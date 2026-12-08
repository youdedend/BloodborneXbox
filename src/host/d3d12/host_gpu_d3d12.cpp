// SPDX-License-Identifier: GPL-3.0-or-later
// The guest's GPU, on the console: `host/gpu.h` over the port's D3D12 device.
//
// `host/gpu_stub.cpp` is upstream's no-Vulkan build of this surface: every call
// answers "no GPU", so a boot runs, draws nothing and never waits on a fence.
// This file replaces it for the console. It is a *seam* over the device owner
// (the port's D3d12Session) rather than a second device: the session installs a
// binding at Create and clears it at Destroy, and everything here either forwards
// to it or counts why it could not.
//
// What is real (Slice 5B-1):
//
//   * the timeline fence - host_gpu_available, host_gpu_submit,
//     host_gpu_flush, host_gpu_submissions_completed, host_gpu_work_needs and
//     host_gpu_wait_completed all answer from the device's own fence, so
//     gnm_exec's EOP/label waits and video.cpp's g_flip_after_gpu track real
//     submissions instead of believing nothing was ever submitted;
//   * host_gpu_mem_write / _fill / _copy / host_gpu_read_guest, which go to the
//     guest's slabs through bbx_guest_mem (bbx::d3d12::GuestMemory), so a CPU
//     write lands where the shader's page table says it should;
//   * host_gpu_dispatch's shader identity: the program is read from guest
//     memory, its stage key computed exactly as the bake computes it
//     (ConsoleStageKeyOf), and the interface hash looked up in the baked cache.
//     A miss, or a shader the cache will not vouch for, is counted once by key
//     and refused - never dispatched as something the console cannot run.
//
// What is not (Slice 5B-2): the pipeline. A dispatch that *does* find its blob
// hands the resolved key, DXIL and GpuDispatch to the binding's `dispatch` hook,
// which is where the compute PSO (PsoCache), the StageParams CBV and the space-3
// tables are bound and `Dispatch`/`ExecuteIndirect` issued. Until that hook is
// installed the dispatch is counted as `kNoPipeline` and refused. `host_gpu_draw`
// decodes each draw's identity from the guest's own registers (5B-2b's graphics
// half, first step), logs it once per unique draw, and refuses a draw it cannot
// build for by name; recording the pipeline itself is the step that follows. The
// render-target surface (`host_gpu_clear_view`, the copy/blit paths) stays the
// stub's, counted, until then.
//
// Everything else in this file is `gpu_stub.cpp`'s answer, unchanged: the console
// has one device and it is the D3D12 session's, so the Vulkan-only reporting,
// captures and plugin surfaces have nothing to say.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "host/gpu.h"
#include "host/memory_policy.h"
#include "host/shader_overrides.h"
#include "src/host/d3d12/bbx_guest_draw.h"
#include "src/host/d3d12/bbx_guest_mem.h"
#include "src/host/d3d12/host_gpu_d3d12.h"

