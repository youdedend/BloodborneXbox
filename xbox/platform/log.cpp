// SPDX-License-Identifier: GPL-3.0-or-later
#include "src/host/core/bbx_async_log_ring.h"
#include "src/host/core/bbx_fault_filter.h"
#include "xbox/platform/log.h"

#include <windows.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/win_vm.h"
#include "xbox/platform/guest_memory.h"
#include "xbox/platform/host_fs.h"

namespace bbx::platform {
namespace {

std::mutex g_mutex;
// The log is a hostfs handle, not a FILE*: the static CRT's stdio reaches
// CreateFileW, which an AppContainer refuses on the dump's granted folders -
// and the same layer is what writes loader.log into LocalState. hostfs is the
// seam that is FromApp on the console (xbox/platform/host_fs.h), and it is what
// the USB mirror already used.
std::atomic<int> g_file{-1};
std::atomic<int> g_errors{-1};
std::atomic<int> g_bake_telemetry{-1}, g_bake_mirror{-1};
// The freeze witness: its own file, its own handle, written only by
// LogHeartbeatDirect - independent of the async ring and of g_mutex.
std::atomic<int> g_heartbeat{-1};
std::atomic<bool> g_emergency_halted{false};
std::atomic<std::uint64_t> g_emergency_started_ms{0};
std::atomic<std::uint64_t> g_guest_core_mask{0};
std::atomic<bool> g_async_mode{false};
std::atomic<bool> g_emergency_ring_drained{false};
bbx::core::AsyncLogRing g_async_ring;
std::atomic<Level> g_level{Level::kInfo};
std::uint64_t g_start = 0;
char g_last_line[512] = {};
constexpr std::size_t kRecentLineCap = 64;
char g_recent_lines[kRecentLineCap][512] = {};
std::size_t g_recent_next = 0;
std::size_t g_recent_count = 0;
std::atomic<bool> g_installed{false};

// --- the black box on the player's stick ----------------------------------
//
// A run that dies on a console is a run nobody can read: LocalState is inside
// the package's own data and the console has no file browser. So as soon as a
// dump folder is granted, the same lines are mirrored, unbuffered, into
// `<dump>\bbxbox_logs\`, and a fault writes its whole report to `crash.log`
// there. The player copies one folder off a USB stick and the report is in it.
//
// The mirror goes through `xbox/platform/host_fs.h`, not `std::fopen`: the
// granted folder is reached through a `FutureAccessList` token, and a CRT
// stream is a `CreateFileW` stream, which the AppContainer refuses there.
std::atomic<int> g_mirror{-1};         // <dump>\bbxbox_logs\loader.log, appended
std::atomic<int> g_mirror_errors{-1};  // <dump>\bbxbox_logs\errors.log, appended
// Runtime mirror writes (xbox.log_mirror, default OFF): the mirror shares the
// USB device the game streams its dump from; log-8's UI froze inside one of
// these writes. Boot banners in LogOpen still run (t < 1 s, drive idle).
std::atomic<bool> g_mirror_enabled{false};
std::atomic<int> g_crash{-1};          // <dump>\bbxbox_logs\crash.log, appended
std::mutex g_mirror_mu; // serialises the mirrors, never held across a fault path
char g_crumb[160] = {}; // the last thing the backend was doing
long g_device_reason = 0;
bool g_device_removed = false;

// The report is built here: the fault path allocates nothing and locks only
// what is free (see LastChance).
char g_report[8192] = {};
CONTEXT g_unwind_frame = {};
std::atomic_flag g_unwind_busy = ATOMIC_FLAG_INIT;
std::mutex g_drain_mu;
alignas(64) char g_drain_loader[bbx::core::AsyncLogRing::kDefaultCapacity + 16384] = {};
alignas(64) char g_drain_errors[bbx::core::AsyncLogRing::kDefaultErrorsCapacity + 4096] = {};
char g_veh_source[64] = "not installed";

int MirrorError() { return hostfs::LastError(); }

// ---- console-freeze safeguards ------------------------------------------------
// (1) Per-file size cap: the startup rotation only renames loader.log to
// loader.prev.log, so one pathological run could grow a LocalState file
// without bound. 32 MiB per runtime file (loader/errors/heartbeat); the
// thread whose write crosses the limit writes one final notice, every later
// write for that handle is dropped. Crash reports and kill lines are written
// through the same handles, but the cap is only ever reached by a run that
// outlives any diagnostic value.
constexpr std::uint64_t kLogFileMaxBytes = 32ull << 20;
std::atomic<std::uint64_t> g_file_bytes{0};
std::atomic<std::uint64_t> g_errors_bytes{0};
std::atomic<std::uint64_t> g_heartbeat_bytes{0};

// Returns false once this handle has used its byte budget. Single relaxed
// fetch_add per write batch (the async worker batches lines, so this is
// effectively free).
bool LogCapAdmit(int handle, std::size_t size) {
    std::atomic<std::uint64_t>* counter = nullptr;
    if (handle == g_file.load(std::memory_order_relaxed)) {
        counter = &g_file_bytes;
    } else if (handle == g_errors.load(std::memory_order_relaxed)) {
        counter = &g_errors_bytes;
    } else if (handle == g_heartbeat.load(std::memory_order_relaxed)) {
        counter = &g_heartbeat_bytes;
    }
    if (counter == nullptr) return true;  // bake/mirror handles: bounded runs
    const std::uint64_t prev =
        counter->fetch_add(static_cast<std::uint64_t>(size), std::memory_order_relaxed);
    if (prev >= kLogFileMaxBytes) return false;
    if (prev + static_cast<std::uint64_t>(size) >= kLogFileMaxBytes) {
        static const char kNote[] =
            "[     cap I] log size cap reached (32 MiB); further lines dropped for this file\n";
        (void)hostfs::Write(handle, kNote, sizeof(kNote) - 1);
        return false;
    }
    return true;
}

// (2) Per-site repeat cap for plain warn/error lines (the "same line in a
// hot loop" class that used to fill loader.log before a freeze). Keyed by
// the format-string pointer - static literals, so one direct-mapped slot
// lookup, no locks, no formatting on the suppressed path. 10 lines per
// second per site. Milestones, mirrored lines and the emergency/kill
// writers bypass this by construction (they never reach this check).
constexpr unsigned kWarnSiteCap = 10;
constexpr unsigned kWarnSiteWindowMs = 1000;
struct WarnSite {
    std::atomic<const char*> fmt{nullptr};
    std::atomic<std::uint32_t> tick{0};
    std::atomic<std::uint16_t> count{0};
};
WarnSite g_warn_sites[64];

bool WarnSiteAllow(const char* format, std::uint32_t now_ms) {
    WarnSite& site =
        g_warn_sites[(reinterpret_cast<std::uintptr_t>(format) >> 4) & 63u];
    const char* seen = site.fmt.load(std::memory_order_relaxed);
    if (seen != format) {
        site.fmt.store(format, std::memory_order_relaxed);
        site.tick.store(now_ms, std::memory_order_relaxed);
        site.count.store(1, std::memory_order_relaxed);
        return true;
    }
    const std::uint32_t tick = site.tick.load(std::memory_order_relaxed);
    if (static_cast<std::uint32_t>(now_ms - tick) >= kWarnSiteWindowMs) {
        site.tick.store(now_ms, std::memory_order_relaxed);
        site.count.store(1, std::memory_order_relaxed);
        return true;
    }
    return site.count.fetch_add(1, std::memory_order_relaxed) < kWarnSiteCap;
}

void MirrorWriteBytes(int handle, const char* data, std::size_t size) {
    if (handle < 0 || data == nullptr || size == 0) return;
    if (!LogCapAdmit(handle, size)) return;
    std::size_t put = 0;
    while (put < size) {
        const std::int64_t n = hostfs::Write(handle, data + put, size - put);
        if (n <= 0) return;
        put += static_cast<std::size_t>(n);
    }
}

void MirrorWrite(int handle, const char* text) {
    if (text == nullptr) return;
    MirrorWriteBytes(handle, text, std::strlen(text));
}

void WriteAndFlush(int handle, const char* text) {
    if (handle < 0) return;
    MirrorWrite(handle, text);
    (void)hostfs::Flush(handle);
}

void ApplyAsyncWorkerAffinity() {
    const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
    if (gmask != 0) {
        (void)::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(gmask));
    }
    (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

void AsyncWorkerInit(void*) {
    ApplyAsyncWorkerAffinity();
}

void AsyncWriteBatch(void*, const char* loader_data, std::size_t loader_len,
                     const char* errors_data, std::size_t errors_len, bool flush_now) {
    ApplyAsyncWorkerAffinity();
    const int file = g_file.load(std::memory_order_relaxed);
    const int errs = g_errors.load(std::memory_order_relaxed);
    if (loader_len > 0) MirrorWriteBytes(file, loader_data, loader_len);
    if (errors_len > 0) MirrorWriteBytes(errs, errors_data, errors_len);
    if (flush_now) {
        if (file >= 0) (void)hostfs::Flush(file);
        if (errs >= 0 && errors_len > 0) (void)hostfs::Flush(errs);
    }
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    if (g_mirror >= 0 || (errors_len > 0 && g_mirror_errors >= 0) || flush_now) {
        std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
        if (lock.owns_lock()) {
            const int m = g_mirror.load(std::memory_order_relaxed);
            const int me = g_mirror_errors.load(std::memory_order_relaxed);
            if (loader_len > 0 && m >= 0) MirrorWriteBytes(m, loader_data, loader_len);
            if (errors_len > 0 && me >= 0) MirrorWriteBytes(me, errors_data, errors_len);
            if (flush_now) {
                if (m >= 0) (void)hostfs::Flush(m);
                if (me >= 0 && errors_len > 0) (void)hostfs::Flush(me);
            }
        }
    }
}

void EmergencyLocalSink(void*, const char* loader_data, std::size_t loader_len,
                        const char* errors_data, std::size_t errors_len, bool flush_now) {
    const int file = g_file.load(std::memory_order_relaxed);
    const int errs = g_errors.load(std::memory_order_relaxed);
    if (loader_len > 0) MirrorWriteBytes(file, loader_data, loader_len);
    if (errors_len > 0) MirrorWriteBytes(errs, errors_data, errors_len);
    if (flush_now) {
        if (file >= 0) (void)hostfs::Flush(file);
        if (errs >= 0 && errors_len > 0) (void)hostfs::Flush(errs);
    }
}

void EmergencyMirrorSink(void*, const char* loader_data, std::size_t loader_len,
                         const char* errors_data, std::size_t errors_len, bool flush_now) {
    const int m = g_mirror.load(std::memory_order_relaxed);
    const int me = g_mirror_errors.load(std::memory_order_relaxed);
    if (loader_len > 0 && m >= 0) MirrorWriteBytes(m, loader_data, loader_len);
    if (errors_len > 0 && me >= 0) MirrorWriteBytes(me, errors_data, errors_len);
    if (flush_now) {
        if (m >= 0) (void)hostfs::Flush(m);
        if (me >= 0 && errors_len > 0) (void)hostfs::Flush(me);
    }
}

void DrainAsyncRingNonBlocking(bool halt) noexcept {
    std::unique_lock<std::mutex> dlk(g_drain_mu, std::try_to_lock);
    if (!dlk.owns_lock()) {
        if (halt) {
            (void)g_async_ring.TryDrainBuffers(true, nullptr, 0, nullptr, nullptr, 0, nullptr);
        }
        return;
    }
    (void)bbx::core::EmergencyDrainAndMirror(
        g_async_ring, halt, g_drain_loader, sizeof(g_drain_loader), g_drain_errors,
        sizeof(g_drain_errors), &EmergencyLocalSink, nullptr, g_mirror_mu, &EmergencyMirrorSink,
        nullptr);
}

void DrainAsyncRingToLocalOnce() {
    if (g_emergency_ring_drained.exchange(true, std::memory_order_acq_rel)) return;
    DrainAsyncRingNonBlocking(/*halt=*/true);
}

void LogFlushNow() {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    // Best-effort drain (try-locks the drain mutex; the worker's own cadence is
    // <=300 ms so a second attempt almost always lands), then flush every local
    // handle explicitly: the marker line a caller just enqueued through LogF
    // must be in loader.log before its next statement can wedge.
    DrainAsyncRingNonBlocking(/*halt=*/false);
    const int file = g_file.load(std::memory_order_relaxed);
    if (file >= 0) (void)hostfs::Flush(file);
    const int errs = g_errors.load(std::memory_order_relaxed);
    if (errs >= 0) (void)hostfs::Flush(errs);
    if (g_mirror.load(std::memory_order_relaxed) >= 0 ||
        g_mirror_errors.load(std::memory_order_relaxed) >= 0) {
        std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
        if (lock.owns_lock()) {
            const int m = g_mirror.load(std::memory_order_relaxed);
            const int me = g_mirror_errors.load(std::memory_order_relaxed);
            if (m >= 0) (void)hostfs::Flush(m);
            if (me >= 0) (void)hostfs::Flush(me);
        }
    }
}

// The handler must not allocate or lock: take the mutex only if it is free.
void WriteRaw(const char* text, bool also_errors = false, bool to_debugger = true) {
    WriteAndFlush(g_file, text);
    if (also_errors) WriteAndFlush(g_errors, text);
    if (g_mirror_enabled.load(std::memory_order_acquire) &&
        (g_mirror >= 0 || (also_errors && g_mirror_errors >= 0))) {
        std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
        if (lock.owns_lock()) {
            WriteAndFlush(g_mirror, text);
            if (also_errors) WriteAndFlush(g_mirror_errors, text);
        }
    }
    if (to_debugger) ::OutputDebugStringA(text);
}

// --- the crash report ------------------------------------------------------
//
// Everything here is bounded and on the stack or in `g_report`: no heap, no
// format function, no C++ string. A reporter that faults while reporting is
// worth nothing.

// Where `pc` lives: the module's file name and the offset from its base, the
// form `xbox/scripts/symbolicate.py` resolves against the build's .map.
void DescribePc(std::uintptr_t pc, char* out, std::size_t cap) {
    HMODULE module = nullptr;
    std::uintptr_t base = 0;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(pc), &module) &&
        module != nullptr) {
        base = reinterpret_cast<std::uintptr_t>(module);
        wchar_t wide[MAX_PATH] = {};
        const DWORD got = ::GetModuleFileNameW(module, wide, MAX_PATH);
        char narrow[MAX_PATH] = {};
        if (got > 0) {
            const int need = ::WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(got), narrow,
                                                   MAX_PATH, nullptr, nullptr);
            if (need > 0) narrow[need < MAX_PATH ? need : MAX_PATH - 1] = '\0';
        }
        const char* slash = std::strrchr(narrow, '\\');
        std::snprintf(out, cap, "%s+0x%llx", slash != nullptr ? slash + 1 : narrow,
                      static_cast<unsigned long long>(pc - base));
        return;
    }
    std::snprintf(out, cap, "0x%llx", static_cast<unsigned long long>(pc));
}

