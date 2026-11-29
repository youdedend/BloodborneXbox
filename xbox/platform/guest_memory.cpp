// SPDX-License-Identifier: GPL-3.0-or-later
// The console side of the guest arena: bbhost's core/memory.cpp contract,
// implemented by xbox/platform/guest_memory.inc over the FromApp APIs.
//
// bbhost calls these from the ELF loader and from every patch installer, so the
// signatures are its own (`guest_alloc`, `guest_protect_rwx`, ...) and the
// CMake build replaces bbhost's memory.cpp with this file. Nothing else in the
// tree needs to know that the console cannot call VirtualAlloc.
#include "xbox/platform/guest_memory.h"

// The arena implementation itself (Alloc/Free/Protect/KeepWritable/
// MarkExecutableRange/CommittedMib) is shared with the host tests, so it lives in
// the header-like .inc; the same ledger runs over VirtualAlloc2FromApp here and
// over malloc there.
#include "xbox/platform/guest_memory.inc"

#include "core/win_vm.h"
#include "xbox/platform/log.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace bbx::guest {
// One arena per process. bbhost loads exactly one eboot.
Arena g_arena;
bool g_warned_wx = false;

Arena& GlobalArena() { return g_arena; }

bool AllocGlobal(std::uint64_t slide, std::size_t size) {
    if (g_arena.base != nullptr) FreeGlobal();
    const std::uint64_t mib = (size + (1u << 20) - 1) >> 20;
    if (!Alloc(g_arena, slide, size)) {
        bbx::platform::LogF("guest: VirtualAlloc2FromApp(0x%llx, %zu) refused (limit 1 TiB, %llu MiB)",
                            static_cast<unsigned long long>(slide), size,
                            static_cast<unsigned long long>(mib));
        return false;
    }
    bbx::platform::LogF("guest: arena at 0x%llx, %zu bytes (%llu MiB committed), below the 1 TiB line",
                        static_cast<unsigned long long>(g_arena.slide), g_arena.size,
                        static_cast<unsigned long long>(CommittedMib(g_arena)));
    return true;
}

void FreeGlobal() { Free(g_arena); }

namespace {

void* AllocBelowLimit(std::size_t bytes, std::uint64_t lo, std::uint64_t hi) {
    MEM_ADDRESS_REQUIREMENTS req{};
    req.LowestStartingAddress = reinterpret_cast<void*>(static_cast<std::uintptr_t>(lo));
    req.HighestEndingAddress = reinterpret_cast<void*>(static_cast<std::uintptr_t>(hi));
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    return VirtualAlloc2FromApp(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_COMMIT,
                                PAGE_READWRITE, &ext, 1);
}

}  // namespace

}  // namespace bbx::guest

// --- bbhost's contract ------------------------------------------------------
// `extern "C"` at namespace scope is the one form clang-cl accepts with
// __attribute__((sysv_abi)) callers on the other side (bbhost's thunk table).

