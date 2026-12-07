// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU progress watch, as described in bbx_gpu_watch.h: the fence's progress
// history in, a present gate and a hang latch out.
#include "src/host/d3d12/bbx_gpu_watch.h"

#include <algorithm>
#include <cstdio>

namespace bbx::d3d12 {
namespace {

// A clock that went backwards is not evidence of progress: it is clamped to the
// last sample, so a caller with a coarse or adjust-on-sync timer cannot make the
// watch forget a stall.
std::uint64_t Since(std::uint64_t now_ms, std::uint64_t then_ms) {
    return now_ms > then_ms ? now_ms - then_ms : 0;
}

PresentGate GateHealthy() {
    PresentGate gate{};
    gate.present = true;
    gate.do_not_wait = true;
    gate.why = "gpu ok";
    return gate;
}

PresentGate GateStalled() {
    PresentGate gate{};
    gate.present = true;
    gate.do_not_wait = true;
    gate.why = "gpu stalled";
    return gate;
}

PresentGate GateHung() {
    PresentGate gate{};
    gate.present = false;
    gate.do_not_wait = false;
    gate.why = "gpu hung";
    return gate;
}

PresentGate GateIdle() {
    PresentGate gate{};
    gate.present = true;
    gate.do_not_wait = true;
    gate.why = "gpu idle";
    return gate;
}

}  // namespace

const char* GpuHealthName(GpuHealth health) {
    switch (health) {
    case GpuHealth::kIdle: return "idle";
    case GpuHealth::kOk: return "ok";
    case GpuHealth::kStalled: return "stalled";
    case GpuHealth::kHung: return "hung";
    }
    return "?";
}

GpuProgressWatch::GpuProgressWatch(GpuHealthConfig config) { Configure(config); }

void GpuProgressWatch::Configure(GpuHealthConfig config) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        if (config_.hang_ms < config_.stall_ms) {
            // A hang threshold below the stall threshold would latch before it had
            // anything to report; the order is the meaning, so it is enforced.
            config_.hang_ms = config_.stall_ms;
        }
    }
    Reset();
}

void GpuProgressWatch::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    last_ = GpuHealthSample{};
    last_.health = GpuHealth::kIdle;
    last_.gate = GateIdle();
    have_sample_ = false;
    quiet_since_ms_ = 0;
    last_completed_ = 0;
}

GpuHealthSample GpuProgressWatch::Sample(std::uint64_t now_ms, std::uint64_t submitted,
                                        std::uint64_t completed) {
    std::lock_guard<std::mutex> lock(mutex_);

    GpuHealthSample sample{};
    sample.submitted = submitted;
    sample.completed = completed;
    sample.outstanding = submitted > completed ? submitted - completed : 0;
    sample.progressed = have_sample_ && completed > last_completed_;

    // A latched hang is final for this device: a fence value that moves again
    // after a wedge is the driver recovering, not the queue becoming usable.
    if (last_.latched) {
        sample.health = GpuHealth::kHung;
        sample.latched = true;
        sample.silent_ms = Since(now_ms, quiet_since_ms_);
        sample.gate = GateHung();
        last_ = sample;
        return sample;
    }

    if (sample.outstanding == 0) {
        quiet_since_ms_ = now_ms;
        sample.health = GpuHealth::kIdle;
        sample.silent_ms = 0;
        sample.gate = GateIdle();
    } else {
        // The clock the silence is measured against: this sample when the last
        // one saw the queue empty or saw a completion, otherwise the sample that
        // last saw progress.
        if (!have_sample_ || sample.progressed || last_.outstanding == 0) {
            quiet_since_ms_ = now_ms;
        }
        sample.silent_ms = Since(now_ms, quiet_since_ms_);
        if (sample.silent_ms >= config_.hang_ms) {
            sample.health = GpuHealth::kHung;
            sample.latched = true;
            sample.gate = GateHung();
        } else if (sample.silent_ms >= config_.stall_ms) {
            sample.health = GpuHealth::kStalled;
            sample.gate = GateStalled();
        } else {
            sample.health = GpuHealth::kOk;
            sample.gate = GateHealthy();
        }
    }

    last_completed_ = completed;
    have_sample_ = true;
    last_ = sample;
    return sample;
}