namespace bbx::d3d12 {
namespace {

std::mutex g_mu;
const GuestGpuBinding* g_bound = nullptr;

struct Counters {
    std::uint64_t dispatches = 0;
    std::uint64_t dispatched = 0;
    std::uint64_t cache_misses = 0;
    std::uint64_t no_pipeline = 0;
    std::uint64_t no_device = 0;
    std::uint64_t bad_program = 0;
    std::uint64_t draws = 0;
    std::uint64_t draws_identified = 0;       // a draw whose identity this port decoded
    std::uint64_t draws_executed = 0;         // ... and which the graphics pipeline submitted
    std::uint64_t draw_refusals = 0;          // ... and which it refused, by name
    std::uint64_t draw_pipeline_missing = 0;  // identified, but no graphics pipeline recorded it
    // Which draw identities have already put a line in the log (5B-2b): a level
    // makes the same draw thousands of times and the answer is one line.
    std::set<std::uint64_t> logged_draws;
    std::set<std::uint64_t> logged_draw_refusals;
    std::uint64_t clears = 0;
    std::uint64_t target_copies = 0;
    std::uint64_t texture_writes = 0;
    std::uint64_t mem_writes = 0, mem_fills = 0, mem_copies = 0, mem_reads = 0;
    std::uint64_t mem_refused = 0;
    GuestGpuCounts published;  // the snapshot host_gpu_d3d12.h hands out
    // Which keys have already put a line in the log, so a shader that misses is
    // reported once and a level that misses a thousand times does not flood it.
    std::map<std::uint64_t, GuestDispatchRefusal> refused;
};

std::mutex& mutex() { return g_mu; }
Counters& counters() {
    static Counters c;
    return c;
}

const char* RefusalName(GuestDispatchRefusal why) {
    switch (why) {
    case GuestDispatchRefusal::kNone: return "none";
    case GuestDispatchRefusal::kNoDevice: return "no-device";
    case GuestDispatchRefusal::kBadProgram: return "bad-program";
    case GuestDispatchRefusal::kCacheMiss: return "cache-miss";
    case GuestDispatchRefusal::kNoPipeline: return "no-pipeline";
    }
    return "?";
}

void Publish() {
    Counters& c = counters();
    c.published.dispatches = c.dispatches;
    c.published.dispatched = c.dispatched;
    c.published.cache_misses = c.cache_misses;
    c.published.no_pipeline = c.no_pipeline;
    c.published.no_device = c.no_device;
    c.published.bad_program = c.bad_program;
    c.published.draws = c.draws;
    c.published.draws_executed = c.draws_executed;
    c.published.draw_refusals = c.draw_refusals;
    c.published.draw_pipeline_missing = c.draw_pipeline_missing;
    c.published.clears = c.clears;
    c.published.target_copies = c.target_copies;
    c.published.texture_writes = c.texture_writes;
    c.published.mem_writes = c.mem_writes;
    c.published.mem_fills = c.mem_fills;
    c.published.mem_copies = c.mem_copies;
    c.published.mem_reads = c.mem_reads;
    c.published.mem_refused = c.mem_refused;
    c.published.refused_keys = static_cast<std::uint64_t>(c.refused.size());
}

// One line per key, at the first refusal: the boot's log carries why a shader
// never ran, and the count of how often it was asked for.
void Refuse(std::uint64_t key, GuestDispatchRefusal why, const std::string& detail) {
    Counters& c = counters();
    switch (why) {
    case GuestDispatchRefusal::kNoDevice: ++c.no_device; break;
    case GuestDispatchRefusal::kBadProgram: ++c.bad_program; break;
    case GuestDispatchRefusal::kCacheMiss: ++c.cache_misses; break;
    case GuestDispatchRefusal::kNoPipeline: ++c.no_pipeline; break;
    case GuestDispatchRefusal::kNone: break;
    }
    auto& entry = c.refused[key];
    if (entry == GuestDispatchRefusal::kNone) {
        entry = why;
        std::fprintf(stderr, "host_gpu: dispatch key %016llx refused: %s%s%s\n", static_cast<unsigned long long>(key),
                     RefusalName(why), detail.empty() ? "" : " (", detail.empty() ? "" : detail.c_str());
        if (!detail.empty()) std::fputs(")\n", stderr);
    }
    Publish();
}

ClearViewInput ToClearViewInput(const GpuClearView& c) {
    ClearViewInput in{};
    in.depth = c.depth;
    in.extent = c.extent;
    for (int i = 0; i < 5; ++i) in.color[i] = c.color[i];
    for (int i = 0; i < 4; ++i) in.rgba[i] = c.rgba[i];
    in.z_info = c.z_info;
    in.stencil_info = c.stencil_info;
    in.z_read_base = c.z_read_base;
    in.depth_size = c.depth_size;
    in.flags = c.flags;
    in.depth_value = c.depth_value;
    in.stencil = c.stencil;
    return in;
}

}  // namespace

void SetGuestGpuBinding(const GuestGpuBinding* binding) {
    std::lock_guard<std::mutex> lock(mutex());
    g_bound = (binding && binding->ready) ? binding : nullptr;
    Publish();
}

const GuestGpuBinding* GuestGpu() {
    std::lock_guard<std::mutex> lock(mutex());
    return g_bound;
}

GuestGpuCounts GuestGpuStats() {
    std::lock_guard<std::mutex> lock(mutex());
    return counters().published;
}

namespace {

std::string FormatGuestGpuReportLocked(const Counters& c) {
    char line[512];
    std::snprintf(line, sizeof(line),
                  "guest gpu: %llu dispatch(es) (%llu dispatched, %llu cache miss, %llu no pipeline, %llu no device, "
                  "%llu bad program), %llu draw(s) (%llu drawn, %llu refused, %llu no pipeline), "
                  "%llu clear(s), %llu copy(s), %llu upload(s) (%llu refused)",
                  static_cast<unsigned long long>(c.dispatches), static_cast<unsigned long long>(c.dispatched),
                  static_cast<unsigned long long>(c.cache_misses), static_cast<unsigned long long>(c.no_pipeline),
                  static_cast<unsigned long long>(c.no_device), static_cast<unsigned long long>(c.bad_program),
                  static_cast<unsigned long long>(c.draws), static_cast<unsigned long long>(c.draws_executed),
                  static_cast<unsigned long long>(c.draw_refusals),
                  static_cast<unsigned long long>(c.draw_pipeline_missing),
                  static_cast<unsigned long long>(c.clears),
                  static_cast<unsigned long long>(c.target_copies),
                  static_cast<unsigned long long>(c.mem_writes + c.mem_fills + c.mem_copies),
                  static_cast<unsigned long long>(c.mem_refused));
    return line;
}

}  // namespace

std::string GuestGpuReport() {
    std::lock_guard<std::mutex> lock(mutex());
    return FormatGuestGpuReportLocked(counters());
}

std::string GuestDispatchReport() {
    std::lock_guard<std::mutex> lock(mutex());
    std::string out = FormatGuestGpuReportLocked(counters());
    for (const auto& [key, why] : counters().refused) {
        char line[128];
        std::snprintf(line, sizeof(line), "\n  key %016llx: %s", static_cast<unsigned long long>(key), RefusalName(why));
        out += line;
    }
    return out;
}

}  // namespace bbx::d3d12