// A return address read off the stack is only followed when the stack pointer
// that would be read looks like one: the alternate reporter's own frame is
// never trusted with a wild read.
bool PlausibleStack(std::uint64_t rsp) {
    return rsp >= 0x10000ull && (rsp & 0x7ull) == 0 && rsp < (1ull << 47);
}

bool SafeReadU64(std::uint64_t addr, std::uint64_t* out) {
    if (!PlausibleStack(addr) || out == nullptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD p = mbi.Protect & 0xFFu;
    if (p == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0) return false;
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (addr + sizeof(std::uint64_t) > end) return false;
    *out = *reinterpret_cast<const std::uint64_t*>(addr);
    return true;
}

// Up to `max` frames as module+offset, unwound with the image's own unwind
// data (RtlVirtualUnwind): the .pdata the linker emitted is what the console
// uses for its own crashes, so a stack here resolves the same way.
int AppendFrames(const CONTEXT& context, bool stack_overflow, char* out, std::size_t cap,
                 std::size_t* used) {
    if (stack_overflow) {
        char desc[160];
        DescribePc(static_cast<std::uintptr_t>(context.Rip), desc, sizeof(desc));
        const int wrote = std::snprintf(out + *used, cap - *used,
                                        "  #00 %s (stack overflow: unwind skipped)\n", desc);
        if (wrote > 0 && static_cast<std::size_t>(wrote) < cap - *used) {
            *used += static_cast<std::size_t>(wrote);
        }
        return 1;
    }
    if (g_unwind_busy.test_and_set(std::memory_order_acquire)) {
        return 0;
    }
    struct UnwindRelease {
        ~UnwindRelease() { g_unwind_busy.clear(std::memory_order_release); }
    } release_guard;

    g_unwind_frame = context;  // BSS copy: never puts 1,232 bytes onto a faulting stack
    std::uint64_t stack_lo = 0;
    std::uint64_t stack_hi = UINT64_MAX;
    if (const auto* tib = reinterpret_cast<const NT_TIB*>(::NtCurrentTeb()); tib != nullptr) {
        const auto lo = reinterpret_cast<std::uint64_t>(tib->StackLimit);
        const auto hi = reinterpret_cast<std::uint64_t>(tib->StackBase);
        if (lo < hi && g_unwind_frame.Rsp >= lo && g_unwind_frame.Rsp < hi) {
            stack_lo = lo;
            stack_hi = hi;
        }
    }
    int frames = 0;
    for (; frames < 32; ++frames) {
        char desc[160];
        DescribePc(static_cast<std::uintptr_t>(g_unwind_frame.Rip), desc, sizeof(desc));
        const int wrote = std::snprintf(out + *used, cap - *used, "  #%02d %s\n", frames, desc);
        if (wrote <= 0 || static_cast<std::size_t>(wrote) >= cap - *used) break;
        *used += static_cast<std::size_t>(wrote);

        if (g_unwind_frame.Rsp < stack_lo || g_unwind_frame.Rsp + 8 > stack_hi) break;

        DWORD64 image_base = 0;
        const PRUNTIME_FUNCTION entry =
            ::RtlLookupFunctionEntry(g_unwind_frame.Rip, &image_base, nullptr);
        if (entry == nullptr) {
            // A leaf function has no unwind data: its caller's address is at
            // the top of the stack, verified readable via VirtualQuery so a
            // corrupted Rsp never faults inside the crash reporter.
            std::uint64_t next = 0;
            if (!SafeReadU64(g_unwind_frame.Rsp, &next) || next == 0) break;
            g_unwind_frame.Rip = next;
            g_unwind_frame.Rsp += 8;
            continue;
        }
        std::uint64_t probe = 0;
        if (!SafeReadU64(g_unwind_frame.Rsp, &probe)) break;
        const std::uint64_t prev_rsp = g_unwind_frame.Rsp;
        PVOID handler = nullptr;
        DWORD64 establisher = 0;
        KNONVOLATILE_CONTEXT_POINTERS volatile_ctx = {};
        ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, g_unwind_frame.Rip, entry,
                           &g_unwind_frame, &handler, &establisher, &volatile_ctx);
        if (g_unwind_frame.Rip == 0 || g_unwind_frame.Rsp < prev_rsp) break;
    }
    return frames;
}