PresentGate GpuProgressWatch::Gate(std::uint64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return GateLocked(now_ms);
}

PresentGate GpuProgressWatch::GateLocked(std::uint64_t now_ms) const {
    if (last_.latched) { return GateHung(); }
    if (last_.outstanding == 0) { return GateIdle(); }
    const std::uint64_t silent = Since(now_ms, quiet_since_ms_);
    if (silent >= config_.hang_ms) { return GateHung(); }
    if (silent >= config_.stall_ms) { return GateStalled(); }
    return GateHealthy();
}

GpuHealth GpuProgressWatch::Health() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_.health;
}

bool GpuProgressWatch::Hung() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_.latched || last_.health == GpuHealth::kHung;
}

bool GpuProgressWatch::Stalled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_.latched || last_.health == GpuHealth::kStalled || last_.health == GpuHealth::kHung;
}

GpuHealthSample GpuProgressWatch::Last() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_;
}

GpuHealthConfig GpuProgressWatch::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

std::string GpuProgressWatch::Describe() const {
    std::lock_guard<std::mutex> lock(mutex_);
    char line[192];
    std::snprintf(line, sizeof(line),
                  "gpu watch: %s, fence %llu/%llu (%llu outstanding), silent %llu ms "
                  "(stall %llu, hang %llu)%s",
                  GpuHealthName(last_.health), static_cast<unsigned long long>(last_.completed),
                  static_cast<unsigned long long>(last_.submitted),
                  static_cast<unsigned long long>(last_.outstanding),
                  static_cast<unsigned long long>(last_.silent_ms),
                  static_cast<unsigned long long>(config_.stall_ms),
                  static_cast<unsigned long long>(config_.hang_ms),
                  last_.latched ? ", latched" : "");
    return line;
}

bool GpuFrameDiagWanted(const GpuFrameDiag& diag, std::uint64_t first_frames,
                        std::uint64_t slow_ms) {
    if (diag.frame <= first_frames) { return true; }
    if (diag.health != GpuHealth::kOk && diag.health != GpuHealth::kIdle) { return true; }
    // A pacing skip is not evidence of anything: the swapchain said "every buffer
    // is still mine", which is what a loop faster than the refresh sees forever.
    // The gate refusing a present is the opposite: that only happens on a hang.
    if (diag.present == PresentOutcome::kRefusedHung) { return true; }
    if (slow_ms != 0 && diag.end_frame_ms >= slow_ms) { return true; }
    if (diag.removed_reason != 0) { return true; }
    return false;
}

const char* PresentOutcomeName(PresentOutcome outcome) {
    switch (outcome) {
        case PresentOutcome::kPresented: return "presented";
        case PresentOutcome::kPaced: return "paced";
        case PresentOutcome::kRefusedHung: return "refused (hung)";
    }
    return "unknown";
}

std::string FormatGpuFrameDiag(const GpuFrameDiag& diag) {
    char line[448];
    std::snprintf(
        line, sizeof(line),
        "gpu frame %llu: present %llu ms%s, fence %llu/%llu (%u outstanding, %s, silent %llu ms, "
        "removed 0x%08lX); guest draws %llu (+%llu), dispatches %llu (+%llu), PSOs %llu (last %llu us); "
        "untile %llu dispatch(es), %llu slab(s) resident; guest frames %u (+%u dropped)",
        static_cast<unsigned long long>(diag.frame),
        static_cast<unsigned long long>(diag.end_frame_ms),
        diag.present == PresentOutcome::kRefusedHung
            ? " (refused: gpu hung)"
            : (diag.present == PresentOutcome::kPaced ? " (paced: buffers still drawing)" : ""),
        static_cast<unsigned long long>(diag.completed), static_cast<unsigned long long>(diag.submitted),
        diag.outstanding, GpuHealthName(diag.health),
        static_cast<unsigned long long>(diag.silent_ms),
        static_cast<unsigned long>(static_cast<std::uint32_t>(diag.removed_reason)),
        static_cast<unsigned long long>(diag.draws),
        static_cast<unsigned long long>(diag.draws_frame),
        static_cast<unsigned long long>(diag.dispatches),
        static_cast<unsigned long long>(diag.dispatches_frame),
        static_cast<unsigned long long>(diag.pso_created),
        static_cast<unsigned long long>(diag.pso_last_us),
        static_cast<unsigned long long>(diag.untile_dispatches),
        static_cast<unsigned long long>(diag.slabs_resident), diag.guest_frames,
        diag.guest_frames_dropped);
    std::string out = line;
    if (diag.submit_ms != 0 || diag.dxgi_present_ms != 0) {
        char split[80];
        std::snprintf(split, sizeof(split), "; end_frame split submit %llu ms + dxgi %llu ms",
                      static_cast<unsigned long long>(diag.submit_ms),
                      static_cast<unsigned long long>(diag.dxgi_present_ms));
        out += split;
    }
    if (diag.vs_key != 0 || diag.ps_key != 0) {
        char keys[96];
        // The two cache keys are the shaders the frame's last draw named: the
        // first thing to compare against the bake's manifest on the next run.
        std::snprintf(keys, sizeof(keys), "; last draw vs %016llx ps %016llx",
                      static_cast<unsigned long long>(diag.vs_key),
                      static_cast<unsigned long long>(diag.ps_key));
        out += keys;
    }
    return out;
}