using namespace bbx::d3d12;

bool host_gpu_init(const char* const*, std::uint32_t, bool) {
    // The device is the session's; a guest-visible GPU exists when the session
    // installed its binding, and not before (a boot that never creates a device
    // still runs, as it does on upstream's stub).
    return host_gpu_available();
}

bool host_gpu_available() { return GuestGpu() != nullptr; }
// Xbox Dev Mode enforces a 5,120 MiB unified memory cap; reporting tight memory
// keeps live_resolution's display buffers and GFX_GraphicsPrivate heap capped at
// 1920x1080 (avoiding 5120x2160 buffers, +1,088 MiB heap bloat, and 5K clears).
bool host_gpu_memory_tight() { return true; }
bool host_gpu_small_vram() { return false; }
bool host_gpu_integrated() {
    GpuMemoryGlance g{};
    return host_gpu_memory_glance(g) ? g.integrated : false;
}
bool host_gpu_integrated_with_room() { return false; }
const memory_policy::Policy& host_gpu_memory_policy() {
    static const memory_policy::Policy p;
    return p;
}

// ---- the timeline fence ------------------------------------------------------------
// gnm_exec's EOP waits and video.cpp's flip-after-GPU ask these questions, and
// the answers are the device's monotonic fence values.
std::uint64_t host_gpu_work_needs() {
    GuestGpuBinding snap{};
    {
        std::lock_guard<std::mutex> lock(mutex());
        if (!g_bound || !g_bound->fence_submitted) return 0;
        snap = *g_bound;
    }
    const std::uint64_t submitted = snap.fence_submitted(snap.user);
    const bool pending = snap.has_pending ? snap.has_pending(snap.user)
                                          : (snap.mem_has_pending && snap.mem_has_pending(snap.user));
    return pending ? (submitted + 1ull) : submitted;
}

bool host_gpu_submit_for_flip(std::uint64_t need) {
    if (need == 0) return false;
    GuestGpuBinding snap{};
    {
        std::lock_guard<std::mutex> lock(mutex());
        if (!g_bound || !g_bound->fence_submitted || !g_bound->fence_signal) return false;
        snap = *g_bound;
    }
    if (snap.fence_submitted(snap.user) >= need) return false;
    const std::uint64_t now = snap.fence_signal(snap.user);
    return now >= need;
}

std::uint64_t host_gpu_submissions_completed() {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->fence_completed) return 0;  // nothing has ever been submitted
    return gpu->fence_completed(gpu->user);
}

