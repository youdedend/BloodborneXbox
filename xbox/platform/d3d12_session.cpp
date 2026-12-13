// SPDX-License-Identifier: GPL-3.0-or-later
// The console session (see d3d12_session.h): device, swapchain, pipelines, replay.
#include "xbox/platform/d3d12_session.h"

#include "hle/modules.h"
#include "src/host/d3d12/bbx_descriptors.h"
#include "src/host/d3d12/bbx_guest_mem.h"
#include "src/host/d3d12/bbx_guest_root.h"
#include "src/host/d3d12/host_gpu_d3d12.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "src/host/d3d12/bbx_gpu_watch.h"
#include "src/host/d3d12/device.h"
#include "src/host/d3d12/pipeline.h"
#include "src/host/d3d12/replay.h"
#include "src/host/d3d12/swapchain.h"
#include "xbox/platform/bbhost_bridge.h"
#include "xbox/platform/guest_compute.h"
#include "xbox/platform/guest_frames.h"
#include "xbox/platform/guest_graphics.h"
#include "xbox/platform/log.h"
#include "xbox/platform/png_decode.h"
#include "xbox/platform/storage.h"
#include "xbox/platform/ui_font_atlas.h"
#include "xbox/platform/ui_icon_atlas.h"

namespace bbx::platform {
namespace {

std::string Narrow(const wchar_t* text) {
    if (text == nullptr) { return {}; }
    // Adapter descriptions are ASCII in practice; a character the C locale cannot
    // map becomes '?', which is better than a printf that truncates the line.
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) { return {}; }
    std::string out(static_cast<std::size_t>(size - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
    return out;
}

}  // namespace

struct D3d12Session::Impl {
    d3d12::Device device;
    d3d12::Swapchain swapchain;
    d3d12::PipelineSet pipelines;
    d3d12::Replay replay;
    ConsoleCaps console_caps;
    float tv_refresh_hz = 60.0f;
    OutputPlan plan;
    Hud hud{1920.0f, 1080.0f};
    GpuReport report;
    bool ready = false;

    // Bundled 4K launcher background (Assets\LauncherBackground.png), uploaded
    // once to Replay on the first Present() call before any guest frame arrives.
    std::vector<std::uint8_t> launcher_bg_rgba;
    std::uint32_t launcher_bg_w = 0, launcher_bg_h = 0;
    bool launcher_bg_uploaded = false;

    // The guest's frame, triple buffered: the guest thread writes `frame_pixels`
    // (or hands over `frame_direct_va` for zero-copy GPU scanout), Present swaps
    // it with `frame_upload` and presents outside the lock.
    std::mutex frame_mutex;
    std::vector<std::uint8_t> frame_pixels;
    std::vector<std::uint8_t> frame_upload;
    std::uint32_t frame_width = 0, frame_height = 0;
    // The buffer's attribute, carried from the flip: the pixels are in the
    // guest's own layout (format, tiling, pitch), and this says which.
    d3d12::ScanoutDesc frame_desc;
    bool frame_pending = false;
    std::uint64_t frame_direct_va = 0;
    std::uint32_t frame_direct_w = 0, frame_direct_h = 0;
    bool frame_direct_pending = false;
    std::uint64_t guest_frames = 0, guest_frames_dropped = 0;
    HANDLE frame_event = nullptr;

    // UI-thread-only retention for zero-copy direct GPU scanout targets so an
    // RTV sampled by DrawPresentDirect stays alive until the present fence completes.
    struct RetiredPresentTarget {
        d3d12::ComPtr<ID3D12Resource> resource;
        std::uint64_t fence = 0;
    };
    d3d12::ComPtr<ID3D12Resource> last_direct_rt;
    DXGI_FORMAT last_direct_fmt = DXGI_FORMAT_UNKNOWN;
    std::uint32_t last_direct_w = 0, last_direct_h = 0;
    bool last_frame_was_direct = false;
    std::vector<RetiredPresentTarget> retired_present_targets;

    // Serializes batched guest GPU recording/flushing (GuestMemory, GuestCompute,
    // GuestGraphics, DescriptorRing, Budget) between the guest thread and ui-main.
    // Never held across disk I/O, PSO compilation, GPU waits, or swapchain Present().
    mutable std::timed_mutex gpu_mutex;
    std::atomic<const char*> present_phase{"idle"};
    mutable std::atomic<const char*> gpu_mutex_owner{"none"};
    // When the current owner acquired gpu_mutex (GetTickCount64 | 1; 0 =
    // free) and which internal call it is inside. The watchdog's held-too-
    // long kill reads both, so a skip-spin freeze (run-H: owner=MemWrite
    // from 133.688, ui-main alive and heartbeating, therefore no silence-
    // based kill ever fired) is reported with the exact hanging call.
    mutable std::atomic<std::uint64_t> gpu_mutex_held_since_ms{0};
    mutable std::atomic<const char*> gpu_mutex_stage{"idle"};
    mutable std::atomic<bool> present_wants_gpu_mutex{false};
    mutable std::atomic<std::uint64_t> gpu_mutex_present_skips{0};

    // The single stamp point for owner + held-since + stage. Every acquire
    // and release goes through here so the watchdog can never observe an
    // owner without its timestamp.
    void NoteOwner(const char* name) const {
        gpu_mutex_owner.store(name, std::memory_order_release);
        if (name == nullptr || std::strcmp(name, "none") == 0) {
            gpu_mutex_held_since_ms.store(0, std::memory_order_release);
            gpu_mutex_stage.store("idle", std::memory_order_release);
        } else {
            gpu_mutex_held_since_ms.store(
                static_cast<std::uint64_t>(::GetTickCount64()) | 1ull,
                std::memory_order_release);
            gpu_mutex_stage.store("enter", std::memory_order_release);
        }
    }
    bool last_waitable_paced = false;
    bool last_frame_presented = false;
    D3d12Session::FrameTiming last_frame_timing{};

    // The guest's memory (Slice 5B-1): the page table and the lazily resident
    // slabs, and the binding host/gpu.h's implementation sees. The hooks are
    // static functions over this Impl, installed at Create and cleared at
    // Destroy, so a boot without a device falls back to the stub's answers.
    d3d12::GuestPlan guest_plan;
    d3d12::GuestMemory guest_memory;
    d3d12::GuestGpuBinding guest_binding;
    std::string guest_memory_line;
    // The guest arena's descriptors, reserved once at Create: eight space-3 versions and
    // three stage regions of 319 (bbx_guest_root.h's GuestHeapLayout), followed
    // by the dynamic ring-buffered CBV/SRV/UAV descriptor pool.
    std::unique_ptr<d3d12::DescriptorRing> guest_arena;
    std::unique_ptr<d3d12::DescriptorRing> guest_sampler_arena;
    std::uint32_t guest_arena_base = 0, guest_sampler_base = 0;
    GuestCompute guest_compute;
    GuestGraphics guest_graphics;

    void FlushMemoryLocked() {
        if (guest_memory.HasPending()) (void)guest_memory.Flush();
    }
    void FlushComputeLocked() {
        if (guest_compute.HasPending()) guest_compute.Flush();
    }
    void FlushGraphicsLocked() {
        if (guest_graphics.HasPending()) guest_graphics.Flush();
    }
    void FlushAllLocked() {
        FlushMemoryLocked();
        FlushComputeLocked();
        FlushGraphicsLocked();
    }

    [[nodiscard]] d3d12::DeviceDesc Desc(bool debug) const {
        d3d12::DeviceDesc desc{};
        desc.enable_debug_layer = debug;
        return desc;
    }

    struct ScopedOwner {
        Impl& impl;
        explicit ScopedOwner(Impl& i, const char* name) : impl(i) {
            impl.NoteOwner(name);
        }
        ~ScopedOwner() { impl.NoteOwner("none"); }
    };

    static void YieldForPresentIfWaiting(const Impl& impl) {
        // Priority handoff for ui-main: when Present() is waiting in
        // try_lock_for(25ms), yield briefly before acquiring gpu_mutex so a
        // tight guest upload/dispatch/draw burst can NEVER starve Present().
        if (impl.present_wants_gpu_mutex.load(std::memory_order_acquire)) {
            std::this_thread::yield();
            if (impl.present_wants_gpu_mutex.load(std::memory_order_acquire)) {
                ::Sleep(1);
            }
        }
    }

    struct GuestGpuLock {
        const Impl& impl;
        std::unique_lock<std::timed_mutex> lk;

        // report_wait_ms > 0 converts the otherwise-infinite lock wait into a
        // one-shot flushed log naming function, line and current owner/stage
        // (run-E rule: every infinite wait in the freeze path gets a 5 s
        // timeout log), then keeps waiting - the caller still gets the lock
        // or never does, but the record says who is holding it.
        GuestGpuLock(const Impl& i, const char* name, std::uint64_t report_wait_ms = 0,
                     int line = 0)
            : impl(i), lk(i.gpu_mutex, std::defer_lock) {
            YieldForPresentIfWaiting(impl);
            if (report_wait_ms == 0) {
                lk.lock();
            } else {
                const std::uint64_t t0 = static_cast<std::uint64_t>(::GetTickCount64());
                bool reported = false;
                while (!lk.try_lock()) {
                    const std::uint64_t waited =
                        static_cast<std::uint64_t>(::GetTickCount64()) - t0;
                    if (!reported && waited >= report_wait_ms) {
                        reported = true;
                        LogEnqueue(Level::kInfo,
                                   "%s: waiting %llu ms for gpu_mutex "
                                   "(d3d12_session.cpp:%d, owner=%s, stage=%s)",
                                   name, static_cast<unsigned long long>(waited), line,
                                   impl.gpu_mutex_owner.load(std::memory_order_acquire),
                                   impl.gpu_mutex_stage.load(std::memory_order_acquire));
                    }
                    ::Sleep(1);
                }
            }
            impl.NoteOwner(name);
        }
        ~GuestGpuLock() {
            if (lk.owns_lock()) {
                impl.NoteOwner("none");
            }
        }
        GuestGpuLock(const GuestGpuLock&) = delete;
        GuestGpuLock& operator=(const GuestGpuLock&) = delete;
    };

