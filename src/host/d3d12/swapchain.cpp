// SPDX-License-Identifier: GPL-3.0-or-later
// The swapchain, as described in swapchain.h: CoreWindow, flip-discard, three
// buffers, sized by the output plan and inverse-scaled onto the panel.
#include "src/host/d3d12/swapchain.h"

#include <atomic>
#include <chrono>
#include <mutex>

#include "src/host/d3d12/device.h"
#include "xbox/platform/log.h"

namespace bbx::d3d12 {
namespace {

// DXGI's "the compositor still owns every buffer, nothing was presented" answer
// to the non-blocking form of Present. It is a *skip*, not a failure: the frame
// stays on the screen and the next one replaces it.
constexpr HRESULT kDxgiWasStillDrawing = static_cast<HRESULT>(0x887A000AL);
// ... and the two ways a swapchain says the flags it was handed are not a legal
// combination for it (a console that does not implement DO_NOT_WAIT answers
// E_INVALIDARG; a swapchain in a state that refuses a flag answers
// DXGI_ERROR_INVALID_CALL).
constexpr HRESULT kDxgiInvalidCall = static_cast<HRESULT>(0x887A0001L);

// Start timestamp (GetTickCount64() | 1, 0 = not in flight) of the raw
// IDXGISwapChain3::Present call, if one is currently executing on any thread.
// The in-thread max_present_ms_abort check after Present() can never run if
// Present() itself never returns, so the Core-0 watchdog reads this atomic
// from the outside and hard-aborts past kPresentInFlightAbortMs.
std::atomic<std::uint64_t> g_dxgi_present_entered_ms{0};

}  // namespace

Swapchain::~Swapchain() { Destroy(); }

Status Swapchain::Create(Device& device, IUnknown* core_window, const platform::OutputPlan& plan,
                         bool allow_tearing) {
    Destroy();
    first_present_done_ = false;
    non_blocking_ok_ = true;
    presents_ = 0;
    skipped_ = 0;
    last_present_paced_ = false;
    paced_logged_ = 0;
    if (core_window == nullptr) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: CreateSwapChainForCoreWindow refused (core_window=null, hr=0x%08lX)",
            static_cast<unsigned long>(E_INVALIDARG));
        Log("swapchain: no CoreWindow; the device cannot present");
        return Status::kInvalidArgument;
    }
    if (device.Get() == nullptr || device.GraphicsQueue() == nullptr || device.Factory() == nullptr) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: CreateSwapChainForCoreWindow refused (device not ready, hr=0x%08lX)",
            static_cast<unsigned long>(E_INVALIDARG));
        Log("swapchain: the device is not ready");
        return Status::kInvalidArgument;
    }
    device_ = &device;
    tearing_allowed_ = allow_tearing;
    rtv_stride_ = device.RtvStride();
    rtv_base_ = device.RtvHeap()->GetCPUDescriptorHandleForHeapStart();

    width_ = plan.swap_width;
    height_ = plan.swap_height;
    if (width_ == 0 || height_ == 0) {
        Log("swapchain: the output plan has no size; using 1920x1080");
        width_ = 1920;
        height_ = 1080;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.Format = kFormat;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBufferCount;
    // STRETCH, not NONE: with the matrix transform doing the scaling, the
    // compositor must not add its own.
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    bool want_waitable = true;
    const auto build_flags = [](bool tearing, bool waitable) -> UINT {
        UINT f = 0u;
        if (tearing) f |= static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        if (waitable) f |= static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        return f;
    };
    desc.Flags = build_flags(allow_tearing, want_waitable);

    ComPtr<IDXGISwapChain1> swapchain1;
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "d3d12: CreateSwapChainForCoreWindow enter (core_window=%p, %ux%u, buffers=%u, tearing=%d, waitable=%d)",
        static_cast<const void*>(core_window), width_, height_, kBufferCount,
        allow_tearing ? 1 : 0, want_waitable ? 1 : 0);
    HRESULT hr = device.Factory()->CreateSwapChainForCoreWindow(
        device.GraphicsQueue(), core_window, &desc, nullptr, swapchain1.GetAddressOf());
    if (FAILED(hr) && allow_tearing) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "d3d12: CreateSwapChainForCoreWindow with ALLOW_TEARING failed (hr=0x%08lX); retrying without tearing",
            static_cast<unsigned long>(hr));
        allow_tearing = false;
        tearing_allowed_ = false;
        desc.Flags = build_flags(false, want_waitable);
        swapchain1.Reset();
        hr = device.Factory()->CreateSwapChainForCoreWindow(
            device.GraphicsQueue(), core_window, &desc, nullptr, swapchain1.GetAddressOf());
    }
    if (FAILED(hr) && want_waitable) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "d3d12: CreateSwapChainForCoreWindow with WAITABLE_OBJECT failed (hr=0x%08lX); retrying without waitable",
            static_cast<unsigned long>(hr));
        want_waitable = false;
        desc.Flags = build_flags(allow_tearing, false);
        swapchain1.Reset();
        hr = device.Factory()->CreateSwapChainForCoreWindow(
            device.GraphicsQueue(), core_window, &desc, nullptr, swapchain1.GetAddressOf());
    }
    swapchain_flags_ = SUCCEEDED(hr) ? desc.Flags : 0u;
    waitable_object_enabled_ = SUCCEEDED(hr) && want_waitable;
    bbx::platform::LogMirroredMessage(
        hr == S_OK ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
        "d3d12: CreateSwapChainForCoreWindow exit (hr=0x%08lX, tearing=%d, waitable=%d, flags=0x%X)",
        static_cast<unsigned long>(hr), tearing_allowed_ ? 1 : 0,
        waitable_object_enabled_ ? 1 : 0, static_cast<unsigned>(swapchain_flags_));
    if (FAILED(hr)) {
        Log("CreateSwapChainForCoreWindow(%ux%u, 3 buffers, flip-discard) failed: 0x%08lX", width_,
            height_, static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    const HRESULT qi_hr = swapchain1.As(&swapchain_);
    if (FAILED(qi_hr)) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: CreateSwapChainForCoreWindow QueryInterface(IDXGISwapChain3) failed (hr=0x%08lX)",
            static_cast<unsigned long>(qi_hr));
        Log("the swapchain is not IDXGISwapChain3; no matrix transform and no frame index");
        return Status::kUnavailable;
    }
    if (waitable_object_enabled_) {
        ComPtr<IDXGISwapChain2> swapchain2;
        if (SUCCEEDED(swapchain_.As(&swapchain2))) {
            const HRESULT lat_hr = swapchain2->SetMaximumFrameLatency(kMaxFrameLatency);
            if (FAILED(lat_hr)) {
                Log("swapchain: SetMaximumFrameLatency(%u) failed: 0x%08lX",
                    kMaxFrameLatency, static_cast<unsigned long>(lat_hr));
            }
            frame_latency_handle_ = swapchain2->GetFrameLatencyWaitableObject();
            if (frame_latency_handle_ != nullptr) {
                latency_slot_acquired_ = false;
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kInfo,
                    "d3d12: frame latency waitable object active (max_latency=%u)",
                    kMaxFrameLatency);
            } else {
                waitable_object_enabled_ = false;
                Log("swapchain: GetFrameLatencyWaitableObject returned null; relying on DO_NOT_WAIT");
            }
        } else {
            waitable_object_enabled_ = false;
        }
    }
    // No NameObject here: DXGI interfaces are not ID3D12Object and carry no debug
    // name; the debug layer labels the swapchain from its CoreWindow.

    const Status targets = CreateRenderTargets();
    if (targets != Status::kOk) { return targets; }
    return ApplyMatrixTransform(plan);
}