bool host_gpu_wait_completed(std::uint64_t value, std::uint64_t timeout_ns) {
    GuestGpuBinding snap{};
    {
        std::lock_guard<std::mutex> lock(mutex());
        if (!g_bound || !g_bound->fence_wait) return false;
        snap = *g_bound;
    }
    if (snap.fence_completed && snap.fence_completed(snap.user) >= value) return true;
    const std::uint64_t timeout_ms =
        timeout_ns == 0 ? 0ull
                        : std::min<std::uint64_t>(0xffffffffull, (timeout_ns + 999999ull) / 1000000ull);
    return snap.fence_wait(snap.user, value, timeout_ms);
}

void host_gpu_submit() {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (gpu && gpu->fence_signal) gpu->fence_signal(gpu->user);
}

void host_gpu_flush() {
    GuestGpuBinding snap{};
    std::uint64_t target = 0;
    {
        std::lock_guard<std::mutex> lock(mutex());
        if (!g_bound) return;
        snap = *g_bound;
        if (snap.fence_signal) snap.fence_signal(snap.user);
        if (snap.fence_submitted) target = snap.fence_submitted(snap.user);
    }
    if (target > 0 && snap.fence_wait) {
        // The guest thread's own fence wait, on the flip's behalf: bounded at the
        // device's 1.5 s budget (d3d12::Device::kFenceTimeoutMs) rather than 4.
        // Four seconds spent here on a stopped GPU are four seconds in which the
        // presenting thread's presents never happen, which is the freeze.
        (void)snap.fence_wait(snap.user, target, 1500ull);
    }
}

// ---- guest memory ----------------------------------------------------------------
bool host_gpu_mem_write(std::uint64_t va, const void* data, std::size_t bytes) {
    if (va == 0 || !data || bytes == 0) {
        std::lock_guard<std::mutex> lock(mutex());
        ++counters().mem_refused;
        Publish();
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex());
    Counters& c = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->mem_write) {
        ++c.mem_refused;
        Publish();
        return false;
    }
    const bool ok = gpu->mem_write(gpu->user, va, data, bytes);
    if (ok) {
        ++c.mem_writes;
    } else {
        ++c.mem_refused;
    }
    Publish();
    return ok;
}

bool host_gpu_mem_write_serial(std::uint64_t va, const void* data, std::size_t bytes, std::uint64_t* serial) {
    if (va == 0 || !data || bytes == 0) {
        std::lock_guard<std::mutex> lock(mutex());
        ++counters().mem_refused;
        Publish();
        return false;
    }
    // Landmine #62: NEVER call `fence_signal()` (`ExecuteCommandLists()`) per
    // 4/8-byte label/counter write. Record into GuestMemory's open batch and
    // return `device.SubmittedValue()` (or `SubmittedValue() - 1` if kMaxBatchOps
    // auto-flushed) so `gnm_exec`'s `t_cp_writes_need = *serial + 1` matches the
    // single fence signaled on the next Flush (`FenceWait`, `Dispatch`, `Draw`,
    // `Present`, or `kMaxBatchOps`).
    GuestGpuBinding snap{};
    {
        std::lock_guard<std::mutex> lock(mutex());
        if (!g_bound || (!g_bound->mem_write_serial && !g_bound->mem_write)) {
            ++counters().mem_refused;
            Publish();
            return false;
        }
        snap = *g_bound;
    }
    if (snap.mem_write_serial) {
        std::uint64_t s = 0;
        const bool ok = snap.mem_write_serial(snap.user, va, data, bytes, &s);
        {
            std::lock_guard<std::mutex> lock(mutex());
            Counters& c = counters();
            if (ok) {
                ++c.mem_writes;
            } else {
                ++c.mem_refused;
            }
            Publish();
        }
        if (!ok) return false;
        if (serial) *serial = s;
        return true;
    }
    if (!host_gpu_mem_write(va, data, bytes)) return false;
    if (serial) {
        if (snap.fence_submitted) {
            const std::uint64_t sub = snap.fence_submitted(snap.user);
            const bool pending = !snap.mem_has_pending || snap.mem_has_pending(snap.user);
            *serial = pending ? sub : (sub > 0 ? sub - 1 : 0);
        } else {
            const std::uint64_t completed = host_gpu_submissions_completed();
            *serial = completed > 0 ? (completed - 1) : 0;
        }
    }
    return true;
}

bool host_gpu_mem_write_ordered(std::uint64_t va, const void* data, std::size_t bytes, std::uint64_t* serial) {
    return host_gpu_mem_write_serial(va, data, bytes, serial);
}

