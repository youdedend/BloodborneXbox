// SPDX-License-Identifier: GPL-3.0-or-later
// The device: one D3D12 device at feature level 11_0, one graphics queue, one
// fence, three frame allocators and four descriptor heaps.
//
// The decisions that are the port rather than boilerplate are in device.h; what
// this file adds is the console's own rules:
//
//  * Feature level 11_0, never 12_0. The console's part reports 11_0 and the
//    shaders are SM 6.4; asking for 12_0 makes D3D12CreateDevice fail on hardware
//    that runs the game at 60 FPS.
//  * No CreatePipelineLibrary, ever. It removes the device on a console (see
//    docs/ARCHITECTURE_XBOX_D3D12.md §2), and the PSO cache reads a manifest
//    instead.
//  * The budget starts with the Game Mode limit and every committed resource is
//    charged to an owner (`bbx_budget`); a device that allocates without asking is
//    how the guest's 5,120 MiB disappears.
//  * Device loss is a status, not an exception: the removed reason is captured at
//    the moment it is noticed, because DXGI forgets it after the next call.
#include "src/host/d3d12/device.h"

#include <chrono>
#include <cstdio>

#include "src/host/d3d12/bbx_caps.h"
#include "xbox/platform/log.h"

namespace bbx::d3d12 {
namespace {
std::atomic<bool> g_guest_retirement_quarantined{false};

// The watch's clock: monotonic milliseconds, never the wall clock, so a console
// whose time is adjusted mid-frame cannot reset a stall.
std::uint64_t SteadyMs() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point epoch = Clock::now();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - epoch).count());
}

// DXGI's own code for "the GPU stopped responding", used as the removed reason
// when the watch is the one that noticed the wedge (GetDeviceRemovedReason can
// still say S_OK for as long as the driver has not finished its own recovery).
constexpr HRESULT kDeviceHung = static_cast<HRESULT>(0x887A0006L);

// The port's shader-model constants and the SDK's enumerators are the same
// units (6.4 is 0x64, i.e. one hundred), and this is where that is proved rather
// than assumed: a mismatch fails the build instead of refusing a device that
// D3D12CreateDevice already created.
static_assert(kShaderModel64 == D3D_SHADER_MODEL_6_4,
              "kShaderModel64 must be D3D_SHADER_MODEL_6_4 (0x64), not the decimal 64");
static_assert(ShaderModelMinor(kShaderModel64) == 4, "0x64 is shader model 6.4");
static_assert(ShaderModelMajor(kShaderModel64) == 6, "0x64 is shader model 6.4");

// What the device reports, in the port's own vocabulary, so Validate() can log
// a mismatch instead of leaving it to a PSO that fails to create much later.
Caps CapsFromDevice(ID3D12Device* device) {
    Caps caps = XboxSeriesCaps();
    caps.gpu_class = GpuClass::kXboxSeries;

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
                                             sizeof(options)))) {
        caps.binding_tier = options.ResourceBindingTier;
        // ResourceDescriptorHeap indexing is a shader-model 6.6 feature and is not
        // reachable through the 12_0 options block; the port never uses it.
        caps.descriptor_heap_indexing = false;
    }

    // The device's own answer, in D3D_SHADER_MODEL units. The query is seeded
    // with the enumerator, never with a literal, and its result is stored
    // unclamped in `device_shader_model`: that is the number the log quotes.
    D3D12_FEATURE_DATA_SHADER_MODEL shader_model{};
    shader_model.HighestShaderModel = D3D_SHADER_MODEL_6_4;
    const HRESULT sm_hr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model,
                                                      sizeof(shader_model));
    if (SUCCEEDED(sm_hr)) {
        caps.device_shader_model = shader_model.HighestShaderModel;
    } else {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "d3d12: CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL) failed (hr=0x%08lX); "
            "assuming SM 6.4",
            static_cast<unsigned long>(sm_hr));
        caps.device_shader_model = D3D_SHADER_MODEL_6_4;
    }
    // What the shaders may target: the console's ceiling, and never more than the
    // device answered. A device that reports newer is fine; the port's shaders
    // are 6.4.
    caps.shader_model = caps.device_shader_model < D3D_SHADER_MODEL_6_4
                            ? caps.device_shader_model
                            : static_cast<std::uint32_t>(D3D_SHADER_MODEL_6_4);

    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1,
                                             sizeof(options1)))) {
        if (options1.WaveLaneCountMin != 0) { caps.wave_lanes = options1.WaveLaneCountMin; }
    }
    return caps;
}

}  // namespace

Device::~Device() { Destroy(); }