const char* GpuSubmitKindName(GpuSubmitKind kind) {
    switch (kind) {
        case GpuSubmitKind::kUnknown: return "unknown";
        case GpuSubmitKind::kUntile: return "untile";
        case GpuSubmitKind::kUpload: return "upload";
        case GpuSubmitKind::kCopy: return "copy";
        case GpuSubmitKind::kReadback: return "readback";
        case GpuSubmitKind::kPresent: return "present";
        case GpuSubmitKind::kCompute: return "compute";
        case GpuSubmitKind::kGraphics: return "graphics";
        case GpuSubmitKind::kSignal: return "signal";
        case GpuSubmitKind::kAtlas: return "atlas";
        case GpuSubmitKind::kSelftest: return "selftest";
    }
    return "unknown";
}

namespace {

int FormatSubmitLine(char* buf, std::size_t cap, const GpuSubmitRecord& rec,
                     bool show_done, std::uint64_t completed_fence) {
    char slab_buf[24];
    if (rec.slab == GpuSubmitRecord::kNoSlab) {
        std::snprintf(slab_buf, sizeof(slab_buf), "none");
    } else {
        std::snprintf(slab_buf, sizeof(slab_buf), "%u", rec.slab);
    }
    char dur_buf[32];
    if (rec.submit_ms == GpuSubmitRecord::kInFlight) {
        std::snprintf(dur_buf, sizeof(dur_buf), "IN_SUBMIT");
    } else {
        std::snprintf(dur_buf, sizeof(dur_buf), "%u ms", rec.submit_ms);
    }
    const char* status = "";
    if (show_done) {
        status = (rec.fence <= completed_fence) ? " [done]" : " [PENDING]";
    }
    if (rec.tag != 0) {
        return std::snprintf(
            buf, cap,
            "#%llu fence=%llu type=%s dispatch=(%u,%u,%u) bytes=%llu slab=%s ops=%u cpu=%s "
            "t=%llums tag=0x%016llx%s",
            static_cast<unsigned long long>(rec.seq),
            static_cast<unsigned long long>(rec.fence), GpuSubmitKindName(rec.kind),
            rec.dispatch_x, rec.dispatch_y, rec.dispatch_z,
            static_cast<unsigned long long>(rec.bytes), slab_buf, rec.ops, dur_buf,
            static_cast<unsigned long long>(rec.timestamp_ms),
            static_cast<unsigned long long>(rec.tag), status);
    }
    return std::snprintf(
        buf, cap,
        "#%llu fence=%llu type=%s dispatch=(%u,%u,%u) bytes=%llu slab=%s ops=%u cpu=%s t=%llums%s",
        static_cast<unsigned long long>(rec.seq), static_cast<unsigned long long>(rec.fence),
        GpuSubmitKindName(rec.kind), rec.dispatch_x, rec.dispatch_y, rec.dispatch_z,
        static_cast<unsigned long long>(rec.bytes), slab_buf, rec.ops, dur_buf,
        static_cast<unsigned long long>(rec.timestamp_ms), status);
}

}  // namespace

