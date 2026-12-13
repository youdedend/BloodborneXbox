// SPDX-License-Identifier: GPL-3.0-or-later
// Is the GPU still making progress? The one question that decides whether the
// presenting thread is allowed to call DXGI Present, and whether the guest's
// threads are allowed to submit anything else.
//
// Why this exists (docs/ARCHITECTURE_XBOX_D3D12.md §10, docs/d3d12-backend.md §5):
//
//   `IDXGISwapChain3::Present` is a *blocking* call. On a flip-model swapchain
//   the runtime waits for a back buffer to become free, and on a console that
//   wait is inside the kernel-mode driver: if the GPU never retires the work a
//   buffer holds, Present never returns. The thread that called it is the
//   launcher's only presenting thread, so the television keeps the last picture
//   and the shell's compositor - which shares the same GPU - is waiting behind
//   it. That is a frozen console, not a dropped frame, and it is what a first
//   real guest draw produced on Series S: presents 58473 -> 58478 -> 58479, then
//   `ui_phase=EndFrame_Present` for five seconds until the watchdog exited.
//
//   The fix has two halves and this file is the decision half:
//
//   * never let a wait be unbounded (the callers pass a budget to every fence
//     wait), and
//   * never *present* while the GPU has stopped retiring submissions, so a
//     wedged queue is noticed by this watch and not by the compositor.
//
// What it watches is the only thing a driver cannot lie about: the timeline
// fence. `submitted` is a monotonic count of submissions the CPU has handed to
// the queue, `completed` the value the GPU has signalled. If `submitted` is
// ahead of `completed` and `completed` has not moved for `hang_ms`, the queue is
// wedged: not "slow", not "a big upload" - a submission older than 700 ms
// that has produced no completion at all.
//
// The thresholds are deliberately far apart (default 250 ms to *report* a stall,
// 700 ms to declare a hang) because the two answers are different: a stall is
// a diagnostic line ("this frame waited 380 ms on the GPU"), a hang latches the
// device out and the process exits to protect the console. A legitimate
// 300 ms GPU hitch is therefore a log line, not an exit. 700 ms and not the
// old 1500 ms: on-console the whole console dies ~1-1.5 s after a wedge begins
// (two runs lost that race and died unflushed; one run won at 1500 ms) - the
// latch has to flush the logs first.
//
// Device-free on purpose: `tests/gpu_watch_test.cpp` pins every transition on
// the build machine with an injected clock, so the state machine that decides
// whether a console freezes is tested without a console.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>

namespace bbx::d3d12 {

// What the watch says about the queue. kIdle and kOk are the healthy pair.
enum class GpuHealth : std::uint8_t {
    kIdle = 0,   // nothing outstanding: the last sample saw submitted <= completed
    kOk,         // work is outstanding and the GPU is retiring it
    kStalled,    // outstanding work has not retired for `stall_ms` (report it)
    kHung,       // ... for `hang_ms`, and this latches until Reset()
};

[[nodiscard]] const char* GpuHealthName(GpuHealth health);

// Whether a caller may present, and whether the present must be the
// non-blocking form. `do_not_wait` is what keeps a *stalled* queue from turning
// into a frozen compositor: the fence watchdog has the lead time of one frame.
struct PresentGate {
    bool present = true;      // false: skip this present entirely
    bool do_not_wait = false; // true: pass DXGI_PRESENT_DO_NOT_WAIT
    const char* why = "ok";   // a static string, for the log
    [[nodiscard]] bool operator==(const PresentGate& other) const {
        return present == other.present && do_not_wait == other.do_not_wait;
    }
};

struct GpuHealthConfig {
    // Outstanding work older than this is a *stall*: the frame waited, the log
    // says how long, and the present becomes non-blocking.
    std::uint64_t stall_ms = 250;
    // Outstanding work with no completion at all for this long is a hang. The
    // callers latch the device out on it (DXGI_ERROR_DEVICE_HUNG) and stop
    // submitting, which is what lets the watchdog exit cleanly.
    std::uint64_t hang_ms = 700;
};

struct GpuHealthSample {
    GpuHealth health = GpuHealth::kIdle;
    std::uint64_t submitted = 0;
    std::uint64_t completed = 0;
    std::uint64_t outstanding = 0;  // submissions the GPU has not retired
    std::uint64_t silent_ms = 0;    // how long `completed` has stood still
    bool progressed = false;        // `completed` moved since the previous sample
    bool latched = false;           // the watch declared a hang (sticky)
    // The gate this sample implies, so a caller cannot read the health and then
    // decide something else: one answer, one place.
    PresentGate gate{};
};

// The state machine. Thread-safe: the guest thread samples it on every submit
// and the presenting thread on every frame, and neither may see the other's
// half-written sample.
class GpuProgressWatch {
public:
    explicit GpuProgressWatch(GpuHealthConfig config = {});