// The guest's own address, when the fault is inside the arena or one of the
// fixed Orbis direct-memory windows: a guest pointer's offset is what the
// game's own crash reports use.
void DescribeTarget(std::uintptr_t address, char* out, std::size_t cap) {
    const bbx::guest::Arena& arena = bbx::guest::GlobalArena();
    if (arena.base != nullptr && address >= arena.slide &&
        address < arena.slide + arena.size) {
        std::snprintf(out, cap, " guest=0x%llx (arena+0x%llx)", static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(address - arena.slide));
        return;
    }
    constexpr std::uint64_t kDmemVaBase = 0x100000000ull;
    constexpr std::uint64_t kGpuDmemBase = 0xff00000000ull;
    constexpr std::uint64_t kDmemMaxSize = 0x1f0000000ull;
    const std::uint64_t a = static_cast<std::uint64_t>(address);
    if (a >= kDmemVaBase && a < kDmemVaBase + kDmemMaxSize) {
        std::snprintf(out, cap, " guest-dmem (dmem+0x%llx)",
                      static_cast<unsigned long long>(a - kDmemVaBase));
        return;
    }
    if (a >= kGpuDmemBase && a < kGpuDmemBase + kDmemMaxSize) {
        std::snprintf(out, cap, " guest-gpu-dmem (phys+0x%llx)",
                      static_cast<unsigned long long>(a - kGpuDmemBase));
        return;
    }
    const char* where = "host";
    if (address >= bbx::guest::kAddressLimit) where = "host (above the guest's 1 TiB)";
    std::snprintf(out, cap, " %s", where);
}

