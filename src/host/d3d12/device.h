// SPDX-License-Identifier: GPL-3.0-or-later
// The device, its queues and its fences.
//
// Three things about this file are the port rather than boilerplate:
//
//  * One device, chosen for a UMA part. Series X|S have no separate video
//    memory; every resource is in system memory and the "video memory" budget is
//    a slice of the same 5,120 MiB. `Heaps` therefore creates DEFAULT-heap
//    resources and treats their sizes as *both* budget owners (GPU + shadows),
//    which is what `bbx_budget`'s owners name.
//  * Timeline-like fences per queue, always waited on before a resource is
//    released, and read by the labels sink (`labels.h`) so a `bb-labels` row can
//    say when the GPU actually finished rather than when the CPU submitted.
//  * Device-removed is not fatal to the process: the backend reports
//    `Status::kDeviceLost`, the launcher shows it, and the crash report has the
//    last submitted label. A driver reset during a shader compile is exactly the
//    case Lesson #6 exists for.
#pragma once
#include <memory>
#include "src/host/d3d12/bbx_retirement.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "src/host/d3d12/bbx_budget.h"
#include "src/host/d3d12/bbx_fence.h"
#include "src/host/d3d12/bbx_d3d12.h"
#include "src/host/d3d12/bbx_gpu_watch.h"

namespace bbx::d3d12 {

class Labels;

struct DeviceDesc {
    bool enable_debug_layer = false;
    bool d3d12_validation = false;
    // The budget's limit, 5,120 MiB in Game Mode. Passed in rather than queried:
    // the console reports a *system* budget that includes the shell.
    std::uint64_t limit_bytes = kGameModeLimit;
    // When an outstanding submission becomes a stall (a log line) and a hang (the
    // device is latched out and the process exits). The defaults are the
    // console's: 250 ms is a hitch worth reporting, 700 ms with no completion at
    // all is a wedged queue (the console itself dies ~1-1.5 s into a wedge, so
    // the latch must fire before that to flush logs and exit cleanly).
    GpuHealthConfig health{};
};

class Device {
public:
    // Three frames in flight: enough for a GPU to be a frame behind without the
    // CPU stalling, and the number the swapchain is built for.
    static constexpr std::uint32_t kFrameCount = 3;
    // Bounded descriptor budgets. 128K CBV/SRV/UAV (~8 MiB of descriptors) gives
    // ring-buffered per-stage space-1 descriptor tables ~680 concurrent 191-slot
    // slices in flight without GPU stalls, while 2,048 samplers is the documented cap.
    static constexpr std::uint32_t kCbvSrvUavDescriptors = 131072;
    static constexpr std::uint32_t kSamplerDescriptors = 2048;
    static constexpr std::uint32_t kRtvDescriptors = 64;
    static constexpr std::uint32_t kDsvDescriptors = 16;
    // The fence budget for every wait the port makes: 1.5 s. A GPU that has not
    // retired a submission in a second and a half has stopped, and waiting
    // longer is what turned a wedged queue into a frozen console.
    static constexpr std::uint32_t kFenceTimeoutMs = 1500;

    Device() = default;
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    Status Create(const DeviceDesc& desc);
    void Destroy();

    [[nodiscard]] ID3D12Device* Get() const { return device_.Get(); }
    [[nodiscard]] ID3D12Device8* Get8() const { return device8_.Get(); }
    [[nodiscard]] IDXGIAdapter4* Adapter() const { return adapter_.Get(); }
    [[nodiscard]] IDXGIFactory6* Factory() const { return factory_.Get(); }

    // PLM Suspend hygiene (#41): call IDXGIDevice3::Trim() to release GPU
    // memory before the Suspending deferral completes, so Xbox OS does not
    // terminate the app on resume. Returns kOk on success or kUnavailable if
    // the DXGI device cannot be queried (non-fatal: the app still suspends).
    Status Trim();

