// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for strict Xbox CPU core partitioning, guest affinity clamping,
// heavy guest worker pool classification, and the DXGI Present latency
// cooldown/abort tripwire (`src/host/core/bbx_resource_caps.h`).
#include "harness.h"
#include "src/host/core/bbx_resource_caps.h"

#include <cstdint>

using bbx::core::ClampGuestAffinityMask;
using bbx::core::ComputeCpuAffinityPartition;
using bbx::core::CpuAffinityPartition;
using bbx::core::IsHeavyGuestWorkerThreadName;
using bbx::core::Popcount64;
using bbx::core::PresentLatencyAction;
using bbx::core::PresentLatencyTripwire;

TEST(CpuPartitionReservesCore0And1On6CoreMask) {
    const CpuAffinityPartition p = ComputeCpuAffinityPartition(0x3Full, 2, 4);
    CHECK(p.total_cores == 6u);
    CHECK(p.reserved_cores == 2u);
    CHECK(p.os_ui_mask == 0x03ull);
    CHECK(p.watchdog_mask == 0x01ull);
    CHECK(p.ui_mask == 0x02ull);
    CHECK(p.guest_core_mask == 0x3Cull);
    CHECK(p.guest_cores == 4u);
    CHECK((p.guest_core_mask & p.os_ui_mask) == 0ull);
    CHECK((p.guest_core_mask & 0x03ull) == 0ull);
}

TEST(CpuPartitionReservesCore0And1On7CoreSeriesSMask) {
    // Xbox Series S Dev Mode exposes 7 logical cores (bits 0..6).
    const CpuAffinityPartition p = ComputeCpuAffinityPartition(0x7Full, 2, 4);
    CHECK(p.total_cores == 7u);
    CHECK(p.reserved_cores == 2u);
    CHECK(p.os_ui_mask == 0x03ull);
    CHECK(p.watchdog_mask == 0x01ull);
    CHECK(p.ui_mask == 0x02ull);
    CHECK(p.guest_core_mask == 0x3Cull);
    CHECK(p.guest_cores == 4u);
    CHECK((p.guest_core_mask & p.os_ui_mask) == 0ull);
}

TEST(CpuPartitionReservesCore0And1On8And16CoreMasks) {
    const CpuAffinityPartition p8 = ComputeCpuAffinityPartition(0xFFull, 2, 4);
    CHECK(p8.total_cores == 8u);
    CHECK(p8.reserved_cores == 2u);
    CHECK(p8.os_ui_mask == 0x03ull);
    CHECK(p8.watchdog_mask == 0x01ull);
    CHECK(p8.ui_mask == 0x02ull);
    CHECK(p8.guest_core_mask == 0x3Cull);
    CHECK(p8.guest_cores == 4u);
    CHECK((p8.guest_core_mask & 0x03ull) == 0ull);

    const CpuAffinityPartition p16 = ComputeCpuAffinityPartition(0xFFFFull, 2, 4);
    CHECK(p16.total_cores == 16u);
    CHECK(p16.reserved_cores == 2u);
    CHECK(p16.os_ui_mask == 0x03ull);
    CHECK(p16.watchdog_mask == 0x01ull);
    CHECK(p16.ui_mask == 0x02ull);
    CHECK(p16.guest_core_mask == 0x3Cull);
    CHECK(p16.guest_cores == 4u);
    CHECK((p16.guest_core_mask & 0x03ull) == 0ull);

    // Higher guest_max_cores cap on 16-core host still never touches Core 0/1.
    const CpuAffinityPartition p16_wide = ComputeCpuAffinityPartition(0xFFFFull, 2, 12);
    CHECK(p16_wide.guest_cores == 12u);
    CHECK((p16_wide.guest_core_mask & 0x03ull) == 0ull);
    CHECK(Popcount64(p16_wide.guest_core_mask) == 12u);
}

