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

}  // namespace bbx::d3d12