    // #47 Live D3D12 object accounting: lightweight counters for committed
    // resources, command allocators, and PSOs so VRAM leaks are visible on TV
    // without PIX.
    [[nodiscard]] std::uint32_t CommittedResourceCount() const { return committed_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t CommandAllocatorCount() const { return allocator_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t PsoCount() const { return pso_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t DescriptorHeapCount() const { return heap_count_.load(std::memory_order_relaxed); }
    // Called by the replay layer after each successful CreateCommittedResource.
    void TrackCommittedResource() { committed_count_.fetch_add(1, std::memory_order_relaxed); }
    void TrackCommandAllocator() { allocator_count_.fetch_add(1, std::memory_order_relaxed); }
    void TrackPso() { pso_count_.fetch_add(1, std::memory_order_relaxed); }
    void TrackDescriptorHeap() { heap_count_.fetch_add(1, std::memory_order_relaxed); }

    // The three descriptor heaps the frame uses, and their strides. Allocation
    // policy is `bbx_descriptors`' (portable, tested); this only owns the memory.
    [[nodiscard]] ID3D12DescriptorHeap* CbvSrvUavHeap() const { return cbv_srv_uav_heap_.Get(); }
    [[nodiscard]] ID3D12DescriptorHeap* SamplerHeap() const { return sampler_heap_.Get(); }
    [[nodiscard]] ID3D12DescriptorHeap* RtvHeap() const { return rtv_heap_.Get(); }
    [[nodiscard]] ID3D12DescriptorHeap* DsvHeap() const { return dsv_heap_.Get(); }
    [[nodiscard]] std::uint32_t CbvSrvUavStride() const { return cbv_srv_uav_stride_; }
    [[nodiscard]] std::uint32_t SamplerStride() const { return sampler_stride_; }
    [[nodiscard]] std::uint32_t RtvStride() const { return rtv_stride_; }
    [[nodiscard]] std::uint32_t DsvStride() const { return dsv_stride_; }

    // The frame ring: one command allocator per frame in flight, cycled after the
    // fence proves the GPU is done with the oldest.
    [[nodiscard]] ID3D12CommandAllocator* FrameAllocator() const { return frames_[frame_].Get(); }
    [[nodiscard]] std::uint32_t FrameIndex() const { return frame_; }
    void MarkFrameSubmitted(std::uint64_t fence) { frame_fences_[frame_] = fence; }
    // The frame slot's allocator is recycled only when the GPU has finished the
    // submission that used it. This wait is bounded at 1.5 s - not 8 - because it
    // runs at the top of every presented frame: an unbounded frame-slot wait is
    // a frozen compositor in exactly the case it exists for.
    bool WaitForFrameSlot(std::uint32_t timeout_ms = kFenceTimeoutMs) {
        const std::uint64_t fence = frame_fences_[frame_];
        return fence == 0 || WaitFor(fence, timeout_ms);
    }
    void NextFrame() { frame_ = (frame_ + 1) % kFrameCount; }
    [[nodiscard]] Budget& Memory() { return *budget_; }
    [[nodiscard]] const Budget& Memory() const { return *budget_; }
    // ---------------------------------------------------------------------
    // The GPU progress watch (bbx_gpu_watch.h). `SampleHealth` reads the fence,
    // feeds the watch, and latches the device out (DXGI_ERROR_DEVICE_HUNG) the
    // moment the watch calls it a hang: from that point on nothing is submitted,
    // nothing is presented, and every wait returns at once.
    GpuHealthSample SampleHealth();
    // 100% lock-free / allocation-free poll for the dedicated hardware watchdog
    // thread. Never acquires `watch_.mutex_`, never logs via `g_mutex`, and
    // never calls `GetDeviceRemovedReason()` on the driver; latches
    // `watch_hung_` + `device_lost_` and fires the hang callback synchronously
    // on either `kFenceDeviceRemoved` or `silent_ms >= hang_ms`.
    GpuHealthSample SampleHealthNonBlocking();
    // The present decision for this instant: sample, then answer with the gate.
    // A `present == false` answer is "do not touch DXGI Present this frame".
    PresentGate PresentDecision(bool* skipped = nullptr);
    // True once the device is lost or the watch latched a hang. Every submission
    // path checks it, so a wedged queue stops growing.
    [[nodiscard]] bool Halted() const {
        return device_lost_.load(std::memory_order_acquire) ||
               watch_hung_.load(std::memory_order_acquire);
    }
    [[nodiscard]] GpuHealth Health() const { return watch_.Health(); }
    // Lock-free reads of the watch's atomic shadow (safe from the watchdog
    // thread without touching watch_.mutex_).
    [[nodiscard]] GpuHealth HealthLockFree() const { return watch_.HealthLockFree(); }
    [[nodiscard]] std::uint64_t LastOutstandingLockFree() const {
        return watch_.LastOutstandingLockFree();
    }
    [[nodiscard]] std::uint64_t LastSilentMsLockFree() const {
        return watch_.LastSilentMsLockFree();
    }
    // Latch-only device-lost read: never touches the fence. DeviceLost()
    // probes GetCompletedValue() (a driver call that blocks forever under a
    // wedged driver - the run-F freeze class) and must not run on the
    // heartbeat, watchdog or submit threads; the 250 ms gpu-sampler latches
    // device_lost_ within one cadence.
    [[nodiscard]] bool DeviceLostLockFree() const {
        return device_lost_.load(std::memory_order_acquire);
    }
    // The sampler-mirrored completed fence value (<=250 ms stale, never ahead
    // of the real fence): for callers on gpu_mutex-holding submit paths that
    // only need a conservative retirement answer, not a live fence query.
    [[nodiscard]] std::uint64_t CompletedValueLockFree() const {
        return watch_.CompletedLockFree();
    }
    // The last sample, for a caller that wants the silence and the outstanding
    // count as well as the verdict (the frame diagnostic does).
    [[nodiscard]] GpuHealthSample LastHealth() const { return watch_.Last(); }
    // True once the GPU has stopped making progress (a reportable stall) or is
    // gone: the guest's submit paths use it to decide whether a batch is worth
    // logging.
    [[nodiscard]] bool Stalled() const {
        return device_lost_.load(std::memory_order_acquire) || watch_.Stalled();
    }
    [[nodiscard]] std::string DescribeHealth() const { return watch_.Describe(); }
    std::size_t FormatHealthTo(char* out, std::size_t cap, bool non_blocking = false) const {
        return watch_.FormatDescribeTo(out, cap, non_blocking);
    }

    // Pre-submit ring breadcrumb (last 8 queue submits, recorded *before*
    // ExecuteCommandLists / Signal).
    [[nodiscard]] const GpuSubmitRing& SubmitRing() const { return submit_ring_; }
    // Lock-free completed value: diagnostics only, never a live fence query
    // (these format helpers run on the frame-diag path under gpu_mutex).
    [[nodiscard]] std::string FormatSubmitRing() const {
        return submit_ring_.Format(CompletedValueLockFree());
    }
    std::size_t FormatSubmitRingTo(char* out, std::size_t cap, bool non_blocking = false) const {
        return submit_ring_.FormatTo(out, cap, CompletedValueLockFree(), non_blocking);
    }

    // Optional callback fired synchronously (at most once per device lifetime)
    // the instant `gpu_watch` latches `kHung` or a device-removed fence appears,
    // *after* `watch_hung_` and `device_lost_` are latched and *without* issuing
    // any further D3D12 work. Plain function pointer for -fno-exceptions safety.
    using HangCallback = void (*)(void* user, const char* detail);
    void SetHangCallback(HangCallback cb, void* user);

    [[nodiscard]] bool IsUma() const { return uma_; }
    [[nodiscard]] bool TearingSupported() const { return tearing_supported_; }
    [[nodiscard]] bool DeviceLost() const { return device_lost_.load(std::memory_order_acquire) ||
        (fence_ && fence_->GetCompletedValue() == kFenceDeviceRemoved); }
    // GetDeviceRemovedReason() as captured when the loss was noticed: the
    // crash report carries it, because "device lost 0x887A0006" and "removed
    // reason 0x887A0005" (an actual GPU hang) mean different bugs.
    [[nodiscard]] HRESULT RemovedReason() const { return removed_reason_; }

    // Queues. The graphics queue also accepts compute and copy work; a dedicated
    // compute queue would let the untiling shader overlap with a submission, but
    // bbhost submits one command list per frame and the overlap measured under
    // 0.2 ms on Series S, so the port keeps one queue and one fence for the
    // frame's ordering (and the labels').
    [[nodiscard]] ID3D12CommandQueue* GraphicsQueue() const { return graphics_.Get(); }
    // Serializes IDXGISwapChain3::Present() with ExecuteCommandLists()/Signal()
    // because ID3D12CommandQueue is not free-threaded in Direct3D 12. Never held
    // across WaitFor() or telemetry's lock-free SampleHealth() polling.
    std::mutex& QueueMutex() { return signal_mutex_; }

    // Fences: the graphics fence's value after the frame's last submission.
    [[nodiscard]] ID3D12Fence* GraphicsFence() const { return fence_.Get(); }
    [[nodiscard]] std::uint64_t SubmittedValue() const { return submitted_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t CompletedValue() const {
        return fence_ ? FenceForReclamation(fence_->GetCompletedValue()) : 0;
    }
    // Atomically submits command lists on GraphicsQueue() and signals the fence
    // under signal_mutex_ so concurrent guest and UI submissions never race on
    // ID3D12CommandQueue (which is not free-threaded in Direct3D 12).
    // Checks the atomic `Halted()` latch *before* submitting so a hung queue
    // never receives another command list (health sampling itself lives on
    // the 250 ms gpu-sampler - submit threads must never issue fence reads),
    // and writes `meta` into `submit_ring_` before entering
    // `ExecuteCommandLists`.
    std::uint64_t ExecuteAndSignal(ID3D12CommandList* const* lists, UINT count);
    std::uint64_t ExecuteAndSignal(ID3D12CommandList* const* lists, UINT count,
                                   const GpuSubmitRecord& meta);
    std::uint64_t Signal();
    // Waits until `value` is complete. False on device loss, a latched hang, or
    // the bounded timeout (`kFenceTimeoutMs` by default) - all three mean "the
    // caller must not rely on anything the GPU was given".
    bool WaitFor(std::uint64_t value, std::uint32_t timeout_ms = kFenceTimeoutMs);
    // Waits until everything submitted so far is done; used before releasing
    // resources and before the process exits.
    bool WaitIdle();

    void NoteDeviceLost(HRESULT hr);
    void RetireGuestRegion(std::uint32_t base, std::uint32_t count, std::uint64_t fence, std::shared_ptr<void> payload);
    bool GuestRegionAvailable(std::uint32_t base, std::uint32_t count);
    void CollectGuestRegions();

    // The memory the port has actually committed, across owners, in MiB. Fed to
    // the labels' per-frame row so a 60 FPS drop has a number next to it.
    [[nodiscard]] std::string DescribeMemory() const;

private:
    Status PickAdapter(bool debug_layer);
    Status CreateQueuesAndFence();
    Status CreateDescriptorHeaps();
    Status QueryAndValidate(bool debug_layer);

    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter4> adapter_;
    ComPtr<ID3D12Device8> device8_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> graphics_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fence_event_ = nullptr;
    std::mutex signal_mutex_;
    std::mutex wait_events_mutex_;
    std::vector<HANDLE> wait_events_;
    std::atomic<std::uint64_t> submitted_{0};
    bool uma_ = false;
    bool tearing_supported_ = false;
    std::atomic<bool> device_lost_{false};
    // #47 Live D3D12 object accounting counters (lightweight, relaxed atomic).
    std::atomic<std::uint32_t> committed_count_{0};
    std::atomic<std::uint32_t> allocator_count_{0};
    std::atomic<std::uint32_t> pso_count_{0};
    std::atomic<std::uint32_t> heap_count_{0};
    std::shared_ptr<Budget> budget_ = std::make_shared<Budget>();
    struct RetiredRegion {
        std::uint32_t base, count;
        std::shared_ptr<Budget> budget;
        std::shared_ptr<void> payload;
    };
    FenceRetirement<RetiredRegion> retired_regions_;
    // The watch's latch, mirrored as an atomic so `Halted()` is one load on the
    // hot path instead of a mutex on every draw.
    std::atomic<bool> watch_hung_{false};
    // One submit-ring dump per stall episode: the console can die before the
    // 700 ms latch's flush reaches disk (measured), so the window is captured
    // at the 250 ms stall instead. Shared by both samplers; reset on recovery.
    std::atomic<bool> stall_dumped_{false};
    std::atomic<bool> hang_cb_fired_{false};
    std::mutex hang_cb_mutex_;
    HangCallback hang_cb_ = nullptr;
    void* hang_cb_user_ = nullptr;
    GpuProgressWatch watch_;
    GpuSubmitRing submit_ring_;
    void FireHangCallback(const char* detail);
    std::array<ComPtr<ID3D12CommandAllocator>, kFrameCount> frames_{};
    std::array<std::uint64_t, kFrameCount> frame_fences_{};
    std::uint32_t frame_ = 0;
    ComPtr<ID3D12DescriptorHeap> cbv_srv_uav_heap_;
    ComPtr<ID3D12DescriptorHeap> sampler_heap_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> dsv_heap_;
    std::uint32_t cbv_srv_uav_stride_ = 0;
    std::uint32_t sampler_stride_ = 0;
    std::uint32_t rtv_stride_ = 0;
    std::uint32_t dsv_stride_ = 0;
    HRESULT removed_reason_ = 0;
};

}  // namespace bbx::d3d12