bool host_gpu_mem_fill(std::uint64_t va, std::uint32_t value, std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex());
    Counters& c = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->mem_fill || va == 0 || bytes == 0) {
        ++c.mem_refused;
        Publish();
        return false;
    }
    const bool ok = gpu->mem_fill(gpu->user, va, value, bytes);
    ok ? ++c.mem_fills : ++c.mem_refused;
    Publish();
    return ok;
}

bool host_gpu_mem_copy(std::uint64_t dst_va, std::uint64_t src_va, std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex());
    Counters& c = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->mem_copy || dst_va == 0 || src_va == 0 || bytes == 0) {
        ++c.mem_refused;
        Publish();
        return false;
    }
    const bool ok = gpu->mem_copy(gpu->user, dst_va, src_va, bytes);
    ok ? ++c.mem_copies : ++c.mem_refused;
    Publish();
    return ok;
}

void host_gpu_read_guest(std::uint64_t va, std::size_t bytes, void* out) {
    std::lock_guard<std::mutex> lock(mutex());
    Counters& c = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->read_guest || va == 0 || !out || bytes == 0) {
        if (out && bytes != 0) std::memset(out, 0, bytes);  // a read of nothing is zeroes, not garbage
        ++c.mem_refused;
        Publish();
        return;
    }
    if (gpu->read_guest(gpu->user, va, out, bytes)) {
        ++c.mem_reads;
    } else {
        std::memset(out, 0, bytes);
        ++c.mem_refused;
    }
    Publish();
}

// ---- dispatch ---------------------------------------------------------------------
bool host_gpu_dispatch(const GpuDispatch& d) {
    GuestGpuBinding snap{};
    {
        std::lock_guard<std::mutex> lock(mutex());
        Counters& c = counters();
        ++c.dispatches;
        if (!g_bound) {
            Refuse(0, GuestDispatchRefusal::kNoDevice, "no device binding installed");
            return false;
        }
        snap = *g_bound;
    }
    std::uint64_t key = 0;
    if (snap.dispatch_key) {
        key = snap.dispatch_key(snap.user, d);
    }
    if (key == 0) {
        std::lock_guard<std::mutex> lock(mutex());
        Refuse(d.code_va, GuestDispatchRefusal::kBadProgram, "the dispatch names no readable program");
        return false;
    }
    if (snap.dispatch) {
        if (snap.dispatch(snap.user, key, d)) {
            std::lock_guard<std::mutex> lock(mutex());
            ++counters().dispatched;
            Publish();
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex());
        Refuse(key, GuestDispatchRefusal::kNoPipeline, "the binding could not build the pipeline");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex());
    Refuse(key, GuestDispatchRefusal::kCacheMiss, "no dispatch hook: the baked cache answered nothing");
    return false;
}

GpuDispatchClass host_gpu_last_dispatch_class(const char** program) {
    if (program) *program = "-";  // the classifications are the Vulkan path's census
    return kDcNone;
}

std::uint32_t host_gpu_dispatch_user_reads() { return 0; }