const char* MemStateName(DWORD state) {
    switch (state) {
        case MEM_COMMIT: return "MEM_COMMIT";
        case MEM_RESERVE: return "MEM_RESERVE";
        case MEM_FREE: return "MEM_FREE";
        default: return "UNKNOWN";
    }
}

const char* MemTypeName(DWORD type) {
    switch (type) {
        case MEM_MAPPED: return "MEM_MAPPED";
        case MEM_PRIVATE: return "MEM_PRIVATE";
        case MEM_IMAGE: return "MEM_IMAGE";
        case 0: return "NONE";
        default: return "UNKNOWN";
    }
}

const char* PageProtName(DWORD prot) {
    switch (prot & 0xffu) {
        case 0: return "NONE";
        case PAGE_NOACCESS: return "PAGE_NOACCESS";
        case PAGE_READONLY: return "PAGE_READONLY";
        case PAGE_READWRITE: return "PAGE_READWRITE";
        case PAGE_WRITECOPY: return "PAGE_WRITECOPY";
        case PAGE_EXECUTE: return "PAGE_EXECUTE";
        case PAGE_EXECUTE_READ: return "PAGE_EXECUTE_READ";
        case PAGE_EXECUTE_READWRITE: return "PAGE_EXECUTE_READWRITE";  // xbox-audit-ignore: formatting VirtualQuery bitmask in crash log, never requested
        case PAGE_EXECUTE_WRITECOPY: return "PAGE_EXECUTE_WRITECOPY";
        default: return "PAGE_OTHER";
    }
}

const char* FaultKind(ULONG_PTR code) {
    switch (code) {
        case 0: return "read";
        case 1: return "write";
        case 8: return "execute";
        default: return "?";
    }
}

// Flushes local and mirrored crash logs without blocking on busy locks, then
// ends the process cleanly so Xbox OS never hangs in WER or DLL teardown behind
// detached guest threads.
[[noreturn]] void FatalFlushAndTerminate(const char* report_text) {
    LogEmergencyHalt();
    DrainAsyncRingToLocalOnce();
    if (report_text != nullptr && report_text[0] != '\0') {
        WriteAndFlush(g_file, report_text);
        WriteAndFlush(g_errors, report_text);
    } else {
        if (g_file >= 0) (void)hostfs::Flush(g_file);
        if (g_errors >= 0) (void)hostfs::Flush(g_errors);
    }
    if (g_mirror >= 0 || g_mirror_errors >= 0 || g_crash >= 0) {
        std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
        if (lock.owns_lock()) {
            if (report_text != nullptr && report_text[0] != '\0') {
                WriteAndFlush(g_mirror, report_text);
                WriteAndFlush(g_mirror_errors, report_text);
                WriteAndFlush(g_crash, report_text);
            } else {
                if (g_mirror >= 0) (void)hostfs::Flush(g_mirror);
                if (g_mirror_errors >= 0) (void)hostfs::Flush(g_mirror_errors);
                if (g_crash >= 0) (void)hostfs::Flush(g_crash);
            }
        }
    }
    ::TerminateProcess(::GetCurrentProcess(), 1u);
    std::_Exit(1);
}

void ReportFault(const EXCEPTION_POINTERS* info, const char* lead) {
    const auto* record = info != nullptr ? info->ExceptionRecord : nullptr;
    const auto* context = info != nullptr ? info->ContextRecord : nullptr;
    const auto fault = reinterpret_cast<std::uintptr_t>(
        record != nullptr ? record->ExceptionAddress : nullptr);
    std::size_t used = 0;
    const std::size_t cap = sizeof(g_report);
    auto advance = [&](int n) {
        if (n <= 0) return;
        const std::size_t avail = cap > used ? cap - used - 1 : 0;
        const std::size_t added = static_cast<std::size_t>(n);
        used += added < avail ? added : avail;
    };

    char at[192];
    DescribePc(fault, at, sizeof(at));
    int wrote = std::snprintf(g_report, cap,
                              "\n! %s code=0x%08lx at %s (0x%llx)\n", lead,
                              record != nullptr ? record->ExceptionCode : 0ul, at,
                              static_cast<unsigned long long>(fault));
    advance(wrote);

    if (record != nullptr && record->NumberParameters >= 2 &&
        (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR)) {
        char target[192];
        // ExceptionInformation[1] is a ULONG_PTR holding the faulting address.
        const auto address = static_cast<std::uintptr_t>(record->ExceptionInformation[1]);
        DescribeTarget(address, target, sizeof(target));
        wrote = std::snprintf(g_report + used, cap - used, "  %s of 0x%llx%s\n",
                              FaultKind(record->ExceptionInformation[0]),
                              static_cast<unsigned long long>(address), target);
        advance(wrote);

        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) != 0) {
            wrote = std::snprintf(
                g_report + used, cap - used,
                "  vquery: State=%s(0x%lx) Protect=%s%s(0x%lx) AllocProtect=%s(0x%lx) "
                "AllocBase=0x%llx Base=0x%llx RegionSize=0x%llx Type=%s(0x%lx)\n",
                MemStateName(mbi.State), static_cast<unsigned long>(mbi.State),
                PageProtName(mbi.Protect), (mbi.Protect & PAGE_GUARD) ? "+GUARD" : "",
                static_cast<unsigned long>(mbi.Protect),
                PageProtName(mbi.AllocationProtect), static_cast<unsigned long>(mbi.AllocationProtect),
                static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(mbi.AllocationBase)),
                static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(mbi.BaseAddress)),
                static_cast<unsigned long long>(mbi.RegionSize),
                MemTypeName(mbi.Type), static_cast<unsigned long>(mbi.Type));
        } else {
            wrote = std::snprintf(g_report + used, cap - used,
                                  "  vquery: failed (err=%lu)\n",
                                  static_cast<unsigned long>(::GetLastError()));
        }
        advance(wrote);

        char vm_desc[320] = {};
        win_vm_describe_fault(address, vm_desc, sizeof(vm_desc));
        if (vm_desc[0] != '\0') {
            wrote = std::snprintf(g_report + used, cap - used, "  win_vm: %s\n", vm_desc);
            advance(wrote);
        }
    }

    if (context != nullptr) {
        wrote = std::snprintf(g_report + used, cap - used,
                              "  rip=%016llx rsp=%016llx rbp=%016llx eflags=%08lx\n"
                              "  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n"
                              "  rsi=%016llx rdi=%016llx r08=%016llx r09=%016llx\n"
                              "  r10=%016llx r11=%016llx r12=%016llx r13=%016llx\n"
                              "  r14=%016llx r15=%016llx\n",
                              static_cast<unsigned long long>(context->Rip),
                              static_cast<unsigned long long>(context->Rsp),
                              static_cast<unsigned long long>(context->Rbp),
                              static_cast<unsigned long>(context->EFlags),
                              static_cast<unsigned long long>(context->Rax),
                              static_cast<unsigned long long>(context->Rbx),
                              static_cast<unsigned long long>(context->Rcx),
                              static_cast<unsigned long long>(context->Rdx),
                              static_cast<unsigned long long>(context->Rsi),
                              static_cast<unsigned long long>(context->Rdi),
                              static_cast<unsigned long long>(context->R8),
                              static_cast<unsigned long long>(context->R9),
                              static_cast<unsigned long long>(context->R10),
                              static_cast<unsigned long long>(context->R11),
                              static_cast<unsigned long long>(context->R12),
                              static_cast<unsigned long long>(context->R13),
                              static_cast<unsigned long long>(context->R14),
                              static_cast<unsigned long long>(context->R15));
        advance(wrote);
        wrote = std::snprintf(g_report + used, cap - used, "  stack:\n");
        advance(wrote);
        const bool is_stack_overflow =
            record != nullptr && record->ExceptionCode == EXCEPTION_STACK_OVERFLOW;
        const int frames = AppendFrames(*context, is_stack_overflow, g_report, cap, &used);
        wrote = std::snprintf(g_report + used, cap - used, "  (%d of 32 frame(s))\n", frames);
        advance(wrote);
    }

    wrote = std::snprintf(g_report + used, cap - used,
                          "  backend: %s\n  device: %s%s\n  last: %s\n",
                          g_crumb[0] != '\0' ? g_crumb : "(nothing recorded)",
                          g_device_removed ? "removed" : "present",
                          g_device_removed ? "" : " ", g_last_line);
    if (wrote < 0) {
        g_report[used] = '\0';
    } else {
        advance(wrote);
    }
}