Status Swapchain::CreateRenderTargets() {
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "d3d12: RTV creation enter (buffers=%u, rtv_stride=%u)",
        buffer_count_, rtv_stride_);
    HRESULT rtv_hr = S_OK;
    for (std::uint32_t index = 0; index < buffer_count_; ++index) {
        HRESULT hr = swapchain_->GetBuffer(index, __uuidof(ID3D12Resource),
                                          reinterpret_cast<void**>(buffers_[index].GetAddressOf()));
        if (hr != S_OK) {
            rtv_hr = hr;
        }
        if (FAILED(hr)) {
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kError,
                "d3d12: RTV creation exit (GetBuffer[%u] hr=0x%08lX)",
                index, static_cast<unsigned long>(hr));
            Log("swapchain GetBuffer(%u) failed: 0x%08lX", index, static_cast<unsigned long>(hr));
            return FromHresult(hr);
        }
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = kFormat;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipSlice = 0;
        view.Texture2D.PlaneSlice = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_base_;
        handle.ptr += static_cast<SIZE_T>(index) * rtv_stride_;
        device_->Get()->CreateRenderTargetView(buffers_[index].Get(), &view, handle);
    }
    bbx::platform::LogMirroredMessage(
        rtv_hr == S_OK ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
        "d3d12: RTV creation exit (hr=0x%08lX, buffers=%u)",
        static_cast<unsigned long>(rtv_hr), buffer_count_);
    return Status::kOk;
}

