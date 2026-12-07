// SPDX-License-Identifier: GPL-3.0-or-later
#include "harness.h"

#include "host/d3d12/bbx_present.h"

using namespace bbx::d3d12;

TEST(VsyncIsTheDefaultAndNeverTears) {
    PresentConfig config;  // vsync on
    config.tearing_supported = true;
    const PresentDecision d = DecidePresent(config);
    CHECK(d.mode == PresentMode::kVsync);
    CHECK_EQ(d.sync_interval, 1u);
    CHECK_EQ(d.flags, 0u);
    CHECK(!d.swapchain_allow_tearing);
}

TEST(TearingNeedsSupportAndVsyncOff) {
    PresentConfig config;
    CHECK(!config.allow_tearing_setting);  // Xbox default: tearing off
    config.vsync = false;
    config.allow_tearing_setting = true;
    config.tearing_supported = true;
    const PresentDecision d = DecidePresent(config);
    CHECK(d.mode == PresentMode::kTearing);
    CHECK_EQ(d.sync_interval, 0u);
    CHECK_EQ(d.flags, 0x200u);
    CHECK(d.swapchain_allow_tearing);
}

TEST(NoTearingFlagWithoutSupport) {
    PresentConfig config;
    config.vsync = false;
    config.allow_tearing_setting = true;
    config.tearing_supported = false;
    const PresentDecision d = DecidePresent(config);
    CHECK(d.mode == PresentMode::kComposed);
    CHECK_EQ(d.flags, 0u);
    CHECK(!d.swapchain_allow_tearing);
}

TEST(PlayerCanTurnTearingOff) {
    PresentConfig config;
    config.vsync = false;
    config.tearing_supported = true;
    config.allow_tearing_setting = false;
    const PresentDecision d = DecidePresent(config);
    CHECK(d.mode == PresentMode::kComposed);
    CHECK_EQ(d.flags, 0u);
}

TEST(PacerPresentsOncePerPeriod) {
    FramePacer pacer(60);
    CHECK_EQ(pacer.period_ns(), 16'666'666ull);
    // First frame always presents.
    CHECK_EQ(pacer.OnFrame(0), 1u);
    pacer.OnPresented(1, 0);
    // 16 ms later: on time.
    CHECK_EQ(pacer.OnFrame(16'000'000), 1u);
    pacer.OnPresented(1, 16'000'000);
    // 33 ms after 16 ms: 17 ms, past the period.
    CHECK_EQ(pacer.OnFrame(33'000'000), 1u);
    pacer.OnPresented(1, 33'000'000);
    CHECK_EQ(pacer.missed(), 0u);
    CHECK_EQ(pacer.presented(), 3u);
}

TEST(PacerCatchesUpOneMissOnly) {
    FramePacer pacer(60, 2);
    pacer.OnFrame(0);
    pacer.OnPresented(1, 0);
    pacer.OnFrame(16'000'000);
    pacer.OnPresented(1, 16'000'000);
    // 40 ms later: a deadline was missed. Present straight away (no waitable
    // wait) so the miss is not compounded, and count it.
    CHECK_EQ(pacer.OnFrame(56'000'000), 1u);
    CHECK(pacer.late());
    CHECK_EQ(pacer.missed(), 1u);
}

TEST(PacerSkipsEarlyFrames) {
    FramePacer pacer(60, 2);
    pacer.OnFrame(0);
    pacer.OnPresented(1, 0);
    // 2 ms after a present is far too early: the waitable has not signalled.
    CHECK_EQ(pacer.OnFrame(2'000'000), 0u);
    CHECK(!pacer.late());
}

TEST(PacerLearnsTheRealPeriod) {
    FramePacer pacer(60);
    pacer.OnFrame(0);
    pacer.OnPresented(1, 0);
    // A 59.94 Hz display: present every 16.683 ms.
    std::uint64_t now = 0;
    for (int i = 0; i < 60; ++i) {
        now += 16'683'000;
        pacer.OnFrame(now);
        pacer.OnPresented(1, now);
    }
    CHECK(pacer.period_ns() > 16'670'000ull);
    CHECK(pacer.period_ns() < 16'700'000ull);
}