    // A sample with the caller's monotonic millisecond clock (`now_ms` must not
    // go backwards; a caller whose clock does is clamped, not trusted).
    GpuHealthSample Sample(std::uint64_t now_ms, std::uint64_t submitted, std::uint64_t completed);

    // 100% non-blocking sample for the high-priority hardware watchdog thread.
    // Uses `std::try_to_lock` on `mutex_` and falls back to lock-free atomic
    // shadow fields if another thread is stalled/suspended while holding
    // `mutex_`. Never waits on a lock and never allocates.
    GpuHealthSample SampleNonBlocking(std::uint64_t now_ms, std::uint64_t submitted,
                                      std::uint64_t completed);

    // The gate for `now_ms` without a new fence reading: what a caller that has
    // no fresher numbers (a second wait in the same frame) should ask.
    PresentGate Gate(std::uint64_t now_ms) const;

    [[nodiscard]] GpuHealth Health() const;
    [[nodiscard]] bool Hung() const;
    // Lock-free sticky hang latch read (safe from watchdog/crash paths).
    [[nodiscard]] bool HungLockFree() const {
        return atomic_latched_.load(std::memory_order_acquire);
    }
    // Lock-free reads of the last outstanding submission count and health
    // (safe from the watchdog thread without touching mutex_).
    [[nodiscard]] std::uint64_t LastOutstandingLockFree() const {
        return atomic_last_outstanding_.load(std::memory_order_acquire);
    }
    // How long the completed fence has not moved while work is outstanding
    // (0 = progress or empty queue). Driver-free atomic shadow: the watchdog's
    // 1500 ms fence-stall hard-abort reads it even when the sacrificial
    // gpu-sampler is frozen inside a wedged GetCompletedValue.
    [[nodiscard]] std::uint64_t LastSilentMsLockFree() const {
        return atomic_last_silent_ms_.load(std::memory_order_acquire);
    }
    [[nodiscard]] GpuHealth HealthLockFree() const {
        return static_cast<GpuHealth>(atomic_health_.load(std::memory_order_acquire));
    }
    // Sampler-mirrored completed fence value: <=250 ms stale, never ahead of
    // the real fence (it is only ever written from a real GetCompletedValue
    // sample). Conservative answer for submit-path retirement checks that must
    // not issue a live fence query under gpu_mutex (run-H class: a fence query
    // on the MemWrite thread blocks forever under a wedged driver).
    [[nodiscard]] std::uint64_t CompletedLockFree() const {
        return atomic_last_completed_.load(std::memory_order_acquire);
    }
    // kStalled or kHung: anything but "the queue is healthy".
    [[nodiscard]] bool Stalled() const;
    [[nodiscard]] GpuHealthSample Last() const;
    [[nodiscard]] GpuHealthConfig config() const;
    // Clears the latch and the progress history. Only a new device calls it: a
    // queue that wedged once is not trusted again by the same boot.
    void Reset();
    // A new device's thresholds: the watch is a member of the device, so a
    // second Create() reconfigures this one instead of assigning a new one.
    void Configure(GpuHealthConfig config);
    [[nodiscard]] std::string Describe() const;
    // Format the health line into a caller-provided stack buffer (zero heap
    // allocation). When `non_blocking` is true, uses `try_to_lock` and falls
    // back to the atomic shadow snapshot if `mutex_` is held.
    std::size_t FormatDescribeTo(char* out, std::size_t cap, bool non_blocking = false) const;

private:
    GpuHealthSample SampleLocked(std::uint64_t now_ms, std::uint64_t submitted,
                                 std::uint64_t completed);
    void PublishAtomicsLocked();
    PresentGate GateLocked(std::uint64_t now_ms) const;

