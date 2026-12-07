// SPDX-License-Identifier: GPL-3.0-or-later
// tests/win_vm_prot_test.cpp -- per-subrange SEC_RESERVE protection tracking,
// demand-commit window clamping, and 64 KiB partial-unmap planning.
#include <cstdint>
#include <vector>

#include "core/win_vm_prot.h"
#include "harness.h"

namespace {

constexpr std::uint32_t kNoAccess = 0x01u;
constexpr std::uint32_t kReadOnly = 0x02u;
constexpr std::uint32_t kReadWrite = 0x04u;
constexpr std::uint64_t kDmemBase = 0x100000000ull;
constexpr std::uint64_t kDmemLen = 0x13c000000ull;
constexpr std::uint64_t kPage16k = 0x4000ull;
constexpr std::uint64_t kGran64k = 0x10000ull;

}  // namespace

TEST(WinVmProt_InitialSpanCoversWholeViewAndRejectsOutside) {
    WinVmProtMap map(kDmemBase, kDmemLen, kReadWrite);
    CHECK(map.size() == 1u);

    WinVmProtSpan span{};
    CHECK(!map.lookup(kDmemBase - 1u, &span));
    CHECK(!map.lookup(kDmemBase + kDmemLen, &span));

    CHECK(map.lookup(kDmemBase, &span));
    CHECK(span.lo == kDmemBase);
    CHECK(span.hi == kDmemBase + kDmemLen);
    CHECK(span.prot == kReadWrite);

    CHECK(map.lookup(0x12e4426f8ull, &span));
    CHECK(span.prot == kReadWrite);
}

TEST(WinVmProt_SubrangeMprotectDoesNotClobberUnrelatedDmemChunks) {
    // Regression for Xbox Series S 114d42b write fault at 0x12e4426f8:
    // mprotecting a sub-range to NOACCESS or READONLY previously overwrote the
    // entire view's single (noaccess, prot), breaking demand-commit when guest
    // heap allocations crossed the 64 KiB boundary 0x12e440000.
    WinVmProtMap map(kDmemBase, kDmemLen, kReadWrite);

    map.set_range(0x110000000ull, 0x110004000ull, kNoAccess);
    map.set_range(0x12e400000ull, 0x12e410000ull, kReadOnly);

    WinVmProtSpan span{};
    CHECK(map.lookup(0x110001000ull, &span));
    CHECK(span.prot == kNoAccess);
    CHECK(span.lo == 0x110000000ull && span.hi == 0x110004000ull);

    CHECK(map.lookup(0x12e408000ull, &span));
    CHECK(span.prot == kReadOnly);
    CHECK(span.lo == 0x12e400000ull && span.hi == 0x12e410000ull);

    // Adjacent 64 KiB chunk at 0x12e4426f8 stays writable.
    CHECK(map.lookup(0x12e43e6f0ull, &span));
    CHECK(span.prot == kReadWrite);
    CHECK(map.lookup(0x12e4426f8ull, &span));
    CHECK(span.prot == kReadWrite);
    CHECK(span.lo == 0x12e410000ull);
    CHECK(span.hi == kDmemBase + kDmemLen);
}

TEST(WinVmProt_RestoringProtectionCoalescesAdjacentSpans) {
    WinVmProtMap map(kDmemBase, 0x100000ull, kReadWrite);
    map.set_range(kDmemBase + 0x10000ull, kDmemBase + 0x20000ull, kNoAccess);
    map.set_range(kDmemBase + 0x20000ull, kDmemBase + 0x30000ull, kReadOnly);
    CHECK(map.size() == 4u);

    map.set_range(kDmemBase + 0x10000ull, kDmemBase + 0x20000ull, kReadOnly);
    CHECK(map.size() == 3u);

    // Upgrade entire region back to RW (clamped against wider caller bounds).
    map.set_range(kDmemBase - 0x4000ull, kDmemBase + 0x200000ull, kReadWrite);
    CHECK(map.size() == 1u);
    WinVmProtSpan span{};
    CHECK(map.lookup(kDmemBase + 0x24000ull, &span));
    CHECK(span.lo == kDmemBase);
    CHECK(span.hi == kDmemBase + 0x100000ull);
    CHECK(span.prot == kReadWrite);
}