void Swapchain::ReleaseRenderTargets() {
    for (auto& buffer : buffers_) { buffer.Reset(); }
}

D3D12_CPU_DESCRIPTOR_HANDLE Swapchain::Rtv(std::uint32_t index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_base_;
    handle.ptr += static_cast<SIZE_T>(index < buffer_count_ ? index : 0) * rtv_stride_;
    return handle;
}

Status Swapchain::ApplyMatrixTransform(const platform::OutputPlan& plan) {
    // The matrix transform is how a swapchain smaller than the panel lands on it
    // without the compositor stretching it. It is cosmetic: at identity it does
    // nothing at all, and on some swapchains the call is refused outright with
    // DXGI_ERROR_INVALID_CALL (0x887A0001). Neither case is a reason to throw
    // away a swapchain that CreateSwapChainForCoreWindow already created - doing
    // that left the console on a black screen that never presented a frame.
    const bool identity = plan.matrix[0] == 1.0f && plan.matrix[1] == 0.0f &&
                          plan.matrix[2] == 0.0f && plan.matrix[3] == 1.0f;
    if (identity) {
        Log("matrix transform: identity, skipped (swapchain %ux%u lands 1:1 on the panel)",
            width_, height_);
        return Status::kOk;
    }
    ComPtr<IDXGISwapChain2> swapchain2;
    if (FAILED(swapchain_.As(&swapchain2))) {
        // Without the matrix transform a 4K swapchain is stretched by the
        // compositor from a 1080p window, which is the "it says 4K but looks
        // 1080p" bug. Say so rather than pretend.
        Log("swapchain has no IDXGISwapChain2: the %ux%u picture will be composited at window scale",
            width_, height_);
        return Status::kOk;
    }
    DXGI_MATRIX_3X2_F matrix{};
    matrix._11 = plan.matrix[0];
    matrix._12 = plan.matrix[1];
    matrix._21 = plan.matrix[2];
    matrix._22 = plan.matrix[3];
    matrix._31 = 0.0f;
    matrix._32 = 0.0f;
    const HRESULT hr = swapchain2->SetMatrixTransform(&matrix);
    if (FAILED(hr)) {
        // Present anyway: the picture is composited at window scale instead of
        // being inverse-scaled, which is a quality loss and not a dead display.
        Log("SetMatrixTransform(%.4f %.4f %.4f %.4f) failed: 0x%08lX; keeping the swapchain and "
            "presenting at window scale",
            matrix._11, matrix._12, matrix._21, matrix._22, static_cast<unsigned long>(hr));
        return Status::kOk;
    }
    if (plan.scaled()) {
        Log("swapchain %ux%u with matrix inverse scale %.3f (%s)", width_, height_, plan.scale,
            plan.reason.c_str());
    }
    return Status::kOk;
}