    static void UnlockComputeGpuMutex(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        impl.NoteOwner("none");
        impl.gpu_mutex.unlock();
    }
    static void RelockComputeGpuMutex(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        YieldForPresentIfWaiting(impl);
        impl.gpu_mutex.lock();
        impl.NoteOwner("Dispatch");
        impl.FlushMemoryLocked();
        impl.FlushGraphicsLocked();
    }
    static void UnlockGraphicsGpuMutex(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        impl.NoteOwner("none");
        impl.gpu_mutex.unlock();
    }
    static void RelockGraphicsGpuMutex(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        YieldForPresentIfWaiting(impl);
        impl.gpu_mutex.lock();
        impl.NoteOwner("Draw");
        impl.FlushMemoryLocked();
        impl.FlushComputeLocked();
    }

    static constexpr std::size_t kGuestUploadYieldSliceBytes = 4u * 1024u * 1024u;

    // The binding's hooks. Each one is the device's own answer, or a plain false
    // when the thing it names does not exist: a null hook is never installed.
    static std::uint64_t FenceSubmitted(void* user) { return static_cast<Impl*>(user)->device.SubmittedValue(); }
    static std::uint64_t FenceCompleted(void* user) { return static_cast<Impl*>(user)->device.CompletedValue(); }
    static std::uint64_t FenceSignal(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "FenceSignal");
        impl.FlushAllLocked();
        // FlushAllLocked() calls ExecuteAndSignal() whenever any memory, compute,
        // or graphics batch had pending ops. When no command list was open, return
        // the latest already-submitted fence directly instead of hammering
        // ID3D12CommandQueue::Signal() with empty `type=signal ops=0` calls on
        // every idle CP job (host_gpu_mem_write_serial returns submitted - 1 to
        // match upstream host/gpu.h's strictly-greater serial contract).
        return impl.device.SubmittedValue();
    }
    static bool FenceWait(void* user, std::uint64_t value, std::uint64_t timeout_ms) {
        Impl& impl = *static_cast<Impl*>(user);
        // Lock-free fast path: a live GetCompletedValue() here blocks the
        // guest CP thread forever under a wedged driver (run-F class).
        if (impl.device.CompletedValueLockFree() >= value) return true;
        // Flush open batched command lists whenever `value > SubmittedValue()`
        // (e.g. coalesced 4/8-byte `host_gpu_mem_write_ordered` writes waiting on
        // `t_cp_writes_need = SubmittedValue() + 1`), then release `gpu_mutex`
        // before waiting so `ui-main` / `Present()` is never blocked.
        if (value > impl.device.SubmittedValue()) {
            GuestGpuLock lk(impl, "FenceWait_Flush");
            if (value > impl.device.SubmittedValue()) {
                impl.FlushAllLocked();
            }
        }
        const std::uint64_t target = std::min(value, impl.device.SubmittedValue());
        if (target == 0 || impl.device.CompletedValueLockFree() >= target) return true;
        while (true) {
            const auto slice = static_cast<std::uint32_t>(timeout_ms > 0xffffffffull ? 0xffffffffull : timeout_ms);
            if (impl.device.WaitFor(target, slice)) return true;
            // Halted() = atomic latch; DeviceLost() probes the fence (a
            // driver call that blocks forever under a wedged driver).
            if (impl.device.Halted() || timeout_ms <= 0xffffffffull) return false;
            timeout_ms -= slice;
        }
    }

    static bool MemWriteImpl(void* user, std::uint64_t va, const void* data, std::size_t bytes,
                             std::uint64_t* out_serial) {
        if (va == 0 || va == ~0ull || data == nullptr || bytes == 0 || bytes % 4 != 0) return false;
        Impl& impl = *static_cast<Impl*>(user);
        const auto* src = static_cast<const std::uint8_t*>(data);
        std::size_t done = 0;
        while (done < bytes) {
            const std::size_t chunk = std::min<std::size_t>(bytes - done, kGuestUploadYieldSliceBytes);
            // 5 s wait report (run-E rule): if another owner wedges holding
            // gpu_mutex this names function, line and holder instead of the
            // caller vanishing into an infinite lock wait.
            GuestGpuLock lk(impl, "MemWrite", 5000, __LINE__);
            // Stage checkpoints: one atomic store between every call in the
            // critical section. The watchdog's held-too-long kill reads the
            // stage, so a run that dies here reports the EXACT hanging call
            // (flush-c / flush-g / write) in its kill line even if the log
            // ring never drains (run-H: owner=MemWrite, call unknown).
            impl.gpu_mutex_stage.store("flush-c", std::memory_order_relaxed);
            impl.FlushComputeLocked();
            impl.gpu_mutex_stage.store("flush-g", std::memory_order_relaxed);
            impl.FlushGraphicsLocked();
            impl.gpu_mutex_stage.store("write", std::memory_order_relaxed);
            if (impl.guest_memory.WriteGuest(impl.guest_plan.table, va + done, src + done, chunk) !=
                d3d12::Status::kOk) {
                return false;
            }
            done += chunk;
            if (done >= bytes && out_serial != nullptr) {
                const std::uint64_t sub = impl.device.SubmittedValue();
                *out_serial = impl.guest_memory.HasPending() ? sub : (sub > 0 ? sub - 1 : 0);
            }
        }
        return true;
    }

