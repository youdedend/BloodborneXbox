#include "core/win_vm.h"

#if defined(_WIN32)

#include "core/win_vm_prot.h"
#include "log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <vector>

namespace {

constexpr std::uint64_t kGran = 0x10000;  // the allocation granularity
constexpr std::uint64_t kHostPage = 0x1000;

#if defined(BBX_UWP)
// The two plain calls this file still makes, through the AppContainer's
// entry points: `VirtualProtect` and `VirtualAlloc` are refused here, and they
// are the same request as `VirtualProtectFromApp`/`VirtualAllocFromApp`
// (memoryapi.h, WindowsApp.lib).
inline BOOL VmProtect(void* p, SIZE_T len, DWORD prot, DWORD* old) {
    return ::VirtualProtectFromApp(p, len, prot, old);
}
inline void* VmAlloc(void* at, SIZE_T len, DWORD type, DWORD prot) {
    return ::VirtualAllocFromApp(at, len, type, prot);
}
#else
inline BOOL VmProtect(void* p, SIZE_T len, DWORD prot, DWORD* old) {
    return ::VirtualProtect(p, len, prot, old);
}
inline void* VmAlloc(void* at, SIZE_T len, DWORD type, DWORD prot) {
    return ::VirtualAlloc(at, len, type, prot);
}
#endif

using PFN_VirtualAlloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using PFN_MapViewOfFile3 = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                          MEM_EXTENDED_PARAMETER*, ULONG);
using PFN_UnmapViewOfFile2 = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct Api {
    PFN_VirtualAlloc2 VirtualAlloc2 = nullptr;
    PFN_MapViewOfFile3 MapViewOfFile3 = nullptr;
    PFN_UnmapViewOfFile2 UnmapViewOfFile2 = nullptr;
    bool ok = false;
};

#if defined(BBX_UWP)
// Under BBX_UWP these are the AppContainer's own entry points. Two of the three
// are resolved from kernelbase by name rather than imported, and that is
// deliberate: the SDK's app-partition import library binds
// `MapViewOfFile3FromApp` to the `MapViewOfFile2` symbol, which the port's
// import audit refuses (and rightly - it is the desktop name). The *export*
// `MapViewOfFile3FromApp` exists in the api-set, so asking for it by name gets
// the AppContainer's behaviour without importing the forbidden symbol.
// `GetProcAddress` on an already-loaded module is not a LoadLibrary call and is
// allowed inside the container; `VirtualAlloc2FromApp` is imported normally,
// as `xbox/platform/guest_memory.cpp` and the memory self-test already do.
const Api& api() {
    static const Api a = [] {
        Api r;
        r.VirtualAlloc2 = &::VirtualAlloc2FromApp;
        HMODULE kernel = ::GetModuleHandleW(L"kernelbase.dll");
        if (kernel == nullptr) kernel = ::GetModuleHandleW(L"kernel32.dll");
        if (kernel != nullptr) {
            r.MapViewOfFile3 = reinterpret_cast<PFN_MapViewOfFile3>(
                ::GetProcAddress(kernel, "MapViewOfFile3FromApp"));
            if (r.MapViewOfFile3 == nullptr) {
                r.MapViewOfFile3 = reinterpret_cast<PFN_MapViewOfFile3>(
                    ::GetProcAddress(kernel, "MapViewOfFile3"));
            }
            r.UnmapViewOfFile2 = reinterpret_cast<PFN_UnmapViewOfFile2>(
                ::GetProcAddress(kernel, "UnmapViewOfFile2"));
        }
        r.ok = r.VirtualAlloc2 != nullptr && r.MapViewOfFile3 != nullptr && r.UnmapViewOfFile2 != nullptr;
        if (!r.ok) {
            host_log("win-vm: the AppContainer's view entry points are missing; guest mappings are best effort");
        }
        return r;
    }();
    return a;
}
#else
const Api& api() {
    static const Api a = [] {
        Api r;
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        if (!kb) kb = LoadLibraryW(L"kernelbase.dll");
        if (kb) {
            r.VirtualAlloc2 = reinterpret_cast<PFN_VirtualAlloc2>(GetProcAddress(kb, "VirtualAlloc2"));
            r.MapViewOfFile3 = reinterpret_cast<PFN_MapViewOfFile3>(GetProcAddress(kb, "MapViewOfFile3"));
            r.UnmapViewOfFile2 = reinterpret_cast<PFN_UnmapViewOfFile2>(GetProcAddress(kb, "UnmapViewOfFile2"));
        }
        r.ok = r.VirtualAlloc2 && r.MapViewOfFile3 && r.UnmapViewOfFile2;
        if (!r.ok) host_log("win-vm: VirtualAlloc2/MapViewOfFile3 unavailable; fixed guest addresses are best effort");
        return r;
    }();
    return a;
}
#endif  // BBX_UWP

// Every view this layer made: base -> section, offset, length, ownership, and
// per-subrange tracked protections (BBX_UWP: prevents a sub-range mprotect from
// clobbering unrelated uncommitted 64 KiB chunks in the same SEC_RESERVE view).
struct View {
    HANDLE section = nullptr;
    std::uint64_t offset = 0;
    std::uint64_t len = 0;
    bool owned = false;  // a private section: closed when its last view goes
    WinVmProtMap prots;
};
SRWLOCK g_srw = SRWLOCK_INIT;
thread_local int t_vm_lock_depth = 0;
thread_local WinVmFaultRetryTracker t_fault_retry;

