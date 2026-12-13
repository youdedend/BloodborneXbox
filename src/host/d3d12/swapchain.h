// SPDX-License-Identifier: GPL-3.0-or-later
// The swapchain: what is on the TV.
//
// Three decisions, and each of them is a measured failure from the reference port
// (KytyPS5 `src/uwp/src/app.cpp`, docs/ARCHITECTURE_XBOX_D3D12.md §5):
//
//  * `CreateSwapChainForCoreWindow` with `DXGI_SWAP_EFFECT_FLIP_DISCARD` and three
//    buffers. The old blt-model `DISCARD` path goes through a copy the console
//    charges a frame for; flip-discard is what the compositor wants.
//  * The size comes from `bbx::platform::PlanOutput`, not from the CoreWindow:
//    the window is 1920x1080 whatever the TV is doing, so a title that sizes its
//    swapchain from the window never shows 4K on a 4K panel. The plan clamps at
//    3840x2160 (guard G8: above it the console loses the device).
//  * The inverse of the window/panel scale goes to
//    `IDXGISwapChain2::SetMatrixTransform`, so a 4K swapchain lands on the panel
//    1:1 while the window remains 1080p.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "src/host/d3d12/bbx_d3d12.h"
#include "xbox/platform/display.h"

namespace bbx::d3d12 {

class Device;

class Swapchain {
public:
    static constexpr std::uint32_t kBufferCount = 3;
    // Bound flip-queue latency via DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
    // so Present() never blocks on an exhausted compositor queue.
    static constexpr std::uint32_t kMaxFrameLatency = 2;
    // A raw DXGI Present at or above this is the compositor falling behind
    // (normal is single-digit ms): Present() then marks the frame paced so the
    // pacer backs off instead of escalating (the 281 -> 593 ms load burst).
    static constexpr std::uint64_t kSlowPresentMs = 100;
    // The format the CoreWindow composite expects. R10G10B10A2 for HDR is a
    // later step; the backbuffer stays SDR-ranged for now and the present pass
    // applies the transfer.
    static constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    Swapchain() = default;
    ~Swapchain();
    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;

    // `core_window` is the UWP CoreWindow's IUnknown (the ABI pointer), as
    // `CreateSwapChainForCoreWindow` takes it.
    Status Create(Device& device, IUnknown* core_window, const platform::OutputPlan& plan,
                  bool allow_tearing = false);
    void Destroy();

    // Called when the output plan changes (a TV mode change, or the player
    // choosing a different resolution). Waits for the GPU, because resizing a
    // swapchain with a frame in flight is a device-removed.
    Status Resize(const platform::OutputPlan& plan);

    // `sync_interval` 1 with vsync, 0 for the tearing path when it is allowed.
    //
    // Never blocks: the port asks DXGI for the non-waiting form of Present
    // (DXGI_PRESENT_DO_NOT_WAIT) and treats DXGI_ERROR_WAS_STILL_DRAWING as "the
    // compositor still owns every buffer, skip this flip". A blocking Present on
    // a wedged queue is a frozen console - see bbx_gpu_watch.h - so the only
    // blocking path left is the one-time fallback for a swapchain that refuses
    // the flag (logged, then never asked again).
    // Bounded wait for a free swapchain flip-queue slot via the DXGI waitable
    // object (DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT). Call outside
    // GPU mutexes before BeginFrame(). Returns true when a slot is available
    // (or when the swapchain fell back without a waitable object); returns false
    // on timeout so the caller skips recording/Present() without blocking.
    bool AcquireFrameSlot(std::uint32_t timeout_ms);
    [[nodiscard]] bool WaitableObjectEnabled() const { return waitable_object_enabled_; }
    [[nodiscard]] std::uint64_t WaitableTimeouts() const { return waitable_timeouts_; }
    [[nodiscard]] bool TearingAllowed() const { return tearing_allowed_; }