extern "C" bool guest_alloc(bbx::guest::Arena* mem, std::uint64_t slide, std::size_t size) {
    if (mem == nullptr || size == 0) return false;
    *mem = bbx::guest::Arena{};
    const std::size_t round = (size + 0xffffu) & ~static_cast<std::size_t>(0xffffu);

    // 1. Preferred slide (0x400000).
    if (!bbx::guest::Alloc(*mem, slide, round)) {
        // 2. Fixed fallback window reserved by ReserveGuestWindows() (0x300000000),
        //    matching upstream core/memory.cpp when 0x400000 is occupied by OS/ASLR.
        constexpr std::uint64_t kImageFallbackBase = 0x300000000ull;
        void* base = win_vm_commit(reinterpret_cast<void*>(static_cast<std::uintptr_t>(kImageFallbackBase)),
                                   round, PAGE_READWRITE, bbx::guest::kAddressLimit - 1ull);
        if (base == nullptr) {
            // 3. Any 64 KiB-aligned region below 4 GiB, then below 1 TiB.
            base = bbx::guest::AllocBelowLimit(round, 0x10000000ull, 0xffffffffull);
        }
        if (base == nullptr) {
            base = bbx::guest::AllocBelowLimit(round, 0x10000000ull, bbx::guest::kAddressLimit - 1ull);
        }
        if (base == nullptr) {
            bbx::platform::LogMessage(
                bbx::platform::Level::kError,
                "guest: failed to allocate %zu MiB ELF arena at 0x%llx or fallback <1 TiB (win32=%lu)",
                round >> 20, static_cast<unsigned long long>(slide),
                static_cast<unsigned long>(::GetLastError()));
            return false;
        }
        const auto actual_slide = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(base));
        if (actual_slide >= bbx::guest::kAddressLimit || round > bbx::guest::kAddressLimit - actual_slide) {
            VirtualFree(base, 0, MEM_RELEASE);
            return false;
        }
        std::memset(base, 0, round);
        mem->base = base;
        mem->slide = actual_slide;
        mem->size = size;
        mem->committed = round;
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "guest: ELF arena placed at fallback slide 0x%llx (%zu MiB; preferred 0x%llx was taken)",
            static_cast<unsigned long long>(actual_slide), round >> 20,
            static_cast<unsigned long long>(slide));
    } else {
        std::memset(mem->base, 0, round);
        mem->size = size;
    }

    // Mirror active arena bounds into GlobalArena() so LastChance crash reports
    // can translate guest addresses into arena+offset.
    bbx::guest::Arena& g = bbx::guest::GlobalArena();
    g.base = mem->base;
    g.slide = mem->slide;
    g.size = mem->size;
    g.committed = mem->committed;
    return true;
}

extern "C" void guest_free(bbx::guest::Arena* mem) {
    if (mem != nullptr) {
        bbx::guest::Arena& g = bbx::guest::GlobalArena();
        if (g.base == mem->base) {
            g.base = nullptr;
            g.slide = 0;
            g.size = 0;
            g.committed = 0;
        }
        bbx::guest::Free(*mem);
    }
}

extern "C" bool guest_protect_rx(bbx::guest::Arena* mem, std::uint64_t va, std::size_t size) {
    return mem != nullptr && bbx::guest::Protect(*mem, va, size, bbx::guest::kR | bbx::guest::kX);
}

extern "C" bool guest_protect_rw(bbx::guest::Arena* mem, std::uint64_t va, std::size_t size) {
    return mem != nullptr &&
           bbx::guest::Protect(*mem, va, size, bbx::guest::kR | bbx::guest::kW);
}

extern "C" bool guest_protect_rwx(bbx::guest::Arena* mem, std::uint64_t va, std::size_t size) {
    if (mem == nullptr) return false;
    // Strict W^X: the page becomes writable now and executable when bbhost asks
    // for RX again (its installers do, immediately after writing).
    return bbx::guest::Protect(*mem, va, size, bbx::guest::kR | bbx::guest::kW);
}

extern "C" void guest_keep_writable(bbx::guest::Arena* mem, std::uint64_t va) {
    if (mem == nullptr) return;
    bbx::guest::KeepWritable(*mem, va);
    if (bbx::guest::WxConflict(*mem, va & ~0xfffull) && !bbx::guest::g_warned_wx) {
        bbx::guest::g_warned_wx = true;
        bbx::platform::LogF(
            "guest: page 0x%llx is both kept-writable and executable; W^X keeps it writable and the "
            "call site must ask for RX before running it",
            static_cast<unsigned long long>(va & ~0xfffull));
    }
}

extern "C" void guest_mark_executable(bbx::guest::Arena* mem, std::uint64_t va, std::size_t size) {
    if (mem != nullptr) bbx::guest::MarkExecutableRange(*mem, va, size);
}

extern "C" std::size_t guest_seal_executable(bbx::guest::Arena* mem) {
    return mem != nullptr ? bbx::guest::SealExecutablePages(*mem) : 0u;
}