Status Device::Create(const DeviceDesc& desc) {
    Destroy();
    if (g_guest_retirement_quarantined.load(std::memory_order_acquire)) {
        Log("guest memory: restart required after unconfirmed GPU retirement; refusing another device");
        return Status::kDeviceLost;
    }
    budget_ = std::make_shared<Budget>(desc.limit_bytes);
    // A new device gets a clean watch (thresholds, latch and progress history):
    // the queue it owns has never wedged. Configure, not assignment - the watch
    // holds a mutex and so is not assignable.
    watch_.Configure(desc.health);
    watch_hung_.store(false, std::memory_order_release);

    const Status adapter = PickAdapter(desc.enable_debug_layer);
    if (adapter != Status::kOk) { return adapter; }

    Status status = Status::kOk;
    if (desc.enable_debug_layer) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(__uuidof(ID3D12Debug),
                                             reinterpret_cast<void**>(debug.GetAddressOf())))) {
            debug->EnableDebugLayer();
            Log("debug layer enabled (non-shipping build)");
        } else {
            Log("debug layer requested but D3D12GetDebugInterface failed; continuing without it");
        }
    }

    // 11_0: the console's part. See the header comment.
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "d3d12: D3D12CreateDevice enter (adapter=%p, feature_level=11_0)",
        static_cast<const void*>(adapter_.Get()));
    HRESULT hr = D3D12CreateDevice(adapter_.Get(), D3D_FEATURE_LEVEL_11_0,
                                   __uuidof(ID3D12Device), reinterpret_cast<void**>(device_.GetAddressOf()));
    bbx::platform::LogMirroredMessage(
        hr == S_OK ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
        "d3d12: D3D12CreateDevice exit (hr=0x%08lX)",
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        Log("D3D12CreateDevice at 11_0 failed: 0x%08lX", static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    // Device8 is the 1.4 core; the console ships it, and `bbx_descriptors` wants
    // its explicit subresource and heap APIs. A desktop development build without
    // it still works: Get8() is only used where it is known to exist.
    if (FAILED(device_.As(&device8_))) {
        Log("ID3D12Device8 unavailable; keeping ID3D12Device (1.0 core)");
        device8_.Reset();
    }
    NameObject(device_.Get(), L"bbxbox device");

    status = QueryAndValidate(desc.enable_debug_layer);
    if (status != Status::kOk) { return status; }

    status = CreateQueuesAndFence();
    if (status != Status::kOk) { return status; }
    status = CreateDescriptorHeaps();
    if (status != Status::kOk) { return status; }

    Log("device ready: %s, %s; %s", uma_ ? "UMA" : "discrete", budget_->Describe().c_str(),
        watch_.Describe().c_str());
    return Status::kOk;
}

Status Device::PickAdapter(bool debug_layer) {
    // 0 is "no flags": the SDK spells no DXGI_CREATE_FACTORY_FLAGS_NONE.
    const UINT flags = debug_layer ? DXGI_CREATE_FACTORY_DEBUG : 0u;
    HRESULT hr = CreateDXGIFactory2(flags, __uuidof(IDXGIFactory6),
                                   reinterpret_cast<void**>(factory_.GetAddressOf()));
    if (FAILED(hr)) {
        // The debug factory needs the Graphics Tools feature on demand; a shipping
        // build never asks for it, and a development machine may not have it.
        Log("CreateDXGIFactory2(debug=%d) failed: 0x%08lX; retrying without the debug flag",
            debug_layer ? 1 : 0, static_cast<unsigned long>(hr));
        hr = CreateDXGIFactory2(0u, __uuidof(IDXGIFactory6),
                                reinterpret_cast<void**>(factory_.GetAddressOf()));
    }
    if (hr != S_OK) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: CreateDXGIFactory2 failed (hr=0x%08lX)",
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        Log("no DXGI factory: 0x%08lX", static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }

    // Probe VRR / FreeSync tearing support (DXGI_FEATURE_PRESENT_ALLOW_TEARING)
    // so V-Sync Off on Xbox Series X|S uses true low-latency tearing / VRR.
    BOOL allow_tearing = FALSE;
    if (SUCCEEDED(factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                &allow_tearing, sizeof(allow_tearing)))) {
        tearing_supported_ = allow_tearing != FALSE;
    } else {
        tearing_supported_ = false;
    }
    Log("dxgi: ALLOW_TEARING / VRR %s", tearing_supported_ ? "supported" : "not supported");

    // The console has one adapter and it is the high-performance one; a desktop
    // development machine may have several, and picking the integrated part would
    // make every measurement wrong.
    hr = factory_->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                              __uuidof(IDXGIAdapter4),
                                              reinterpret_cast<void**>(adapter_.GetAddressOf()));
    if (hr != S_OK) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: EnumAdapterByGpuPreference failed (hr=0x%08lX)",
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        Log("EnumAdapterByGpuPreference failed: 0x%08lX", static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }

    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (SUCCEEDED(adapter_->GetDesc1(&adapter_desc)) && adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
        // WARP would run the game at a few frames a second and hide every timing
        // problem the port exists to fix.
        Log("the selected adapter is the software rasterizer; refusing it");
        adapter_.Reset();
        return Status::kUnavailable;
    }
    return Status::kOk;
}