struct LastFaultDiag {
    std::atomic<const char*> reason{nullptr};
    std::atomic<std::uint64_t> addr{0};
    std::atomic<std::uint64_t> rip{0};
    std::atomic<std::uint32_t> retries{0};
    std::atomic<std::uint32_t> access{0};
    std::atomic<std::uint64_t> view_base{0};
    std::atomic<std::uint64_t> view_len{0};
    std::atomic<std::uint64_t> span_lo{0};
    std::atomic<std::uint64_t> span_hi{0};
    std::atomic<std::uint32_t> span_prot{0};
    std::atomic<std::uint32_t> mbi_state{0};
    std::atomic<std::uint32_t> mbi_prot{0};
    std::atomic<std::uint32_t> mbi_alloc_prot{0};
    std::atomic<std::uint64_t> chunk_lo{0};
    std::atomic<std::uint64_t> chunk_hi{0};
    std::atomic<std::uint32_t> commit_err{0};
    std::atomic<std::uint32_t> page_err{0};
    std::atomic<std::uint32_t> prot_err{0};
};
LastFaultDiag g_last_fault;

void record_fault_diag(const char* reason, std::uintptr_t addr, std::uint64_t rip, std::uint32_t retries,
                       ULONG_PTR access, std::uintptr_t vb, std::uint64_t vlen, const WinVmProtSpan& span,
                       const MEMORY_BASIC_INFORMATION& m, std::uint64_t chunk_lo, std::uint64_t chunk_hi,
                       DWORD commit_err, DWORD page_err, DWORD prot_err) {
    g_last_fault.addr.store(static_cast<std::uint64_t>(addr), std::memory_order_relaxed);
    g_last_fault.rip.store(rip, std::memory_order_relaxed);
    g_last_fault.retries.store(retries, std::memory_order_relaxed);
    g_last_fault.access.store(static_cast<std::uint32_t>(access), std::memory_order_relaxed);
    g_last_fault.view_base.store(static_cast<std::uint64_t>(vb), std::memory_order_relaxed);
    g_last_fault.view_len.store(vlen, std::memory_order_relaxed);
    g_last_fault.span_lo.store(span.lo, std::memory_order_relaxed);
    g_last_fault.span_hi.store(span.hi, std::memory_order_relaxed);
    g_last_fault.span_prot.store(span.prot, std::memory_order_relaxed);
    g_last_fault.mbi_state.store(static_cast<std::uint32_t>(m.State), std::memory_order_relaxed);
    g_last_fault.mbi_prot.store(static_cast<std::uint32_t>(m.Protect), std::memory_order_relaxed);
    g_last_fault.mbi_alloc_prot.store(static_cast<std::uint32_t>(m.AllocationProtect), std::memory_order_relaxed);
    g_last_fault.chunk_lo.store(chunk_lo, std::memory_order_relaxed);
    g_last_fault.chunk_hi.store(chunk_hi, std::memory_order_relaxed);
    g_last_fault.commit_err.store(static_cast<std::uint32_t>(commit_err), std::memory_order_relaxed);
    g_last_fault.page_err.store(static_cast<std::uint32_t>(page_err), std::memory_order_relaxed);
    g_last_fault.prot_err.store(static_cast<std::uint32_t>(prot_err), std::memory_order_relaxed);
    g_last_fault.reason.store(reason, std::memory_order_release);
}

struct ExclusiveLock {
    ExclusiveLock() {
        AcquireSRWLockExclusive(&g_srw);
        ++t_vm_lock_depth;
    }
    ~ExclusiveLock() {
        --t_vm_lock_depth;
        ReleaseSRWLockExclusive(&g_srw);
    }
    ExclusiveLock(const ExclusiveLock&) = delete;
    ExclusiveLock& operator=(const ExclusiveLock&) = delete;
};

struct SharedLock {
    SharedLock() { AcquireSRWLockShared(&g_srw); }
    ~SharedLock() { ReleaseSRWLockShared(&g_srw); }
    SharedLock(const SharedLock&) = delete;
    SharedLock& operator=(const SharedLock&) = delete;
};

std::map<std::uintptr_t, View> g_views;
std::vector<std::pair<std::uint64_t, std::uint64_t>> g_reserved_windows;

