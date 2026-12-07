// SPDX-License-Identifier: GPL-3.0-or-later
// Present mode, tearing and 60 Hz pacing.
//
// Three console rules, learned the hard way by every UWP port:
//   1. DXGI_PRESENT_ALLOW_TEARING is legal only when the swapchain was created
//      with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING *and* CheckFeatureSupport says
//      yes *and* vsync is off. Anything else is DXGI_ERROR_INVALID_CALL.
//   2. With vsync on, presenting more than once per refresh costs a frame.
//   3. At 60 Hz, a frame that misses 16.67 ms must not be followed by a second
//      missed deadline: catch up once, then settle.
#pragma once

#include <cstdint>

namespace bbx::d3d12 {

enum class PresentMode : std::uint8_t {
    kVsync = 0,      // FLIP_DISCARD, SyncInterval 1
    kTearing,        // FLIP_DISCARD, SyncInterval 0, ALLOW_TEARING
    kComposed,       // SyncInterval 0 without tearing (Xbox composition clock)
};

struct PresentConfig {
    bool vsync = true;
    bool tearing_supported = false;      // DXGI_FEATURE_PRESENT_ALLOW_TEARING
    bool allow_tearing_setting = false;  // Xbox default: off (vsync=1, allow_tearing=0)
    bool hdr = false;                    // affects only the colour space, not the mode
};

struct PresentDecision {
    PresentMode mode = PresentMode::kVsync;
    std::uint32_t sync_interval = 1;
    std::uint32_t flags = 0;   // DXGI_PRESENT_*; only ALLOW_TEARING is ever set
    bool swapchain_allow_tearing = false;  // the flag the swapchain must be created with
};

// The whole rule, in one function, with the reason in the log if a request is
// not honoured.
[[nodiscard]] PresentDecision DecidePresent(const PresentConfig& config,
                                            std::uint32_t refresh_hz = 60);

// Pacing. The swapchain's waitable object does the waiting; this decides
// whether to present, to skip (the compositor already has the previous frame)
// and how many deadlines have been missed.
class FramePacer {
public:
    FramePacer(std::uint32_t refresh_hz, std::uint32_t max_in_flight = 2);

    // `now_ns` is the monotonic clock at the top of the frame. Returns 1 when a
    // frame should be presented on this call and 0 when it is too early -- the
    // swapchain's waitable has not signalled, and presenting anyway would cost
    // the frame the previous present just bought. `late()` then says whether
    // the caller should skip the waitable wait for this frame (a deadline was
    // already missed: catch up once, do not compound it).
    std::uint32_t OnFrame(std::uint64_t now_ns);
    [[nodiscard]] bool late() const { return late_; }

    // Called after a present with the time it happened; used to learn the
    // compositor's actual period (some panels are 59.94 Hz).
    void OnPresented(std::uint32_t count, std::uint64_t now_ns);

    [[nodiscard]] std::uint64_t period_ns() const { return period_ns_; }
    [[nodiscard]] std::uint32_t missed() const { return missed_; }
    [[nodiscard]] std::uint32_t presented() const { return presented_; }

    void SetRefresh(std::uint32_t refresh_hz);

private:
    std::uint64_t period_ns_ = 16'666'667;
    std::uint64_t last_present_ns_ = 0;
    bool started_ = false;
    bool late_ = false;
    std::uint32_t max_in_flight_ = 2;
    std::uint32_t missed_ = 0;
    std::uint32_t presented_ = 0;
};

struct HostPresentDecision {
    bool should_present = false;
    bool is_heartbeat = false;
    std::uint32_t sleep_ms = 0;  // bounded sleep so WinRT input/events stay responsive
};

// Strictly paces the UWP host UI/game present loop to `fps_cap` (default 30 FPS
// = 33.333 ms, 60 FPS = 16.667 ms) and skips redundant host presents when no new
// guest frame arrived and no UI animation/input requires a redraw.
//
// While idle (e.g. Bloodborne loading screens or static launcher menu), emits a
// low-rate heartbeat present (default 250 ms = 4 Hz = 20 presents per 5 s) so
// the Xbox compositor stays live and StallWatchdog (`delta_presents < 5`) never
// false-triggers.
class HostPresentPacer {
public:
    static constexpr std::uint32_t kDefaultFpsCap = 30;
    static constexpr std::uint64_t kDefaultHeartbeatNs = 250'000'000ull;  // 4 Hz
    static constexpr std::uint32_t kMaxSleepMs = 16;

    explicit HostPresentPacer(std::uint32_t fps_cap = kDefaultFpsCap,
                              std::uint64_t heartbeat_ns = kDefaultHeartbeatNs);

    void SetFpsCap(std::uint32_t fps_cap);
    [[nodiscard]] std::uint32_t fps_cap() const { return fps_cap_; }
    [[nodiscard]] std::uint64_t frame_period_ns() const { return frame_period_ns_; }
    [[nodiscard]] std::uint64_t heartbeat_ns() const { return heartbeat_ns_; }

    // Decide whether to record & present at `now_ns`.
    //  * `content_dirty`: a new guest frame is pending, the user interacted with
    //    UI/overlay, or an active progress animation requires a redraw.
    //  * `prev_paced`: the prior attempt was deferred by the waitable object or
    //    DXGI_ERROR_WAS_STILL_DRAWING. Enforces a full `frame_period_ns_`
    //    cooldown so the loop never spin-submits Present().
    [[nodiscard]] HostPresentDecision Evaluate(std::uint64_t now_ns,
                                               bool content_dirty,
                                               bool prev_paced = false) const;

    // Update deadlines after calling DrawFrame/Present. Never accumulates burst
    // catch-up debt across long stalls (e.g. multi-second shader/menu loads).
    void RecordPresent(std::uint64_t now_ns, bool paced = false);
    void RecordSkip() { ++skipped_; }

    [[nodiscard]] std::uint64_t presented() const { return presented_; }
    [[nodiscard]] std::uint64_t skipped() const { return skipped_; }
    [[nodiscard]] std::uint64_t paced_backoffs() const { return paced_backoffs_; }
    [[nodiscard]] std::uint64_t last_present_ns() const { return last_present_ns_; }

private:
    std::uint32_t fps_cap_ = kDefaultFpsCap;
    std::uint64_t frame_period_ns_ = 33'333'333ull;
    std::uint64_t heartbeat_ns_ = kDefaultHeartbeatNs;
    std::uint64_t last_present_ns_ = 0;
    std::uint64_t next_deadline_ns_ = 0;
    bool started_ = false;
    bool last_was_paced_ = false;
    std::uint64_t presented_ = 0;
    std::uint64_t skipped_ = 0;
    std::uint64_t paced_backoffs_ = 0;
};

}  // namespace bbx::d3d12