Status Swapchain::Resize(const platform::OutputPlan& plan) {
    if (swapchain_ == nullptr || device_ == nullptr) { return Status::kInvalidArgument; }
    const std::uint32_t width = plan.swap_width ? plan.swap_width : width_;
    const std::uint32_t height = plan.swap_height ? plan.swap_height : height_;
    // #50 ResizeTarget(0,0) guard: a zero-dimension resize collapses the viewport
    // and can put the swapchain into a bad state. Never resize to 0x0.
    if (width == 0 || height == 0) {
        Log("swapchain: ignoring Resize(%ux%u) — zero dimension collapses the viewport",
            width, height);
        return Status::kOk;
    }
    if (width == width_ && height == height_) {
        // A mode change that leaves the size alone still moves the matrix (the
        // window/panel relationship can change without the pixel count changing).
        return ApplyMatrixTransform(plan);
    }
    // Every buffer must be free before ResizeBuffers, and every RTV must be
    // released before the buffers: either the resize fails or the device is lost.
    if (!device_->WaitIdle()) {
        Log("swapchain: the GPU did not go idle; not resizing");
        return Status::kDeviceLost;
    }
    ReleaseRenderTargets();
    // Preserve exact creation flags (including FRAME_LATENCY_WAITABLE_OBJECT and
    // ALLOW_TEARING when enabled), or DXGI returns DXGI_ERROR_INVALID_CALL.
    const HRESULT hr = swapchain_->ResizeBuffers(kBufferCount, width, height, kFormat, swapchain_flags_);
    if (FAILED(hr)) {
        Log("ResizeBuffers(%ux%u, flags=0x%X) failed: 0x%08lX", width, height,
            static_cast<unsigned>(swapchain_flags_), static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    width_ = width;
    height_ = height;
    const Status targets = CreateRenderTargets();
    if (targets != Status::kOk) { return targets; }
    Log("swapchain resized to %ux%u", width_, height_);
    return ApplyMatrixTransform(plan);
}

bool Swapchain::AcquireFrameSlot(std::uint32_t timeout_ms) {
    if (frame_latency_handle_ == nullptr) { return true; }
    if (latency_slot_acquired_) { return true; }
    // Never wait indefinitely: cap to a short bounded slice so an exhausted flip
    // queue returns cleanly without stalling the UI thread or freezing the OS.
    if (timeout_ms > 250u) { timeout_ms = 250u; }
    const DWORD wait_rc = ::WaitForSingleObjectEx(frame_latency_handle_, timeout_ms, FALSE);
    if (wait_rc == WAIT_OBJECT_0) {
        latency_slot_acquired_ = true;
        return true;
    }
    ++waitable_timeouts_;
    ++skipped_;
    last_present_paced_ = true;
    if (waitable_timeout_logged_ == 0) {
        waitable_timeout_logged_ = 1;
        const std::uint64_t completed = device_ != nullptr ? device_->CompletedValue() : 0u;
        const std::uint64_t submitted = device_ != nullptr ? device_->SubmittedValue() : 0u;
        const std::uint64_t pending = submitted > completed ? (submitted - completed) : 0u;
        Log("swapchain: frame latency waitable busy (timeout=%ums, rc=0x%lX, completed=%llu, "
            "submitted=%llu, pending=%llu); skipping frame instead of blocking Present",
            timeout_ms, static_cast<unsigned long>(wait_rc),
            static_cast<unsigned long long>(completed),
            static_cast<unsigned long long>(submitted),
            static_cast<unsigned long long>(pending));
    }
    return false;
}

Status Swapchain::Present(bool vsync) {
    if (swapchain_ == nullptr) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: Present refused (swapchain=null, hr=0x%08lX)",
            static_cast<unsigned long>(E_INVALIDARG));
        return Status::kInvalidArgument;
    }
    // The gate first: a device the watch has latched out, or a lost device, must
    // never reach DXGI Present. On a console that call does not fail, it waits -
    // inside the kernel driver, behind the shell's compositor - which is the
    // frozen console this check exists to make impossible.
    // The gate is read before the flags are built, so the non-blocking decision
    // and the watch cannot disagree: `do_not_wait` is the watch's answer, not a
    // second policy set here.
    PresentGate gate{};
    gate.do_not_wait = true;  // no device to ask: present as the healthy case does
    if (device_ != nullptr) {
        bool skipped = false;
        gate = device_->PresentDecision(&skipped);
        if (!gate.present || device_->DeviceLost()) {
            ++skipped_;
            if (!gate_logged_ || last_gate_why_ != gate.why) {
                gate_logged_ = true;
                last_gate_why_ = gate.why;
                Log("Present refused: %s (%s); the frame stays on the TV", gate.why,
                    device_->DescribeHealth().c_str());
            }
            return Status::kDeviceLost;
        }
    }

    // A flip-model swapchain with ALLOW_TEARING may only pass the tearing flag
    // with sync interval 0; the reverse pair is E_INVALIDARG.
    const UINT sync_interval = vsync ? 1u : 0u;
    UINT flags = (!vsync && tearing_allowed_) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    if (non_blocking_ok_ && gate.do_not_wait) { flags |= DXGI_PRESENT_DO_NOT_WAIT; }
    last_present_paced_ = false;
    last_queue_mutex_wait_ms_ = 0;
    last_dxgi_call_ms_ = 0;
    const bool is_first = !first_present_done_;
    if (is_first) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "d3d12: first Present enter (sync_interval=%u, flags=0x%X, do_not_wait=%d)",
            sync_interval, flags, non_blocking_ok_ ? 1 : 0);
    }
    HRESULT hr = S_OK;
    auto call_present_timed = [&](UINT si, UINT fl) -> HRESULT {
        // Serialize IDXGISwapChain3::Present() against Device::ExecuteAndSignal()
        // and Device::Signal() on the shared non-free-threaded ID3D12CommandQueue.
        // Never hold this lock across logging or Device::NoteDeviceLost().
        std::unique_lock<std::mutex> qlk;
        const auto t0 = std::chrono::steady_clock::now();
        if (device_ != nullptr) {
            // std::mutex has no timed lock: poll try_lock at 1 ms up to 5 s.
            // Dirty bypass (log-8/9 class): a holder wedged inside a stalled
            // driver call would block ui-main here unbounded - this lock is
            // also held across the raw DXGI Present (the 946 ms blackout).
            // Skip the flip after 5 s: paced semantics, counted, not an error
            // - and never touch the queue unlocked.
            bool queue_locked = false;
            for (int waited_ms = 0; waited_ms <= 5000; ++waited_ms) {
                if (device_->QueueMutex().try_lock()) {
                    queue_locked = true;
                    qlk = std::unique_lock<std::mutex>(device_->QueueMutex(),
                                                       std::adopt_lock);
                    break;
                }
                if (waited_ms == 5000) break;
                ::Sleep(1);
            }
            if (!queue_locked) {
                last_queue_mutex_wait_ms_ += 5000;
                ++skipped_;
                last_present_paced_ = true;
                bbx::platform::LogMessage(
                    bbx::platform::Level::kInfo,
                    "d3d12: Present skipped; QueueMutex busy >5000 ms (this flip only)");
                return kDxgiWasStillDrawing;
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        g_dxgi_present_entered_ms.store(
            static_cast<std::uint64_t>(::GetTickCount64()) | 1ull,
            std::memory_order_release);
        const HRESULT res = swapchain_->Present(si, fl);
        g_dxgi_present_entered_ms.store(0, std::memory_order_release);
        const auto t2 = std::chrono::steady_clock::now();
        last_queue_mutex_wait_ms_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
        last_dxgi_call_ms_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count());
        return res;
    };
    hr = call_present_timed(sync_interval, flags);
    if (is_first) {
        first_present_done_ = true;
        // WAS_STILL_DRAWING on the very first Present is normal pacing, not a
        // failure: the first-present line must not call it one.
        const bool paced = hr == kDxgiWasStillDrawing;
        bbx::platform::LogMirroredMessage(
            SUCCEEDED(hr) || paced ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
            "d3d12: first Present exit (hr=0x%08lX%s)",
            static_cast<unsigned long>(hr), paced ? ", paced: buffers still drawing" : "");
    }
    // The swapchain refused the non-blocking flag outright: remember it, say so
    // once, and present again without it (this one call may block, and nothing
    // after it will).
    if ((hr == E_INVALIDARG || hr == kDxgiInvalidCall) && non_blocking_ok_) {
        non_blocking_ok_ = false;
        flags &= ~static_cast<UINT>(DXGI_PRESENT_DO_NOT_WAIT);
        Log("Present refused DXGI_PRESENT_DO_NOT_WAIT (hr=0x%08lX); presenting synchronously from now on "
            "(the swapchain's answer, not the port's)",
            static_cast<unsigned long>(hr));
        hr = call_present_timed(sync_interval, flags);
    }
    if (hr == kDxgiWasStillDrawing) {
        // Not a failure and not a fault: every back buffer is still the
        // compositor's. Keep latency_slot_acquired_ true because DXGI rejected
        // the flip and will not signal the waitable handle for it. The caller's
        // HostPresentPacer backs off a full frame period (never spin-submits).
        ++skipped_;
        last_present_paced_ = true;
        if (paced_logged_ == 0) {
            paced_logged_ = 1;
            Log("present paced (sync_interval=%u): the swapchain still owns every buffer; flips are "
                "skipped and counted, not errors",
                sync_interval);
        }
        return Status::kOk;
    }
    if (hr != S_OK && !is_first) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: Present exit (hr=0x%08lX, sync_interval=%u, flags=0x%X)",
            static_cast<unsigned long>(hr), sync_interval, flags);
    }
    // DXGI_ERROR_DEVICE_REMOVED (0x887A0005) and DXGI_ERROR_DEVICE_RESET
    // (0x887A0007, the landmine #18 ALLOW_TEARING class): latch device-lost
    // once, log GetDeviceRemovedReason via NoteDeviceLost, and let the gate
    // stop every further submit - the app must degrade, never re-present into
    // a removed device or keep feeding the driver.
    if (hr == static_cast<HRESULT>(0x887A0005L) ||
        hr == static_cast<HRESULT>(0x887A0007L)) {
        if (device_ != nullptr) { device_->NoteDeviceLost(hr); }
        return Status::kDeviceLost;
    }
    if (FAILED(hr)) {
        Log("Present(%u, %u) failed: 0x%08lX", sync_interval, flags, static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    // A raw Present that took >= 100 ms means the compositor is draining more
    // slowly than we are feeding it: this is the 281 -> 593 ms escalation from
    // the .gfx load burst, and every millisecond of it was spent holding
    // QueueMutex across the DXGI call (which then also silenced the fence
    // behind it). Mark the frame paced so the pacer backs off a full period
    // before the next flip instead of piling another one onto a queue that is
    // already behind. Counted and logged (rate-limited), never an error.
    if (SUCCEEDED(hr) && last_dxgi_call_ms_ >= kSlowPresentMs) {
        last_present_paced_ = true;
        const std::uint64_t now_ms = ::GetTickCount64();
        if (now_ms - last_slow_log_ms_ >= 5000) {
            last_slow_log_ms_ = now_ms;
            Log("present slow: %llu ms inside DXGI Present (sync_interval=%u, flags=0x%X); "
                "pacer backing off one frame period so the compositor can drain",
                static_cast<unsigned long long>(last_dxgi_call_ms_), sync_interval, flags);
        }
    }
    // Present entered the DXGI flip queue, consuming the waitable latency slot.
    latency_slot_acquired_ = false;
    ++presents_;
    return Status::kOk;
}

void Swapchain::Destroy() {
    // The caller is expected to have presented or discarded the last frame; a
    // swapchain released with work in flight is a device-removed on the next boot.
    ReleaseRenderTargets();
    if (frame_latency_handle_ != nullptr) {
        ::CloseHandle(frame_latency_handle_);
        frame_latency_handle_ = nullptr;
    }
    latency_slot_acquired_ = false;
    waitable_object_enabled_ = false;
    swapchain_flags_ = 0;
    swapchain_.Reset();
    device_ = nullptr;
    first_present_done_ = false;
    gate_logged_ = false;
    last_gate_why_ = "ok";
    last_present_paced_ = false;
    waitable_timeout_logged_ = 0;
}

std::uint64_t DxgiPresentInFlightMs() {
    const std::uint64_t entered =
        g_dxgi_present_entered_ms.load(std::memory_order_acquire);
    if (entered == 0) {
        return 0;
    }
    const std::uint64_t at = entered & ~1ull;
    const std::uint64_t now = static_cast<std::uint64_t>(::GetTickCount64());
    return now > at ? now - at : 0;
}

}  // namespace bbx::d3d12