    mutable std::mutex mutex_;
    GpuHealthConfig config_;
    GpuHealthSample last_{};
    bool have_sample_ = false;
    // The last `now_ms` that saw either progress or an empty queue.
    std::uint64_t quiet_since_ms_ = 0;
    std::uint64_t last_completed_ = 0;

    // Lock-free atomic shadow mirrored on every locked update and consulted by
    // SampleNonBlocking() / FormatDescribeTo(..., true) if `mutex_` is busy.
    std::atomic<std::uint64_t> atomic_stall_ms_{250};
    std::atomic<std::uint64_t> atomic_hang_ms_{700};
    std::atomic<bool> atomic_latched_{false};
    std::atomic<bool> atomic_have_sample_{false};
    std::atomic<std::uint64_t> atomic_quiet_since_ms_{0};
    std::atomic<std::uint64_t> atomic_last_completed_{0};
    std::atomic<std::uint64_t> atomic_last_submitted_{0};
    std::atomic<std::uint64_t> atomic_last_outstanding_{0};
    std::atomic<std::uint64_t> atomic_last_silent_ms_{0};
    std::atomic<std::uint8_t> atomic_health_{static_cast<std::uint8_t>(GpuHealth::kIdle)};
};

// Pure decision helper for the lock-free UI/present stall watchdog.
// While the guest is running and the app is visible, either `ui-main`'s loop
// heartbeat (`last_ui_heartbeat_ms`) or its flip timestamp (`last_present_ms`)
// going silent for strictly more than `threshold_ms` (default 3,000 ms) means
// the UI/present path is wedged and must be terminated before the Xbox OS
// hard-freezes. `armed_since_ms` floors both timestamps on guest start or
// visibility resume so resuming from the Guide never false-fires.
inline constexpr std::uint64_t kUiPresentWatchdogMs = 3000;

// Independent 1500 ms hard-abort inputs for the Core-0 watchdog (the 71.563 s
// freeze class): the in-thread max_present_ms_abort check runs only AFTER
// Present() returns, so a Present stuck inside DXGI - or a fence with work
// outstanding that stops advancing - must be caught from a driver-free thread
// and dumped straight to disk BEFORE the Xbox TDR (~2 s) wedges the whole
// console (Q64), which is exactly how the last freeze left zero kill lines.
inline constexpr std::uint64_t kPresentInFlightAbortMs = 1500;
inline constexpr std::uint64_t kFenceSilentAbortMs = 1500;

// How long the raw IDXGISwapChain3::Present call has been in flight on any
// thread right now (0 = none), measured around the call itself in
// swapchain.cpp. Lock-free atomic; the watchdog thread reads it without ever
// touching the driver or the swapchain.
[[nodiscard]] std::uint64_t DxgiPresentInFlightMs();

struct UiPresentWatchdogVerdict {
    bool stalled = false;
    bool ui_stalled = false;
    bool present_stalled = false;
    std::uint64_t ui_silent_ms = 0;
    std::uint64_t present_silent_ms = 0;
};

[[nodiscard]] inline UiPresentWatchdogVerdict EvaluateUiPresentWatchdog(
    std::uint64_t now_ms, std::uint64_t last_ui_heartbeat_ms, std::uint64_t last_present_ms,
    std::uint64_t armed_since_ms = 0, std::uint64_t threshold_ms = kUiPresentWatchdogMs) {
    UiPresentWatchdogVerdict v{};
    const std::uint64_t eff_ui =
        last_ui_heartbeat_ms > armed_since_ms ? last_ui_heartbeat_ms : armed_since_ms;
    const std::uint64_t eff_present =
        last_present_ms > armed_since_ms ? last_present_ms : armed_since_ms;
    if (eff_ui != 0 && now_ms > eff_ui) {
        v.ui_silent_ms = now_ms - eff_ui;
        v.ui_stalled = v.ui_silent_ms > threshold_ms;
    }
    if (eff_present != 0 && now_ms > eff_present) {
        v.present_silent_ms = now_ms - eff_present;
        v.present_stalled = v.present_silent_ms > threshold_ms;
    }
    v.stalled = v.ui_stalled || v.present_stalled;
    return v;
}

// ---------------------------------------------------------------------------
// The per-frame diagnostic line: what a frame submitted, how long its present
// took, and what the queue looked like at the end of it.
//
// Written for the first frames of a boot and for every frame that went wrong
// (a present over 250 ms, a stalled or hung queue): the next console run then
// carries the flip number, the draws and dispatches it recorded, the PSO build
// that cost the time, and the device's removed reason - in the log, next to the
// watchdog line, instead of in a stack trace.
// ---------------------------------------------------------------------------
// What the frame's flip did. The distinction is the difference between a log
// that says "gpu hung" twelve thousand times on a healthy console and one that
// says nothing at all: a loop faster than the refresh legitimately gets
// DXGI_ERROR_WAS_STILL_DRAWING from a sync_interval=1 flip-model swapchain, and
// that is pacing, not a fault.
enum class PresentOutcome : std::uint8_t {
    kPresented = 0,   // the swapchain took the flip
    kPaced,           // DXGI_ERROR_WAS_STILL_DRAWING: every buffer still the compositor's
    kRefusedHung,     // the gate refused: the watch latched a hang (or the device is gone)
};

[[nodiscard]] const char* PresentOutcomeName(PresentOutcome outcome);

struct GpuFrameDiag {
    std::uint64_t frame = 0;          // flips presented (Replay::Stats().frames)
    std::uint64_t submitted = 0;      // the device fence, at the end of the frame
    std::uint64_t completed = 0;
    std::uint64_t end_frame_ms = 0;   // submit + Present, wall clock
    std::uint64_t draws = 0;          // guest draws recorded, cumulative
    std::uint64_t dispatches = 0;     // guest dispatches recorded, cumulative
    std::uint64_t draws_frame = 0;    // ... in this frame
    std::uint64_t dispatches_frame = 0;
    std::uint64_t pso_created = 0;    // graphics PSOs built, cumulative
    std::uint64_t pso_last_us = 0;    // the last one's CreateGraphicsPipelineState
    std::uint64_t untile_dispatches = 0;  // UntileCs dispatches, cumulative
    std::uint64_t slabs_resident = 0;     // guest slabs the page table can name
    std::uint64_t vs_key = 0;         // the last draw's VS/PS cache keys
    std::uint64_t ps_key = 0;
    std::uint32_t guest_frames = 0;   // flips the guest submitted (zero-copy or uploaded)
    std::uint32_t guest_frames_dropped = 0;
    GpuHealth health = GpuHealth::kIdle;
    std::uint64_t silent_ms = 0;
    std::uint32_t outstanding = 0;
    long removed_reason = 0;          // GetDeviceRemovedReason(), 0 when S_OK
    PresentOutcome present = PresentOutcome::kPresented;
    std::uint64_t submit_ms = 0;      // CloseAndSubmit() wall clock (optional split)
    std::uint64_t dxgi_present_ms = 0;  // IDXGISwapChain3::Present() wrapper wall clock
    std::uint64_t queue_mutex_wait_ms = 0;  // wait on Device::QueueMutex() before Present()
    std::uint64_t dxgi_call_ms = 0;         // raw IDXGISwapChain3::Present() driver wall clock
};

// One line, no allocation beyond the string: the log has one line's budget.
[[nodiscard]] std::string FormatGpuFrameDiag(const GpuFrameDiag& diag);

// Whether a frame's numbers deserve the line: the first `first_frames` of a
// boot, or any frame that was slow, stalled, hung, or refused by the gate. A
// *paced* flip is deliberately not in that list: at 61 Hz on a 60 Hz panel every
// second frame gets DXGI_ERROR_WAS_STILL_DRAWING, and a diagnostic that fires on
// normal pacing is a 3 MB log, not a diagnostic.
[[nodiscard]] bool GpuFrameDiagWanted(const GpuFrameDiag& diag, std::uint64_t first_frames = 20,
                                      std::uint64_t slow_ms = 250);

// ---------------------------------------------------------------------------
// Pre-submit GPU ring breadcrumb: records the last 8 queue submissions *before*
// `ExecuteCommandLists` / `Signal` enters `SraKmd_arden`, and stamps duration
// once the driver call returns. When the GPU hangs (even if a thread is wedged
// inside `ExecuteCommandLists`) or when `present > 200 ms`, this ring is
// flushed straight to `errors.log` so every silent fence has a name, type,
// dispatch grid, byte count, and slab index.
// ---------------------------------------------------------------------------
inline constexpr std::uint64_t kSlowPresentRingMs = 200;

// Diagnostic switch (`xbox.skip_gpu_untile=1` in bbxbox.ini): suppresses only
// the untile Dispatch() while keeping every barrier, so a GPU hang can be
// split between the untile dispatch and the rest of the submit batch. Set by
// ApplyXboxResourceCaps; checked per dispatch in Replay::DispatchUntile.
inline std::atomic<bool> g_skip_gpu_untile{false};

enum class GpuSubmitKind : std::uint8_t {
    kUnknown = 0,
    kUntile,
    kUpload,
    kCopy,
    kReadback,
    kPresent,
    kCompute,
    kGraphics,
    kSignal,
    kAtlas,
    kSelftest,
};

[[nodiscard]] const char* GpuSubmitKindName(GpuSubmitKind kind);

struct GpuSubmitRecord {
    static constexpr std::uint32_t kNoSlab = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::uint32_t kInFlight = std::numeric_limits<std::uint32_t>::max();