Status Device::QueryAndValidate(bool debug_layer) {
    const Caps reported = CapsFromDevice(device_.Get());
    D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
    if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture,
                                               sizeof(architecture)))) {
        uma_ = architecture.UMA != FALSE;
    }

    // The console is UMA; a desktop development build is not, and `IsUma()` is what
    // tells the budget that a texture's size is charged once, not twice.
    const Caps expected = XboxSeriesCaps();

    // Point 1: the device's value, the expected value and both in hex on one
    // line, so a units mistake can never be read as a version again.
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo, "d3d12: %s",
        FormatShaderModelLine(reported.device_shader_model, expected.shader_model).c_str());

    // A caps mismatch is a log line, never a failed device: D3D12CreateDevice
    // already created this device at feature level 11_0, so the port continues to
    // swapchain creation and the first Present regardless. Only the two faults the
    // hardware work documented (a pipeline library on a console, which removes the
    // device) still stop it here.
    const CapsCheck check = Validate(expected, reported);
    if (!check.ok) {
        if (expected.gpu_class == GpuClass::kXboxSeries && reported.pipeline_library) {
            bbx::platform::LogMirroredMessage(bbx::platform::Level::kError,
                                              "d3d12: caps check failed: %s",
                                              check.problem.c_str());
            return Status::kUnavailable;
        }
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "d3d12: caps note: %s; continuing (the device is already created)",
            check.problem.c_str());
    }
    if (reported.device_shader_model < expected.shader_model) {
        // The shaders are DXIL 6.4; a device below that will fail PSO creation.
        // That is worth an error line, but it is not a reason to hide the window.
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: device SM %s is below the shaders' SM %s; PSO creation may fail",
            ShaderModelText(reported.device_shader_model).c_str(),
            ShaderModelText(expected.shader_model).c_str());
    }
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "d3d12: caps: SM %s (%s), binding tier %u, %u-lane waves, %s",
        ShaderModelText(reported.shader_model).c_str(),
        ShaderModelValues(reported.shader_model).c_str(), reported.binding_tier,
        reported.wave_lanes, debug_layer ? "validation on" : "validation off");
    return Status::kOk;
}

Status Device::CreateQueuesAndFence() {
    // One queue: bbhost submits one command list per frame, and a dedicated compute
    // queue's overlap measured under 0.2 ms on Series S (device.h).
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_desc.Priority = static_cast<INT>(D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    HRESULT hr = device_->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue),
                                             reinterpret_cast<void**>(graphics_.GetAddressOf()));
    if (FAILED(hr)) {
        Log("CreateCommandQueue failed: 0x%08lX", static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    NameObject(graphics_.Get(), L"bbxbox graphics queue");

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                              reinterpret_cast<void**>(fence_.GetAddressOf()));
    if (FAILED(hr)) {
        Log("CreateFence failed: 0x%08lX", static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    NameObject(fence_.Get(), L"bbxbox frame fence");

    fence_event_ = CreateEventExW(nullptr, nullptr, 0, 0x1F0003);
    if (fence_event_ == nullptr) {
        Log("CreateEventExW for the fence failed: %lu", static_cast<unsigned long>(GetLastError()));
        return Status::kUnavailable;
    }

    for (std::uint32_t index = 0; index < kFrameCount; ++index) {
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            __uuidof(ID3D12CommandAllocator),
                                            reinterpret_cast<void**>(frames_[index].GetAddressOf()));
        if (FAILED(hr)) {
            Log("CreateCommandAllocator(%u) failed: 0x%08lX", index, static_cast<unsigned long>(hr));
            return FromHresult(hr);
        }
        TrackCommandAllocator();
    }
    frame_fences_.fill(0);
    frame_ = 0;
    submitted_.store(0, std::memory_order_release);
    device_lost_.store(false, std::memory_order_release);
    return Status::kOk;
}

Status Device::CreateDescriptorHeaps() {
    struct Request {
        D3D12_DESCRIPTOR_HEAP_TYPE type;
        std::uint32_t count;
        D3D12_DESCRIPTOR_HEAP_FLAGS flags;
        ComPtr<ID3D12DescriptorHeap>* heap;
        std::uint32_t* stride;
        const wchar_t* name;
    };
    const Request requests[] = {
        {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCbvSrvUavDescriptors,
         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, &cbv_srv_uav_heap_, &cbv_srv_uav_stride_,
         L"bbxbox cbv/srv/uav heap"},
        {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerDescriptors,
         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, &sampler_heap_, &sampler_stride_,
         L"bbxbox sampler heap"},
        {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
         &rtv_heap_, &rtv_stride_, L"bbxbox rtv heap"},
        {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
         &dsv_heap_, &dsv_stride_, L"bbxbox dsv heap"},
    };

    for (const Request& request : requests) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = request.type;
        desc.NumDescriptors = request.count;
        desc.Flags = request.flags;
        const HRESULT hr = device_->CreateDescriptorHeap(
            &desc, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void**>(request.heap->GetAddressOf()));
        if (FAILED(hr)) {
            Log("CreateDescriptorHeap(type %u, %u descriptors) failed: 0x%08lX",
                static_cast<unsigned>(request.type), request.count,
                static_cast<unsigned long>(hr));
            return FromHresult(hr);
        }
        TrackDescriptorHeap();
        NameObject(request.heap->Get(), request.name);
        *request.stride = device_->GetDescriptorHandleIncrementSize(request.type);
    }
    // The shader-visible heaps' descriptor memory is charged to kHeaps, so the
    // budget's report matches what the device actually holds.
    const std::uint64_t bytes =
        static_cast<std::uint64_t>(kCbvSrvUavDescriptors) * cbv_srv_uav_stride_ +
        static_cast<std::uint64_t>(kSamplerDescriptors) * sampler_stride_ +
        static_cast<std::uint64_t>(kRtvDescriptors) * rtv_stride_ +
        static_cast<std::uint64_t>(kDsvDescriptors) * dsv_stride_;
    const AllocationResult result = budget_->Allocate(Owner::kHeaps, bytes);
    if (!result.ok) {
        // Descriptor memory is already committed by the device; failing here would
        // leak it. Report it and let the first real allocation decide.
        Log("descriptor heaps are %llu bytes, which crosses the %s budget: %s",
            static_cast<unsigned long long>(bytes), OwnerName(Owner::kHeaps),
            result.reason.c_str());
    }
    return Status::kOk;
}

