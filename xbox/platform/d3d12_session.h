// SPDX-License-Identifier: GPL-3.0-or-later
// The console's device, swapchain, pipelines and replay, owned as one object and
// handed to the launcher as a small interface: create it with the CoreWindow, ask
// it for a boot report, draw a HUD frame.
//
// Why this is its own translation unit rather than living in main.cpp: main.cpp
// is C++/WinRT (activation, view provider, winrt types) which no host compiler can
// check. Everything here takes an `IUnknown*` and Windows SDK headers only, so
// tools/syntax_check.sh compiles it on every precheck, and the WinRT part of the
// wiring stays two lines wide.
#pragma once

#include <memory>
#include <string>

#include "src/host/d3d12/bbx_d3d12.h"
#include "src/host/d3d12/bbx_gpu_watch.h"
#include "xbox/platform/display.h"
#include "xbox/platform/guest_frames.h"
#include "xbox/platform/hud.h"

namespace bbx::platform {

// What the launcher's boot report says about the GPU, in the strings it prints.
// A failed creation is not an exception: the report carries the reason, the
// session stays unusable, and the launcher keeps its window up with no SDL
// fallback (SDL cannot initialise under UWP).
struct GpuReport {
    bbx::d3d12::Status status = bbx::d3d12::Status::kUnavailable;
    bool ready = false;
    std::string adapter;         // the TV's adapter, as DXGI names it
    std::string console;         // Xbox Series X / Series S / etc.
    std::string feature_level;   // always 11_0: the console's floor
    std::string memory;          // the budget's own accounting
    std::string swapchain;       // size, buffer count, the plan's reason
    std::string selftest;        // the GPU self-test's verdict
    std::string guest;           // the guest's memory plan and compute dispatches
    bool uma = false;
    bool selftest_ok = false;
};

class D3d12Session {
public:
    D3d12Session();
    ~D3d12Session();
    D3d12Session(const D3d12Session&) = delete;
    D3d12Session& operator=(const D3d12Session&) = delete;

    // `core_window` is the CoreWindow's ABI pointer (`winrt::get_abi`). `window_*`
    // are the window's physical pixels; the swapchain is sized from them and the
    // television's mode by display.h's plan.
    bbx::d3d12::Status Create(IUnknown* core_window, std::uint32_t window_width,
                              std::uint32_t window_height, bool debug_layer = false,
                              bool allow_tearing = false);
    void Destroy();
    [[nodiscard]] bool Ready() const;

    // Runs the boot self-test once. Called by Create; exposed for the "run it
    // again" path the dev menu will have.
    bbx::d3d12::Status RunSelftest();

    [[nodiscard]] const GpuReport& Report() const;
    // The boot report and the self-test's row, laid out for the current size.
    [[nodiscard]] Hud BuildReportHud() const;

    // Draws one HUD frame and presents it. `hud` is consumed as it is.
    bbx::d3d12::Status Present(const Hud& hud, bool vsync = true, bool sharp_upscale = true);

    // The guest's scanout frame, handed over from the guest thread on its flip
    // (host_present): copied here and uploaded on the next Present, which keeps
    // only the newest. A memcpy and a short lock are all the guest thread pays,
    // so a flip never waits on the GPU, and a frame the presenter has not taken
    // yet is counted and dropped rather than queued behind it.
    void SubmitGuestFrame(const bbx::platform::GuestFrame& frame);

    // Waits for the guest thread to signal a new frame (or until timeout_ms
    // elapses), replacing Sleep(1) polling in the UI present loop.
    bool WaitForGuestFrame(std::uint32_t timeout_ms);
    // True when a new guest scanout frame (direct GPU target or CPU upload) is
    // waiting to be consumed by Present().
    [[nodiscard]] bool HasPendingGuestFrame() const;

    // Indexes embedded Shdr containers inside eboot.bin (Scaleform, YEBIS,
    // gamma, present) into GuestGraphics::noted_by_hash outside gpu_mutex.
    void IndexEbootShaders(const std::string& eboot_path);

    // Loads bbx_shaders.cache (plus embedded eboot.bin container metadata when
    // eboot_path is non-empty) and kicks off multi-threaded compute PSO
    // pre-warming outside gpu_mutex.
    void PrewarmShaders(const std::string& eboot_path = {});