namespace {

GxDrawInputs GxInputsFromGpuDraw(const GpuDrawInputs& src) {
    GxDrawInputs out{};
    std::memcpy(out.vs_pgm, src.vs_pgm, sizeof(out.vs_pgm));
    std::memcpy(out.ps_pgm, src.ps_pgm, sizeof(out.ps_pgm));
    std::memcpy(out.vs_user, src.vs_user, sizeof(out.vs_user));
    std::memcpy(out.ps_user, src.ps_user, sizeof(out.ps_user));
    out.gs = src.gs;
    out.tess = src.tess;
    out.prim = src.prim;
    out.target_mask = src.target_mask;
    out.cb_shader_mask = src.cb_shader_mask;
    out.ps_col_format = src.ps_col_format;
    std::memcpy(out.color, src.color, sizeof(out.color));
    std::memcpy(out.blend, src.blend, sizeof(out.blend));
    std::memcpy(out.color_extent, src.color_extent, sizeof(out.color_extent));
    out.depth_extent = src.depth_extent;
    std::memcpy(out.blend_const, src.blend_const, sizeof(out.blend_const));
    out.depth_control = src.depth_control;
    out.stencil_control = src.stencil_control;
    out.stencil_ref = src.stencil_ref;
    out.stencil_ref_bf = src.stencil_ref_bf;
    out.render_control = src.render_control;
    out.depth_clear = src.depth_clear;
    out.stencil_clear = src.stencil_clear;
    out.z_info = src.z_info;
    out.stencil_info = src.stencil_info;
    out.z_read_base = src.z_read_base;
    out.depth_size = src.depth_size;
    out.su_sc_mode = src.su_sc_mode;
    out.clip_cntl = src.clip_cntl;
    out.ps_input_ena = src.ps_input_ena;
    out.ps_in_control = src.ps_in_control;
    out.vs_out_cntl = src.vs_out_cntl;
    std::memcpy(out.ps_input_cntl, src.ps_input_cntl, sizeof(out.ps_input_cntl));
    out.ps_input_count = src.ps_input_count;
    std::memcpy(out.vport, src.vport, sizeof(out.vport));
    std::memcpy(out.screen_scissor, src.screen_scissor, sizeof(out.screen_scissor));
    std::memcpy(out.generic_scissor, src.generic_scissor, sizeof(out.generic_scissor));
    std::memcpy(out.vport_scissor, src.vport_scissor, sizeof(out.vport_scissor));
    out.sc_mode_cntl_0 = src.sc_mode_cntl_0;
    out.base_vertex = src.base_vertex;
    return out;
}

}  // namespace

bool host_gpu_draw(const GpuDraw& d) {
    GuestGpuBinding snap{};
    bool has_binding = false;
    DrawIdentity identity{};
    std::uint64_t draw_num = 0;
    bool log_refusal = false;
    bool log_identified = false;
    {
        std::lock_guard<std::mutex> lock(mutex());
        Counters& c = counters();
        draw_num = ++c.draws;
        if (g_bound != nullptr) {
            snap = *g_bound;
            has_binding = true;
        }
        const std::uint32_t stages =
            d.gx != nullptr ? d.gx->stages : (d.ctx != nullptr ? d.ctx[0x2d5] : 0u);
        if (d.gx != nullptr && d.gx_render) {
            const GxDrawInputs gx_in = GxInputsFromGpuDraw(*d.gx);
            if (d.gx_partial) {
                const GxDrawInputs reg_in = InputsFromRegisters(d.sh, d.ctx, d.uconfig);
                identity = DecodeDrawInputs(MergeGxDrawInputs(reg_in, gx_in), stages);
            } else {
                identity = DecodeDrawInputs(gx_in, stages);
            }
        } else {
            identity = DecodeDraw(d.sh, d.ctx, d.uconfig, stages);
        }
        const std::uint64_t fingerprint = DrawFingerprint(identity);
        if (identity.verdict != DrawVerdict::kOk) {
            ++c.draw_refusals;
            log_refusal = c.logged_draw_refusals.insert(fingerprint).second &&
                          c.logged_draw_refusals.size() <= 32;
            Publish();
        } else {
            ++c.draws_identified;
            log_identified = c.logged_draws.insert(fingerprint).second &&
                             c.logged_draws.size() <= 24;
        }
    }

    if (identity.verdict != DrawVerdict::kOk) {
        if (log_refusal) {
            char msg[512];
            std::snprintf(msg, sizeof(msg), "host_gpu: draw %llu refused: %s",
                          static_cast<unsigned long long>(draw_num),
                          DrawIdentityLine(identity).c_str());
            std::fprintf(stderr, "%s\n", msg);
            if (has_binding && snap.log_line != nullptr) {
                snap.log_line(snap.user, /*warn=*/true, msg);
            }
        }
        return false;
    }

    if (log_identified) {
        char msg[512];
        std::snprintf(msg, sizeof(msg), "host_gpu: draw %llu: %s",
                      static_cast<unsigned long long>(draw_num),
                      DrawIdentityLine(identity).c_str());
        std::fprintf(stderr, "%s\n", msg);
        if (has_binding && snap.log_line != nullptr) {
            snap.log_line(snap.user, /*warn=*/false, msg);
        }
    }

    // Release `host_gpu_d3d12`'s internal `mutex()` across `snap.draw()` so cold
    // graphics PSO compilation (`EnsureGraphicsPso`) never holds `host_gpu_d3d12`
    // mutex while `ui-main` or other threads query `host_gpu_work_needs` / stats!
    if (has_binding && snap.draw != nullptr) {
        if (snap.draw(snap.user, d, identity)) {
            std::lock_guard<std::mutex> lock(mutex());
            ++counters().draws_executed;
            Publish();
            return true;
        }
    }

    bool log_miss = false;
    {
        std::lock_guard<std::mutex> lock(mutex());
        Counters& c = counters();
        ++c.draw_pipeline_missing;
        log_miss = (c.draw_pipeline_missing <= 16);
        Publish();
    }
    if (log_miss) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "host_gpu: draw %llu identified but not recorded (%s)",
                      static_cast<unsigned long long>(draw_num),
                      (has_binding && snap.draw) ? "graphics pipeline refused or cache miss"
                                                 : "no graphics hook installed");
        std::fprintf(stderr, "%s\n", msg);
        if (has_binding && snap.log_line != nullptr) {
            snap.log_line(snap.user, /*warn=*/true, msg);
        }
    }
    return false;
}