TEST(WinVmProt_SlicePreservesSubrangeProtectionsAcrossPartialUnmap) {
    WinVmProtMap map(0x100000000ull, 0x60000ull, kReadWrite);
    map.set_range(0x100010000ull, 0x100014000ull, kNoAccess);
    map.set_range(0x10003c000ull, 0x100044000ull, kReadOnly);

    // Unmap middle [0x100020000, 0x100040000), keeping left and right slices.
    const WinVmProtMap left = map.slice(0x100000000ull, 0x20000ull, kReadWrite);
    const WinVmProtMap right = map.slice(0x100040000ull, 0x20000ull, kReadWrite);

    WinVmProtSpan span{};
    CHECK(left.lookup(0x100004000ull, &span) && span.prot == kReadWrite);
    CHECK(left.lookup(0x100012000ull, &span) && span.prot == kNoAccess);
    CHECK(left.lookup(0x100018000ull, &span) && span.prot == kReadWrite);
    CHECK(!left.lookup(0x100020000ull, &span));

    CHECK(!right.lookup(0x10003ffffull, &span));
    CHECK(right.lookup(0x100040000ull, &span) && span.prot == kReadOnly &&
          span.hi == 0x100044000ull);
    CHECK(right.lookup(0x100048000ull, &span) && span.prot == kReadWrite &&
          span.hi == 0x100060000ull);
}

TEST(WinVmProt_CommitWindowCommitsFull64kChunkAndClampsToGuardAndMbi) {
    // Full 64 KiB demand-commit for 0x12e4426f8 when view, span, and MBI allow it.
    const WinVmRange full = win_vm_compute_commit_window(
        0x12e4426f8ull, kDmemBase, kDmemBase + kDmemLen,
        0x12e410000ull, kDmemBase + kDmemLen,
        0x12e440000ull, kDmemBase + kDmemLen);
    CHECK(full.lo == 0x12e440000ull);
    CHECK(full.hi == 0x12e450000ull);

    // Adjacent 16 KiB NOACCESS guard at [0x12e444000, 0x12e448000) inside the same
    // 64 KiB block must NOT be committed when 0x12e4426f8 faults.
    const WinVmRange clamped_span = win_vm_compute_commit_window(
        0x12e4426f8ull, kDmemBase, kDmemBase + kDmemLen,
        0x12e440000ull, 0x12e444000ull,
        0x12e440000ull, 0x12e480000ull);
    CHECK(clamped_span.lo == 0x12e440000ull);
    CHECK(clamped_span.hi == 0x12e444000ull);

    // Already-committed tail at 0x12e448000 limits the contiguous MEM_RESERVE MBI run.
    const WinVmRange clamped_mbi = win_vm_compute_commit_window(
        0x12e4426f8ull, kDmemBase, kDmemBase + kDmemLen,
        kDmemBase, kDmemBase + kDmemLen,
        0x12e442000ull, 0x12e448000ull);
    CHECK(clamped_mbi.lo == 0x12e442000ull);
    CHECK(clamped_mbi.hi == 0x12e448000ull);
}

TEST(WinVmProt_PlanUnmap64kPreservesLiveSiblingsInPartialBlock) {
    struct Region {
        std::uint64_t lo, hi;
    };
    // Live sibling occupies [0x12e444000, 0x12e450000) in the same 64 KiB block.
    const std::vector<Region> live_with_sibling = {{0x12e444000ull, 0x12e450000ull}};
    auto has_live = [](const std::vector<Region>& regs) {
        return [&](std::uint64_t blo, std::uint64_t bhi) {
            for (const auto& r : regs) {
                if (r.lo < bhi && r.hi > blo) return true;
            }
            return false;
        };
    };

    // Unmapping 16 KiB at 0x12e440000 must NOT unmap [0x12e440000, 0x12e450000).
    const auto p1 = win_vm_plan_unmap_64k(0x12e440000ull, 0x12e440000ull + kPage16k,
                                          has_live(live_with_sibling), kGran64k);
    CHECK(p1.unmap_blocks.empty());
    CHECK(p1.protect_noaccess.size() == 1u);
    CHECK(p1.protect_noaccess[0].lo == 0x12e440000ull);
    CHECK(p1.protect_noaccess[0].hi == 0x12e444000ull);

    // Once the sibling is also unmapped, the whole 64 KiB block is returned.
    const std::vector<Region> empty_live;
    const auto p2 = win_vm_plan_unmap_64k(0x12e444000ull, 0x12e450000ull,
                                          has_live(empty_live), kGran64k);
    CHECK(p2.protect_noaccess.empty());
    CHECK(p2.unmap_blocks.size() == 1u);
    CHECK(p2.unmap_blocks[0].lo == 0x12e440000ull);
    CHECK(p2.unmap_blocks[0].hi == 0x12e450000ull);

    // Multi-block unmap with partial live head and tail unmaps only the free middle.
    const std::vector<Region> head_tail = {
        {0x12e430000ull, 0x12e43c000ull},
        {0x12e454000ull, 0x12e460000ull},
    };
    const auto p3 = win_vm_plan_unmap_64k(0x12e43c000ull, 0x12e454000ull,
                                          has_live(head_tail), kGran64k);
    CHECK(p3.unmap_blocks.size() == 1u);
    CHECK(p3.unmap_blocks[0].lo == 0x12e440000ull);
    CHECK(p3.unmap_blocks[0].hi == 0x12e450000ull);
    CHECK(p3.protect_noaccess.size() == 2u);
    CHECK(p3.protect_noaccess[0].lo == 0x12e43c000ull && p3.protect_noaccess[0].hi == 0x12e440000ull);
    CHECK(p3.protect_noaccess[1].lo == 0x12e450000ull && p3.protect_noaccess[1].hi == 0x12e454000ull);
}

