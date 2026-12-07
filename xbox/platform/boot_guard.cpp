// SPDX-License-Identifier: GPL-3.0-or-later
// The crash-loop guard: the file half. The policy itself is in the header, so it
// can be read (and tested) without a file system; this is the part that has to
// survive a console being killed mid-launch.
#include "xbox/platform/boot_guard.h"

#include "xbox/platform/host_fs.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace bbx::platform {
namespace {

constexpr const char* kKeyArmed = "armed=";
constexpr const char* kKeyCrashes = "crashes=";
constexpr const char* kKeyStage = "stage=";

// The stage string lands in a text file that a person may read on a USB stick,
// so it is kept to the characters a stage name needs.
std::string SanitizeStage(std::string_view stage) {
    std::string out;
    out.reserve(std::min<std::size_t>(stage.size(), 64));
    for (const char ch : stage) {
        if (out.size() >= 64) break;
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ' ';
        out.push_back(ok ? ch : '_');
    }
    return out;
}

std::string TrimLine(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
    return std::string(line);
}

}  // namespace

BootGuardRecord BootGuardRecord::Parse(std::string_view text) {
    BootGuardRecord record;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        const std::string line =
            TrimLine(text.substr(at, end == std::string_view::npos ? text.size() - at : end - at));
        at = (end == std::string_view::npos) ? text.size() : end + 1;
        if (line.rfind(kKeyArmed, 0) == 0) {
            record.armed = line.size() > std::strlen(kKeyArmed) && line[std::strlen(kKeyArmed)] == '1';
        } else if (line.rfind(kKeyCrashes, 0) == 0) {
            const char* digits = line.c_str() + std::strlen(kKeyCrashes);
            record.crashes = std::clamp(static_cast<int>(std::strtol(digits, nullptr, 10)), 0, 1000);
        } else if (line.rfind(kKeyStage, 0) == 0) {
            record.stage = SanitizeStage(line.substr(std::strlen(kKeyStage)));
        }
    }
    // A record whose stage is empty tells us nothing; treat it as no record so a
    // half-written file cannot put a launch into safe mode on its own.
    if (record.stage.empty()) record.armed = false;
    return record;
}

std::string BootGuardRecord::Serialize() const {
    std::string out;
    out += "# bbxbox boot guard: written before every launch, removed once the\n";
    out += "# app has presented frames for 20 seconds. Do not edit by hand unless a\n";
    out += "# build is stuck: delete this file to start from a clean launch.\n";
    out += kKeyArmed;
    out += armed ? "1" : "0";
    out += "\n";
    out += kKeyCrashes;
    out += std::to_string(crashes);
    out += "\n";
    out += kKeyStage;
    out += SanitizeStage(stage);
    out += "\n";
    return out;
}

void BootGuard::Bind(std::string local_state) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (bound_) return;
    local_state_ = std::move(local_state);
    path_ = bbx::hostfs::JoinPath(local_state_, kBootGuardFlagName);
    bound_ = true;
}

bool BootGuard::Bound() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bound_;
}

std::string BootGuard::Stage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stage_;
}

int BootGuard::Crashes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return crashes_;
}

bool BootGuard::Armed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return armed_;
}

bool BootGuard::SafeMode() const { return safe_mode_.load(std::memory_order_relaxed); }

BootGuardDecision BootGuard::Begin(std::string_view stage) {
    std::lock_guard<std::mutex> lock(mutex_);
    BootGuardDecision decision;
    if (!bound_) {
        // No LocalState means no memory of the last launch: run the normal path
        // and say so through the decision (last_stage stays empty).
        decision.safe_mode = false;
        return decision;
    }
    if (begun_) {
        decision.safe_mode = safe_mode_.load(std::memory_order_relaxed);
        decision.previous_crashes = crashes_;
        decision.crashes = crashes_;
        decision.last_stage = stage_;
        return decision;
    }
    BootGuardRecord previous;
    if (const int handle = bbx::hostfs::Open(path_, bbx::hostfs::kRead); handle >= 0) {
        char buffer[512] = {};
        const std::int64_t got =
            bbx::hostfs::Read(handle, buffer, sizeof(buffer) - 1);
        (void)bbx::hostfs::Close(handle);
        if (got > 0) {
            previous = BootGuardRecord::Parse(std::string_view(buffer, static_cast<std::size_t>(got)));
        }
    }
    decision = DecideFromRecord(previous);
    safe_mode_.store(decision.safe_mode, std::memory_order_relaxed);
    crashes_ = decision.crashes;
    armed_ = true;
    stage_ = SanitizeStage(stage.empty() ? std::string_view(boot_stage::kBoot) : stage);
    begun_ = true;
    WriteLocked(armed_, crashes_, stage_);
    return decision;
}

void BootGuard::SetStage(std::string_view stage) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bound_ || !armed_) return;
    const std::string next = SanitizeStage(stage);
    if (next == stage_) return;  // a per-frame caller costs one string compare
    stage_ = next;
    WriteLocked(armed_, crashes_, stage_);
}

bool BootGuard::FramePresented(double seconds_running) {
    if (!armed_) return false;                     // never begun, or already cleared
    if (cleared_.load(std::memory_order_relaxed)) return false;
    if (seconds_running < kBootGuardHealthySeconds) return false;
    // One clear per process, and only the thread that wins it writes.
    if (cleared_.exchange(true, std::memory_order_relaxed)) return false;
    Clear();
    return true;
}

void BootGuard::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bound_) return;
    if (!path_.empty()) (void)bbx::hostfs::Unlink(path_);
    armed_ = false;
    crashes_ = 0;
    stage_ = boot_stage::kHealthy;
}

void BootGuard::WriteLocked(bool armed, int crashes, std::string_view stage) {
    if (!bound_) return;
    const std::string text = BootGuardRecord{armed, crashes, std::string(stage)}.Serialize();
    // Truncate, write, flush, close: the file has to be right if the process is
    // killed in the next instruction, because that is the only case it exists for.
    const int handle = bbx::hostfs::Open(path_, bbx::hostfs::kWrite | bbx::hostfs::kCreate |
                                                    bbx::hostfs::kTruncate);
    if (handle < 0) return;
    (void)bbx::hostfs::Write(handle, text.data(), static_cast<std::uint64_t>(text.size()));
    (void)bbx::hostfs::Flush(handle);
    (void)bbx::hostfs::Close(handle);
}

BootGuard& Guard() {
    static BootGuard guard;
    return guard;
}

BootGuardDecision BootGuardStart(const std::string& local_state) {
    Guard().Bind(local_state);
    return Guard().Begin(boot_stage::kBoot);
}

void BootGuardStage(std::string_view stage) { Guard().SetStage(stage); }

bool BootGuardHealthyTick(double seconds_running) {
    return Guard().FramePresented(seconds_running);
}

bool InSafeMode() { return Guard().SafeMode(); }

}  // namespace bbx::platform
