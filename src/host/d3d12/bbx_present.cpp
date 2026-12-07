// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/d3d12/bbx_present.h"

#include <algorithm>

namespace bbx::d3d12 {
namespace {
// DXGI_PRESENT_ALLOW_TEARING. Repeated rather than included so this file
// compiles (and its test runs) without the SDK.
constexpr std::uint32_t kDxgiPresentAllowTearing = 0x200;
}  // namespace

PresentDecision DecidePresent(const PresentConfig& config, std::uint32_t refresh_hz) {
    PresentDecision d;
    const bool want_tearing = !config.vsync && config.allow_tearing_setting;
    if (want_tearing && config.tearing_supported) {
        d.mode = PresentMode::kTearing;
        d.sync_interval = 0;
        d.flags = kDxgiPresentAllowTearing;
        d.swapchain_allow_tearing = true;
        return d;
    }
    if (!config.vsync) {
        // Tearing was asked for but the display path does not support it (or
        // the player turned it off). SyncInterval 0 without the flag is legal
        // only in composition; it is the safe "as fast as the compositor
        // allows" mode.
        d.mode = PresentMode::kComposed;
        d.sync_interval = 0;
        d.flags = 0;
        d.swapchain_allow_tearing = false;
        return d;
    }
    d.mode = PresentMode::kVsync;
    d.sync_interval = 1;
    d.flags = 0;
    d.swapchain_allow_tearing = false;
    (void)refresh_hz;
    return d;
}

FramePacer::FramePacer(std::uint32_t refresh_hz, std::uint32_t max_in_flight)
    : max_in_flight_(std::max(1u, max_in_flight)) {
    SetRefresh(refresh_hz);
}

void FramePacer::SetRefresh(std::uint32_t refresh_hz) {
    if (refresh_hz == 0) refresh_hz = 60;
    period_ns_ = 1'000'000'000ull / refresh_hz;
}

std::uint32_t FramePacer::OnFrame(std::uint64_t now_ns) {
    if (!started_) {
        started_ = true;
        last_present_ns_ = now_ns;
        late_ = false;
        return 1;
    }
    const std::uint64_t since = now_ns > last_present_ns_ ? now_ns - last_present_ns_ : 0;
    // A frame that arrives before the compositor's period (with a small
    // tolerance for clock and scheduling jitter) must not be presented: the
    // swapchain would block on its waitable and the present would be charged to
    // the next period.
    if (since + period_ns_ / 8 < period_ns_) {
        late_ = false;
        return 0;
    }
    // One deadline missed: present now without waiting for the next, so the
    // stutter does not double. Two or more: count it, the frame is late anyway.
    late_ = since >= period_ns_ * 3 / 2;
    if (since >= 2 * period_ns_) ++missed_;
    return 1;
}

void FramePacer::OnPresented(std::uint32_t count, std::uint64_t now_ns) {
    if (count == 0) return;
    presented_ += count;
    // Learn the real period: a 59.94 Hz panel is 16.683 ms, and pacing to
    // 16.667 there produces a periodic missed deadline.
    if (started_ && now_ns > last_present_ns_) {
        const std::uint64_t observed = now_ns - last_present_ns_;
        if (observed > period_ns_ / 2 && observed < period_ns_ * 3 / 2) {
            period_ns_ = (period_ns_ * 7 + observed) / 8;  // slow, stable average
        }
    }
    started_ = true;
    last_present_ns_ = now_ns;
    (void)max_in_flight_;
}

namespace {
std::uint32_t BoundedSleepMs(std::uint64_t remaining_ns, std::uint32_t max_sleep_ms) {
    if (remaining_ns == 0) return 0;
    // Sleep until at least 1 ms boundary (never busy-spin while waiting > 0.5 ms).
    const std::uint64_t ms = remaining_ns / 1'000'000ull;
    if (ms == 0) return 1u;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(ms, max_sleep_ms));
}
}  // namespace