    static bool MemWrite(void* user, std::uint64_t va, const void* data, std::size_t bytes) {
        return MemWriteImpl(user, va, data, bytes, nullptr);
    }
    static bool MemWriteSerial(void* user, std::uint64_t va, const void* data, std::size_t bytes,
                               std::uint64_t* out_serial) {
        return MemWriteImpl(user, va, data, bytes, out_serial);
    }
    static bool MemHasPending(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "MemHasPending");
        return impl.guest_memory.HasPending();
    }
    static bool HasPending(void* user) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "HasPending");
        return impl.guest_memory.HasPending() || impl.guest_compute.HasPending() ||
               impl.guest_graphics.HasPending();
    }
    static void LogLine(void* /*user*/, bool warn, const char* msg) {
        if (msg == nullptr || msg[0] == '\0') return;
        if (warn) {
            LogMessage(Level::kWarn, "%s", msg);
        } else {
            LogMilestone(Level::kInfo, "%s", msg);
        }
    }
    static bool MemFill(void* user, std::uint64_t va, std::uint32_t value, std::size_t bytes) {
        if (va == 0 || va == ~0ull || bytes == 0 || bytes % 4 != 0) return false;
        Impl& impl = *static_cast<Impl*>(user);
        std::size_t done = 0;
        while (done < bytes) {
            const std::size_t chunk = std::min<std::size_t>(bytes - done, kGuestUploadYieldSliceBytes);
            GuestGpuLock lk(impl, "MemFill");
            impl.FlushComputeLocked();
            impl.FlushGraphicsLocked();
            if (impl.guest_memory.FillGuest(impl.guest_plan.table, va + done, value, chunk) !=
                d3d12::Status::kOk) {
                return false;
            }
            done += chunk;
        }
        return true;
    }
    static bool MemCopy(void* user, std::uint64_t dst, std::uint64_t src, std::size_t bytes) {
        if (dst == 0 || dst == ~0ull || src == 0 || src == ~0ull || bytes == 0) return false;
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "MemCopy");
        impl.FlushComputeLocked();
        impl.FlushGraphicsLocked();
        return impl.guest_memory.CopyGuest(impl.guest_plan.table, dst, src, bytes) == d3d12::Status::kOk;
    }
    static bool ReadGuest(void* user, std::uint64_t va, void* out, std::size_t bytes) {
        if (va == 0 || va == ~0ull || out == nullptr || bytes == 0) return false;
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "ReadGuest");
        impl.FlushAllLocked();
        return impl.guest_memory.ReadGuest(impl.guest_plan.table, va, out, bytes) == d3d12::Status::kOk;
    }
    // The pipeline halves (guest_compute.cpp + guest_graphics.cpp): compute keys
    // and dispatches, plus graphics shader creation notes and draw execution.
    static std::uint64_t DispatchKey(void* user, const GpuDispatch& d) {
        Impl& impl = *static_cast<Impl*>(user);
        // Load bbx_shaders.cache + bbx_shaders.paths outside gpu_mutex so disk/USB
        // I/O never stalls Present().
        impl.guest_compute.EnsureCacheLoaded();
        GuestGpuLock lk(impl, "DispatchKey");
        return impl.guest_compute.KeyFor(d);
    }
    static bool Dispatch(void* user, std::uint64_t key, const GpuDispatch& d) {
        Impl& impl = *static_cast<Impl*>(user);
        // Load cache, inflate DXIL, and compile cold compute PSOs OUTSIDE gpu_mutex
        // (ID3D12Device::CreateComputePipelineState is free-threaded).
        impl.guest_compute.EnsureCacheLoaded();
        impl.guest_compute.WarmPso(key);
        GuestGpuLock lk(impl, "Dispatch");
        impl.FlushMemoryLocked();
        impl.FlushGraphicsLocked();
        return impl.guest_compute.Run(key, d);
    }
    static void NoteShaderCreated(void* user, int stage, const std::uint8_t* container, std::size_t size) {
        Impl& impl = *static_cast<Impl*>(user);
        // Pure CPU container decode + ConsoleStageKeyOf hash (guarded by noted_mutex);
        // runs completely outside gpu_mutex.
        impl.guest_graphics.NoteShaderCreated(stage, container, size);
    }
    static bool Draw(void* user, const GpuDraw& d, const d3d12::DrawIdentity& identity) {
        Impl& impl = *static_cast<Impl*>(user);
        // Ensure bbx_shaders.cache + bbx_shaders.paths are loaded outside gpu_mutex;
        // cold graphics PSO compilation inside GuestGraphics::Draw also unlocks
        // gpu_mutex via UnlockGraphicsGpuMutex / RelockGraphicsGpuMutex.
        impl.guest_compute.EnsureCacheLoaded();
        GuestGpuLock lk(impl, "Draw");
        impl.FlushMemoryLocked();
        impl.FlushComputeLocked();
        return impl.guest_graphics.Draw(d, identity);
    }
    static bool ClearView(void* user, const d3d12::DecodedClearView& view, bool apply, bool* out_created) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "ClearView");
        impl.FlushMemoryLocked();
        impl.FlushComputeLocked();
        return impl.guest_graphics.ClearView(view, apply, out_created);
    }
    static bool ClearTarget(void* user, std::uint64_t va, std::uint32_t value, std::size_t bytes) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "ClearTarget");
        impl.FlushMemoryLocked();
        impl.FlushComputeLocked();
        return impl.guest_graphics.ClearTargetAt(va, value, bytes);
    }
    static bool CopyTarget(void* user, std::uint64_t dst_va, std::uint64_t src_va, std::size_t bytes) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "CopyTarget");
        impl.FlushMemoryLocked();
        impl.FlushComputeLocked();
        return impl.guest_graphics.CopyTarget(dst_va, src_va, bytes);
    }
    static void ForgetRegion(void* user, std::uint64_t lo, std::uint64_t hi) {
        Impl& impl = *static_cast<Impl*>(user);
        GuestGpuLock lk(impl, "ForgetRegion");
        impl.FlushComputeLocked();
        impl.FlushGraphicsLocked();
        impl.guest_compute.InvalidatePrograms(lo, hi);
        impl.guest_graphics.ForgetRegion(lo, hi);
    }
    static void TextureWritten(void* user, std::uint64_t va, std::size_t bytes) {
        // Reject null/zero-byte/wrapping ranges (e.g. deferred Scaleform
        // stubs reporting memory 0x0, 0 bytes) BEFORE taking gpu_mutex or
        // flushing graphics/compute queues.
        if (va == 0 || va == ~0ull || bytes == 0 || bytes > (~0ull - va)) return;
        Impl& impl = *static_cast<Impl*>(user);
        if (hle_kernel_va_mapped(va, bytes) && (bytes % 4 == 0)) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(va));
            std::size_t done = 0;
            while (done < bytes) {
                const std::size_t chunk = std::min<std::size_t>(bytes - done, kGuestUploadYieldSliceBytes);
                GuestGpuLock lk(impl, "TextureWritten");
                impl.FlushComputeLocked();
                impl.FlushGraphicsLocked();
                (void)impl.guest_memory.WriteGuest(impl.guest_plan.table, va + done, src + done, chunk);
                done += chunk;
            }
        }
        GuestGpuLock lk(impl, "TextureWritten");
        impl.FlushComputeLocked();
        impl.FlushGraphicsLocked();
        impl.guest_compute.InvalidatePrograms(va, va + bytes);
        impl.guest_graphics.InvalidatePrograms(va, va + bytes);
    }
    static bool MemoryGlance(void* user, GpuMemoryGlance* out) {
        if (out == nullptr) return false;
        const Impl& impl = *static_cast<const Impl*>(user);
        GuestGpuLock lk(impl, "MemoryGlance");
        const d3d12::Budget& b = impl.device.Memory();
        out->vram = b.used();
        out->cache = b.used_by(d3d12::Owner::kShaderTools) + b.used_by(d3d12::Owner::kHeaps);
        out->shared = b.used_by(d3d12::Owner::kGuest) + b.used_by(d3d12::Owner::kGpuShadows);
        out->cache_known = true;
        out->integrated = impl.device.IsUma();
        return true;
    }
    static std::string MemoryBudgetReport(void* user) {
        const Impl& impl = *static_cast<const Impl*>(user);
        GuestGpuLock lk(impl, "MemoryBudgetReport");
        return impl.device.DescribeMemory();
    }
    static std::string DeviceIdentity(void* user) {
        return static_cast<const Impl*>(user)->report.adapter;
    }

    // Installs the binding the guest's HLE calls through (host_gpu_d3d12.h).
    void InstallGuestBinding() {
        guest_binding = d3d12::GuestGpuBinding{};
        guest_binding.user = this;
        guest_binding.fence_submitted = &Impl::FenceSubmitted;
        guest_binding.fence_completed = &Impl::FenceCompleted;
        guest_binding.fence_signal = &Impl::FenceSignal;
        guest_binding.fence_wait = &Impl::FenceWait;
        guest_binding.mem_write = &Impl::MemWrite;
        guest_binding.mem_write_serial = &Impl::MemWriteSerial;
        guest_binding.mem_has_pending = &Impl::MemHasPending;
        guest_binding.has_pending = &Impl::HasPending;
        guest_binding.log_line = &Impl::LogLine;
        guest_binding.mem_fill = &Impl::MemFill;
        guest_binding.mem_copy = &Impl::MemCopy;
        guest_binding.read_guest = &Impl::ReadGuest;
        guest_binding.texture_written = &Impl::TextureWritten;
        guest_binding.memory_glance = &Impl::MemoryGlance;
        guest_binding.memory_budget_report = &Impl::MemoryBudgetReport;
        guest_binding.device_identity = &Impl::DeviceIdentity;
        if (guest_compute.Ready()) {
            guest_binding.dispatch_key = &Impl::DispatchKey;
            guest_binding.dispatch = &Impl::Dispatch;
        }
        if (guest_graphics.Ready()) {
            guest_binding.note_shader_created = &Impl::NoteShaderCreated;
            guest_binding.draw = &Impl::Draw;
            guest_binding.clear_view = &Impl::ClearView;
            guest_binding.clear_target = &Impl::ClearTarget;
            guest_binding.copy_target = &Impl::CopyTarget;
            guest_binding.forget_region = &Impl::ForgetRegion;
        }
        guest_binding.ready = ready && guest_memory.Ready();
        d3d12::SetGuestGpuBinding(&guest_binding);
    }

    // The frame's own line (bbx_gpu_watch.h's GpuFrameDiag): the fence, the
    // health the watch reported, what the guest submitted, and how long the
    // present took. Written for the first twenty frames of a boot and for every
    // frame that went wrong, so the next console run names the flip a hang began
    // on instead of leaving the watchdog's five-second window as the only clue.
    std::uint64_t diag_prev_draws = 0;
    std::uint64_t diag_prev_dispatches = 0;
    // A ceiling on the frame lines, so "diagnostics on anomalies" can never become
    // "diagnostics on every frame" again: the run that produced 12,000 false
    // "gpu hung" lines is why this exists.
    static constexpr std::uint64_t kMaxDiagLines = 400;
    std::uint64_t diag_lines = 0;
    void LogFrameDiag(std::uint64_t end_frame_ms, d3d12::PresentOutcome outcome) {
        d3d12::GpuFrameDiag diag{};
        diag.frame = replay.Stats().frames;
        const d3d12::GpuHealthSample health = device.LastHealth();
        diag.submitted = device.SubmittedValue();
        // Lock-free: LogFrameDiag runs on ui-main under gpu_mutex.
        diag.completed = device.CompletedValueLockFree();
        diag.end_frame_ms = end_frame_ms;
        diag.draws = guest_graphics.Drawn();
        diag.dispatches = guest_compute.Ran();
        diag.draws_frame = diag.draws >= diag_prev_draws ? diag.draws - diag_prev_draws : 0;
        diag.dispatches_frame =
            diag.dispatches >= diag_prev_dispatches ? diag.dispatches - diag_prev_dispatches : 0;
        diag.pso_created = guest_graphics.PsosCreated();
        diag.pso_last_us = guest_graphics.LastPsoUs();
        diag.untile_dispatches = replay.Stats().dispatches;
        diag.slabs_resident = guest_memory.SlabsResident();
        diag.vs_key = guest_graphics.LastVsKey();
        diag.ps_key = guest_graphics.LastPsKey();
        {
            std::lock_guard<std::mutex> lk(frame_mutex);
            diag.guest_frames = static_cast<std::uint32_t>(
                guest_frames > 0xffffffffull ? 0xffffffffull : guest_frames);
            diag.guest_frames_dropped = static_cast<std::uint32_t>(
                guest_frames_dropped > 0xffffffffull ? 0xffffffffull : guest_frames_dropped);
        }
        diag.health = health.health;
        diag.silent_ms = health.silent_ms;
        diag.outstanding = static_cast<std::uint32_t>(
            health.outstanding > 0xffffffffull ? 0xffffffffull : health.outstanding);
        diag.removed_reason = static_cast<long>(device.RemovedReason());
        diag.present = outcome;
        diag.submit_ms = replay.LastSubmitMs();
        diag.dxgi_present_ms = replay.LastDxgiPresentMs();
        diag.queue_mutex_wait_ms = replay.LastQueueMutexWaitMs();
        diag.dxgi_call_ms = replay.LastDxgiCallMs();
        diag_prev_draws = diag.draws;
        diag_prev_dispatches = diag.dispatches;
        const bool dump_ring = d3d12::GpuSubmitRingDumpWanted(diag);
        if (!d3d12::GpuFrameDiagWanted(diag) && !dump_ring) { return; }
        if (diag_lines >= kMaxDiagLines) {
            if (diag_lines == kMaxDiagLines) {
                ++diag_lines;
                LogEnqueue(Level::kWarn,
                           "d3d12: %llu frame diagnostic line(s) written; further ones are "
                           "suppressed until the next boot",
                           static_cast<unsigned long long>(kMaxDiagLines));
            }
            return;
        }
        ++diag_lines;
        const bool healthy = (diag.health == d3d12::GpuHealth::kOk || diag.health == d3d12::GpuHealth::kIdle) &&
                             diag.removed_reason == 0 && diag.end_frame_ms <= d3d12::kSlowPresentRingMs &&
                             diag.present != d3d12::PresentOutcome::kRefusedHung;
        // Enqueued, never flushed here: this runs on ui-main after every frame,
        // and the synchronous mirror write behind it wedged the UI for 3.6 s
        // (log-8: dxgi 946 ms, then the mirror's USB write, then the 3 s
        // watchdog kill at t=68.688 with ph=Present_Diag). Hang survival for
        // this line is the sampler's stall-time dump (device.cpp), which runs
        // on its own thread and demonstrably reaches disk (log-8 dump complete).
        LogEnqueue(healthy ? Level::kInfo : Level::kWarn, "d3d12: %s",
                   d3d12::FormatGpuFrameDiag(diag).c_str());
        // On a GPU hang or any slow present (> 200 ms), the last pre-submit
        // GPU breadcrumbs go through the ring for the same reason.
        if (dump_ring && ring_dumps < kMaxRingDumps) {
            ++ring_dumps;
            char ring_buf[2900];
            if (device.FormatSubmitRingTo(ring_buf, sizeof(ring_buf), /*non_blocking=*/true) > 0) {
                LogEnqueueBlock(ring_buf);
            }
        }
    }
    static constexpr std::uint64_t kMaxRingDumps = 64;
    std::uint64_t ring_dumps = 0;

    void FillReport() {
        report.ready = ready;
        report.uma = device.IsUma();
        report.console = console_caps.name != nullptr ? console_caps.name : "Xbox";
        report.feature_level = "11_0";
        if (device.Adapter() != nullptr) {
            DXGI_ADAPTER_DESC1 adapter{};
            if (SUCCEEDED(device.Adapter()->GetDesc1(&adapter))) {
                report.adapter = Narrow(adapter.Description);
            }
        }
        if (report.adapter.empty()) { report.adapter = "unknown adapter"; }
        report.memory = device.DescribeMemory();
        report.guest = guest_memory_line + " | " + guest_compute.Report() + " | " + guest_graphics.Report();
        char text[224];
        std::snprintf(text, sizeof(text), "%ux%u @ %d Hz x%u (%s%s%s%s)", swapchain.Width(),
                      swapchain.Height(), static_cast<int>(tv_refresh_hz + 0.5f),
                      swapchain.BufferCount(), report.console.c_str(),
                      device.TearingSupported() ? ", VRR" : "",
                      plan.clamped ? ", clamped" : "",
                      plan.scaled() ? ", scaled" : "");
        report.swapchain = text;
    }
};