    GpuSubmitKind kind = GpuSubmitKind::kUnknown;
    std::uint32_t ops = 0;             // batch op count (copies/dispatches/draws/clears)
    std::uint64_t seq = 0;             // monotonic 1-based record sequence
    std::uint64_t fence = 0;           // fence value assigned to this submit
    std::uint64_t timestamp_ms = 0;    // monotonic ms right before queue submit
    std::uint32_t dispatch_x = 0;      // untile/compute groups X (graphics: draw count)
    std::uint32_t dispatch_y = 0;      // untile/compute groups Y (graphics: clear count)
    std::uint32_t dispatch_z = 0;      // untile/compute groups Z (graphics: copy count)
    std::uint32_t slab = kNoSlab;      // guest memory slab index, or kNoSlab
    std::uint64_t bytes = 0;           // upload/copy/staging/readback byte count
    std::uint64_t tag = 0;             // optional shader key / first slab / (w<<32|h)
    std::uint32_t submit_ms = kInFlight;  // driver call duration, or kInFlight if inside KMD
};

[[nodiscard]] std::string FormatGpuSubmitRecord(const GpuSubmitRecord& rec);

// Whether `diag` should trigger flushing the pre-submit ring to `errors.log`
// (on any hang, refused present, device-removed code, or present > 200 ms).
[[nodiscard]] bool GpuSubmitRingDumpWanted(const GpuFrameDiag& diag,
                                           std::uint64_t slow_present_ms = kSlowPresentRingMs);

class GpuSubmitRing {
public:
    // 64 so a hang dump keeps the whole submit window (last graphics/atlas
    // submits plus the pending wedge batch) instead of only the final 8.
    static constexpr std::size_t kCapacity = 64;