    // Frames the guest offered and the presenter took (and how many it dropped
    // because the guest outran it), for the HUD.
    [[nodiscard]] std::uint64_t GuestFrames() const;
    [[nodiscard]] std::uint64_t GuestFramesDropped() const;
    [[nodiscard]] std::uint32_t OutputWidth() const;
    [[nodiscard]] std::uint32_t OutputHeight() const;
    [[nodiscard]] float RefreshHz() const;
    [[nodiscard]] ConsoleCaps Console() const;
    [[nodiscard]] bool DeviceLost() const;
    [[nodiscard]] bool LastFramePaced() const;
    [[nodiscard]] bool LastFramePresented() const;
    // Wall-clock split of the most recent Present() that ran EndFrame()
    // (`ran_end_frame == false` when skipped at the waitable latency gate).
    struct FrameTiming {
        bool ran_end_frame = false;
        std::uint64_t end_frame_ms = 0;
        std::uint64_t submit_ms = 0;
        std::uint64_t dxgi_present_ms = 0;
        std::uint64_t queue_mutex_wait_ms = 0;
        std::uint64_t dxgi_call_ms = 0;
    };
    [[nodiscard]] FrameTiming LastFrameTiming() const;
    // Actively poll the GPU fence progress watch (safe from the telemetry thread
    // even when ui-main or guest threads are stuck inside D3D12/DXGI).
    void PollHealth();
    // 100% lock-free / allocation-free GPU fence watch poll for the dedicated
    // HIGHEST-priority watchdog thread. Never blocks on any mutex or log handle.
    void PollHealthLockFree();
    // Register a synchronous callback fired once if `gpu_watch` latches `hung`
    // or a device-removed fence is observed.
    using HangCallback = void (*)(void* user, const char* detail);
    void SetHangCallback(HangCallback cb, void* user);
    // Format the pre-submit 8-entry GPU ring into a stack buffer (no heap).
    std::size_t FormatSubmitRingTo(char* out, std::size_t cap, bool non_blocking = false) const;
    // Format the gpu_watch health line into a stack buffer (no heap).
    std::size_t FormatHealthTo(char* out, std::size_t cap, bool non_blocking = false) const;
    [[nodiscard]] std::string DescribeHealth() const;
    // Lock-free GPU watch state for the watchdog thread: safe to call from
    // the HIGHEST-priority watchdog without touching any mutex.
    [[nodiscard]] bbx::d3d12::GpuHealth HealthLockFree() const;
    [[nodiscard]] std::uint64_t LastOutstandingLockFree() const;
    // Completed-fence silence while work is outstanding (atomic shadow only).
    [[nodiscard]] std::uint64_t LastSilentMsLockFree() const;
    // device_lost_ latch only - never probes the fence (DeviceLost() does,
    // and blocks forever under a wedged driver; heartbeat/watchdog/health
    // threads must use this instead).
    [[nodiscard]] bool DeviceLostLockFree() const;
    [[nodiscard]] const char* PresentPhase() const;
    [[nodiscard]] const char* GpuMutexOwner() const;
    // Skip-spin diagnostics for the watchdog: when the current owner acquired
    // gpu_mutex (0 = free), which internal call it is inside, and how many
    // Presents have skipped behind it. All lock-free atomic reads.
    [[nodiscard]] std::uint64_t GpuMutexHeldSinceMs() const;
    [[nodiscard]] const char* GpuMutexStage() const;
    [[nodiscard]] std::uint64_t GpuMutexPresentSkips() const;
    // A television mode change: re-plan, resize the swapchain, resize the HUD.
    bbx::d3d12::Status OnModeChanged(std::uint32_t window_width, std::uint32_t window_height);

    // PLM Suspend hygiene (#41): call IDXGIDevice3::Trim() before completing the
    // Suspending deferral, so Xbox OS does not terminate the app on resume.
    bbx::d3d12::Status TrimDevice();

    // #47 Live D3D12 object accounting: lightweight counters for the Debug tab.
    struct DeviceCounters {
        std::uint32_t committed = 0;
        std::uint32_t allocators = 0;
        std::uint32_t psos = 0;
        std::uint32_t heaps = 0;
    };
    [[nodiscard]] DeviceCounters GetDeviceCounters() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bbx::platform