D3d12Session::D3d12Session() : impl_(std::make_unique<Impl>()) {}

D3d12Session::~D3d12Session() { Destroy(); }

bool D3d12Session::Ready() const { return impl_ != nullptr && impl_->ready; }

const GpuReport& D3d12Session::Report() const {
    static const GpuReport kMissing{};
    return impl_ != nullptr ? impl_->report : kMissing;
}

namespace {

// The session host_present hands frames to: the window's, which is the only one
// the swapchain belongs to. Null while no device is up, which is what the seam
// treats as "drop the frame".
D3d12Session* g_frame_target = nullptr;

void TakeGuestFrame(const bbx::platform::GuestFrame& frame) {
    if (g_frame_target != nullptr) { g_frame_target->SubmitGuestFrame(frame); }
}

}  // namespace

bbx::d3d12::Status D3d12Session::Create(IUnknown* core_window, std::uint32_t window_width,
                                        std::uint32_t window_height, bool debug_layer,
                                        bool allow_tearing) {
    if (impl_ == nullptr) { return d3d12::Status::kUnavailable; }
    Impl& impl = *impl_;
    impl.ready = false;
    if (core_window == nullptr) {
        // Without a CoreWindow there is nothing to present into. There is no SDL
        // fallback on this target: the launcher keeps its window up and reports
        // this line once a second from its gate line.
        impl.report.status = d3d12::Status::kInvalidArgument;
        LogMessage(Level::kError,
                   "d3d12: no CoreWindow was stored in SetWindow, so there is nothing to "
                   "create a swapchain for; there is no SDL fallback on this target");
        return impl.report.status;
    }

    impl.report.status = impl.device.Create(impl.Desc(debug_layer));
    if (impl.report.status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: device creation failed (%s)",
                   d3d12::StatusName(impl.report.status));
        impl.FillReport();
        return impl.report.status;
    }

    // Query the console hardware model first so Xbox Series S is capped at
    // 2560x1440 (a 4K UWP swapchain crashes on Series S even on a 4K TV).
    impl.console_caps = ConsoleCapsFor(QueryConsoleModel());
    const TvMode tv = QueryTvMode();
    impl.tv_refresh_hz = (tv.valid && tv.refresh_hz >= 23.0f && tv.refresh_hz <= 240.0f)
                             ? tv.refresh_hz
                             : 60.0f;
    impl.plan = PlanOutput(window_width, window_height, tv, /*match_tv=*/true,
                           impl.console_caps.max_swap_width, impl.console_caps.max_swap_height);
    LogMessage(Level::kInfo, "d3d12: console %s (max swapchain %ux%u); %s",
               impl.console_caps.name, impl.console_caps.max_swap_width,
               impl.console_caps.max_swap_height, DescribeOutput(impl.plan, tv).c_str());

    const bool enable_tearing = allow_tearing && impl.device.TearingSupported();
    LogMessage(Level::kInfo, "d3d12: swapchain tearing=%d (requested=%d, hw_supported=%d)",
               enable_tearing ? 1 : 0, allow_tearing ? 1 : 0,
               impl.device.TearingSupported() ? 1 : 0);
    impl.report.status =
        impl.swapchain.Create(impl.device, core_window, impl.plan, enable_tearing);
    if (impl.report.status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: swapchain creation failed (%s)",
                   d3d12::StatusName(impl.report.status));
        impl.device.Destroy();
        impl.FillReport();
        return impl.report.status;
    }

    impl.report.status = impl.pipelines.Create(impl.device);
    if (impl.report.status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: pipelines failed (%s)",
                   d3d12::StatusName(impl.report.status));
        impl.swapchain.Destroy();
        impl.device.Destroy();
        impl.FillReport();
        return impl.report.status;
    }

    impl.report.status = impl.replay.Create(impl.device, impl.swapchain, impl.pipelines);
    if (impl.report.status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: replay failed (%s)",
                   d3d12::StatusName(impl.report.status));
        impl.pipelines.Destroy();
        impl.swapchain.Destroy();
        impl.device.Destroy();
        impl.FillReport();
        return impl.report.status;
    }

    // Upload the 1024x1024 anti-aliased R8_UNORM UI font atlas once at boot
    // (top-left 8x8 texels are solid white for rounded panels and UI chrome).
    {
        const std::vector<std::uint8_t> atlas = DecodeUiFontAtlas();
        const d3d12::Status atlas_status =
            impl.replay.UploadGlyphAtlas(atlas.data(), kUiFontAtlasW, kUiFontAtlasH);
        if (atlas_status != d3d12::Status::kOk) {
            LogMessage(Level::kWarn, "d3d12: UI font atlas upload failed (%s)",
                       d3d12::StatusName(atlas_status));
        }
    }

    // Upload the 1024x1024 anti-aliased R8_UNORM icon atlas (Kenney Xbox Series
    // controller-button sprites) once at boot.  Sampled via texsel=1 in the
    // overlay shader; tinted through the vertex colour like the glyph atlas.
    {
        const std::vector<std::uint8_t> icon_atlas = DecodeUiIconAtlas();
        const d3d12::Status icon_status =
            impl.replay.UploadIconAtlas(icon_atlas.data(), kUiIconAtlasW, kUiIconAtlasH);
        if (icon_status != d3d12::Status::kOk) {
            LogMessage(Level::kWarn, "d3d12: UI icon atlas upload failed (%s)",
                       d3d12::StatusName(icon_status));
        }
    }

    // Load the bundled 4K launcher background artwork from the package Assets
    // folder; it will be uploaded to the GPU on the first Present() call.
    {
        const std::string pkg_root = Paths().package;
        const std::string bg_path =
            pkg_root.empty() ? "Assets\\LauncherBackground.png" : (pkg_root + "\\Assets\\LauncherBackground.png");
        std::vector<std::uint8_t> png_bytes;
        if (ReadBinary(bg_path, png_bytes, 32u << 20)) {
            if (DecodePngRgba(png_bytes.data(), png_bytes.size(), impl.launcher_bg_rgba,
                              impl.launcher_bg_w, impl.launcher_bg_h)) {
                LogMessage(Level::kInfo, "d3d12: loaded 4K launcher background (%ux%u)",
                           impl.launcher_bg_w, impl.launcher_bg_h);
            } else {
                LogMessage(Level::kWarn, "d3d12: failed to decode %s", bg_path.c_str());
            }
        }
    }

    impl.ready = true;
    // The guest's memory: the console's own windows (5 GiB of RAM and the GPU's
    // 4 GiB alias over it) in on-demand 32 MiB slabs, and the two tables the shaders walk
    // (bbx_guest_mem.h). A plan that does not fit is a boot report line, not a
    // failed device: the rest of the port still runs.
    impl.guest_plan = d3d12::PlanConsoleGuestMemory();
    impl.guest_memory_line = impl.guest_plan.Report();
    // The guest arena's descriptors first: space 3 (eight versions of the page table and 249 slab views)
    // and one region per stage, out of the device's single shader-visible heap
    // (bbx_guest_root.h's rule 4 - one heap per command list, and a copy may not
    // come from a shader-visible source).
    impl.guest_arena = std::make_unique<d3d12::DescriptorRing>(impl.device.CbvSrvUavHeap() != nullptr
                                                                  ? d3d12::Device::kCbvSrvUavDescriptors
                                                                  : 0);
    impl.guest_sampler_arena = std::make_unique<d3d12::DescriptorRing>(d3d12::Device::kSamplerDescriptors);
    // Reserve Replay's own descriptors at the front of the shader-visible heap
    // so GuestMemory/GuestCompute never overwrite frame_srv_/white_srv_/atlas_srv_.
    const std::optional<d3d12::DescriptorSlice> replay_reserved =
        impl.guest_arena->ReservePermanent(d3d12::Replay::kReservedCbvSrvUavDescriptors);
    const std::optional<d3d12::DescriptorSlice> arena =
        replay_reserved.has_value()
            ? impl.guest_arena->ReservePermanent(d3d12::GuestHeapLayout::kCbvSrvUavDescriptors)
            : std::nullopt;
    const std::optional<d3d12::DescriptorSlice> samplers =
        impl.guest_sampler_arena->ReservePermanent(d3d12::GuestHeapLayout::kStageRegions *
                                                   d3d12::GuestHeapLayout::kSamplerCount);
    if (!arena.has_value() || !samplers.has_value()) {
        LogMessage(Level::kError, "d3d12: the guest descriptor arena does not fit the device's heaps");
        impl.guest_arena_base = 0;
        impl.guest_sampler_base = 0;
    } else {
        impl.guest_arena_base = arena->offset;
        impl.guest_sampler_base = samplers->offset;
    }
    if (impl.guest_plan.ok()) {
        const d3d12::Status memory = impl.guest_memory.Create(
            impl.device, impl.device.Memory(), impl.guest_plan,
            impl.guest_arena_base + d3d12::GuestHeapLayout::kSpace3Base);
        if (memory != d3d12::Status::kOk) {
            LogMessage(Level::kWarn, "d3d12: guest memory not created (%s): guest dispatches will be refused",
                       d3d12::StatusName(memory));
        }
        LogMessage(Level::kInfo, "d3d12: %s", impl.guest_memory.Describe().c_str());
    } else {
        LogMessage(Level::kError, "d3d12: %s", impl.guest_plan.refused.c_str());
    }
    impl.guest_memory.SetFlushCallback([&impl] { impl.FlushAllLocked(); });
    if (impl.guest_memory.Ready()) {
        const d3d12::Status compute = impl.guest_compute.Create(
            impl.device, impl.pipelines, impl.guest_memory, impl.guest_arena.get(),
            impl.guest_arena_base, impl.guest_sampler_base);
        if (compute != d3d12::Status::kOk) {
            LogMessage(Level::kWarn, "d3d12: guest compute not created (%s): dispatches will be refused",
                       d3d12::StatusName(compute));
        } else {
            impl.guest_compute.SetGpuMutexHooks(
                &impl, &Impl::UnlockComputeGpuMutex, &Impl::RelockComputeGpuMutex);
            std::string line = impl.guest_compute.Report();
            for (char& c : line) {
                if (c == '\n') c = ' ';
            }
            LogMessage(Level::kInfo, "d3d12: %s", line.c_str());
            const d3d12::Status graphics = impl.guest_graphics.Create(
                impl.device, impl.pipelines, impl.guest_memory, impl.guest_compute,
                impl.guest_arena.get(), impl.guest_arena_base, impl.guest_sampler_base);
            if (graphics != d3d12::Status::kOk) {
                LogMessage(Level::kWarn, "d3d12: guest graphics not created (%s): draws will be refused",
                           d3d12::StatusName(graphics));
            } else {
                impl.guest_graphics.SetGpuMutexHooks(
                    &impl, &Impl::UnlockGraphicsGpuMutex, &Impl::RelockGraphicsGpuMutex);
                LogMessage(Level::kInfo, "d3d12: %s", impl.guest_graphics.Report().c_str());
            }
        }
    }
    if (impl.frame_event == nullptr) {
        impl.frame_event = ::CreateEventExW(nullptr, nullptr, 0, 0x1F0003);
    }
    // The guest's HLE now sees the device's fence and the guest's slabs
    // (host_gpu_d3d12.h): a dispatch checks `available` before anything else.
    impl.InstallGuestBinding();
    // The guest's flips find this session from now on (guest_frames.h): the
    // swapchain is up, so a frame handed over has somewhere to go.
    g_frame_target = this;
    SetGuestFrameSink(&TakeGuestFrame);
    impl.hud.Resize(static_cast<float>(impl.swapchain.Width()),
                    static_cast<float>(impl.swapchain.Height()));
    impl.FillReport();
    LogMessage(Level::kInfo, "d3d12: ready, %s, %s", impl.report.adapter.c_str(),
               impl.report.memory.c_str());
    // The self-test runs before the first present: a GPU that cannot advance a
    // fence is a launcher row, not a hang in the middle of a frame.
    RunSelftest();
    return impl.report.status;
}