std::string FormatGpuSubmitRecord(const GpuSubmitRecord& rec) {
    char line[256];
    FormatSubmitLine(line, sizeof(line), rec, false, 0);
    return line;
}

bool GpuSubmitRingDumpWanted(const GpuFrameDiag& diag, std::uint64_t slow_present_ms) {
    if (diag.health == GpuHealth::kHung || diag.present == PresentOutcome::kRefusedHung) {
        return true;
    }
    if (diag.removed_reason != 0) { return true; }
    if (slow_present_ms != 0 && diag.end_frame_ms > slow_present_ms) { return true; }
    return false;
}

void GpuSubmitRing::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    slots_.fill(GpuSubmitRecord{});
    total_ = 0;
}

std::uint64_t GpuSubmitRing::Begin(const GpuSubmitRecord& meta, std::uint64_t fence,
                                   std::uint64_t timestamp_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t seq = ++total_;
    GpuSubmitRecord rec = meta;
    rec.seq = seq;
    rec.fence = fence;
    rec.timestamp_ms = timestamp_ms;
    rec.submit_ms = GpuSubmitRecord::kInFlight;
    slots_[static_cast<std::size_t>((seq - 1) % kCapacity)] = rec;
    return seq;
}

void GpuSubmitRing::Complete(std::uint64_t seq, std::uint32_t submit_ms) {
    if (seq == 0) { return; }
    std::lock_guard<std::mutex> lock(mutex_);
    GpuSubmitRecord& slot = slots_[static_cast<std::size_t>((seq - 1) % kCapacity)];
    if (slot.seq == seq) {
        slot.submit_ms = submit_ms;
    }
}

std::size_t GpuSubmitRing::Snapshot(std::array<GpuSubmitRecord, kCapacity>& out,
                                    bool non_blocking) const {
    std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
    if (non_blocking) {
        if (!lock.try_lock()) { return 0; }
    } else {
        lock.lock();
    }
    const std::size_t count =
        total_ < kCapacity ? static_cast<std::size_t>(total_) : kCapacity;
    const std::uint64_t oldest_seq = total_ - count + 1;
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = slots_[static_cast<std::size_t>((oldest_seq + i - 1) % kCapacity)];
    }
    return count;
}

std::size_t GpuSubmitRing::FormatTo(char* out, std::size_t cap, std::uint64_t completed_fence,
                                    bool non_blocking) const {
    if (out == nullptr || cap == 0) { return 0; }
    out[0] = '\0';
    std::array<GpuSubmitRecord, kCapacity> snap{};
    const std::size_t count = Snapshot(snap, non_blocking);
    std::size_t pos = 0;
    auto append = [&](const char* text) {
        if (pos + 1 >= cap) { return; }
        const int n = std::snprintf(out + pos, cap - pos, "%s", text);
        if (n > 0) {
            const std::size_t avail = cap - pos - 1;
            pos += static_cast<std::size_t>(n) < avail ? static_cast<std::size_t>(n) : avail;
        }
    };
    char header[128];
    if (count == 0) {
        std::snprintf(header, sizeof(header),
                      "gpu submit ring: 0 entries (completed fence=%llu)\n",
                      static_cast<unsigned long long>(completed_fence));
        append(header);
        return pos;
    }
    std::snprintf(header, sizeof(header),
                  "gpu submit ring: last %zu submit(s) (completed fence=%llu, oldest->newest):\n",
                  count, static_cast<unsigned long long>(completed_fence));
    append(header);
    for (std::size_t i = 0; i < count; ++i) {
        char line[280];
        FormatSubmitLine(line, sizeof(line), snap[i], true, completed_fence);
        append("  submit[");
        char idx[32];
        std::snprintf(idx, sizeof(idx), "%zu]: ", i);
        append(idx);
        append(line);
        append("\n");
    }
    return pos;
}

std::string GpuSubmitRing::Format(std::uint64_t completed_fence) const {
    char buf[2800];
    const std::size_t written = FormatTo(buf, sizeof(buf), completed_fence, false);
    return std::string(buf, written);
}

std::uint64_t GpuSubmitRing::TotalRecorded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_;
}

}  // namespace bbx::d3d12