    GpuSubmitRing() = default;
    GpuSubmitRing(const GpuSubmitRing&) = delete;
    GpuSubmitRing& operator=(const GpuSubmitRing&) = delete;

    // Reset all recorded entries (called on Device::Create).
    void Clear();

    // Record an entry immediately *before* ExecuteCommandLists / Signal. Returns
    // its monotonic sequence number for `Complete()`.
    std::uint64_t Begin(const GpuSubmitRecord& meta, std::uint64_t fence,
                        std::uint64_t timestamp_ms);

    // Stamp driver call duration after ExecuteCommandLists / Signal returns.
    // Safe if the entry has already been overwritten by 8 newer submits.
    void Complete(std::uint64_t seq, std::uint32_t submit_ms);

    // Snapshot entries in chronological order (oldest -> newest). Returns count
    // in [0, kCapacity]. If `non_blocking` is true, uses try_to_lock so an
    // emergency crash/hang logger can never deadlock on another thread.
    std::size_t Snapshot(std::array<GpuSubmitRecord, kCapacity>& out,
                         bool non_blocking = false) const;

    // Format chronological entries into a stack buffer with zero heap allocation.
    // Returns bytes written (excluding NUL).
    std::size_t FormatTo(char* out, std::size_t cap, std::uint64_t completed_fence,
                         bool non_blocking = false) const;

    [[nodiscard]] std::string Format(std::uint64_t completed_fence) const;

    [[nodiscard]] std::uint64_t TotalRecorded() const;

private:
    mutable std::mutex mutex_;
    std::array<GpuSubmitRecord, kCapacity> slots_{};
    std::uint64_t total_ = 0;
};

}  // namespace bbx::d3d12