// The first-chance handler. The console run at 954a97c died here: it logged
// DBG_PRINTEXCEPTION_C (what OutputDebugString raises), logging raised another,
// and the nesting ended in a stack overflow. So the rules are bbx_fault_filter's
// and they are applied before anything is written: a debug print, a breakpoint, a
// C++ throw or a fault while this handler is already running is passed straight
// on; at most 32 faults are logged and then one line says the rest were dropped.
// Nothing here calls OutputDebugString, WinRT or LogMessage - one bounded write to
// the raw report and the crash mirror, and out.
LONG CALLBACK LastChance(EXCEPTION_POINTERS* info) {
    static bbx::core::FaultGate gate;
    const auto* record = info != nullptr ? info->ExceptionRecord : nullptr;
    const std::uint32_t code = record != nullptr ? record->ExceptionCode : 0u;
    const bbx::core::FaultAction action = gate.EnterAndAdmit(code);
    if (action == bbx::core::FaultAction::kPass) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    struct GateLeave {
        bbx::core::FaultGate& g;
        ~GateLeave() { g.Leave(); }
    } leave{gate};
    if (action == bbx::core::FaultAction::kSuppressed) {
        WriteRaw("\n! further faults suppressed (only the first 32 are logged)\n", true,
                 /*to_debugger=*/false);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    ReportFault(info, "fault");
    DrainAsyncRingNonBlocking(/*halt=*/false);
    WriteRaw(g_report, true, /*to_debugger=*/false);
    if (g_crash >= 0) {
        std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
        if (lock.owns_lock()) {
            MirrorWrite(g_crash, g_report);
            (void)hostfs::Flush(g_crash);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;  // a caught fault never ends the process
}

void OnTerminate() {
    std::snprintf(g_report, sizeof(g_report),
                  "\n! std::terminate: unhandled exception\n  backend: %s\n  last: %s\n",
                  g_crumb[0] != '\0' ? g_crumb : "(nothing recorded)", g_last_line);
    FatalFlushAndTerminate(g_report);
}

void FormatAndWrite(Level level, bool mirror_to_errors, bool immediate, bool force_async,
                    const char* format, std::va_list args) {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    if (level < g_level.load(std::memory_order_relaxed)) return;
    // Per-site repeat cap for plain warn/error lines only: milestones
    // (immediate), mirrored lines and emergency writers bypass it, and kInfo
    // is already ring-bounded. Checked before formatting so the suppressed
    // path costs one pointer-keyed slot probe.
    if (level >= Level::kWarn && !mirror_to_errors && !immediate &&
        !WarnSiteAllow(format, static_cast<std::uint32_t>(::GetTickCount64()))) {
        return;
    }
    thread_local bool in_log = false;
    if (in_log) return;
    struct LogGuard {
        bool& flag;
        ~LogGuard() { flag = false; }
    } guard{in_log};
    in_log = true;
    char message[1024];
    std::vsnprintf(message, sizeof(message), format, args);
    char line[1200];
    const unsigned long long ms = g_start == 0 ? 0 : ::GetTickCount64() - g_start;
    static const char* kNames[] = {"D", "I", "W", "E"};
    std::snprintf(line, sizeof(line), "[%7llu.%03llu %s] %s\n", ms / 1000, ms % 1000,
                  kNames[static_cast<int>(level)], message);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::snprintf(g_last_line, sizeof(g_last_line), "%s", message);
        std::size_t recent_len = std::strlen(line);
        if (recent_len > 0 && line[recent_len - 1] == '\n') --recent_len;
        if (recent_len >= sizeof(g_recent_lines[0])) {
            recent_len = sizeof(g_recent_lines[0]) - 1;
        }
        std::memcpy(g_recent_lines[g_recent_next], line, recent_len);
        g_recent_lines[g_recent_next][recent_len] = '\0';
        g_recent_next = (g_recent_next + 1) % kRecentLineCap;
        if (g_recent_count < kRecentLineCap) ++g_recent_count;
    }
    // Never hold recent-log metadata across disk/USB flushes. Once the guest
    // starts (`g_async_mode`), `kDebug` and ordinary `kInfo` enqueue into the
    // 256 KiB RAM ring so `ui-main` and CP threads NEVER block on USB
    // `FlushFileBuffers` (#63). `kWarn`, `kError`, `LogMirroredMessage`, and
    // `LogMilestone` drain queued RAM lines non-blockingly and flush immediately.
    const bool also_errors = mirror_to_errors || level >= Level::kWarn;
    const bool sync_flush = immediate || mirror_to_errors || level >= Level::kWarn;
    if (g_async_mode.load(std::memory_order_acquire) && (!sync_flush || force_async)) {
        ::OutputDebugStringA(line);
        if (g_async_ring.Enqueue(line, std::strlen(line), also_errors)) {
            return;
        }
        // force_async callers (the UI present path) drop a line rather than
        // fall into WriteRaw: a synchronous mirror write once wedged ui-main
        // for 3.6 s behind a stalled USB drive and the 3 s watchdog killed
        // the run (log-8, ph=Present_Diag). Hang survival for those lines is
        // the sampler's stall-time dump, written from its own thread.
        if (force_async) return;
    } else if (g_async_mode.load(std::memory_order_acquire)) {
        DrainAsyncRingNonBlocking(/*halt=*/false);
    }
    WriteRaw(line, also_errors);
}

}  // namespace

bool LogOpen(const std::string& local_state) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Idempotent, and it has to be: wWinMain opens the log before anything that
        // can fail, and the framework view opens it again when the platform enters
        // it. Rotating twice would move the lines written between the two into
        // `loader.prev.log` - exactly the lines a launch that died needs to keep.
        if (g_file >= 0) return true;
    }
    // Perform hostfs operations outside g_mutex so an OpenImpl failure logging
    // via LogF cannot self-deadlock on g_mutex.
    const std::string current = local_state + "\\loader.log";
    const std::string previous = local_state + "\\loader.prev.log";
    (void)hostfs::Unlink(previous);
    (void)hostfs::Rename(current, previous, true);
    // Truncation requires write-data access; do it once, close, then reopen
    // append-only. Separate append-only handles cannot overwrite each other's
    // lines even if their current file positions differ.
    const int reset_file = hostfs::Open(current, hostfs::kWrite | hostfs::kCreate | hostfs::kTruncate);
    if (reset_file >= 0) (void)hostfs::Close(reset_file);
    const int opened_file = reset_file >= 0
        ? hostfs::Open(current, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend) : -1;
    const int opened_telemetry = hostfs::Open(current, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend);

    const std::string errors_current = local_state + "\\errors.log";
    const std::string errors_previous = local_state + "\\errors.prev.log";
    (void)hostfs::Unlink(errors_previous);
    (void)hostfs::Rename(errors_current, errors_previous, true);
    const int reset_errors = hostfs::Open(errors_current, hostfs::kWrite | hostfs::kCreate | hostfs::kTruncate);
    if (reset_errors >= 0) (void)hostfs::Close(reset_errors);
    const int opened_errors = reset_errors >= 0
        ? hostfs::Open(errors_current, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend) : -1;

    // heartbeat.log rotates like the others, but nothing except
    // LogHeartbeatDirect ever writes it: a separate file and handle, so a
    // wedge in loader.log's ring, g_mutex or flush cannot silence it.
    const std::string heartbeat_current = local_state + "\\heartbeat.log";
    const std::string heartbeat_previous = local_state + "\\heartbeat.prev.log";
    (void)hostfs::Unlink(heartbeat_previous);
    (void)hostfs::Rename(heartbeat_current, heartbeat_previous, true);
    const int reset_heartbeat = hostfs::Open(heartbeat_current,
                                             hostfs::kWrite | hostfs::kCreate | hostfs::kTruncate);
    if (reset_heartbeat >= 0) (void)hostfs::Close(reset_heartbeat);
    const int opened_heartbeat = reset_heartbeat >= 0
        ? hostfs::Open(heartbeat_current, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend) : -1;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_file >= 0) {
            if (opened_file >= 0) (void)hostfs::Close(opened_file);
            if (opened_errors >= 0) (void)hostfs::Close(opened_errors);
            if (opened_telemetry >= 0) (void)hostfs::Close(opened_telemetry);
            if (opened_heartbeat >= 0) (void)hostfs::Close(opened_heartbeat);
            return true;
        }
        g_start = ::GetTickCount64();
        g_recent_next = 0;
        g_recent_count = 0;
        g_file = opened_file;
        g_bake_telemetry = opened_telemetry;
        g_errors = opened_errors;
        g_heartbeat = opened_heartbeat;
    }
    if (g_file >= 0) {
        LogMessage(Level::kInfo, "log: LastChance VEH %s", g_veh_source);
    }
    return g_file >= 0;
}