LONG CALLBACK sec_reserve_veh(EXCEPTION_POINTERS* ep) {
    if (ep == nullptr || ep->ExceptionRecord == nullptr ||
        ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        ep->ExceptionRecord->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const ULONG_PTR access = ep->ExceptionRecord->ExceptionInformation[0];
    const std::uintptr_t addr = static_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
    const std::uint64_t rip =
        ep->ContextRecord != nullptr
            ? static_cast<std::uint64_t>(ep->ContextRecord->Rip)
            : static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionAddress));
    MEMORY_BASIC_INFORMATION empty_m{};
    WinVmProtSpan span{};
    if (access == 8) return EXCEPTION_CONTINUE_SEARCH;  // never treat DEP/execute as demand-commit
    // Never deadlock if a fault occurs on the same thread already holding g_srw exclusively.
    if (t_vm_lock_depth > 0) {
        record_fault_diag("vm_lock_reentrant", addr, rip, 0, access, 0, 0, span, empty_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Lock-free per-thread consecutive retry cap (max 2 retries at the same
    // (rip, addr)): on the 3rd consecutive fault at the same instruction and
    // address, break out immediately so a stuck fault never turns into a
    // kernel page-fault storm that freezes Xbox OS.
    if (t_fault_retry.would_exceed(rip, static_cast<std::uint64_t>(addr))) {
        (void)t_fault_retry.allow_retry(rip, static_cast<std::uint64_t>(addr));
        std::uintptr_t diag_vb = 0;
        std::uint64_t diag_vlen = 0;
        if (TryAcquireSRWLockShared(&g_srw)) {
            auto it = g_views.upper_bound(addr);
            if (it != g_views.begin()) {
                --it;
                if (addr >= it->first && addr - it->first < it->second.len) {
                    diag_vb = it->first;
                    diag_vlen = it->second.len;
                    (void)it->second.prots.lookup(static_cast<std::uint64_t>(addr), &span);
                }
            }
            ReleaseSRWLockShared(&g_srw);
        }
        MEMORY_BASIC_INFORMATION diag_m{};
        (void)VirtualQuery(reinterpret_cast<void*>(addr), &diag_m, sizeof(diag_m));
        record_fault_diag("retry_cap_exceeded", addr, rip, t_fault_retry.consecutive, access, diag_vb, diag_vlen,
                          span, diag_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    std::uintptr_t vb = 0;
    std::uint64_t vlen = 0;
    bool found = false;
    bool span_found = false;
    {
        // Block on shared lock so concurrent guest threads faulting while
        // another thread maps/unmaps wait cleanly instead of crashing with AV.
        SharedLock lk;
        auto it = g_views.upper_bound(addr);
        if (it != g_views.begin()) {
            --it;
            if (addr >= it->first && addr - it->first < it->second.len) {
                vb = it->first;
                vlen = it->second.len;
                span_found = it->second.prots.lookup(static_cast<std::uint64_t>(addr), &span);
                found = true;
            }
        }
    }
    if (!found) {
        record_fault_diag("not_in_view", addr, rip, 0, access, 0, 0, span, empty_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!span_found) {
        record_fault_diag("missing_prot_span", addr, rip, 0, access, vb, vlen, span, empty_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD vprot = static_cast<DWORD>(span.prot);
    if (vprot == PAGE_NOACCESS) {
        record_fault_diag("span_noaccess", addr, rip, 0, access, vb, vlen, span, empty_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    auto page_allows = [access](DWORD prot) {
        if ((prot & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        const DWORD base = prot & 0xffu;
        if (access == 1) {
            return base == PAGE_READWRITE || base == PAGE_WRITECOPY || base == PAGE_EXECUTE_READWRITE ||  // xbox-audit-ignore: protection constant compared, never requested
                   base == PAGE_EXECUTE_WRITECOPY;
        }
        return base == PAGE_READONLY || base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
               base == PAGE_EXECUTE_READ || base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;  // xbox-audit-ignore: protection constant compared, never requested
    };
    if (!page_allows(vprot)) {
        record_fault_diag("span_prot_denied", addr, rip, 0, access, vb, vlen, span, empty_m, 0, 0, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    auto continue_with_cap = [&](const MEMORY_BASIC_INFORMATION& mbi, std::uint64_t clo,
                                 std::uint64_t chi) -> LONG {
        if (!t_fault_retry.allow_retry(rip, static_cast<std::uint64_t>(addr))) {
            record_fault_diag("retry_cap_exceeded", addr, rip, t_fault_retry.consecutive, access, vb, vlen, span,
                              mbi, clo, chi, 0, 0, 0);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    };

    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<void*>(addr), &m, sizeof(m))) {
        record_fault_diag("vq_failed", addr, rip, 0, access, vb, vlen, span, empty_m, 0, 0, GetLastError(), 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const std::uintptr_t page_lo = addr & ~static_cast<std::uintptr_t>(kHostPage - 1);
    if (m.State == MEM_RESERVE) {
        const std::uint64_t m_lo = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(m.BaseAddress));
        const std::uint64_t m_hi = m_lo + static_cast<std::uint64_t>(m.RegionSize);
        const WinVmRange win = win_vm_compute_commit_window(
            static_cast<std::uint64_t>(addr), static_cast<std::uint64_t>(vb),
            static_cast<std::uint64_t>(vb) + vlen, span.lo, span.hi, m_lo, m_hi, kGran, kHostPage);
        DWORD commit_err = 0;
        if (win.len() > 0) {
            if (api().VirtualAlloc2(GetCurrentProcess(),
                                    reinterpret_cast<void*>(static_cast<std::uintptr_t>(win.lo)),
                                    static_cast<SIZE_T>(win.len()), MEM_COMMIT, vprot, nullptr, 0) != nullptr) {
                return continue_with_cap(m, win.lo, win.hi);
            }
            commit_err = GetLastError();
        }
        // Fallback: if the 64 KiB chunk commit failed (partial boundary conflict
        // or tight memory), commit just the faulting 4 KiB host page.
        DWORD page_err = 0;
        if (win.len() != kHostPage) {
            if (api().VirtualAlloc2(GetCurrentProcess(), reinterpret_cast<void*>(page_lo),
                                    static_cast<SIZE_T>(kHostPage), MEM_COMMIT, vprot, nullptr, 0) != nullptr) {
                return continue_with_cap(m, page_lo, page_lo + kHostPage);
            }
            page_err = GetLastError();
        }
        // Re-check in case another thread committed the same page concurrently.
        MEMORY_BASIC_INFORMATION m2{};
        if (VirtualQuery(reinterpret_cast<void*>(addr), &m2, sizeof(m2)) && m2.State == MEM_COMMIT &&
            page_allows(m2.Protect)) {
            return continue_with_cap(m2, page_lo, page_lo + kHostPage);
        }
        record_fault_diag("commit_failed", addr, rip, t_fault_retry.consecutive, access, vb, vlen, span, m, win.lo,
                          win.hi, commit_err, page_err, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (m.State == MEM_COMMIT) {
        if (page_allows(m.Protect)) {
            // Another thread already committed this page between the fault and our lock.
            return continue_with_cap(m, page_lo, page_lo + kHostPage);
        }
#if defined(BBX_UWP)
        // write_watch is disabled under BBX_UWP, so View::prots is the sole
        // authoritative protection record. Heal any stale committed PTE left by
        // a race between sec_reserve_veh committing under an older stricter prot
        // and a concurrent sceKernelMprotect upgrading the span to vprot, but
        // never silently swallow PAGE_GUARD faults or unchanged protections.
        if ((m.Protect & PAGE_GUARD) != 0) {
            record_fault_diag("committed_guard_page", addr, rip, t_fault_retry.consecutive, access, vb, vlen, span,
                              m, page_lo, page_lo + kHostPage, 0, 0, 0);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        DWORD old = 0;
        if (VmProtect(reinterpret_cast<void*>(page_lo), static_cast<SIZE_T>(kHostPage), vprot, &old)) {
            MEMORY_BASIC_INFORMATION m2{};
            if (VirtualQuery(reinterpret_cast<void*>(addr), &m2, sizeof(m2)) && m2.State == MEM_COMMIT &&
                page_allows(m2.Protect)) {
                return continue_with_cap(m2, page_lo, page_lo + kHostPage);
            }
            record_fault_diag("committed_prot_unchanged", addr, rip, t_fault_retry.consecutive, access, vb, vlen,
                              span, m2, page_lo, page_lo + kHostPage, 0, 0, 0);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        record_fault_diag("committed_prot_upgrade_failed", addr, rip, t_fault_retry.consecutive, access, vb, vlen,
                          span, m, page_lo, page_lo + kHostPage, 0, 0, GetLastError());
        return EXCEPTION_CONTINUE_SEARCH;
#else
        record_fault_diag("committed_prot_denied", addr, rip, t_fault_retry.consecutive, access, vb, vlen, span, m,
                          page_lo, page_lo + kHostPage, 0, 0, 0);
        return EXCEPTION_CONTINUE_SEARCH;
#endif
    }
    record_fault_diag("unexpected_mbi_state", addr, rip, t_fault_retry.consecutive, access, vb, vlen, span, m, 0, 0,
                      0, 0, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ensure_commit_veh() {
    static std::once_flag once;
    std::call_once(once, []() {
        using PFN_AddVeh = PVOID(WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
        PFN_AddVeh add_veh = nullptr;
        if (HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll")) {
            add_veh = reinterpret_cast<PFN_AddVeh>(::GetProcAddress(k32, "AddVectoredExceptionHandler"));
        }
        if (add_veh == nullptr) {
            if (HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll")) {
                add_veh = reinterpret_cast<PFN_AddVeh>(::GetProcAddress(kb, "AddVectoredExceptionHandler"));
            }
        }
        if (add_veh != nullptr) {
            PVOID h = add_veh(1, sec_reserve_veh);
            host_log("win-vm: SEC_RESERVE demand-commit VEH %s", h ? "installed" : "failed");
        } else {
            host_log("win-vm: AddVectoredExceptionHandler unavailable; large SEC_RESERVE views may fault");
        }
    });
}

#if defined(BBX_UWP)
// Strict AppContainer W^X: never pass PAGE_EXECUTE_READWRITE to FromApp VM calls.
inline DWORD sanitize_prot(DWORD prot) {
    if (prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY) {  // xbox-audit-ignore: this is the W^X sanitiser that strips RWX
        return PAGE_EXECUTE_READ;
    }
    return prot;
}
inline bool is_exec_prot(DWORD prot) {
    return prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ ||
           prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;  // xbox-audit-ignore: protection classification, never a request
}
#else
inline DWORD sanitize_prot(DWORD prot) { return prot; }
#endif

bool aligned(std::uint64_t v) { return (v & (kGran - 1)) == 0; }

const char* state_name(DWORD s) {
    return s == MEM_FREE ? "free" : s == MEM_RESERVE ? "reserved" : s == MEM_COMMIT ? "committed" : "?";
}

bool is_placeholder(const MEMORY_BASIC_INFORMATION& m) {
    return m.State == MEM_RESERVE && m.Type == MEM_PRIVATE;
}

int section_users_locked(HANDLE s) {
    int n = 0;
    for (const auto& [b, v] : g_views) n += v.section == s;
    return n;
}

// Makes [at, at+len) exactly one placeholder: our own views there are
// unmapped first when `replace`, foreign memory fails. Caller holds g_mu.
bool carve_locked(std::uintptr_t at, std::uint64_t len, bool replace);

// Unmaps [at, at+len) of one view [vb, vb+v.len): the whole view when it
// covers it, otherwise the view whole and the kept parts again, with their
// protections. Caller holds g_mu.
bool unmap_view_part_locked(std::uintptr_t vb, const View& v, std::uintptr_t at, std::uint64_t len) {
    const std::uintptr_t lo = at > vb ? at : vb;
    const std::uintptr_t hi = (at + len) < (vb + v.len) ? (at + len) : (vb + v.len);
    if (lo >= hi) return true;
    const bool whole = lo == vb && hi == vb + v.len;
    if (!whole && (!aligned(lo) || !aligned(hi))) {
        host_log("win-vm: partial unmap [%p,%p) of the view at %p is not 64 KiB aligned; it stays mapped",
                 reinterpret_cast<void*>(lo), reinterpret_cast<void*>(hi), reinterpret_cast<void*>(vb));
        return false;
    }
    struct Part {
        std::uintptr_t base;
        std::uint64_t len;
        DWORD protect;
        bool committed;
    };
    std::vector<Part> kept;
    if (!whole) {
        const std::uintptr_t ranges[2][2] = {{vb, lo}, {hi, vb + v.len}};
        for (const auto& r : ranges) {
            for (std::uintptr_t p = r[0]; p < r[1];) {
                MEMORY_BASIC_INFORMATION m{};
                if (!VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m))) break;
                const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(m.BaseAddress) + m.RegionSize;
                const std::uintptr_t e = end < r[1] ? end : r[1];
                kept.push_back({p, e - p, m.Protect ? m.Protect : PAGE_READWRITE, m.State == MEM_COMMIT});
                p = e;
            }
        }
    }
    const View copy = v;
    if (!api().UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<void*>(vb), MEM_PRESERVE_PLACEHOLDER)) {
        host_log("win-vm: UnmapViewOfFile2 %p: error %lu", reinterpret_cast<void*>(vb), GetLastError());
        return false;
    }
    g_views.erase(vb);
    // The kept parts come back as their own views. Parts that only differ in
    // protection are remapped as one run per 64 KiB-aligned piece.
    std::uintptr_t run_base = 0;
    std::uint64_t run_len = 0;
    auto flush = [&]() {
        if (!run_len) return;
        if (!(run_base == vb && run_len == copy.len)) {
            VirtualFree(reinterpret_cast<void*>(run_base), run_len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        }
#if defined(BBX_UWP)
        // AppContainer enforces W^X and our dmem/private sections are created
        // with PAGE_READWRITE | SEC_RESERVE (not executable), so remapping kept
        // slices with PAGE_EXECUTE_READWRITE always fails with ERROR_ACCESS_DENIED.
        constexpr DWORD kRemapProt = PAGE_READWRITE;
#else
        constexpr DWORD kRemapProt = PAGE_EXECUTE_READWRITE;  // xbox-audit-ignore: desktop-only arm, not compiled under BBX_UWP
#endif
        void* p = api().MapViewOfFile3(copy.section, GetCurrentProcess(), reinterpret_cast<void*>(run_base),
                                       copy.offset + (run_base - vb), run_len, MEM_REPLACE_PLACEHOLDER,
                                       kRemapProt, nullptr, 0);
        if (!p) {
            host_log("win-vm: remapping the kept part at %p (0x%llx) failed: error %lu",
                     reinterpret_cast<void*>(run_base), static_cast<unsigned long long>(run_len), GetLastError());
        } else {
            g_views[run_base] = View{
                copy.section,
                copy.offset + (run_base - vb),
                run_len,
                copy.owned,
                copy.prots.slice(static_cast<std::uint64_t>(run_base), run_len, PAGE_READWRITE),
            };
            for (const Part& k : kept) {
                if (!k.committed) continue;
                const DWORD target_prot = sanitize_prot(k.protect);
                if (k.base >= run_base && k.base < run_base + run_len && target_prot != kRemapProt) {
                    DWORD old = 0;
                    VmProtect(reinterpret_cast<void*>(k.base), k.len, target_prot, &old);
                }
            }
        }
        run_len = 0;
    };
    for (const Part& k : kept) {
        if (run_len && run_base + run_len == k.base) {
            run_len += k.len;
        } else {
            flush();
            run_base = k.base;
            run_len = k.len;
        }
    }
    flush();
    if (copy.owned && section_users_locked(copy.section) == 0) CloseHandle(copy.section);
    return true;
}

bool unmap_locked(std::uintptr_t at, std::uint64_t len) {
    bool ok = true;
    for (;;) {
        bool any = false;
        for (const auto& [vb, v] : g_views) {
            if (vb < at + len && vb + v.len > at) {
                ok = unmap_view_part_locked(vb, v, at, len) && ok;
                any = true;
                break;  // g_views changed
            }
        }
        if (!any) break;
        if (!ok) break;
    }
    return ok;
}

bool carve_locked(std::uintptr_t at, std::uint64_t len, bool replace) {
    if (!aligned(at) || !aligned(len)) {
        host_log("win-vm: [%p, +0x%llx) is not 64 KiB aligned", reinterpret_cast<void*>(at),
                 static_cast<unsigned long long>(len));
        return false;
    }
    if (replace && !unmap_locked(at, len)) return false;
    // Free memory in the range (a guest hint outside the reserved windows,
    // as Linux's MAP_FIXED_NOREPLACE would take) becomes placeholder first.
    for (std::uintptr_t p = at; p < at + len;) {
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m))) return false;
        const auto base = reinterpret_cast<std::uintptr_t>(m.BaseAddress);
        const std::uintptr_t end = base + m.RegionSize;
        if (m.State == MEM_FREE) {
            const std::uintptr_t lo = p, hi = end < at + len ? end : at + len;
            if (!api().VirtualAlloc2(GetCurrentProcess(), reinterpret_cast<void*>(lo), hi - lo,
                                     MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)) {
                host_log("win-vm: reserving free [%p, +0x%llx) as a placeholder: error %lu", reinterpret_cast<void*>(lo),
                         static_cast<unsigned long long>(hi - lo), GetLastError());
                return false;
            }
        }
        p = end;
    }
    // Everything in the range must now be placeholder.
    std::uintptr_t first = 0, last_end = 0;
    int regions = 0;
    for (std::uintptr_t p = at; p < at + len;) {
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m))) return false;
        if (!is_placeholder(m)) {
            host_log("win-vm: %p is %s memory (type 0x%lx), not a placeholder; the guest range [%p, +0x%llx) is taken",
                     reinterpret_cast<void*>(p), state_name(m.State), m.Type, reinterpret_cast<void*>(at),
                     static_cast<unsigned long long>(len));
            return false;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(m.BaseAddress);
        if (!regions) first = base;
        last_end = base + m.RegionSize;
        ++regions;
        p = last_end;
    }
    if (regions > 1 &&
        !VirtualFree(reinterpret_cast<void*>(first), last_end - first, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
        host_log("win-vm: coalescing %d placeholders at %p: error %lu", regions, reinterpret_cast<void*>(first),
                 GetLastError());
        return false;
    }
    if (first != at || last_end != at + len) {
        if (!VirtualFree(reinterpret_cast<void*>(at), len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            host_log("win-vm: splitting the placeholder at %p (0x%llx): error %lu", reinterpret_cast<void*>(at),
                     static_cast<unsigned long long>(len), GetLastError());
            return false;
        }
    }
    return true;
}

// A fresh placeholder of len below limit, anywhere; its base a multiple of
// `align` where that is above the granularity.
void* place_anywhere_locked(std::uint64_t len, std::uint64_t limit, std::uint64_t align = 0) {
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<void*>(static_cast<std::uintptr_t>(limit));
    if (align > kGran) req.Alignment = static_cast<SIZE_T>(align);
    MEM_EXTENDED_PARAMETER ep{};
    ep.Type = MemExtendedParameterAddressRequirements;
    ep.Pointer = &req;
    void* p = api().VirtualAlloc2(GetCurrentProcess(), nullptr, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                  PAGE_NOACCESS, &ep, 1);
    if (!p) {
        p = api().VirtualAlloc2(GetCurrentProcess(), nullptr, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                PAGE_NOACCESS, nullptr, 0);
        if (p && reinterpret_cast<std::uintptr_t>(p) + len > limit) {
            host_log("win-vm: a placeholder landed above the guest's address limit (%p)", p);
        }
    }
    if (p && align > kGran && (reinterpret_cast<std::uintptr_t>(p) & (align - 1)) != 0) {
        host_log("win-vm: a placeholder of 0x%llx at %p is not 0x%llx-aligned", static_cast<unsigned long long>(len), p,
                 static_cast<unsigned long long>(align));
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    return p;
}

}  // namespace

bool win_vm_available() { return api().ok; }

bool win_vm_reserve(std::uint64_t base, std::uint64_t len) {
    if (!api().ok) return false;
    {
        SharedLock lk;
        for (const auto& r : g_reserved_windows) {
            if (base >= r.first && len <= r.second && base - r.first <= r.second - len) {
                MEMORY_BASIC_INFORMATION m{};
                if (VirtualQuery(reinterpret_cast<void*>(static_cast<std::uintptr_t>(base)), &m, sizeof(m)) &&
                    m.State != MEM_FREE) {
                    return true;
                }
            }
        }
    }
    void* p = api().VirtualAlloc2(GetCurrentProcess(), reinterpret_cast<void*>(static_cast<std::uintptr_t>(base)),
                                  len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    if (!p) {
        MEMORY_BASIC_INFORMATION m{};
        VirtualQuery(reinterpret_cast<void*>(static_cast<std::uintptr_t>(base)), &m, sizeof(m));
        host_log("win-vm: reserving [0x%llx, +0x%llx) failed: error %lu (there: %s, base %p, 0x%llx)",
                 static_cast<unsigned long long>(base), static_cast<unsigned long long>(len), GetLastError(),
                 state_name(m.State), m.AllocationBase, static_cast<unsigned long long>(m.RegionSize));
        return false;
    }
    {
        ExclusiveLock lk;
        g_reserved_windows.emplace_back(base, len);
    }
    return true;
}

static void* win_vm_map_impl(void* section, void* at, std::uint64_t len, std::uint64_t offset, unsigned long protect,
                             WinVmPlace place, std::uint64_t limit, std::uint64_t align, bool owned) {
    if (!len || !aligned(offset)) {
        host_log("win-vm: view offset 0x%llx is not 64 KiB aligned", static_cast<unsigned long long>(offset));
        return nullptr;
    }
#if defined(BBX_UWP)
    // api().ok is true by construction here: the AppContainer's three entry
    // points are always present, and MapViewOfFileEx is not callable at all.
    if (!api().ok) return nullptr;
#else
    if (!api().ok) {  // best effort: MapViewOfFileEx at the hint
        if (place == WinVmPlace::Anywhere && align > kGran) return nullptr;
        return MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, static_cast<DWORD>(offset >> 32),
                               static_cast<DWORD>(offset), len, place == WinVmPlace::Anywhere ? nullptr : at);
    }
#endif
    ExclusiveLock lk;
    std::uintptr_t base;
    if (place == WinVmPlace::Anywhere) {
        void* p = place_anywhere_locked(len, limit, align);
        if (!p) return nullptr;
        base = reinterpret_cast<std::uintptr_t>(p);
    } else {
        base = reinterpret_cast<std::uintptr_t>(at);
        if (!carve_locked(base, len, place == WinVmPlace::Exact)) return nullptr;
    }
    // Views take a writable maximum protection when mapping NOACCESS or READONLY
    // so a later sceKernelMprotect(..., CPU_READ|CPU_WRITE) or SEC_RESERVE
    // demand-commit is never rejected with ERROR_ACCESS_DENIED on a read-only VAD.
    const DWORD clean_prot = sanitize_prot(static_cast<DWORD>(protect));
    DWORD tracked_prot = clean_prot;
    DWORD view_prot = (clean_prot == PAGE_NOACCESS || clean_prot == PAGE_READONLY)
                          ? PAGE_READWRITE
                          : clean_prot;
    void* p = api().MapViewOfFile3(section, GetCurrentProcess(), reinterpret_cast<void*>(base), offset, len,
                                   MEM_REPLACE_PLACEHOLDER, view_prot, nullptr, 0);
    if (!p && clean_prot == PAGE_READONLY && GetLastError() == ERROR_ACCESS_DENIED) {
        view_prot = PAGE_READONLY;
        p = api().MapViewOfFile3(section, GetCurrentProcess(), reinterpret_cast<void*>(base), offset, len,
                                 MEM_REPLACE_PLACEHOLDER, view_prot, nullptr, 0);
    }
#if defined(BBX_UWP)
    // Our UWP direct-memory and private sections are created with
    // PAGE_READWRITE | SEC_RESERVE (non-executable under W^X), so an RX view
    // request against a data section returns ERROR_ACCESS_DENIED; fall back to
    // PAGE_READWRITE rather than failing the guest mapping.
    if (!p && is_exec_prot(view_prot) && GetLastError() == ERROR_ACCESS_DENIED) {
        view_prot = PAGE_READWRITE;
        tracked_prot = PAGE_READWRITE;
        p = api().MapViewOfFile3(section, GetCurrentProcess(), reinterpret_cast<void*>(base), offset, len,
                                 MEM_REPLACE_PLACEHOLDER, view_prot, nullptr, 0);
    }
#endif
    if (!p) {
        host_log("win-vm: MapViewOfFile3 at %p offset 0x%llx len 0x%llx prot 0x%lx: error %lu",
                 reinterpret_cast<void*>(base), static_cast<unsigned long long>(offset),
                 static_cast<unsigned long long>(len), static_cast<unsigned long>(view_prot), GetLastError());
        if (place == WinVmPlace::Anywhere) VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
        return nullptr;
    }
    ensure_commit_veh();
    // Under BBX_UWP, SEC_RESERVE views are demand-committed in 64 KiB chunks by
    // sec_reserve_veh on first access so unused guest memory never counts
    // against the console's 5,120 MiB Game Mode cap. Only protect pages that
    // are already committed (e.g. an alias view of committed direct memory).
    if (tracked_prot != view_prot) {
        const std::uintptr_t end = base + static_cast<std::uintptr_t>(len);
        for (std::uintptr_t cur = base; cur < end;) {
            MEMORY_BASIC_INFORMATION m{};
            if (!VirtualQuery(reinterpret_cast<void*>(cur), &m, sizeof(m))) break;
            const std::uintptr_t region_end = reinterpret_cast<std::uintptr_t>(m.BaseAddress) + m.RegionSize;
            const std::uintptr_t seg_end = region_end < end ? region_end : end;
            if (m.State == MEM_COMMIT) {
                DWORD old = 0;
                VmProtect(reinterpret_cast<void*>(cur), static_cast<SIZE_T>(seg_end - cur), tracked_prot, &old);
            }
            cur = seg_end;
        }
    }
    g_views[base] = View{section, offset, len, owned,
                         WinVmProtMap(static_cast<std::uint64_t>(base), len, static_cast<std::uint32_t>(tracked_prot))};
    return p;
}

void* win_vm_map(void* section, void* at, std::uint64_t len, std::uint64_t offset, unsigned long protect,
                 WinVmPlace place, std::uint64_t limit, std::uint64_t align) {
    return win_vm_map_impl(section, at, len, offset, protect, place, limit, align, false);
}

void* win_vm_alloc(void* at, std::uint64_t len, unsigned long protect, WinVmPlace place, std::uint64_t limit) {
    const DWORD clean_prot = sanitize_prot(static_cast<DWORD>(protect));
    if (!api().ok) {
        return VmAlloc(place == WinVmPlace::Anywhere ? nullptr : at, len, MEM_RESERVE | MEM_COMMIT, clean_prot);
    }
#if defined(BBX_UWP)
    // AppContainer: the FromApp call, and no RWX (a guest mapping that wants
    // execute is split by the arena's ledger). SEC_RESERVE keeps the section
    // from charging its whole size against the title's 5,120 MiB.
    HANDLE s = CreateFileMappingFromApp(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                        static_cast<ULONG64>(len), nullptr);
#else
    HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, static_cast<DWORD>(len >> 32),  // xbox-audit-ignore: desktop-only arm, not compiled under BBX_UWP
                                  static_cast<DWORD>(len), nullptr);
#endif
    if (!s) {
        host_log("win-vm: private section of 0x%llx failed: error %lu", static_cast<unsigned long long>(len),
                 GetLastError());
        return nullptr;
    }
    void* p = win_vm_map_impl(s, at, len, 0, clean_prot, place, limit, kGran, true);
    if (!p) {
        CloseHandle(s);
        return nullptr;
    }
    return p;
}

void* win_vm_commit(void* at, std::uint64_t len, unsigned long protect, std::uint64_t limit) {
    const DWORD clean_prot = sanitize_prot(static_cast<DWORD>(protect));
    if (!api().ok) return VmAlloc(at, len, MEM_RESERVE | MEM_COMMIT, clean_prot);
    ExclusiveLock lk;
    if (at) {
        if (!carve_locked(reinterpret_cast<std::uintptr_t>(at), len, true)) return nullptr;
    } else {
        at = place_anywhere_locked(len, limit);
        if (!at) return nullptr;
    }
    void* p = api().VirtualAlloc2(GetCurrentProcess(), at, len, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                                  clean_prot, nullptr, 0);
    if (!p) host_log("win-vm: committing %p (0x%llx): error %lu", at, static_cast<unsigned long long>(len), GetLastError());
    return p;
}

void* win_vm_place(void* at, std::uint64_t len, WinVmPlace place, std::uint64_t limit) {
    if (!api().ok) return VmAlloc(place == WinVmPlace::Anywhere ? nullptr : at, len, MEM_RESERVE, PAGE_NOACCESS);
    ExclusiveLock lk;
    if (place == WinVmPlace::Anywhere) return place_anywhere_locked(len, limit);
    return carve_locked(reinterpret_cast<std::uintptr_t>(at), len, place == WinVmPlace::Exact) ? at : nullptr;
}

void win_vm_dump_views() {
    SharedLock lk;
    int overlaps = 0;
    for (const auto& [b, v] : g_views) {
        host_log("win-vm view: base 0x%llx len 0x%llx section %p offset 0x%llx%s", static_cast<unsigned long long>(b),
                 static_cast<unsigned long long>(v.len), v.section, static_cast<unsigned long long>(v.offset),
                 v.owned ? " (private)" : "");
        for (const auto& [b2, v2] : g_views) {
            if (b2 <= b || v2.section != v.section) continue;
            if (v.offset < v2.offset + v2.len && v2.offset < v.offset + v.len) {
                ++overlaps;
                host_log("win-vm ALIAS: views at 0x%llx and 0x%llx share section offsets [0x%llx, 0x%llx)",
                         static_cast<unsigned long long>(b), static_cast<unsigned long long>(b2),
                         static_cast<unsigned long long>(v.offset > v2.offset ? v.offset : v2.offset),
                         static_cast<unsigned long long>((v.offset + v.len) < (v2.offset + v2.len) ? v.offset + v.len
                                                                                                    : v2.offset + v2.len));
            }
        }
    }
    host_log("win-vm: %zu views, %d overlapping pairs", g_views.size(), overlaps);
}

bool win_vm_unmap(void* at, std::uint64_t len) {
#if defined(BBX_UWP)
    if (at == nullptr) return false;
    ExclusiveLock lk;
    return unmap_locked(reinterpret_cast<std::uintptr_t>(at), len);
#else
    if (!api().ok) {
        MEMORY_BASIC_INFORMATION m{};
        VirtualQuery(at, &m, sizeof(m));
        return m.Type == MEM_MAPPED ? UnmapViewOfFile(at) != 0 : VirtualFree(at, 0, MEM_RELEASE) != 0;
    }
    ExclusiveLock lk;
    return unmap_locked(reinterpret_cast<std::uintptr_t>(at), len);
#endif
}

void win_vm_set_view_prot(void* at, std::uint64_t len, unsigned long protect) {
    if (at == nullptr || len == 0) return;
    const std::uint64_t lo = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(at));
    const std::uint64_t hi = (len > UINT64_MAX - lo) ? UINT64_MAX : (lo + len);
    const DWORD clean_prot = sanitize_prot(static_cast<DWORD>(protect));
#if defined(BBX_UWP)
    // Data sections are PAGE_READWRITE | SEC_RESERVE, so demand-commit uses
    // PAGE_READWRITE rather than execute protections while keeping PAGE_NOACCESS
    // and PAGE_READONLY exact on the target sub-range only.
    const DWORD tracked_prot = (clean_prot != PAGE_NOACCESS && is_exec_prot(clean_prot))
                                   ? PAGE_READWRITE
                                   : clean_prot;
#else
    const DWORD tracked_prot = clean_prot;
#endif
    ExclusiveLock lk;
    for (auto& [vb, v] : g_views) {
        const std::uint64_t vlo = static_cast<std::uint64_t>(vb);
        const std::uint64_t vhi = vlo + v.len;
        if (vhi <= lo) continue;
        if (vlo >= hi) break;
        v.prots.set_range(lo, hi, static_cast<std::uint32_t>(tracked_prot));
    }
}

void win_vm_describe_fault(std::uintptr_t addr, char* out, std::size_t cap) {
    if (out == nullptr || cap == 0) return;
    out[0] = '\0';
    std::size_t used = 0;
    auto advance = [&](int n) {
        if (n <= 0) return;
        const std::size_t avail = cap > used ? cap - used - 1 : 0;
        const std::size_t added = static_cast<std::size_t>(n);
        used += added < avail ? added : avail;
    };

    if (t_vm_lock_depth > 0) {
        advance(std::snprintf(out + used, cap - used, "view=locked(depth=%d)", t_vm_lock_depth));
    } else if (TryAcquireSRWLockShared(&g_srw)) {
        auto it = g_views.upper_bound(addr);
        bool matched = false;
        if (it != g_views.begin()) {
            --it;
            if (addr >= it->first && addr - it->first < it->second.len) {
                WinVmProtSpan span{};
                const bool has_span = it->second.prots.lookup(static_cast<std::uint64_t>(addr), &span);
                if (has_span) {
                    advance(std::snprintf(
                        out + used, cap - used,
                        "view=[0x%llx,+0x%llx) spans=%zu span=[0x%llx,0x%llx) prot=0x%x",
                        static_cast<unsigned long long>(it->first),
                        static_cast<unsigned long long>(it->second.len),
                        it->second.prots.size(),
                        static_cast<unsigned long long>(span.lo),
                        static_cast<unsigned long long>(span.hi),
                        static_cast<unsigned>(span.prot)));
                } else {
                    advance(std::snprintf(
                        out + used, cap - used,
                        "view=[0x%llx,+0x%llx) spans=%zu span=none",
                        static_cast<unsigned long long>(it->first),
                        static_cast<unsigned long long>(it->second.len),
                        it->second.prots.size()));
                }
                matched = true;
            }
        }
        if (!matched) {
            advance(std::snprintf(out + used, cap - used, "view=none (total=%zu)", g_views.size()));
        }
        ReleaseSRWLockShared(&g_srw);
    } else {
        advance(std::snprintf(out + used, cap - used, "view=busy(srw)"));
    }

    const char* reason = g_last_fault.reason.load(std::memory_order_acquire);
    if (reason != nullptr) {
        const std::uint64_t faddr = g_last_fault.addr.load(std::memory_order_relaxed);
        if (faddr == static_cast<std::uint64_t>(addr)) {
            advance(std::snprintf(
                out + used, cap - used,
                " veh=%s access=%u retries=%u rip=0x%llx span_prot=0x%x chunk=[0x%llx,0x%llx) err=%u page_err=%u prot_err=%u",
                reason,
                static_cast<unsigned>(g_last_fault.access.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_last_fault.retries.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_last_fault.rip.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_last_fault.span_prot.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_last_fault.chunk_lo.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_last_fault.chunk_hi.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_last_fault.commit_err.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_last_fault.page_err.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_last_fault.prot_err.load(std::memory_order_relaxed))));
        } else {
            advance(std::snprintf(out + used, cap - used, " last_veh=%s@0x%llx", reason,
                                  static_cast<unsigned long long>(faddr)));
        }
    }
}

#endif