void Device::RetireGuestRegion(std::uint32_t base, std::uint32_t count, std::uint64_t fence, std::shared_ptr<void> payload) {
    retired_regions_.Retire(fence, {base, count, budget_, std::move(payload)});
    CollectGuestRegions();
}
void Device::CollectGuestRegions() {
    if (DeviceLost() || !fence_) return;
    const auto completed = fence_->GetCompletedValue();
    if (completed == kFenceDeviceRemoved) return;
    retired_regions_.Collect(completed, DeviceLost());
}
bool Device::GuestRegionAvailable(std::uint32_t base, std::uint32_t count) {
    CollectGuestRegions();
    return !DeviceLost() && !retired_regions_.Any([&](const auto& r) {
        return DescriptorRegionsOverlap(base, count, r.base, r.count);
    });
}

void Device::Destroy() {
    if (device_ == nullptr) {
        if (fence_event_ != nullptr) {
            CloseHandle(fence_event_);
            fence_event_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(wait_events_mutex_);
            for (HANDLE ev : wait_events_) {
                if (ev != nullptr) CloseHandle(ev);
            }
            wait_events_.clear();
        }
        return;
    }
    // Everything the GPU was given must be finished before the device goes away,
    // or the next device is created on a driver that is still tearing down.
    (void)WaitIdle();
    CollectGuestRegions();
    if (!retired_regions_.empty()) {
        // Fail-closed terminal quarantine, NOT fence completion. A removed/hung
        // device may never signal again. Keep the resources, descriptor heap and
        // accounting alive for process lifetime rather than return them to a pool.
        // This deliberately has no reuse path; normal completed teardown is empty.
        struct Quarantine {
            FenceRetirement<RetiredRegion> regions;
            ComPtr<ID3D12DescriptorHeap> heap, samplers, rtvs, dsvs;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Fence> fence;
            ComPtr<ID3D12Device> device;
        };
        static auto* quarantines = new std::vector<std::unique_ptr<Quarantine>>;
        quarantines->push_back(std::unique_ptr<Quarantine>(new Quarantine{
            std::move(retired_regions_), cbv_srv_uav_heap_, sampler_heap_, rtv_heap_, dsv_heap_, graphics_, fence_, device_}));
        g_guest_retirement_quarantined.store(true, std::memory_order_release);
        Log("guest memory: unconfirmed GPU retirement quarantined until process exit");
    }
    for (auto& frame : frames_) { frame.Reset(); }
    sampler_heap_.Reset();
    rtv_heap_.Reset();
    dsv_heap_.Reset();
    cbv_srv_uav_heap_.Reset();
    fence_.Reset();
    graphics_.Reset();
    device8_.Reset();
    device_.Reset();
    adapter_.Reset();
    factory_.Reset();
    if (fence_event_ != nullptr) {
        CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(wait_events_mutex_);
        for (HANDLE ev : wait_events_) {
            if (ev != nullptr) CloseHandle(ev);
        }
        wait_events_.clear();
    }
    submitted_.store(0, std::memory_order_release);
    frame_fences_.fill(0);
    frame_ = 0;
    tearing_supported_ = false;
    device_lost_.store(false, std::memory_order_release);
    watch_hung_.store(false, std::memory_order_release);
    hang_cb_fired_.store(false, std::memory_order_release);
    watch_.Reset();
    submit_ring_.Clear();
}

Status Device::Trim() {
    if (device_ == nullptr) { return Status::kUnavailable; }
    // PLM Suspend hygiene (#41): IDXGIDevice3::Trim() releases GPU memory
    // before the Suspending deferral completes. Without it, Xbox OS may
    // terminate the app on resume instead of suspending cleanly.
    ComPtr<IDXGIDevice3> dxgi_device;
    const HRESULT hr = device_.As(&dxgi_device);
    if (FAILED(hr)) {
        Log("dxgi: Trim() QueryInterface failed (hr=0x%08lX); skipping",
            static_cast<unsigned long>(hr));
        return FromHresult(hr);
    }
    dxgi_device->Trim();
    Log("dxgi: Trim() called for PLM suspend");
    return Status::kOk;
}