TEST(CpuPartitionReservesSingleCoreOn4CoreAndHandlesEdgeMasks) {
    // 4 cores: reserves only 1 core (Core 0), giving guest 3 cores (bits 1..3).
    const CpuAffinityPartition p4 = ComputeCpuAffinityPartition(0x0Full, 2, 4);
    CHECK(p4.total_cores == 4u);
    CHECK(p4.reserved_cores == 1u);
    CHECK(p4.os_ui_mask == 0x01ull);
    CHECK(p4.watchdog_mask == 0x01ull);
    CHECK(p4.ui_mask == 0x01ull);
    CHECK(p4.guest_core_mask == 0x0Eull);
    CHECK(p4.guest_cores == 3u);
    CHECK((p4.guest_core_mask & 0x01ull) == 0ull);

    // 1 core: cannot isolate; falls back gracefully to single shared bit.
    const CpuAffinityPartition p1 = ComputeCpuAffinityPartition(0x01ull, 2, 4);
    CHECK(p1.total_cores == 1u);
    CHECK(p1.guest_core_mask == 0x01ull);
    CHECK(p1.watchdog_mask == 0x01ull);
    CHECK(p1.ui_mask == 0x01ull);

    // Non-contiguous sparse mask (6 bits: 1, 3, 5, 7, 9, 11).
    const std::uint64_t sparse =
        (1ull << 1) | (1ull << 3) | (1ull << 5) | (1ull << 7) | (1ull << 9) | (1ull << 11);
    const CpuAffinityPartition ps = ComputeCpuAffinityPartition(sparse, 2, 3);
    CHECK(ps.total_cores == 6u);
    CHECK(ps.watchdog_mask == (1ull << 1));
    CHECK(ps.ui_mask == (1ull << 3));
    CHECK(ps.os_ui_mask == ((1ull << 1) | (1ull << 3)));
    CHECK(ps.guest_core_mask == ((1ull << 5) | (1ull << 7) | (1ull << 9)));
    CHECK((ps.guest_core_mask & ps.os_ui_mask) == 0ull);
    CHECK((ps.guest_core_mask & ~sparse) == 0ull);

    // Zero mask: returns zeroed struct without underflow or UB.
    const CpuAffinityPartition p0 = ComputeCpuAffinityPartition(0ull, 2, 4);
    CHECK(p0.total_cores == 0u);
    CHECK(p0.guest_core_mask == 0ull);
}

TEST(ClampGuestAffinityMaskIntersectsAndFallsBack) {
    constexpr std::uint64_t kGuest = 0x3Cull;  // cores 2..5 (Core 0/1 excluded)
    // Pure OS-core request (Core 0 or Core 1 or both) falls back to kGuest.
    CHECK(ClampGuestAffinityMask(0x01ull, kGuest) == kGuest);
    CHECK(ClampGuestAffinityMask(0x02ull, kGuest) == kGuest);
    CHECK(ClampGuestAffinityMask(0x03ull, kGuest) == kGuest);
    // Out-of-partition high cores (Core 6/7) also fall back to kGuest.
    CHECK(ClampGuestAffinityMask(0xC0ull, kGuest) == kGuest);
    // Mixed request (Core 0 + Core 3) keeps ONLY Core 3.
    CHECK(ClampGuestAffinityMask(0x09ull, kGuest) == 0x08ull);
    // Request fully inside guest partition is preserved verbatim.
    CHECK(ClampGuestAffinityMask(0x14ull, kGuest) == 0x14ull);
    // Zero guest_core_mask leaves request untouched.
    CHECK(ClampGuestAffinityMask(0x03ull, 0ull) == 0x03ull);
}