bbx::d3d12::Status D3d12Session::RunSelftest() {
    if (impl_ == nullptr || !impl_->ready) { return d3d12::Status::kUnavailable; }
    Impl& impl = *impl_;
    const d3d12::Status status = impl.replay.RunStreamSelftest(64);
    impl.report.selftest_ok = impl.replay.SelftestPassed();
    impl.report.selftest = impl.replay.SelftestReport();
    if (status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: GPU self-test %s", impl.report.selftest.c_str());
        return status;
    }
    LogMessage(Level::kInfo, "d3d12: GPU self-test %s", impl.report.selftest.c_str());
    return status;
}

Hud D3d12Session::BuildReportHud() const {
    if (impl_ == nullptr) { return Hud(1920.0f, 1080.0f); }
    const Impl& impl = *impl_;
    Hud hud = impl.hud;
    hud.Clear();
    if (bridge::Flips() != 0) {
        return hud;
    }
    const float width = hud.Width();
    const float height = hud.Height();
    const float ui_scale = HardwareBadgeScaleFor(width, height);

    // When the 4K launcher artwork is loaded, use a restrained dark scrim so it
    // remains visible without compromising the obsidian-and-brass UI contrast.
    if (impl.launcher_bg_uploaded || !impl.launcher_bg_rgba.empty()) {
        hud.Panel(0.0f, 0.0f, width, height, ThemeTokens::shadow);
    } else {
        hud.Panel(0.0f, 0.0f, width, height, ThemeTokens::bg);
        hud.RoundedPanel(width * 0.14f, -height * 0.22f, width * 0.72f, height * 0.44f, height * 0.22f,
                         ThemeTokens::ambient_crimson);
        hud.RoundedPanel(width * 0.24f, -height * 0.16f, width * 0.52f, height * 0.30f, height * 0.15f,
                         ThemeTokens::ambient_gold);
    }

    // The compact hardware bar sits at the top safe edge, clear of the launcher
    // footer and controller hint bar at the bottom.
    const float bar_h = HardwareBadgeHeightForScale(ui_scale);
    const float bar_y = height * kSafeFraction + HardwareBadgeTopOffsetForScale(ui_scale);
    std::string status = impl.report.console + "  |  D3D12 SM 6.4  |  " + impl.report.swapchain;
    if (!impl.report.selftest_ok) {
        status += "  |  GPU Self-Test Failed";
    }
    const float safe_width = width * (1.0f - 2.0f * kSafeFraction);
    const float text_h = Hud::UiTextHeight(ui_scale);
    const float pill_pad = ui_scale * 10.0f;
    const float max_text_w = std::max(0.0f, safe_width - pill_pad * 2.0f);
    while (!status.empty() && Hud::UiTextWidth(status, ui_scale) > max_text_w) {
        if (status.size() > 3u) {
            status = status.substr(0, status.size() - 4u) + "...";
        } else {
            status.pop_back();
        }
    }
    const float text_w = Hud::UiTextWidth(status, ui_scale);
    const float pill_w = text_w + pill_pad * 2.0f;
    const float pill_x = (width - pill_w) * 0.5f;
    hud.RoundedPanel(pill_x, bar_y, pill_w, bar_h, bar_h * 0.5f, ThemeTokens::surface);
    hud.Hairline(pill_x + bar_h * 0.5f, bar_y, pill_w - bar_h, ThemeTokens::border);
    hud.UiText(pill_x + (pill_w - text_w) * 0.5f, bar_y + (bar_h - text_h) * 0.5f, ui_scale, status,
               impl.report.selftest_ok ? ThemeTokens::text_muted : ThemeTokens::warning);
    return hud;
}