void Device::SetHangCallback(HangCallback cb, void* user) {
    std::lock_guard<std::mutex> lk(hang_cb_mutex_);
    hang_cb_ = cb;
    hang_cb_user_ = user;
}

void Device::FireHangCallback(const char* detail) {
    if (hang_cb_fired_.exchange(true, std::memory_order_acq_rel)) { return; }
    HangCallback cb = nullptr;
    void* user = nullptr;
    {
        std::unique_lock<std::mutex> lk(hang_cb_mutex_, std::try_to_lock);
        if (!lk.owns_lock()) { return; }
        cb = hang_cb_;
        user = hang_cb_user_;
    }
    if (cb != nullptr) { cb(user, detail); }
}

std::uint64_t Device::ExecuteAndSignal(ID3D12CommandList* const* lists, UINT count) {
    GpuSubmitRecord meta{};
    meta.kind = GpuSubmitKind::kUnknown;
    meta.ops = count;
    return ExecuteAndSignal(lists, count, meta);
}

std::uint64_t Device::ExecuteAndSignal(ID3D12CommandList* const* lists, UINT count,
                                       const GpuSubmitRecord& meta) {
    // Check health *before* acquiring QueueMutex() so logging never stalls
    // Swapchain::Present() behind signal_mutex_.
    if (fence_ == nullptr || graphics_ == nullptr || Halted()) {
        return submitted_.load(std::memory_order_acquire);
    }
    // NO SampleHealth() on submit threads: it reads GetCompletedValue() - a
    // driver call that blocks forever under a wedged driver (run-F froze
    // heartbeat/watchdog/UI on this exact call). Every caller here holds
    // gpu_mutex (MemWrite/Draw/Dispatch/FenceSignal), so a blocked fence read
    // wedges the mutex with ui-main alive and skipping Presents - run-H's
    // owner=MemWrite kill-less freeze. Health sampling belongs to the 250 ms
    // sacrificial gpu-sampler (PollHealthLockFree); Halted() below is the
    // atomic latch it publishes.
    if (Halted()) {
        return submitted_.load(std::memory_order_acquire);
    }
    std::uint64_t value = 0;
    HRESULT hr = S_OK;
    {
        std::lock_guard<std::mutex> lk(signal_mutex_);
        if (fence_ == nullptr || graphics_ == nullptr || Halted()) {
            return submitted_.load(std::memory_order_acquire);
        }
        value = submitted_.load(std::memory_order_relaxed) + 1;
        const std::uint64_t t0 = SteadyMs();
        const std::uint64_t seq = submit_ring_.Begin(meta, value, t0);
        // Publish `submitted_` before entering ExecuteCommandLists so the watchdog
        // thread sees an in-flight submit even if SraKmd_arden blocks inside KMD.
        submitted_.store(value, std::memory_order_release);
        // One-shot, flushed BEFORE the call: if this first guest GPU submit is
        // what wedges the console, the exact operation (kind/ops/tag/fence) is
        // already on disk instead of dying inside an unflushed ring.
        static std::atomic<std::uint32_t> first_ecl{0};
        if (first_ecl.fetch_add(1, std::memory_order_relaxed) == 0) {
            bbx::platform::LogMilestone(
                bbx::platform::Level::kInfo,
                "first ExecuteCommandLists: count=%u kind=%s ops=%llu dispatch=(%u,%u,%u) "
                "tag=0x%llx fence=%llu (first guest GPU submit)",
                count, GpuSubmitKindName(meta.kind),
                static_cast<unsigned long long>(meta.ops),
                meta.dispatch_x, meta.dispatch_y, meta.dispatch_z,
                static_cast<unsigned long long>(meta.tag),
                static_cast<unsigned long long>(value));
        }
        if (lists != nullptr && count > 0) {
            graphics_->ExecuteCommandLists(count, lists);
        }
        hr = graphics_->Signal(fence_.Get(), value);
        const std::uint64_t t1 = SteadyMs();
        const std::uint64_t elapsed = t1 >= t0 ? (t1 - t0) : 0;
        submit_ring_.Complete(
            seq, elapsed > 0xFFFFFFFEull ? 0xFFFFFFFEu : static_cast<std::uint32_t>(elapsed));
    }
    // Run NoteDeviceLost() (which queries GetDeviceRemovedReason and logs)
    // strictly OUTSIDE QueueMutex(). No post-submit SampleHealth(): same
    // fence-read rule as above - the sampler owns health sampling.
    if (FAILED(hr)) { NoteDeviceLost(hr); }
    return value;
}