TEST(WinVmFaultRetryTrackerBreaksOutAfterTwoRetries) {
    WinVmFaultRetryTracker tracker{};
    constexpr std::uint64_t kRip = 0x00000000024857dfull;
    constexpr std::uint64_t kAddr = 0x000000012e4426f8ull;

    CHECK(!tracker.would_exceed(kRip, kAddr));
    // 1st fault at (rip, addr): retry #1 allowed.
    CHECK(tracker.allow_retry(kRip, kAddr));
    CHECK(tracker.consecutive == 1u);
    CHECK(!tracker.would_exceed(kRip, kAddr));

    // 2nd consecutive fault at same (rip, addr): retry #2 allowed.
    CHECK(tracker.allow_retry(kRip, kAddr));
    CHECK(tracker.consecutive == 2u);
    CHECK(tracker.would_exceed(kRip, kAddr));

    // 3rd consecutive fault at same (rip, addr): MUST break out so
    // SetUnhandledExceptionFilter logs the fault and terminates instead of
    // spinning in an infinite kernel page-fault storm.
    CHECK(!tracker.allow_retry(kRip, kAddr));
    CHECK(tracker.consecutive == 3u);
    CHECK(tracker.would_exceed(kRip, kAddr));

    // Subsequent stuck faults stay rejected.
    CHECK(!tracker.allow_retry(kRip, kAddr));
    CHECK(tracker.consecutive == 4u);
}

TEST(WinVmFaultRetryTrackerResetsOnDifferentRipOrAddr) {
    WinVmFaultRetryTracker tracker{};
    constexpr std::uint64_t kRipA = 0x00000000024857dfull;
    constexpr std::uint64_t kRipB = 0x00000000024857e4ull;
    constexpr std::uint64_t kAddrA = 0x000000012e4426f8ull;
    constexpr std::uint64_t kAddrB = 0x000000012e443000ull;

    CHECK(tracker.allow_retry(kRipA, kAddrA));
    CHECK(tracker.allow_retry(kRipA, kAddrA));
    CHECK(tracker.would_exceed(kRipA, kAddrA));

    // Advancing to a different address resets the streak (new page fault).
    CHECK(!tracker.would_exceed(kRipA, kAddrB));
    CHECK(tracker.allow_retry(kRipA, kAddrB));
    CHECK(tracker.consecutive == 1u);
    CHECK(tracker.allow_retry(kRipA, kAddrB));
    CHECK(!tracker.allow_retry(kRipA, kAddrB));

    // Advancing to a different RIP on the same address also resets the streak.
    CHECK(!tracker.would_exceed(kRipB, kAddrB));
    CHECK(tracker.allow_retry(kRipB, kAddrB));
    CHECK(tracker.consecutive == 1u);
    CHECK(tracker.allow_retry(kRipB, kAddrB));
    CHECK(!tracker.allow_retry(kRipB, kAddrB));

    // Explicit reset clears state.
    tracker.reset();
    CHECK(tracker.consecutive == 0u);
    CHECK(!tracker.would_exceed(kRipB, kAddrB));
    CHECK(tracker.allow_retry(kRipB, kAddrB));
}