bbx::d3d12::Status D3d12Session::Present(const Hud& hud, bool vsync, bool sharp_upscale) {
    if (impl_ == nullptr || !impl_->ready) { return d3d12::Status::kUnavailable; }
    Impl& impl = *impl_;
    // Halted() = atomic latches only. DeviceLost() probes the fence (driver
    // call) - under a wedged driver that froze ui-main on this very line in
    // log-9; the gpu-sampler thread owns fence reads and sets the latches.
    if (impl.device.Halted()) {
        // A removed device is reported once and never presented into again.
        LogDeviceRemoved(static_cast<long>(impl.device.RemovedReason()));
        impl.ready = false;
        impl.report.ready = false;
        impl.report.status = d3d12::Status::kDeviceLost;
        // Enqueued: the durable hang write already happened on the sampler
        // thread (FireHangCallback flushes); a sync mirror write here would
        // block ui-main on the exact line this path exists to report.
        LogEnqueue(Level::kError, "d3d12: device removed; the HUD stops here (%s)",
                   impl.device.DescribeHealth().c_str());
        return d3d12::Status::kDeviceLost;
    }
    impl.last_waitable_paced = false;
    impl.last_frame_presented = false;
    impl.last_frame_timing = {};
    // Gate recording & Present on the DXGI frame-latency waitable object and
    // current frame-slot fence outside all GPU mutexes so Present() never hits
    // an exhausted compositor flip queue or blocks while holding gpu_mutex.
    impl.present_phase.store("WaitFrameLatency", std::memory_order_relaxed);
    if (!impl.swapchain.AcquireFrameSlot(16u)) {
        impl.last_waitable_paced = true;
        impl.present_phase.store("idle", std::memory_order_relaxed);
        // No SampleHealth here: it reads the fence (driver call). Halted() is
        // atomic; sampling lives on the gpu-sampler thread (log-9: the UI
        // froze on this class of call after skip=4 at t=62.234).
        if (impl.device.Halted()) {
            return d3d12::Status::kDeviceLost;
        }
        return d3d12::Status::kOk;
    }
    impl.present_phase.store("CheckFrameSlot", std::memory_order_relaxed);
    if (!impl.device.WaitForFrameSlot(0u)) {
        impl.last_waitable_paced = true;
        impl.present_phase.store("idle", std::memory_order_relaxed);
        // No fence-reading SampleHealth on this paced path either (see above).
        if (impl.device.Halted()) {
            return d3d12::Status::kDeviceLost;
        }
        return d3d12::Status::kOk;
    }

    // Acquire gpu_mutex ONCE before touching impl.replay, command_list_,
    // swapchain_, or any guest GPU state. Signal `present_wants_gpu_mutex` so
    // any tight guest burst yields immediately between commands/slices. If a
    // guest thread still holds gpu_mutex >25 ms, NEVER fall through to
    // BeginFrame / DrawPresent / DrawOverlay / EndFrame concurrently with the
    // guest thread: return kOk immediately (last_frame_presented = false) so
    // ui-main keeps pumping CoreWindow events and updating its watchdog heartbeat.
    impl.present_phase.store("WaitGpuMutex", std::memory_order_relaxed);
    std::unique_lock<std::timed_mutex> glk(impl.gpu_mutex, std::defer_lock);
    {
        struct ScopedPresentWant {
            std::atomic<bool>& flag;
            explicit ScopedPresentWant(std::atomic<bool>& f) : flag(f) {
                flag.store(true, std::memory_order_release);
            }
            ~ScopedPresentWant() { flag.store(false, std::memory_order_release); }
        } want_gpu(impl.present_wants_gpu_mutex);

        if (!glk.try_lock_for(std::chrono::milliseconds(25))) {
            impl.last_waitable_paced = true;
            const char* holder = impl.gpu_mutex_owner.load(std::memory_order_acquire);
            const std::uint64_t skips =
                impl.gpu_mutex_present_skips.fetch_add(1, std::memory_order_relaxed) + 1;
            if (skips <= 4 || (skips & (skips - 1)) == 0) {
                LogMessage(Level::kInfo,
                           "d3d12: Present skipped; gpu_mutex busy >25 ms (owner=%s, skips=%llu)",
                           holder != nullptr ? holder : "none",
                           static_cast<unsigned long long>(skips));
            }
            impl.present_phase.store("idle", std::memory_order_relaxed);
            // NO SampleHealth on this line: it reads the fence (driver call),
            // and log-9 froze ui-main here right after skip=4 (t=62.234) when
            // the driver wedged - no further beats, no skips, no dump. The
            // atomic Halted() check keeps this path driver-free so ui-main
            // keeps looping (and the watchdog can still see it) while the
            // gpu-sampler thread owns every fence read.
            if (impl.device.Halted()) {
                return d3d12::Status::kDeviceLost;
            }
            return d3d12::Status::kOk;
        }
    }

    struct PresentPhaseReset {
        std::atomic<const char*>& phase;
        ~PresentPhaseReset() { phase.store("idle", std::memory_order_relaxed); }
    } reset_phase{impl.present_phase};
    Impl::ScopedOwner own_gpu(impl, "Present");

    impl.present_phase.store("BeginFrame", std::memory_order_relaxed);
    LogCrumb("replay: begin frame");
    d3d12::Status status = impl.replay.BeginFrame();
    if (status != d3d12::Status::kOk) {
        return status;
    }
    // The guest's frame first, beneath everything: zero-copy GPU direct scanout
    // when display_va matches a GPU-rendered color target, falling back seamlessly
    // to the CPU staging + UntileCs path for CPU-written frames/movies.
    std::vector<std::uint8_t> frame;
    d3d12::ScanoutDesc frame_desc;
    bool direct_pending = false;
    std::uint64_t direct_va = 0;
    std::uint32_t direct_w = 0, direct_h = 0;
    bool has_guest_frame = false;
    {
        std::lock_guard<std::mutex> lk(impl.frame_mutex);
        if (impl.frame_direct_pending) {
            direct_pending = true;
            direct_va = impl.frame_direct_va;
            direct_w = impl.frame_direct_w;
            direct_h = impl.frame_direct_h;
            impl.frame_direct_pending = false;
        } else if (impl.frame_pending) {
            impl.frame_upload.swap(impl.frame_pixels);
            frame.swap(impl.frame_upload);
            frame_desc = impl.frame_desc;
            impl.frame_pending = false;
        }
        has_guest_frame = impl.guest_frames > 0;
    }

    if (direct_pending) {
        d3d12::ComPtr<ID3D12Resource> acquired_rt;
        DXGI_FORMAT acquired_fmt = DXGI_FORMAT_UNKNOWN;
        impl.present_phase.store("Present_Direct", std::memory_order_relaxed);
        impl.FlushAllLocked();
        (void)impl.guest_graphics.TryAcquirePresentTarget(direct_va, direct_w, direct_h,
                                                          &acquired_rt, &acquired_fmt);
        if (acquired_rt != nullptr) {
            if (impl.last_direct_rt != nullptr && impl.last_direct_rt.Get() != acquired_rt.Get()) {
                impl.retired_present_targets.push_back(
                    {impl.last_direct_rt, impl.device.SubmittedValue()});
            }
            impl.last_direct_rt = acquired_rt;
            impl.last_direct_fmt = acquired_fmt;
            impl.last_direct_w = direct_w;
            impl.last_direct_h = direct_h;
            impl.last_frame_was_direct = true;
            {
                std::lock_guard<std::mutex> lk(impl.frame_mutex);
                ++impl.guest_frames;
                has_guest_frame = true;
            }
        } else {
            std::lock_guard<std::mutex> lk(impl.frame_mutex);
            ++impl.guest_frames_dropped;
        }
    } else if (!frame.empty() && frame_desc.width != 0 && frame_desc.height != 0) {
        // The upload is the description's: the image is made in the guest's
        // format, and a tiled buffer is detiled on the GPU before the present
        // pass samples it.
        impl.present_phase.store("UploadFrame", std::memory_order_relaxed);
        const d3d12::Status uploaded = impl.replay.UploadFrame(frame.data(), frame_desc);
        if (uploaded != d3d12::Status::kOk) {
            LogCrumb("replay: guest frame dropped");
        } else {
            if (impl.last_direct_rt != nullptr) {
                impl.retired_present_targets.push_back(
                    {std::move(impl.last_direct_rt), impl.device.SubmittedValue()});
            }
            impl.last_frame_was_direct = false;
        }
        // It goes back to the pool for the next flip, with its capacity intact.
        {
            std::lock_guard<std::mutex> lk(impl.frame_mutex);
            if (uploaded != d3d12::Status::kOk) {
                ++impl.guest_frames_dropped;
            } else {
                ++impl.guest_frames;
                has_guest_frame = true;
            }
            impl.frame_upload.swap(frame);
        }
    }
    // Before the first guest flip, upload the 4K launcher background once and
    // draw it dimmed behind the obsidian Yharnam UI. Once Bloodborne presents
    // frames, draw at full 1.0 brightness with optional RCAS sharpening.
    if (!has_guest_frame && !impl.launcher_bg_uploaded && !impl.launcher_bg_rgba.empty()) {
        impl.present_phase.store("UploadLauncherBg", std::memory_order_relaxed);
        const d3d12::Status bg_status = impl.replay.UploadFrame(
            impl.launcher_bg_rgba.data(), impl.launcher_bg_w, impl.launcher_bg_h);
        if (bg_status == d3d12::Status::kOk) {
            impl.launcher_bg_uploaded = true;
            LogMessage(Level::kInfo, "d3d12: uploaded 4K launcher background (%ux%u)",
                       impl.launcher_bg_w, impl.launcher_bg_h);
        } else {
            LogMessage(Level::kWarn, "d3d12: launcher background upload failed (%s)",
                       d3d12::StatusName(bg_status));
        }
        std::vector<std::uint8_t>().swap(impl.launcher_bg_rgba);
    }

    impl.present_phase.store("DrawPresent", std::memory_order_relaxed);
    d3d12::ComPtr<ID3D12Resource> present_direct_rt;
    if (has_guest_frame && impl.last_frame_was_direct && impl.last_direct_rt != nullptr) {
        present_direct_rt = impl.last_direct_rt;
        status = impl.replay.DrawPresentDirect(present_direct_rt.Get(), impl.last_direct_fmt,
                                               impl.last_direct_w, impl.last_direct_h,
                                               1.0f, 1.0f, 1.0f, sharp_upscale ? 0.75f : 0.0f);
    } else if (has_guest_frame) {
        status = impl.replay.DrawPresent(1.0f, 1.0f, 1.0f, sharp_upscale ? 0.75f : 0.0f);
    } else if (impl.launcher_bg_uploaded) {
        status = impl.replay.DrawPresent(0.78f, 0.73f, 0.66f, 0.20f);
    } else {
        status = impl.replay.DrawPresent(0.02f, 0.02f, 0.03f, 0.0f);
    }
    if (status != d3d12::Status::kOk) {
        (void)impl.replay.EndFrame(vsync);
        return status;
    }
    impl.present_phase.store("DrawOverlay", std::memory_order_relaxed);
    LogCrumb("replay: overlay");
    impl.replay.ResetOverlay();
    for (const HudQuad& quad : hud.Quads()) {
        const float rgba[4] = {quad.r, quad.g, quad.b, quad.a};
        const bool is_solid = (quad.u0 == 0.0f && quad.v0 == 0.0f && quad.u1 == 1.0f && quad.v1 == 1.0f);
        if (is_solid) {
            impl.replay.AddOverlayQuad(quad.x, quad.y, quad.width, quad.height,
                                       kUiFontWhiteU0, kUiFontWhiteV0, kUiFontWhiteU1, kUiFontWhiteV1,
                                       rgba);
        } else if (quad.texsel >= 0.5f) {
            // Icon atlas quad (Kenney controller-button sprite).
            impl.replay.AddOverlayIconQuad(quad.x, quad.y, quad.width, quad.height,
                                           quad.u0, quad.v0, quad.u1, quad.v1, rgba);
        } else {
            impl.replay.AddOverlayQuad(quad.x, quad.y, quad.width, quad.height,
                                       quad.u0, quad.v0, quad.u1, quad.v1, rgba);
        }
    }
    status = impl.replay.DrawOverlay();
    if (status != d3d12::Status::kOk) {
        // An unavailable overlay pass must NEVER abort Present() or stop the
        // display loop. Log once and fall through to EndFrame normally: the
        // frame still presents (just without overlay text/icons).
        LogMessage(Level::kWarn,
                   "d3d12: overlay pass returned %s; presenting without it",
                   d3d12::StatusName(status));
    }
    impl.present_phase.store("EndFrame_Submit", std::memory_order_relaxed);
    // The span that used to freeze the console: close + submit + Present. It is
    // measured and reported, because "present 412 ms" next to the flip number is
    // the difference between a diagnosis and a five-second watchdog window.
    const auto end_frame_started = std::chrono::steady_clock::now();
    const d3d12::Status presented = impl.replay.EndFrame(vsync, &impl.present_phase);
    impl.last_frame_presented = (presented == d3d12::Status::kOk) && impl.replay.LastFramePresented();
    const std::uint64_t end_frame_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - end_frame_started)
            .count());
    impl.last_frame_timing.ran_end_frame = true;
    impl.last_frame_timing.end_frame_ms = end_frame_ms;
    impl.last_frame_timing.submit_ms = impl.replay.LastSubmitMs();
    impl.last_frame_timing.dxgi_present_ms = impl.replay.LastDxgiPresentMs();
    impl.last_frame_timing.queue_mutex_wait_ms = impl.replay.LastQueueMutexWaitMs();
    impl.last_frame_timing.dxgi_call_ms = impl.replay.LastDxgiCallMs();
    if (present_direct_rt != nullptr) {
        impl.retired_present_targets.push_back(
            {std::move(present_direct_rt), impl.device.SubmittedValue()});
    }
    // Reclaim completed direct-present references and guest GPU resources whose
    // fence has passed so shader-visible descriptors and allocators recycle cleanly.
    const std::uint64_t completed = impl.device.CompletedValueLockFree();
    std::size_t keep = 0;
    for (std::size_t i = 0; i < impl.retired_present_targets.size(); ++i) {
        if (impl.retired_present_targets[i].fence > completed) {
            if (keep != i) {
                impl.retired_present_targets[keep] = std::move(impl.retired_present_targets[i]);
            }
            ++keep;
        }
    }
    impl.retired_present_targets.resize(keep);
    impl.present_phase.store("Present_OnFrame", std::memory_order_relaxed);
    impl.guest_memory.OnFrame(completed);
    impl.guest_compute.OnFrame(completed);
    impl.guest_graphics.OnFrame(completed);
    // Frame-boundary budget pressure response (the ~85% watermark, and the
    // pager's first real caller): when ShouldPage()'s hysteresis fires, evict
    // an LRU slice of each PSO cache this frame through the same fence-
    // retirement path OnFrame uses - PSOs recompile on demand, so eviction is
    // free of correctness cost, and the slice is bounded so this never waits.
    // Allocations past the cap still fail fast with a reason (never an OOM
    // hang); the alarm line is rate-limited to one per 5 s.
    if (impl.device.Memory().ShouldPage()) {
        // Floor at a quarter of the shader-tools budget: one pass converges
        // there and later frames are no-ops, so pressure cannot thrash the
        // cache into a rebuild storm.
        const std::uint64_t pso_floor =
            impl.device.Memory().cap(d3d12::Owner::kShaderTools) / 4;
        const std::size_t pso_trimmed = impl.guest_compute.TrimPsoToFloor(pso_floor) +
                                        impl.guest_graphics.TrimPsoToFloor(pso_floor);
        static std::uint64_t last_pressure_ms = 0;
        const std::uint64_t now_ms = ::GetTickCount64();
        if (now_ms - last_pressure_ms >= 5000) {
            last_pressure_ms = now_ms;
            LogEnqueue(Level::kWarn, "budget pressure: %s, pso_trimmed=%zu",
                       impl.device.Memory().Describe().c_str(), pso_trimmed);
        }
    }
    if (impl.guest_arena != nullptr) {
        (void)impl.guest_arena->Collect(completed);
    }
    const bool frame_presented = impl.replay.LastFramePresented();
    const bool frame_paced = impl.replay.LastFramePaced();
    // Breadcrumbs across the one window a freeze has died in with an idle GPU
    // (log-7: ph=Present_OnFrame >=1.9 s, fence complete, no stall, no latch):
    // the next heartbeat's ph must name WHICH step blocked, not the whole window.
    impl.present_phase.store("Present_OnFrameDone", std::memory_order_relaxed);
    impl.NoteOwner("none");
    glk.unlock();
    impl.present_phase.store("Present_Unlocked", std::memory_order_relaxed);

    // Three outcomes, not two: "the swapchain took it", "the swapchain still
    // owned every buffer" (pacing, normal at more than the refresh rate) and "the
    // gate refused because the watch latched a hang". Only the last one may be
    // written into a log as a hang.
    const d3d12::PresentOutcome outcome =
        !frame_presented
            ? (frame_paced ? d3d12::PresentOutcome::kPaced
                           : d3d12::PresentOutcome::kRefusedHung)
            : d3d12::PresentOutcome::kPresented;
    impl.present_phase.store("Present_Diag", std::memory_order_relaxed);
    impl.LogFrameDiag(end_frame_ms, outcome);
    return presented;
}