std::uint64_t Device::Signal() {
    if (fence_ == nullptr || graphics_ == nullptr || Halted()) {
        return submitted_.load(std::memory_order_acquire);
    }
    // No SampleHealth() here either: submit threads hold gpu_mutex and a
    // fence query under a wedged driver freezes the holder (run-H class).
    if (Halted()) {
        return submitted_.load(std::memory_order_acquire);
    }
    std::uint64_t value = 0;
    HRESULT hr = S_OK;
    {
        std::lock_guard<std::mutex> lk(signal_mutex_);
        if (fence_ == nullptr || graphics_ == nullptr || Halted()) {
            return submitted_.load(std::memory_order_acquire);
        }
        GpuSubmitRecord meta{};
        meta.kind = GpuSubmitKind::kSignal;
        value = submitted_.load(std::memory_order_relaxed) + 1;
        const std::uint64_t t0 = SteadyMs();
        const std::uint64_t seq = submit_ring_.Begin(meta, value, t0);
        submitted_.store(value, std::memory_order_release);
        hr = graphics_->Signal(fence_.Get(), value);
        const std::uint64_t t1 = SteadyMs();
        const std::uint64_t elapsed = t1 >= t0 ? (t1 - t0) : 0;
        submit_ring_.Complete(
            seq, elapsed > 0xFFFFFFFEull ? 0xFFFFFFFEu : static_cast<std::uint32_t>(elapsed));
    }
    if (FAILED(hr)) { NoteDeviceLost(hr); }
    return value;
}

bool Device::WaitFor(std::uint64_t value, std::uint32_t timeout_ms) {
    if (fence_ == nullptr) { return true; }
    if (Halted()) { return false; }
    // No live GetCompletedValue() here: the query itself blocks forever
    // inside a wedged driver (run-F froze three threads on it), and this
    // wait runs on guest threads that hold gpu_mutex via FenceWait callers'
    // flush path. Completion is proven by the event below (SetEventOnCompletion
    // on an already-retired fence signals immediately), device loss by the
    // sampler's Halted() latch; the loop stays bounded by timeout_ms.
    // Already-done fast path reads the sampler-mirrored value (<=250 ms
    // stale, never ahead): a zero-timeout poll must still answer without
    // touching the driver, and a stale-low answer only costs the event
    // loop below, which returns at once for an already-retired fence.
    if (FenceReached(CompletedValueLockFree(), value)) { return true; }
    if (timeout_ms == 0) { return false; }

    // The wait is cut into slices so a latched hang ends it at once instead of at
    // the end of the budget: the point of the bound is that a wedged queue costs
    // one slice of discovery, not 1.5 s per waiting thread. The sentinel checks
    // are ce1b1f1's: a fence value that reads back as DXGI_DEVICE_REMOVED is not
    // "retired", and `FenceReached` is the only comparison allowed to say so.
    constexpr std::uint32_t kSliceMs = 50;
    std::uint32_t remaining = timeout_ms;
    DWORD last_wait = 0;
    while (true) {
        const std::uint32_t slice = remaining < kSliceMs ? remaining : kSliceMs;

        // Acquire a dedicated auto-reset event from the pool so concurrent waiters
        // (guest thread and UI thread) never collide on a single event handle.
        HANDLE ev = nullptr;
        {
            std::lock_guard<std::mutex> lk(wait_events_mutex_);
            if (!wait_events_.empty()) {
                ev = wait_events_.back();
                wait_events_.pop_back();
            }
        }
        if (ev == nullptr) {
            ev = CreateEventExW(nullptr, nullptr, 0, 0x1F0003);
            if (ev == nullptr) {
                Log("cannot create fence wait event (win32 %lu)", static_cast<unsigned long>(GetLastError()));
                NoteDeviceLost(E_OUTOFMEMORY);
                return false;
            }
        }

        // SetEventOnCompletion + a bounded wait: an unbounded wait on a hung GPU is
        // how a console app stops responding to the shell.
        if (FAILED(fence_->SetEventOnCompletion(value, ev))) {
            CloseHandle(ev);
            NoteDeviceLost(E_FAIL);
            return false;
        }
        last_wait = WaitForSingleObjectEx(ev, slice, FALSE);
        if (last_wait == WAIT_OBJECT_0) {
            const auto after_wait = fence_->GetCompletedValue();
            if (!FenceReached(after_wait, value)) {
                CloseHandle(ev);
                Log("fence %llu event signaled without retirement (completed %llu)",
                    static_cast<unsigned long long>(value),
                    static_cast<unsigned long long>(after_wait));
                NoteDeviceLost(after_wait == kFenceDeviceRemoved ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL);
                return false;
            }
            std::lock_guard<std::mutex> lk(wait_events_mutex_);
            if (wait_events_.size() < 8) {
                wait_events_.push_back(ev);
            } else {
                CloseHandle(ev);
            }
            return true;
        }
        // Do not recycle an event that still has a pending completion callback.
        CloseHandle(ev);
        // Timeout slice: NO GetCompletedValue()/SampleHealth() probe here -
        // both are live fence queries that block forever under a wedged
        // driver, and this loop runs on threads that can hold gpu_mutex
        // (run-H: owner=MemWrite). If the fence retired during the slice the
        // next SetEventOnCompletion signals immediately; if the driver is
        // gone the sampler's Halted() latch ends the wait within 250 ms.
        if (Halted()) {
            Log("fence %llu did not complete within %u ms (wait %lu): %s",
                static_cast<unsigned long long>(value), timeout_ms,
                static_cast<unsigned long>(last_wait), watch_.Describe().c_str());
            return false;
        }
        if (remaining <= slice) { break; }
        remaining -= slice;
    }

    Log("fence %llu did not complete within %u ms (wait %lu); %s",
        static_cast<unsigned long long>(value), timeout_ms, static_cast<unsigned long>(last_wait),
        watch_.Describe().c_str());
    if (const HRESULT reason = device_ ? device_->GetDeviceRemovedReason() : S_OK; FAILED(reason)) {
        NoteDeviceLost(reason);
    }
    return false;
}