    Status Present(bool vsync);
    // Successful presents (S_OK) and flips skipped because the compositor still
    // had every buffer (DXGI_ERROR_WAS_STILL_DRAWING), for the frame diagnostic.
    [[nodiscard]] std::uint64_t Presents() const { return presents_; }
    [[nodiscard]] std::uint64_t PresentSkips() const { return skipped_; }
    // The last Present's pacing answer: true when DXGI said
    // DXGI_ERROR_WAS_STILL_DRAWING. On a sync_interval=1 flip-model swapchain a
    // loop faster than the refresh gets that forever, and it means a skipped
    // flip, not a fault - so it is counted here and never reported as a hang.
    [[nodiscard]] bool LastPresentPaced() const { return last_present_paced_; }
    [[nodiscard]] bool NonBlockingPresent() const { return non_blocking_ok_; }
    // Split of the most recent Present(): time waiting to acquire
    // Device::QueueMutex() vs raw IDXGISwapChain3::Present() kernel call time.
    [[nodiscard]] std::uint64_t LastQueueMutexWaitMs() const { return last_queue_mutex_wait_ms_; }
    [[nodiscard]] std::uint64_t LastDxgiCallMs() const { return last_dxgi_call_ms_; }

    [[nodiscard]] IDXGISwapChain3* Get() const { return swapchain_.Get(); }
    [[nodiscard]] std::uint32_t Width() const { return width_; }
    [[nodiscard]] std::uint32_t Height() const { return height_; }
    [[nodiscard]] std::uint32_t BufferCount() const { return buffer_count_; }

    // The backbuffer the compositor will show next, and its RTV.
    [[nodiscard]] std::uint32_t CurrentIndex() const {
        return swapchain_ ? swapchain_->GetCurrentBackBufferIndex() : 0;
    }
    [[nodiscard]] ID3D12Resource* BackBuffer(std::uint32_t index) const {
        return index < buffers_.size() ? buffers_[index].Get() : nullptr;
    }
    [[nodiscard]] ID3D12Resource* CurrentBackBuffer() const { return BackBuffer(CurrentIndex()); }
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Rtv(std::uint32_t index) const;

private:
    Status CreateRenderTargets();
    void ReleaseRenderTargets();
    Status ApplyMatrixTransform(const platform::OutputPlan& plan);

    Device* device_ = nullptr;
    ComPtr<IDXGISwapChain3> swapchain_;
    std::array<ComPtr<ID3D12Resource>, kBufferCount> buffers_{};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_base_{};
    std::uint32_t rtv_stride_ = 0;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint32_t buffer_count_ = kBufferCount;
    UINT swapchain_flags_ = 0;
    bool tearing_allowed_ = false;
    bool waitable_object_enabled_ = false;
    HANDLE frame_latency_handle_ = nullptr;
    // Tracks whether a waitable semaphore token was already consumed for an
    // unpresented frame (e.g. aborted before Present or WAS_STILL_DRAWING), so
    // the next AcquireFrameSlot() reuses it instead of leaking a token.
    bool latency_slot_acquired_ = false;
    std::uint64_t waitable_timeouts_ = 0;
    int waitable_timeout_logged_ = 0;
    bool first_present_done_ = false;
    // Cleared when DXGI refuses DXGI_PRESENT_DO_NOT_WAIT, so the refusal is one
    // log line and not one per frame.
    bool non_blocking_ok_ = true;
    std::uint64_t presents_ = 0;
    std::uint64_t skipped_ = 0;
    bool last_present_paced_ = false;
    std::uint64_t last_queue_mutex_wait_ms_ = 0;
    std::uint64_t last_dxgi_call_ms_ = 0;
    std::uint64_t last_slow_log_ms_ = 0;  // rate limit for the slow-present line
    // One line the first time a flip is paced, then nothing: see Present().
    int paced_logged_ = 0;
    // The gate's last refusal, so a hung device is one log line and not 60 a
    // second while the process exits.
    bool gate_logged_ = false;
    std::string last_gate_why_ = "ok";
};

}  // namespace bbx::d3d12