void host_gpu_note_shader_created(int stage, const std::uint8_t* container, std::size_t size, std::uint64_t) {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (gpu && gpu->note_shader_created && container != nullptr && size != 0) {
        gpu->note_shader_created(gpu->user, stage, container, size);
    }
}

int host_gpu_run_commit(const GpuDraw*, const std::uint64_t*, std::uint32_t, std::uint32_t& failed) {
    failed = 0;
    return 0;
}

void host_gpu_report() {
    const std::string line = GuestGpuReport();
    std::printf("%s\n", line.c_str());
}

GpuStats host_gpu_stats() {
    GpuStats stats{};
    const GuestGpuCounts counts = GuestGpuStats();
    stats.dispatches = counts.dispatches;
    stats.draws = counts.draws;
    stats.draw_calls = counts.draws;
    stats.transfers = counts.mem_writes + counts.mem_fills + counts.mem_copies;
    return stats;
}

// ---- render targets, clears, copies, texture updates, and memory queries ----------
bool host_gpu_clear_view_resolvable(const GpuClearView& c, const char** why) {
    const DecodedClearView decoded = DecodeClearView(ToClearViewInput(c));
    if (!decoded.ok) {
        if (why) *why = decoded.why;
        return false;
    }
    const GuestGpuBinding* gpu = GuestGpu();
    if (!gpu || !gpu->clear_view) {
        if (why) *why = "no GPU";
        return false;
    }
    if (why) *why = nullptr;
    return true;
}

bool host_gpu_clear_view(const GpuClearView& c, bool apply, GpuClearViewResult* out) {
    const DecodedClearView decoded = DecodeClearView(ToClearViewInput(c));
    if (!decoded.ok) return false;
    std::lock_guard<std::mutex> lock(mutex());
    Counters& cnt = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->clear_view) return false;
    bool created = false;
    if (!gpu->clear_view(gpu->user, decoded, apply, &created)) return false;
    if (apply) {
        ++cnt.clears;
        Publish();
    }
    if (out != nullptr) {
        out->image = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(decoded.base));
        out->first_layer = c.first_slice;
        out->layers = c.slices != 0 ? c.slices : 1u;
        out->created = created;
    }
    return true;
}

bool host_gpu_clear_target(std::uint64_t va, std::uint32_t value, std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex());
    Counters& cnt = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->clear_target || va == 0 || bytes == 0) return false;
    if (!gpu->clear_target(gpu->user, va, value, bytes)) return false;
    ++cnt.clears;
    Publish();
    return true;
}

bool host_gpu_copy_guest(std::uint64_t dst, std::uint64_t src, std::size_t bytes, std::uint64_t, std::uint64_t,
                         std::uint32_t, std::uint32_t) {
    if (dst == 0 || src == 0 || bytes == 0 || dst == src) return false;
    {
        std::lock_guard<std::mutex> lock(mutex());
        Counters& cnt = counters();
        const GuestGpuBinding* gpu = g_bound;
        if (gpu && gpu->copy_target && gpu->copy_target(gpu->user, dst, src, bytes)) {
            ++cnt.target_copies;
            if (gpu->mem_copy && gpu->mem_copy(gpu->user, dst, src, bytes)) {
                ++cnt.mem_copies;
            }
            Publish();
            return true;
        }
    }
    return host_gpu_mem_copy(dst, src, bytes);
}