GpuHealthSample Device::SampleHealth() {
    if (fence_ == nullptr) {
        GpuHealthSample idle{};
        idle.health = GpuHealth::kIdle;
        idle.gate.present = true;
        idle.gate.why = "no device";
        return idle;
    }
    const std::uint64_t raw_completed = fence_->GetCompletedValue();
    if (raw_completed == kFenceDeviceRemoved) {
        watch_hung_.store(true, std::memory_order_release);
        NoteDeviceLost(DXGI_ERROR_DEVICE_REMOVED);
        GpuHealthSample lost = watch_.Last();
        lost.health = GpuHealth::kHung;
        lost.latched = true;
        lost.gate.present = false;
        lost.gate.do_not_wait = true;
        lost.gate.why = "device removed fence";
        return lost;
    }
    const std::uint64_t completed = FenceForReclamation(raw_completed);
    const GpuHealthSample sample =
        watch_.Sample(SteadyMs(), submitted_.load(std::memory_order_acquire), completed);
    if (sample.health == GpuHealth::kStalled) {
        // The console can die under ~1 s into a wedge (measured twice), before
        // the 700 ms latch's flush reaches disk: capture the submit window at
        // the 250 ms stall transition. Enqueue-only: this locked sampler runs
        // on ui-main and guest submit threads, and the synchronous mirror write
        // behind LogMirroredBlock is what wedged the UI in log-8 (3 s watchdog
        // kill at ph=Present_Diag) and died mid-write in log-9. The ring
        // consumer flushes when storage breathes; a full ring drops instead of
        // blocking the caller.
        if (!stall_dumped_.exchange(true, std::memory_order_acq_rel)) {
            char detail[7400];  // room for the 64-entry submit-ring dump
            char desc[256];
            (void)watch_.FormatDescribeTo(desc, sizeof(desc), /*non_blocking=*/true);
            const int head = std::snprintf(detail, sizeof(detail), "gpu stalled: %s\n", desc);
            const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                        ? static_cast<std::size_t>(head)
                                        : 0;
            if (off + 1 < sizeof(detail)) {
                (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, completed,
                                            /*non_blocking=*/true);
            }
            bbx::platform::LogEnqueueBlock(detail);
        }
    } else if (sample.health == GpuHealth::kOk || sample.health == GpuHealth::kIdle) {
        stall_dumped_.store(false, std::memory_order_release);
    }
    if (sample.health == GpuHealth::kHung && !watch_hung_.exchange(true, std::memory_order_acq_rel)) {
        // Latch device_lost_ atomically *before* any logging or D3D12 call so
        // every thread stops submitting immediately.
        device_lost_.store(true, std::memory_order_release);
        removed_reason_ = kDeviceHung;
        char detail[7400];  // room for the 64-entry submit-ring dump
        char desc[256];
        (void)watch_.FormatDescribeTo(desc, sizeof(desc), /*non_blocking=*/true);
        const int head = std::snprintf(detail, sizeof(detail), "gpu hung: %s\n", desc);
        const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                    ? static_cast<std::size_t>(head)
                                    : 0;
        if (off + 1 < sizeof(detail)) {
            (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, completed,
                                        /*non_blocking=*/true);
        }
        // Fire the immediate hang callback first (when the guest is running,
        // this flushes LocalState/USB once and calls TerminateProcess(1)
        // without touching a wedged driver or waiting on guest threads).
        FireHangCallback(detail);
        // If the callback returned (e.g. launcher-only before guest launch),
        // enqueue the full hang description and submit ring: FireHangCallback
        // already did the durable LocalState flush, and a sync mirror write
        // here would block whichever thread detected the hang (log-9 class).
        bbx::platform::LogEnqueueBlock(detail);
    }
    return sample;
}