TEST(HeavyGuestWorkerThreadClassificationMatchesOnlyPools) {
    CHECK(IsHeavyGuestWorkerThreadName("HavokWorkerThread"));
    CHECK(IsHeavyGuestWorkerThreadName("HavokWorkerThread_3"));
    CHECK(IsHeavyGuestWorkerThreadName("SpClothVertexUpdate"));
    CHECK(IsHeavyGuestWorkerThreadName("SpClothVertexUpdate0"));
    CHECK(IsHeavyGuestWorkerThreadName("EzWorkPool_0"));
    CHECK(IsHeavyGuestWorkerThreadName("Core.Res.PostProcessor_2"));
    CHECK(IsHeavyGuestWorkerThreadName("NexusRevolution"));
    CHECK(IsHeavyGuestWorkerThreadName("NexusRevolutionWorker"));

    // Host and primary guest control threads must NOT be demoted to LOWEST.
    CHECK(!IsHeavyGuestWorkerThreadName(nullptr));
    CHECK(!IsHeavyGuestWorkerThreadName(""));
    CHECK(!IsHeavyGuestWorkerThreadName("ui-main"));
    CHECK(!IsHeavyGuestWorkerThreadName("watchdog"));
    CHECK(!IsHeavyGuestWorkerThreadName("deadman"));
    CHECK(!IsHeavyGuestWorkerThreadName("telemetry"));
    CHECK(!IsHeavyGuestWorkerThreadName("GXRenderThread"));
    CHECK(!IsHeavyGuestWorkerThreadName("MOMainThread"));
    CHECK(!IsHeavyGuestWorkerThreadName("FMOD mixer thread"));
}

TEST(PresentLatencyTripwireWarnsCoolsDownAndAbortsOnTwoConsecutiveSlow) {
    PresentLatencyTripwire tw(/*single_abort_ms=*/1800u);

    // Healthy <= 500 ms.
    const PresentLatencyAction ok = tw.Observe(500u, 480u);
    CHECK(!ok.warn && !ok.cooldown && !ok.abort);
    CHECK(ok.consecutive_slow == 0u);

    // 501..1000 ms warns and requests 50 ms cooldown, does not count toward >1000 streak.
    const PresentLatencyAction warm = tw.Observe(626u, 590u);
    CHECK(warm.warn);
    CHECK(warm.cooldown && warm.cooldown_ms == 50u);
    CHECK(!warm.abort);
    CHECK(warm.consecutive_slow == 0u);

    // 1st frame > 1000 ms (and <= 1800 ms): warns + cools down, streak = 1, no abort yet.
    const PresentLatencyAction slow1 = tw.Observe(1200u, 1150u);
    CHECK(slow1.warn && slow1.cooldown && !slow1.abort);
    CHECK(slow1.consecutive_slow == 1u);

    // One healthy frame resets the consecutive >1000 ms streak.
    const PresentLatencyAction recovered = tw.Observe(33u, 16u);
    CHECK(!recovered.warn && !recovered.abort);
    CHECK(recovered.consecutive_slow == 0u);

    // Two consecutive frames > 1000 ms MUST abort immediately (no cooldown sleep).
    const PresentLatencyAction s1 = tw.Observe(1001u, 900u);
    CHECK(s1.warn && !s1.abort && s1.consecutive_slow == 1u);
    const PresentLatencyAction s2 = tw.Observe(950u, 1100u);  // dxgi_present_ms > 1000
    CHECK(s2.abort);
    CHECK(s2.warn);
    CHECK(!s2.cooldown);
    CHECK(s2.consecutive_slow == 2u);
    CHECK(s2.abort_reason != nullptr);
}

TEST(PresentLatencyTripwireAbortsOnSingleSpikeOverConfiguredCap) {
    PresentLatencyTripwire tw(/*single_abort_ms=*/1800u);

    // Exactly 1800 ms is strictly not > 1800 (streak becomes 1, no single-frame abort).
    const PresentLatencyAction edge = tw.Observe(1800u, 1790u);
    CHECK(!edge.abort);
    CHECK(edge.warn && edge.cooldown);
    CHECK(edge.consecutive_slow == 1u);

    tw.Reset();
    CHECK(tw.ConsecutiveSlow() == 0u);

    // 1801 ms aborts on the very first frame before the next frame can lock Xbox OS.
    const PresentLatencyAction spike = tw.Observe(1801u, 1750u);
    CHECK(spike.abort);
    CHECK(!spike.cooldown);
    CHECK(spike.latency_ms == 1801u);
    CHECK(spike.abort_reason != nullptr);

    // Custom INI threshold via Configure().
    tw.Configure(1200u);
    CHECK(tw.SingleAbortMs() == 1200u);
    CHECK(tw.ConsecutiveSlow() == 0u);
    const PresentLatencyAction custom = tw.Observe(400u, 1250u);
    CHECK(custom.abort);
    CHECK(custom.latency_ms == 1250u);
}