TEST(HostPresentPacerCapsTo30And60Fps) {
    // Simulate a fast 125 Hz (8 ms) loop with dirty frames every iteration (the
    // exact failure mode from loader.log where 15,720 presents fired in 168 s).
    HostPresentPacer p30;
    CHECK_EQ(p30.fps_cap(), 30u);
    CHECK_EQ(p30.frame_period_ns(), 33'333'333ull);
    for (std::uint64_t t_ms = 0; t_ms < 1000; t_ms += 8) {
        const auto d = p30.Evaluate(t_ms * 1'000'000ull, /*content_dirty=*/true);
        if (d.should_present) {
            p30.RecordPresent(t_ms * 1'000'000ull, /*paced=*/false);
        } else {
            CHECK(d.sleep_ms >= 1u && d.sleep_ms <= HostPresentPacer::kMaxSleepMs);
            p30.RecordSkip();
        }
    }
    CHECK(p30.presented() >= 28u && p30.presented() <= 31u);
    CHECK(p30.skipped() > 90u);

    HostPresentPacer p60(60);
    for (std::uint64_t t_ms = 0; t_ms < 1000; t_ms += 4) {
        const auto d = p60.Evaluate(t_ms * 1'000'000ull, /*content_dirty=*/true);
        if (d.should_present) {
            p60.RecordPresent(t_ms * 1'000'000ull, /*paced=*/false);
        } else {
            p60.RecordSkip();
        }
    }
    CHECK(p60.presented() >= 58u && p60.presented() <= 61u);
    CHECK(p60.skipped() > 180u);
}

TEST(HostPresentPacerSkipsIdleFramesWithWatchdogHeartbeat) {
    // Simulate a 5-second static loading screen polled every 8 ms: must skip
    // redundant presents while still emitting a ~4 Hz heartbeat (>= 15 presents
    // in 5 s, well above StallWatchdog's delta_presents < 5 threshold).
    HostPresentPacer pacer(30);
    std::uint64_t heartbeats = 0;
    for (std::uint64_t t_ms = 0; t_ms < 5000; t_ms += 8) {
        const auto d = pacer.Evaluate(t_ms * 1'000'000ull, /*content_dirty=*/false);
        if (d.should_present) {
            if (d.is_heartbeat) ++heartbeats;
            pacer.RecordPresent(t_ms * 1'000'000ull, /*paced=*/false);
        } else {
            pacer.RecordSkip();
        }
    }
    CHECK(pacer.presented() >= 18u && pacer.presented() <= 22u);
    CHECK(heartbeats >= 17u);
    CHECK(pacer.skipped() > 590u);
}

TEST(HostPresentPacerBacksOffOnWasStillDrawing) {
    HostPresentPacer pacer(30);
    CHECK(pacer.Evaluate(0, true).should_present);
    pacer.RecordPresent(0, /*paced=*/true);  // WAS_STILL_DRAWING or waitable timeout
    CHECK_EQ(pacer.presented(), 0u);
    CHECK_EQ(pacer.paced_backoffs(), 1u);
    // Must refuse to spin-submit across the entire 33.3 ms cooldown.
    CHECK(!pacer.Evaluate(8'000'000ull, true, /*prev_paced=*/true).should_present);
    CHECK(!pacer.Evaluate(32'900'000ull, true, /*prev_paced=*/true).should_present);
    CHECK(pacer.Evaluate(33'333'333ull, true, /*prev_paced=*/true).should_present);
    pacer.RecordPresent(33'333'333ull, /*paced=*/false);
    CHECK_EQ(pacer.presented(), 1u);
}

TEST(HostPresentPacerNoBurstAfterLongStall) {
    HostPresentPacer pacer(30);
    pacer.RecordPresent(0, false);
    // Simulate the 2.68 s sceAjmInstanceCreate + menu load stall: one resume
    // present fires immediately, then a full 33.3 ms gap is enforced (no burst).
    const std::uint64_t resume_ns = 2'680'000'000ull;
    CHECK(pacer.Evaluate(resume_ns, true).should_present);
    pacer.RecordPresent(resume_ns, false);
    CHECK(!pacer.Evaluate(resume_ns + 8'000'000ull, true).should_present);
    CHECK(!pacer.Evaluate(resume_ns + 24'000'000ull, true).should_present);
    CHECK(pacer.Evaluate(resume_ns + 33'333'333ull, true).should_present);
}

TEST(HostPresentPacerWakesImmediatelyForDirtyContentDuringIdle) {
    HostPresentPacer pacer(30);
    pacer.RecordPresent(0, false);
    // At 80 ms: idle frame is skipped (heartbeat is 250 ms), but a newly arrived
    // guest frame or button press presents immediately since > 33.3 ms elapsed.
    CHECK(!pacer.Evaluate(80'000'000ull, /*content_dirty=*/false).should_present);
    const auto dirty = pacer.Evaluate(80'000'000ull, /*content_dirty=*/true);
    CHECK(dirty.should_present);
    CHECK(!dirty.is_heartbeat);
}