bool host_gpu_copy_back(std::uint64_t dst, std::uint64_t src, std::size_t bytes) {
    return host_gpu_copy_guest(dst, src, bytes);
}

std::size_t host_gpu_copy_backs(const std::uint64_t* dst, const std::uint64_t* src, const std::uint64_t* bytes,
                                std::size_t n) {
    if (dst == nullptr || src == nullptr || bytes == nullptr) return 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (dst[i] == 0 || src[i] == 0 || bytes[i] == 0) continue;
        if (!host_gpu_copy_guest(dst[i], src[i], static_cast<std::size_t>(bytes[i]))) return i;
    }
    return n;
}

bool host_gpu_draw_window(std::uint64_t dst, const void* data, std::uint32_t bytes) {
    return host_gpu_mem_write(dst, data, bytes);
}

std::uint64_t host_gpu_guest_copy_targets() { return GuestGpuStats().target_copies; }

void host_gpu_forget_region(std::uint64_t lo, std::uint64_t hi) {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (gpu && gpu->forget_region && lo < hi) {
        gpu->forget_region(gpu->user, lo, hi);
    }
}

void host_gpu_targets_rebuild(bool on) {
    if (!on) {
        host_gpu_forget_region(0, ~0ull);
    }
}

void host_gpu_texture_written(std::uint64_t base, std::size_t bytes) {
    if (base == 0 || bytes == 0 || base == ~0ull) return;
    std::lock_guard<std::mutex> lock(mutex());
    Counters& cnt = counters();
    const GuestGpuBinding* gpu = g_bound;
    if (gpu && gpu->texture_written) {
        gpu->texture_written(gpu->user, base, bytes);
        ++cnt.texture_writes;
        Publish();
    }
}

bool host_gpu_yebis_texture_update(std::uint64_t memory, std::uint64_t, std::uint32_t mip, std::uint32_t slice,
                                   std::uint32_t x, std::uint32_t y, std::uint32_t, std::uint32_t h, const void* rows,
                                   std::uint32_t pitch, std::uint64_t) {
    const std::uint64_t total_bytes = static_cast<std::uint64_t>(pitch) * static_cast<std::uint64_t>(h);
    if (mip == 0 && slice == 0 && x == 0 && y == 0 && memory != 0 && memory != ~0ull &&
        rows != nullptr && total_bytes != 0 && total_bytes <= (256ull << 20)) {
        (void)host_gpu_mem_write(memory, rows, static_cast<std::size_t>(total_bytes));
    }
    // Return false so gx_resources also calls host_gpu_texture_written after the
    // guest UpdateSubresource finishes writing its tiled/linear memory.
    return false;
}

bool host_gpu_memory_glance(GpuMemoryGlance& out) {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->memory_glance) return false;
    return gpu->memory_glance(gpu->user, &out);
}

std::string host_gpu_memory_budget_report() {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->memory_budget_report) return {};
    return gpu->memory_budget_report(gpu->user);
}

std::string host_gpu_video_memory_report(bool) { return host_gpu_memory_budget_report(); }

std::string host_gpu_device_identity() {
    std::lock_guard<std::mutex> lock(mutex());
    const GuestGpuBinding* gpu = g_bound;
    if (!gpu || !gpu->device_identity) return {};
    return gpu->device_identity(gpu->user);
}

bool host_gpu_fsr_upscale(void*, void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                          std::uint32_t, std::uint32_t, void*, std::int32_t, std::int32_t, std::uint32_t,
                          std::uint32_t) {
    // D3d12Session::Present applies native SM 6.4 RCAS contrast-adaptive
    // sharpening directly in present.hlsl when sharp_upscale is enabled.
    return false;
}

void host_gpu_save_pipeline_cache() {}
void host_gpu_save_pipeline_cache_at_exit() {}
std::string host_gpu_compile_report() { return {}; }
std::string host_gpu_profile_report() { return {}; }

// ---- the stub's own answers, unchanged -------------------------------------------
// Everything below is gpu_stub.cpp's: with no Vulkan device there is nothing to
// report, capture, plugin or borrow, and a boot that asks gets the same answer it
// always did. Kept verbatim so a later slice can replace them one at a time and
// the diff says which.
#include "src/host/d3d12/host_gpu_d3d12_stub.inc"