HostPresentPacer::HostPresentPacer(std::uint32_t fps_cap, std::uint64_t heartbeat_ns)
    : heartbeat_ns_(heartbeat_ns == 0 ? kDefaultHeartbeatNs : heartbeat_ns) {
    SetFpsCap(fps_cap);
}

void HostPresentPacer::SetFpsCap(std::uint32_t fps_cap) {
    if (fps_cap == 0) fps_cap = kDefaultFpsCap;
    if (fps_cap > 120u) fps_cap = 120u;
    if (fps_cap_ == fps_cap && frame_period_ns_ != 0) return;
    fps_cap_ = fps_cap;
    frame_period_ns_ = 1'000'000'000ull / fps_cap_;
    if (started_) {
        // Re-clamp pending deadline immediately when toggling 30 <-> 60 FPS so
        // lowering the cap takes effect on the very next frame and raising it
        // does not stall on the longer old period.
        next_deadline_ns_ = last_present_ns_ + frame_period_ns_;
    }
}

HostPresentDecision HostPresentPacer::Evaluate(std::uint64_t now_ns,
                                               bool content_dirty,
                                               bool prev_paced) const {
    HostPresentDecision d{};
    if (!started_) {
        d.should_present = true;
        return d;
    }

    // Small 0.5 ms slack absorbs OS Sleep() jitter without allowing fps_cap overshoot.
    constexpr std::uint64_t kJitterSlackNs = 500'000ull;

    // After a WAS_STILL_DRAWING / waitable timeout, enforce a full frame_period_ns_
    // cooldown strictly (zero slack) so Present() is never spin-submitted.
    if (prev_paced || last_was_paced_) {
        const std::uint64_t cooldown_end = last_present_ns_ + frame_period_ns_;
        if (now_ns < cooldown_end) {
            d.should_present = false;
            d.sleep_ms = BoundedSleepMs(cooldown_end - now_ns, kMaxSleepMs);
            return d;
        }
    }

    const std::uint64_t target_deadline = next_deadline_ns_;
    if (content_dirty) {
        if (now_ns + kJitterSlackNs < target_deadline) {
            d.should_present = false;
            d.sleep_ms = BoundedSleepMs(target_deadline - now_ns, kMaxSleepMs);
            return d;
        }
        d.should_present = true;
        return d;
    }

    // Idle / static screen: skip redundant presents until the heartbeat period
    // elapses (4 Hz keeps the Xbox compositor and 5 s StallWatchdog healthy).
    const std::uint64_t effective_heartbeat = std::max(heartbeat_ns_, frame_period_ns_);
    const std::uint64_t heartbeat_due = last_present_ns_ + effective_heartbeat;
    const std::uint64_t due = std::max(target_deadline, heartbeat_due);
    if (now_ns + kJitterSlackNs < due) {
        d.should_present = false;
        d.sleep_ms = BoundedSleepMs(due - now_ns, kMaxSleepMs);
        return d;
    }
    d.should_present = true;
    d.is_heartbeat = true;
    return d;
}

void HostPresentPacer::RecordPresent(std::uint64_t now_ns, bool paced) {
    if (paced) {
        ++paced_backoffs_;
        last_was_paced_ = true;
        started_ = true;
        last_present_ns_ = now_ns;
        next_deadline_ns_ = now_ns + frame_period_ns_;
        return;
    }
    ++presented_;
    last_was_paced_ = false;
    if (started_) {
        const std::uint64_t next_fixed = next_deadline_ns_ + frame_period_ns_;
        // Preserve steady drift-free cadence when close to deadline, but never
        // accumulate burst catch-up debt if a frame stalled past one period.
        if (next_fixed > now_ns && (next_fixed - now_ns) <= frame_period_ns_) {
            next_deadline_ns_ = next_fixed;
        } else {
            next_deadline_ns_ = now_ns + frame_period_ns_;
        }
    } else {
        started_ = true;
        next_deadline_ns_ = now_ns + frame_period_ns_;
    }
    last_present_ns_ = now_ns;
}

}  // namespace bbx::d3d12