GpuHealthSample Device::SampleHealthNonBlocking() {
    if (fence_ == nullptr) {
        GpuHealthSample idle{};
        idle.health = GpuHealth::kIdle;
        idle.gate.present = true;
        idle.gate.why = "no device";
        return idle;
    }
    const std::uint64_t submitted = submitted_.load(std::memory_order_acquire);
    const std::uint64_t raw_completed = fence_->GetCompletedValue();
    if (raw_completed == kFenceDeviceRemoved) {
        device_lost_.store(true, std::memory_order_release);
        removed_reason_ = DXGI_ERROR_DEVICE_REMOVED;
        if (!watch_hung_.exchange(true, std::memory_order_acq_rel)) {
            char detail[7400];  // room for the 64-entry submit-ring dump
            char desc[256];
            (void)watch_.FormatDescribeTo(desc, sizeof(desc), /*non_blocking=*/true);
            const int head = std::snprintf(
                detail, sizeof(detail),
                "gpu device removed (fence=~0, submitted=%llu): %s\n",
                static_cast<unsigned long long>(submitted), desc);
            const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                        ? static_cast<std::size_t>(head)
                                        : 0;
            if (off + 1 < sizeof(detail)) {
                (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, 0,
                                            /*non_blocking=*/true);
            }
            FireHangCallback(detail);
        }
        GpuHealthSample lost{};
        lost.health = GpuHealth::kHung;
        lost.submitted = submitted;
        lost.latched = true;
        lost.gate.present = false;
        lost.gate.do_not_wait = true;
        lost.gate.why = "device removed fence";
        return lost;
    }
    const std::uint64_t completed = FenceForReclamation(raw_completed);
    const GpuHealthSample sample = watch_.SampleNonBlocking(SteadyMs(), submitted, completed);
    if (sample.health == GpuHealth::kStalled) {
        // Same one-shot stall dump as the locked sampler (shared flag), fired
        // from the background pollers (telemetry 250 ms, watchdog). Enqueue-only
        // for the same reason as the locked site: this call runs on the
        // watchdog thread too, and a sync write there suppresses the very kill
        // line that explains the freeze (log-9: no watchdog line at all).
        if (!stall_dumped_.exchange(true, std::memory_order_acq_rel)) {
            char detail[7400];
            char desc[256];
            (void)watch_.FormatDescribeTo(desc, sizeof(desc), /*non_blocking=*/true);
            const int head = std::snprintf(detail, sizeof(detail), "gpu stalled: %s\n", desc);
            const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                        ? static_cast<std::size_t>(head)
                                        : 0;
            if (off + 1 < sizeof(detail)) {
                (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, completed,
                                            /*non_blocking=*/true);
            }
            bbx::platform::LogEnqueueBlock(detail);
        }
    } else if (sample.health == GpuHealth::kOk || sample.health == GpuHealth::kIdle) {
        stall_dumped_.store(false, std::memory_order_release);
    }
    if (sample.health == GpuHealth::kHung && !watch_hung_.exchange(true, std::memory_order_acq_rel)) {
        device_lost_.store(true, std::memory_order_release);
        removed_reason_ = kDeviceHung;
        char detail[7400];  // room for the 64-entry submit-ring dump
        char desc[256];
        (void)watch_.FormatDescribeTo(desc, sizeof(desc), /*non_blocking=*/true);
        const int head = std::snprintf(detail, sizeof(detail), "gpu hung: %s\n", desc);
        const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                    ? static_cast<std::size_t>(head)
                                    : 0;
        if (off + 1 < sizeof(detail)) {
            (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, completed,
                                        /*non_blocking=*/true);
        }
        FireHangCallback(detail);
    }
    return sample;
}

PresentGate Device::PresentDecision(bool* skipped) {
    const GpuHealthSample sample = SampleHealth();
    if (skipped != nullptr) { *skipped = !sample.gate.present; }
    return sample.gate;
}

bool Device::WaitIdle() {
    // A latched hang has nothing to wait for: the fence will never pass, and a
    // teardown path that blocks here is a console that will not return to the
    // shell. Report it and let the caller release resources anyway.
    if (Halted()) { return false; }
    return WaitFor(submitted_.load(std::memory_order_acquire), kFenceTimeoutMs);
}

void Device::NoteDeviceLost(HRESULT hr) {
    if (device_lost_.exchange(true, std::memory_order_acq_rel)) { return; }
    removed_reason_ = hr;
    const std::uint64_t completed = CompletedValue();
    char detail[3200];
    const int head = std::snprintf(
        detail, sizeof(detail),
        "device lost: 0x%08lX (%s)\n",
        static_cast<unsigned long>(hr), watch_.Describe().c_str());
    const std::size_t off = (head > 0 && static_cast<std::size_t>(head) < sizeof(detail))
                                ? static_cast<std::size_t>(head)
                                : 0;
    if (off + 1 < sizeof(detail)) {
        (void)submit_ring_.FormatTo(detail + off, sizeof(detail) - off, completed,
                                    /*non_blocking=*/true);
    }
    FireHangCallback(detail);
    HRESULT reason = S_OK;
    if (device_) { reason = device_->GetDeviceRemovedReason(); }
    // Enqueue-only: FireHangCallback above already did the durable flush (and
    // terminates when the guest is running); these lines only run launcher-side
    // and must not block whichever thread observed the loss (log-9 class).
    bbx::platform::LogEnqueue(
        bbx::platform::Level::kError,
        "device lost: 0x%08lX (removed reason 0x%08lX); the title must be restarted",
        static_cast<unsigned long>(hr), static_cast<unsigned long>(reason));
    bbx::platform::LogEnqueueBlock(detail);
}

std::string Device::DescribeMemory() const { return budget_->Describe(); }

}  // namespace bbx::d3d12