void D3d12Session::SubmitGuestFrame(const bbx::platform::GuestFrame& frame) {
    if (impl_ == nullptr || frame.width == 0 || frame.height == 0) {
        return;
    }
    // Zero-copy direct GPU scanout: when display_va matches a GPU-rendered color
    // target, skip the 8 MiB CPU memcpy + staging upload + UntileCs dispatch.
    bool use_direct = false;
    if (frame.display_va != 0) {
        Impl::GuestGpuLock glk(*impl_, "SubmitGuestFrame");
        use_direct = impl_->guest_graphics.HasRenderedTarget(frame.display_va, frame.width, frame.height);
    }
    if (use_direct) {
        std::lock_guard<std::mutex> lk(impl_->frame_mutex);
        if (impl_->frame_pending || impl_->frame_direct_pending) { ++impl_->guest_frames_dropped; }
        impl_->frame_direct_va = frame.display_va;
        impl_->frame_direct_w = frame.width;
        impl_->frame_direct_h = frame.height;
        impl_->frame_direct_pending = true;
        impl_->frame_pending = false;
        if (impl_->frame_event != nullptr) { ::SetEvent(impl_->frame_event); }
        return;
    }
    if (frame.pixels == nullptr || frame.bytes == 0) {
        return;
    }
    // The console's words, decoded once here: a word this port has no name for
    // is a frame it cannot read, and a frame kept anyway would be presented as
    // the wrong picture on its first flip.
    d3d12::ScanoutFormat format = d3d12::ScanoutFormat::kA8R8G8B8;
    d3d12::ScanoutTiling tiling = d3d12::ScanoutTiling::kTile;
    if (!d3d12::ScanoutFormatFromWord(frame.format, format) ||
        !d3d12::ScanoutTilingFromWord(frame.tiling, tiling)) {
        std::lock_guard<std::mutex> lk(impl_->frame_mutex);
        ++impl_->guest_frames_dropped;
        return;
    }
    std::lock_guard<std::mutex> lk(impl_->frame_mutex);
    // Only the newest survives: a frame the presenter has not taken yet is the
    // one this replaces, which is what a television shows anyway.
    if (impl_->frame_pending || impl_->frame_direct_pending) { ++impl_->guest_frames_dropped; }
    // The copy is of the guest's own bytes - a tiled buffer is the same size, in
    // micro tiles - and the detile and the format are the GPU's work, not this
    // thread's: the guest is between two waits here.
    if (impl_->frame_pixels.size() != frame.bytes) { impl_->frame_pixels.resize(static_cast<std::size_t>(frame.bytes)); }
    std::memcpy(impl_->frame_pixels.data(), frame.pixels, static_cast<std::size_t>(frame.bytes));
    impl_->frame_width = frame.width;
    impl_->frame_height = frame.height;
    impl_->frame_desc.format = format;
    impl_->frame_desc.tiling = tiling;
    impl_->frame_desc.width = frame.width;
    impl_->frame_desc.height = frame.height;
    impl_->frame_desc.pitch_pixels = frame.pitch;
    impl_->frame_pending = true;
    impl_->frame_direct_pending = false;
    if (impl_->frame_event != nullptr) { ::SetEvent(impl_->frame_event); }
}

bool D3d12Session::WaitForGuestFrame(std::uint32_t timeout_ms) {
    if (impl_ == nullptr || impl_->frame_event == nullptr) {
        ::Sleep(timeout_ms > 0 ? timeout_ms : 1);
        return false;
    }
    return ::WaitForSingleObjectEx(impl_->frame_event, timeout_ms, FALSE) == WAIT_OBJECT_0;
}

void D3d12Session::IndexEbootShaders(const std::string& eboot_path) {
    if (impl_ == nullptr || !impl_->ready || eboot_path.empty()) return;
    impl_->guest_graphics.IndexEbootContainers(eboot_path);
}