void LogClose() {
    LogSetAsyncMode(false);
    g_async_ring.Stop(/*flush_remaining=*/true);
    const int telemetry = g_bake_telemetry.exchange(-1);
    const int telemetry_mirror = g_bake_mirror.exchange(-1);
    if (telemetry >= 0) (void)hostfs::Close(telemetry);
    if (telemetry_mirror >= 0) (void)hostfs::Close(telemetry_mirror);
    const int heartbeat = g_heartbeat.exchange(-1);
    if (heartbeat >= 0) (void)hostfs::Close(heartbeat);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file >= 0) (void)hostfs::Close(g_file);
    g_file = -1;
    if (g_errors >= 0) (void)hostfs::Close(g_errors);
    g_errors = -1;
    std::lock_guard<std::mutex> mirror(g_mirror_mu);
    if (g_mirror >= 0) (void)hostfs::Close(g_mirror);
    g_mirror = -1;
    if (g_mirror_errors >= 0) (void)hostfs::Close(g_mirror_errors);
    g_mirror_errors = -1;
    if (g_crash >= 0) (void)hostfs::Close(g_crash);
    g_crash = -1;
}

void LogSetGuestCoreMask(std::uint64_t mask) {
    g_guest_core_mask.store(mask, std::memory_order_release);
}

std::uint64_t LogGuestCoreMask() {
    return g_guest_core_mask.load(std::memory_order_acquire);
}

void LogSetMirrorEnabled(bool enabled) {
    g_mirror_enabled.store(enabled, std::memory_order_release);
}

void LogSetAsyncMode(bool enabled) {
    if (enabled) {
        if (g_emergency_halted.load(std::memory_order_acquire)) return;
        g_async_ring.Start(&AsyncWriteBatch, nullptr, &AsyncWorkerInit,
                           bbx::core::AsyncLogRing::kDefaultCapacity,
                           bbx::core::AsyncLogRing::kDefaultFlushIntervalMs);
        g_async_mode.store(true, std::memory_order_release);
    } else {
        g_async_mode.store(false, std::memory_order_release);
        if (!g_emergency_halted.load(std::memory_order_acquire)) {
            g_async_ring.FlushSync();
        }
    }
}

bool LogAsyncMode() {
    return g_async_mode.load(std::memory_order_acquire);
}

void LogIndependentTelemetry(const char* text) {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    char line[1200];
    const auto ms = LogElapsedMs();
    std::snprintf(line, sizeof(line), "[%7llu.%03llu I] %s\n",
        static_cast<unsigned long long>(ms / 1000), static_cast<unsigned long long>(ms % 1000), text);
    ::OutputDebugStringA(line);
    if (g_async_mode.load(std::memory_order_acquire) &&
        g_async_ring.Enqueue(line, std::strlen(line), /*also_errors=*/false)) {
        return;
    }
    WriteAndFlush(g_bake_telemetry.load(), line);
    WriteAndFlush(g_bake_mirror.load(), line);
}

void LogHeartbeatDirect(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    const int handle = g_heartbeat.load(std::memory_order_acquire);
    if (handle < 0) return;
    char line[400];
    const auto ms = LogElapsedMs();
    const int n = std::snprintf(line, sizeof(line), "[%7llu.%03llu I] %s\n",
        static_cast<unsigned long long>(ms / 1000), static_cast<unsigned long long>(ms % 1000), text);
    if (n <= 0) return;
    // Write + flush on this handle only: no g_mutex, no ring, no mirror. The
    // flush is the point - 1 Hz on LocalState from the telemetry thread (never
    // the watchdog, never USB) costs nothing and the last line has to survive
    // the power-cycle that follows a freeze.
    WriteAndFlush(handle, line);
}