void D3d12Session::PrewarmShaders(const std::string& eboot_path) {
    if (impl_ == nullptr || !impl_->ready) return;
    // Index embedded eboot.bin Shdr containers and load bbx_shaders.cache +
    // bbx_shaders.paths completely OUTSIDE gpu_mutex so reading the ~226 MiB
    // cache from USB E:\ never blocks Present() or trips the 3,500 ms watchdog.
    IndexEbootShaders(eboot_path);
    impl_->guest_compute.EnsureCacheLoaded();
}

std::uint64_t D3d12Session::GuestFrames() const {
    if (impl_ == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(impl_->frame_mutex);
    return impl_->guest_frames;
}

std::uint64_t D3d12Session::GuestFramesDropped() const {
    if (impl_ == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(impl_->frame_mutex);
    return impl_->guest_frames_dropped;
}

std::uint32_t D3d12Session::OutputWidth() const {
    if (impl_ == nullptr || !impl_->ready) { return 0; }
    return impl_->swapchain.Width();
}

std::uint32_t D3d12Session::OutputHeight() const {
    if (impl_ == nullptr || !impl_->ready) { return 0; }
    return impl_->swapchain.Height();
}

float D3d12Session::RefreshHz() const {
    if (impl_ == nullptr) { return 60.0f; }
    return impl_->tv_refresh_hz;
}

ConsoleCaps D3d12Session::Console() const {
    if (impl_ == nullptr) { return ConsoleCaps{}; }
    return impl_->console_caps;
}

bool D3d12Session::DeviceLost() const {
    // Atomic latch only: DeviceLost() also probes the fence (a driver call),
    // and this funnels the heartbeat beat, the watchdog and the HUD - log-9
    // froze the telemetry beat on that probe at t=62.3 (beats end 61.594).
    // The sacrificial gpu-sampler thread owns every fence read.
    return impl_ != nullptr && impl_->device.Halted();
}

bool D3d12Session::HasPendingGuestFrame() const {
    if (impl_ == nullptr) { return false; }
    std::lock_guard<std::mutex> lk(impl_->frame_mutex);
    return impl_->frame_pending || impl_->frame_direct_pending;
}

bool D3d12Session::LastFramePaced() const {
    return impl_ != nullptr && (impl_->last_waitable_paced || impl_->replay.LastFramePaced());
}

bool D3d12Session::LastFramePresented() const {
    return impl_ != nullptr && impl_->last_frame_presented;
}

D3d12Session::FrameTiming D3d12Session::LastFrameTiming() const {
    return impl_ != nullptr ? impl_->last_frame_timing : FrameTiming{};
}

void D3d12Session::PollHealth() {
    if (impl_ == nullptr || !impl_->ready) { return; }
    (void)impl_->device.SampleHealth();
}

void D3d12Session::PollHealthLockFree() {
    if (impl_ == nullptr || !impl_->ready) { return; }
    (void)impl_->device.SampleHealthNonBlocking();
}

void D3d12Session::SetHangCallback(HangCallback cb, void* user) {
    if (impl_ == nullptr) { return; }
    impl_->device.SetHangCallback(cb, user);
}

std::size_t D3d12Session::FormatSubmitRingTo(char* out, std::size_t cap,
                                             bool non_blocking) const {
    if (impl_ == nullptr) {
        if (out != nullptr && cap > 0) out[0] = '\0';
        return 0;
    }
    return impl_->device.FormatSubmitRingTo(out, cap, non_blocking);
}

std::size_t D3d12Session::FormatHealthTo(char* out, std::size_t cap, bool non_blocking) const {
    if (impl_ == nullptr) {
        if (out != nullptr && cap > 0) out[0] = '\0';
        return 0;
    }
    return impl_->device.FormatHealthTo(out, cap, non_blocking);
}

std::string D3d12Session::DescribeHealth() const {
    if (impl_ == nullptr) { return "no device"; }
    return impl_->device.DescribeHealth();
}

bbx::d3d12::GpuHealth D3d12Session::HealthLockFree() const {
    if (impl_ == nullptr) { return bbx::d3d12::GpuHealth::kIdle; }
    return impl_->device.HealthLockFree();
}

std::uint64_t D3d12Session::LastOutstandingLockFree() const {
    if (impl_ == nullptr) { return 0ull; }
    return impl_->device.LastOutstandingLockFree();
}

std::uint64_t D3d12Session::LastSilentMsLockFree() const {
    if (impl_ == nullptr) { return 0ull; }
    return impl_->device.LastSilentMsLockFree();
}

bool D3d12Session::DeviceLostLockFree() const {
    if (impl_ == nullptr) { return false; }
    return impl_->device.DeviceLostLockFree();
}

const char* D3d12Session::PresentPhase() const {
    if (impl_ == nullptr) { return "no-impl"; }
    return impl_->present_phase.load(std::memory_order_relaxed);
}

const char* D3d12Session::GpuMutexOwner() const {
    if (impl_ == nullptr) { return "no-impl"; }
    return impl_->gpu_mutex_owner.load(std::memory_order_relaxed);
}

std::uint64_t D3d12Session::GpuMutexHeldSinceMs() const {
    if (impl_ == nullptr) { return 0; }
    return impl_->gpu_mutex_held_since_ms.load(std::memory_order_acquire);
}

const char* D3d12Session::GpuMutexStage() const {
    if (impl_ == nullptr) { return "no-impl"; }
    return impl_->gpu_mutex_stage.load(std::memory_order_acquire);
}

std::uint64_t D3d12Session::GpuMutexPresentSkips() const {
    if (impl_ == nullptr) { return 0; }
    return impl_->gpu_mutex_present_skips.load(std::memory_order_relaxed);
}

bbx::d3d12::Status D3d12Session::OnModeChanged(std::uint32_t window_width,
                                               std::uint32_t window_height) {
    if (impl_ == nullptr || !impl_->ready) { return d3d12::Status::kUnavailable; }
    Impl& impl = *impl_;
    const TvMode tv = QueryTvMode();
    if (tv.valid && tv.refresh_hz >= 23.0f && tv.refresh_hz <= 240.0f) {
        impl.tv_refresh_hz = tv.refresh_hz;
    }
    const OutputPlan plan = PlanOutput(window_width, window_height, tv, true,
                                       impl.console_caps.max_swap_width,
                                       impl.console_caps.max_swap_height);
    if (plan.swap_width == impl.swapchain.Width() &&
        plan.swap_height == impl.swapchain.Height()) {
        impl.plan = plan;
        impl.FillReport();
        return d3d12::Status::kOk;
    }
    // Wait for all pending GPU work before releasing/resizing swapchain buffers.
    {
        std::lock_guard<std::timed_mutex> glk(impl.gpu_mutex);
        Impl::ScopedOwner own(impl, "OnModeChanged");
        impl.FlushAllLocked();
    }
    (void)impl.device.WaitIdle();
    const d3d12::Status status = impl.swapchain.Resize(plan);
    if (status != d3d12::Status::kOk) {
        LogMessage(Level::kError, "d3d12: resize failed (%s)", d3d12::StatusName(status));
        return status;
    }
    impl.plan = plan;
    impl.hud.Resize(static_cast<float>(impl.swapchain.Width()),
                    static_cast<float>(impl.swapchain.Height()));
    impl.FillReport();
    LogMessage(Level::kInfo, "d3d12: resized swapchain to %ux%u @ %.2f Hz (%s)",
               impl.swapchain.Width(), impl.swapchain.Height(), impl.tv_refresh_hz,
               impl.plan.reason.c_str());
    return status;
}

bbx::d3d12::Status D3d12Session::TrimDevice() {
    if (impl_ == nullptr || !impl_->ready) { return d3d12::Status::kUnavailable; }
    Impl& impl = *impl_;
    std::lock_guard<std::timed_mutex> glk(impl.gpu_mutex);
    Impl::ScopedOwner own(impl, "TrimDevice");
    // PLM Suspend hygiene (#41): trim the DXGI device to release GPU memory
    // before the Suspending deferral completes.
    return impl.device.Trim();
}

D3d12Session::DeviceCounters D3d12Session::GetDeviceCounters() const {
    DeviceCounters counters;
    if (impl_ != nullptr && impl_->ready) {
        counters.committed = impl_->device.CommittedResourceCount();
        counters.allocators = impl_->device.CommandAllocatorCount();
        counters.psos = impl_->device.PsoCount();
        counters.heaps = impl_->device.DescriptorHeapCount();
    }
    return counters;
}

void D3d12Session::Destroy() {
    if (impl_ == nullptr) { return; }
    // The guest's flips go back to being dropped: the swapchain is going away.
    if (g_frame_target == this) {
        g_frame_target = nullptr;
        SetGuestFrameSink(nullptr);
    }
    impl_->ready = false;
    // The guest's HLE must stop calling into this device before it is destroyed.
    d3d12::SetGuestGpuBinding(nullptr);
    {
        std::lock_guard<std::timed_mutex> glk(impl_->gpu_mutex);
        Impl::ScopedOwner own(*impl_, "Destroy");
        impl_->FlushAllLocked();
    }
    (void)impl_->device.WaitIdle();
    impl_->last_direct_rt.Reset();
    impl_->last_frame_was_direct = false;
    impl_->retired_present_targets.clear();
    if (impl_->frame_event != nullptr) {
        ::CloseHandle(impl_->frame_event);
        impl_->frame_event = nullptr;
    }
    impl_->guest_graphics.Destroy();
    impl_->guest_compute.Destroy();
    impl_->guest_arena.reset();
    impl_->guest_sampler_arena.reset();
    impl_->guest_memory.Destroy();
    impl_->guest_binding = d3d12::GuestGpuBinding{};
    impl_->replay.Destroy();
    impl_->pipelines.Destroy();
    impl_->swapchain.Destroy();
    impl_->device.Destroy();
}

}  // namespace bbx::platform