void LogSetLevel(Level level) { g_level.store(level, std::memory_order_relaxed); }

void LogVF(Level level, const char* format, std::va_list args) {
    FormatAndWrite(level, /*mirror_to_errors=*/false, /*immediate=*/false,
                   /*force_async=*/false, format, args);
}

void LogMessage(Level level, const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    LogVF(level, format, args);
    va_end(args);
}

void LogMilestone(Level level, const char* format, ...) {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    std::va_list args;
    va_start(args, format);
    FormatAndWrite(level, /*mirror_to_errors=*/false, /*immediate=*/true,
                   /*force_async=*/false, format, args);
    va_end(args);
}

void LogMirroredMessage(Level level, const char* format, ...) {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    std::va_list args;
    va_start(args, format);
    // FormatAndWrite calls WriteRaw -> WriteAndFlush (hostfs::Flush / FlushFileBuffers)
    // on every open local and mirror handle once; avoid a second redundant flush pass.
    FormatAndWrite(level, /*mirror_to_errors=*/true, /*immediate=*/true,
                   /*force_async=*/false, format, args);
    va_end(args);
}

void LogEnqueue(Level level, const char* format, ...) {
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    std::va_list args;
    va_start(args, format);
    // Same content and bookkeeping as LogMirroredMessage (both files via the
    // ring's also_errors flag), but the calling thread never touches disk or
    // USB: ui-main calls this per frame from LogFrameDiag, where a synchronous
    // mirror write wedged the UI for 3.6 s behind a stalled USB drive and the
    // 3 s watchdog killed the run (log-8, ph=Present_Diag, kill t=68.688).
    FormatAndWrite(level, /*mirror_to_errors=*/true, /*immediate=*/true,
                   /*force_async=*/true, format, args);
    va_end(args);
}

void LogEnqueueBlock(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    if (g_async_mode.load(std::memory_order_acquire)) {
        // Enqueue-only twin of LogMirroredBlock (same also_errors=true), no
        // DrainAsyncRingNonBlocking (file I/O) and no WriteRaw fallback: drop
        // on a full ring rather than block the UI present path.
        ::OutputDebugStringA(text);
        (void)g_async_ring.Enqueue(text, std::strlen(text), /*also_errors=*/true);
        return;
    }
    // Pre-async boot window: the mirror is idle this early; keep durability.
    WriteRaw(text, /*also_errors=*/true, /*to_debugger=*/false);
}

void LogMirroredBlock(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    if (g_emergency_halted.load(std::memory_order_acquire)) return;
    if (g_async_mode.load(std::memory_order_acquire)) {
        DrainAsyncRingNonBlocking(/*halt=*/false);
    }
    WriteRaw(text, /*also_errors=*/true, /*to_debugger=*/false);
}

void LogEmergencyHalt() {
    std::uint64_t expected = 0;
    const std::uint64_t now_ms = static_cast<std::uint64_t>(GetTickCount64()) | 1ull;
    (void)g_emergency_started_ms.compare_exchange_strong(expected, now_ms,
                                                         std::memory_order_acq_rel);
    g_emergency_halted.store(true, std::memory_order_release);
}

std::uint64_t LogEmergencyStartedMs() {
    return g_emergency_started_ms.load(std::memory_order_acquire);
}

void LogEmergencyWriteLocal(const char* text) {
    DrainAsyncRingToLocalOnce();
    if (text == nullptr || text[0] == '\0') {
        const int file = g_file.load(std::memory_order_relaxed);
        const int errs = g_errors.load(std::memory_order_relaxed);
        if (file >= 0) (void)hostfs::Flush(file);
        if (errs >= 0) (void)hostfs::Flush(errs);
        return;
    }
    WriteAndFlush(g_file.load(std::memory_order_relaxed), text);
    WriteAndFlush(g_errors.load(std::memory_order_relaxed), text);
}

void LogEmergencyWriteMirror(const char* text) {
    DrainAsyncRingToLocalOnce();
    if (text == nullptr || text[0] == '\0') return;
    const int mirror = g_mirror.load(std::memory_order_relaxed);
    const int mirror_err = g_mirror_errors.load(std::memory_order_relaxed);
    if (mirror < 0 && mirror_err < 0) return;
    std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
    if (!lock.owns_lock()) return;
    WriteAndFlush(mirror, text);
    WriteAndFlush(mirror_err, text);
}

void LogEmergencyWriteCrash(const char* text) {
    DrainAsyncRingToLocalOnce();
    if (text == nullptr || text[0] == '\0') return;
    const int crash_fd = g_crash.load(std::memory_order_relaxed);
    if (crash_fd < 0) return;
    std::unique_lock<std::mutex> lock(g_mirror_mu, std::try_to_lock_t());
    if (!lock.owns_lock()) return;
    WriteAndFlush(crash_fd, text);
}

std::uint64_t LogElapsedMs() {
    return g_start == 0 ? 0 : static_cast<std::uint64_t>(::GetTickCount64() - g_start);
}

void LogLastChance(const char* what, std::uintptr_t address, std::uintptr_t module_base) {
    LogMessage(Level::kError, "last chance: %s at 0x%llx (RVA 0x%llx)", what,
               static_cast<unsigned long long>(address),
               static_cast<unsigned long long>(address - module_base));
}

void LogCrumb(const char* what) {
    // No lock, no allocation: the backend calls this between commands, and a
    // torn crumb is better than a deadlock in the reporter.
    if (what == nullptr) {
        g_crumb[0] = '\0';
        return;
    }
    std::snprintf(g_crumb, sizeof(g_crumb), "%s", what);
}

void LogDeviceRemoved(long reason) {
    g_device_reason = reason;
    g_device_removed = true;
    LogMessage(Level::kError, "d3d12: device removed (reason 0x%lx)%s", reason,
               g_crumb[0] != '\0' ? "" : " ");
}

long LogDeviceReason() { return g_device_reason; }

bool LogMirrorToUsb(const std::string& dump_root) {
    if (dump_root.empty()) return false;
    const std::string dir = hostfs::JoinPath(dump_root, "bbxbox_logs");
    if (!hostfs::MkDir(dir, true)) {
        LogMessage(Level::kWarn, "log mirror: cannot make %s (errno %d)", dir.c_str(),
                   MirrorError());
        return false;
    }
    const std::string live = hostfs::JoinPath(dir, "loader.log");
    const std::string errors_live = hostfs::JoinPath(dir, "errors.log");
    const std::string crash = hostfs::JoinPath(dir, "crash.log");

    bool opened = false;
    int open_err = 0;
    {
        static std::string g_mirror_dir;
        std::lock_guard<std::mutex> lock(g_mirror_mu);
        if (g_mirror >= 0 && g_mirror_dir == dir) {  // already mirroring this folder
            return true;
        }
        if (g_mirror >= 0) {
            (void)hostfs::Close(g_mirror);
            g_mirror = -1;
        }
        if (g_mirror_errors >= 0) {
            (void)hostfs::Close(g_mirror_errors);
            g_mirror_errors = -1;
        }
        if (g_crash >= 0) {
            (void)hostfs::Close(g_crash);
            g_crash = -1;
        }
        g_mirror_dir.clear();
        const int old_telemetry_mirror = g_bake_mirror.exchange(-1);
        if (old_telemetry_mirror >= 0) (void)hostfs::Close(old_telemetry_mirror);
        g_mirror = hostfs::Open(live, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend);
        if (g_mirror >= 0)
            g_bake_mirror = hostfs::Open(live, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend);
        if (g_mirror < 0) {
            open_err = MirrorError();
        } else {
            opened = true;
            g_mirror_dir = dir;
            g_mirror_errors =
                hostfs::Open(errors_live, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend);
            g_crash = hostfs::Open(crash, hostfs::kWrite | hostfs::kCreate | hostfs::kAppend);
            MirrorWrite(g_mirror,
                        "\n=== bbxbox log mirror: written on the console, readable on a PC ===\n");
            (void)hostfs::Flush(g_mirror);
            if (g_mirror_errors >= 0) {
                MirrorWrite(
                    g_mirror_errors,
                    "\n=== bbxbox errors.log mirror: steps, heartbeats, shutdowns, errors ===\n");
                (void)hostfs::Flush(g_mirror_errors);
            }
        }
    }
    if (!opened) {
        LogMessage(Level::kWarn, "log mirror: cannot open %s (errno %d)", live.c_str(), open_err);
        return false;
    }
    LogMessage(Level::kInfo, "log mirror: %s", live.c_str());
    return true;
}

bool LogMirrorActive() {
    std::lock_guard<std::mutex> lock(g_mirror_mu);
    return g_mirror >= 0;
}

void InstallLastChanceLogger() {
    if (g_installed.exchange(true)) return;
    // On Xbox UWP AppContainer, `kernel32.dll` is not loaded — API sets resolve
    // into `kernelbase.dll` / `ntdll.dll`. Probe `kernelbase.dll`, `ntdll.dll`
    // (`RtlAddVectoredExceptionHandler`), `kernel32.dll`, and finally the module
    // owning `VirtualQuery` so `LastChance` ALWAYS registers on retail Xbox OS.
    using AddVectoredFn = PVOID(WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
    AddVectoredFn add_vectored = nullptr;
    const char* source = nullptr;
    struct Candidate {
        const wchar_t* dll;
        const char* proc;
        const char* label;
    };
    static constexpr Candidate kCandidates[] = {
        {L"kernelbase.dll", "AddVectoredExceptionHandler", "installed via kernelbase.dll"},
        {L"ntdll.dll", "RtlAddVectoredExceptionHandler", "installed via ntdll.dll"},
        {L"kernel32.dll", "AddVectoredExceptionHandler", "installed via kernel32.dll"},
    };
    for (const Candidate& c : kCandidates) {
        if (const HMODULE mod = ::GetModuleHandleW(c.dll); mod != nullptr) {
            if (auto fn = reinterpret_cast<AddVectoredFn>(::GetProcAddress(mod, c.proc));
                fn != nullptr) {
                add_vectored = fn;
                source = c.label;
                break;
            }
        }
    }
    if (add_vectored == nullptr) {
        HMODULE vq_mod = nullptr;
        if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(&::VirtualQuery), &vq_mod) &&
            vq_mod != nullptr) {
            add_vectored = reinterpret_cast<AddVectoredFn>(
                ::GetProcAddress(vq_mod, "AddVectoredExceptionHandler"));
            if (add_vectored != nullptr) source = "installed via VirtualQuery module";
        }
    }
    if (add_vectored != nullptr) {
        // Register LAST (First=0) so demand-commit handlers such as
        // win_vm's sec_reserve_veh (registered with First=1) resolve benign
        // SEC_RESERVE page faults before LastChance logs anything.
        const PVOID handle = add_vectored(0, &LastChance);
        std::snprintf(g_veh_source, sizeof(g_veh_source), "%s (%s)", source,
                      handle != nullptr ? "ok" : "returned null");
    } else {
        std::snprintf(g_veh_source, sizeof(g_veh_source), "unavailable");
        LogMessage(Level::kWarn, "log: no vectored exception handler; first-chance faults unseen");
    }
    ::SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* info) -> LONG {
        ReportFault(info, "unhandled");
        FatalFlushAndTerminate(g_report);
    });
    std::set_terminate(&OnTerminate);
    _set_invalid_parameter_handler(
        [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, std::uintptr_t) {
            std::snprintf(g_report, sizeof(g_report),
                          "\n! invalid CRT parameter\n  backend: %s\n  last: %s\n",
                          g_crumb[0] != '\0' ? g_crumb : "(nothing recorded)", g_last_line);
            FatalFlushAndTerminate(g_report);
        });
    _set_purecall_handler([]() {
        std::snprintf(g_report, sizeof(g_report),
                      "\n! pure virtual call\n  backend: %s\n  last: %s\n",
                      g_crumb[0] != '\0' ? g_crumb : "(nothing recorded)", g_last_line);
        FatalFlushAndTerminate(g_report);
    });
    std::signal(SIGABRT, [](int) {
        std::snprintf(g_report, sizeof(g_report),
                      "=== bbxbox abort (SIGABRT) ===\ncrumb: %s\nlast_line: %s\n",
                      g_crumb, g_last_line);
        FatalFlushAndTerminate(g_report);
    });
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::atexit([] { LogFlush(); });
}

const char* LastLine() { return g_last_line; }

std::vector<std::string> LogRecentLines() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<std::string> out;
    out.reserve(g_recent_count);
    const std::size_t start =
        (g_recent_next + kRecentLineCap - g_recent_count) % kRecentLineCap;
    for (std::size_t i = 0; i < g_recent_count; ++i) {
        const std::size_t idx = (start + i) % kRecentLineCap;
        out.emplace_back(g_recent_lines[idx]);
    }
    return out;
}

void LogFlush() {
    if (!g_emergency_halted.load(std::memory_order_acquire)) {
        g_async_ring.FlushSync();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file >= 0) (void)hostfs::Flush(g_file);
    if (g_errors >= 0) (void)hostfs::Flush(g_errors);
    if (g_mirror >= 0 || g_mirror_errors >= 0) {
        std::unique_lock<std::mutex> mirror(g_mirror_mu, std::try_to_lock_t());
        if (mirror.owns_lock()) {
            if (g_mirror >= 0) (void)hostfs::Flush(g_mirror);
            if (g_mirror_errors >= 0) (void)hostfs::Flush(g_mirror_errors);
        }
    }
}

}  // namespace bbx::platform
