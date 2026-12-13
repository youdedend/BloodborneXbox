// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU progress watch (src/host/d3d12/bbx_gpu_watch.h): every transition of
// the state machine that decides whether a console presents, stalls or exits.
//
// The clock is injected, so these run at build-machine speed and not at the
// speed of a wedged Xbox. What they pin is the rule the first real guest draw
// broke: a queue that has stopped retiring work must never reach Present().
#include "harness.h"
#include "src/host/d3d12/bbx_gpu_watch.h"

#include <atomic>
#include <string>
#include <thread>

using bbx::d3d12::FormatGpuFrameDiag;
using bbx::d3d12::GpuFrameDiag;
using bbx::d3d12::GpuFrameDiagWanted;
using bbx::d3d12::GpuHealth;
using bbx::d3d12::GpuHealthConfig;
using bbx::d3d12::GpuHealthName;
using bbx::d3d12::GpuProgressWatch;
using bbx::d3d12::PresentOutcome;
using bbx::d3d12::PresentGate;

namespace {

// The defaults the console runs with: a stall is a log line at 250 ms, a hang
// latches at 700 ms (before the console dies ~1-1.5 s into a wedge).
GpuProgressWatch DefaultWatch() { return GpuProgressWatch{}; }

}  // namespace

TEST(GpuWatchAnEmptyQueueIsIdleAndPresents) {
    GpuProgressWatch watch = DefaultWatch();
    const auto sample = watch.Sample(0, 0, 0);
    CHECK(sample.health == GpuHealth::kIdle);
    CHECK_EQ(sample.outstanding, std::uint64_t{0});
    CHECK(sample.gate.present);
    // Even a healthy present is non-blocking: the port never issues a Present
    // that can wait inside the kernel driver.
    CHECK(sample.gate.do_not_wait);
    CHECK(!watch.Hung());
    CHECK(!watch.Stalled());
}

TEST(GpuWatchOutstandingWorkThatCompletesIsOk) {
    GpuProgressWatch watch = DefaultWatch();
    const auto first = watch.Sample(1000, 7, 6);
    CHECK(first.health == GpuHealth::kOk);
    CHECK_EQ(first.outstanding, std::uint64_t{1});
    CHECK(first.gate.present);
    CHECK(!watch.Stalled());  // a stall needs time, not one outstanding submission
    CHECK(!watch.Hung());

    const auto second = watch.Sample(1016, 7, 7);
    CHECK(second.health == GpuHealth::kIdle);
    CHECK(second.progressed);
    CHECK_EQ(second.silent_ms, std::uint64_t{0});
}

TEST(GpuWatchAStallIsReportedAndThePresentStopsBlocking) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 4, 3);
    const auto stalled = watch.Sample(300, 4, 3);  // 300 ms with nothing retired
    CHECK(stalled.health == GpuHealth::kStalled);
    CHECK_EQ(stalled.silent_ms, std::uint64_t{300});
    CHECK(stalled.gate.present);       // a stall is not yet a hang: keep drawing
    CHECK(stalled.gate.do_not_wait);   // ... but never block the compositor
    CHECK(watch.Stalled());
    CHECK(!watch.Hung());
}

TEST(GpuWatchAHangLatchesAndStopsPresenting) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 9, 8);
    const auto hung = watch.Sample(1500, 9, 8);
    CHECK(hung.health == GpuHealth::kHung);
    CHECK(hung.latched);
    CHECK(!hung.gate.present);  // the one decision this whole file exists for
    CHECK(watch.Hung());
    CHECK(watch.Stalled());

    // A fence that moves again after the latch is the driver recovering, not a
    // queue that is safe to present into: the latch is final for this device.
    const auto recovered = watch.Sample(2000, 10, 10);
    CHECK(recovered.health == GpuHealth::kHung);
    CHECK(!recovered.gate.present);
    CHECK(watch.Hung());
}

TEST(GpuWatchProgressRestartsTheSilenceClock) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 12, 10);
    const auto stalled = watch.Sample(600, 12, 10);
    CHECK(stalled.health == GpuHealth::kStalled);
    const auto moving = watch.Sample(650, 12, 11);  // one completion
    CHECK(moving.progressed);
    CHECK(moving.health == GpuHealth::kOk);
    CHECK_EQ(moving.silent_ms, std::uint64_t{0});
}

TEST(GpuWatchABackwardsClockDoesNotEraseAStall) {
    // Explicit 1500 ms hang: this test is about clock arithmetic, and with the
    // 700 ms default a 1000 ms silence would already be a hang.
    GpuProgressWatch watch(GpuHealthConfig{/*stall_ms=*/250, /*hang_ms=*/1500});
    (void)watch.Sample(0, 5, 4);
    const auto stalled = watch.Sample(1000, 5, 4);
    CHECK(stalled.health == GpuHealth::kStalled);
    // A timer that adjusts backwards must not be read as progress.
    const auto again = watch.Sample(900, 5, 4);
    CHECK(again.health == GpuHealth::kStalled);
    CHECK(again.silent_ms >= std::uint64_t{900});
}

TEST(GpuWatchAnIdleGapIsNotAHang) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 3, 3);                       // idle
    (void)watch.Sample(5000, 3, 3);                    // still idle, five seconds later
    const auto first_work = watch.Sample(5016, 4, 3);  // the frame after the gap
    CHECK(first_work.health == GpuHealth::kOk);
    CHECK_EQ(first_work.silent_ms, std::uint64_t{0});
}

TEST(GpuWatchTheFirstSampleOfWorkCanNeverBeAHang) {
    // A boot that submits at t=0 and samples at t=1500 without the queue having
    // been seen empty before is still the *first* observation: the silence is
    // measured from it, not from the epoch.
    GpuProgressWatch watch = DefaultWatch();
    const auto sample = watch.Sample(1500, 1, 0);
    CHECK(sample.health == GpuHealth::kOk);
    CHECK_EQ(sample.silent_ms, std::uint64_t{0});
}

TEST(GpuWatchTheThresholdOrderIsEnforced) {
    GpuHealthConfig config{};
    config.stall_ms = 500;
    config.hang_ms = 100;
    const GpuProgressWatch watch(config);
    CHECK_EQ(watch.config().stall_ms, std::uint64_t{500});
    CHECK_EQ(watch.config().hang_ms, std::uint64_t{500});
}

TEST(GpuWatchTheGateCatchesAHangWithoutANewSample) {
    // The presenting thread samples before it submits and then asks the gate
    // again after: the second answer must already know the queue wedged.
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 2, 1);
    const PresentGate early = watch.Gate(100);
    CHECK(early.present);
    CHECK(early.do_not_wait);
    const PresentGate late = watch.Gate(1600);
    CHECK(!late.present);
    CHECK(std::string(late.why) == "gpu hung");
}

TEST(GpuWatchResetClearsTheLatch) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 2, 1);
    (void)watch.Sample(1600, 2, 1);
    CHECK(watch.Hung());
    watch.Reset();
    CHECK(!watch.Hung());
    const auto fresh = watch.Sample(5000, 0, 0);
    CHECK(fresh.health == GpuHealth::kIdle);
    CHECK(fresh.gate.present);
}

TEST(GpuWatchNameCoversEveryState) {
    CHECK(std::string(GpuHealthName(GpuHealth::kIdle)) == "idle");
    CHECK(std::string(GpuHealthName(GpuHealth::kOk)) == "ok");
    CHECK(std::string(GpuHealthName(GpuHealth::kStalled)) == "stalled");
    CHECK(std::string(GpuHealthName(GpuHealth::kHung)) == "hung");
}

TEST(GpuWatchDescribeQuotesTheFenceAndTheThresholds) {
    GpuProgressWatch watch = DefaultWatch();
    (void)watch.Sample(0, 40, 39);
    const std::string line = watch.Describe();
    CHECK(line.find("fence 39/40") != std::string::npos);
    CHECK(line.find("stall 250") != std::string::npos);
    CHECK(line.find("hang 700") != std::string::npos);
}

TEST(GpuFrameDiagWantsTheFirstFramesAndEveryBadOne) {
    GpuFrameDiag diag{};
    diag.frame = 3;
    CHECK(GpuFrameDiagWanted(diag));

    diag.frame = 500;
    diag.end_frame_ms = 16;
    CHECK(!GpuFrameDiagWanted(diag));

    diag.end_frame_ms = 380;  // a slow present
    CHECK(GpuFrameDiagWanted(diag));

    diag.end_frame_ms = 16;
    diag.health = GpuHealth::kStalled;
    CHECK(GpuFrameDiagWanted(diag));

    diag.health = GpuHealth::kIdle;
    // A swapchain that still owns every buffer is *pacing*, and the console sees
    // it thousands of times a minute at more than the refresh rate. Wanting a line
    // for that is what turned a diagnostic into a 3 MB log of false "gpu hung".
    diag.present = PresentOutcome::kPaced;
    CHECK(!GpuFrameDiagWanted(diag));

    // The gate refusing is the opposite: only a latched hang gets there.
    diag.present = PresentOutcome::kRefusedHung;
    CHECK(GpuFrameDiagWanted(diag));

    diag.present = PresentOutcome::kPresented;
    diag.removed_reason = 0x887A0005L;
    CHECK(GpuFrameDiagWanted(diag));

    // The first-frame window is a parameter, not a constant: a boot that wants
    // more of them asks for more.
    diag.removed_reason = 0;
    diag.frame = 40;
    CHECK(!GpuFrameDiagWanted(diag, 20));
    CHECK(GpuFrameDiagWanted(diag, 64));
}

TEST(GpuFrameDiagIsOneLineWithTheNumbersInIt) {
    GpuFrameDiag diag{};
    diag.frame = 33;
    diag.submitted = 412;
    diag.completed = 410;
    diag.end_frame_ms = 21;
    diag.draws = 1200;
    diag.draws_frame = 340;
    diag.dispatches = 260;
    diag.dispatches_frame = 12;
    diag.pso_created = 7;
    diag.pso_last_us = 4300;
    diag.untile_dispatches = 2;
    diag.slabs_resident = 21;
    diag.guest_frames = 33;
    diag.guest_frames_dropped = 1;
    diag.health = GpuHealth::kOk;
    diag.outstanding = 2;
    diag.silent_ms = 18;
    diag.vs_key = 0x1122334455667788ull;
    diag.ps_key = 0x99aabbccddeeff00ull;
    const std::string line = FormatGpuFrameDiag(diag);
    CHECK(line.find('\n') == std::string::npos);
    CHECK(line.find("gpu frame 33") == 0);  // starts with the frame number
    CHECK(line.find("present 21 ms") != std::string::npos);
    CHECK(line.find("fence 410/412") != std::string::npos);
    CHECK(line.find("draws 1200 (+340)") != std::string::npos);
    CHECK(line.find("dispatches 260 (+12)") != std::string::npos);
    CHECK(line.find("PSOs 7 (last 4300 us)") != std::string::npos);
    CHECK(line.find("21 slab(s) resident") != std::string::npos);
    CHECK(line.find("guest frames 33 (+1 dropped)") != std::string::npos);
    CHECK(line.find("vs 1122334455667788 ps 99aabbccddeeff00") != std::string::npos);
}

TEST(GpuFrameDiagSaysWhenThePresentWasRefused) {
    GpuFrameDiag diag{};
    diag.frame = 34;
    diag.present = PresentOutcome::kRefusedHung;
    diag.health = GpuHealth::kHung;
    diag.removed_reason = 0x887A0006L;
    const std::string line = FormatGpuFrameDiag(diag);
    CHECK(line.find("refused: gpu hung") != std::string::npos);
    CHECK(line.find("hung") != std::string::npos);
    CHECK(line.find("0x887A0006") != std::string::npos);
    // No draw has been decoded yet: no key tail rather than a zero pair.
    CHECK(line.find("last draw") == std::string::npos);
}

TEST(GpuFrameDiagNeverCallsAPacedFlipAHang) {
    // The bug this pins, from a real Series S run: present(1, DO_NOT_WAIT) returned
    // DXGI_ERROR_WAS_STILL_DRAWING because the loop ran faster than 60 Hz, and the
    // diagnostic line for each one said "skipped: gpu hung" while the fence read
    // "ok, silent 0, removed 0x00000000" - 12,000 of them in a 3.3 MB log.
    GpuFrameDiag diag{};
    diag.frame = 900;
    diag.end_frame_ms = 0;
    diag.present = PresentOutcome::kPaced;
    diag.health = GpuHealth::kOk;
    diag.silent_ms = 0;
    diag.outstanding = 1;
    diag.removed_reason = 0;
    const std::string line = FormatGpuFrameDiag(diag);
    CHECK(line.find("hung") == std::string::npos);
    CHECK(line.find("gpu hung") == std::string::npos);
    CHECK(line.find("paced") != std::string::npos);
    CHECK(!GpuFrameDiagWanted(diag));

    // ... and a healthy presented frame carries neither word either.
    diag.present = PresentOutcome::kPresented;
    CHECK(FormatGpuFrameDiag(diag).find("hung") == std::string::npos);
    CHECK(FormatGpuFrameDiag(diag).find("paced") == std::string::npos);
}

TEST(PresentOutcomeNamesAreDistinctAndSayHungOnlyForTheClamp) {
    CHECK(std::string(bbx::d3d12::PresentOutcomeName(PresentOutcome::kPresented)) == "presented");
    CHECK(std::string(bbx::d3d12::PresentOutcomeName(PresentOutcome::kPaced)) == "paced");
    // The only name that may contain the word "hung".
    CHECK(std::string(bbx::d3d12::PresentOutcomeName(PresentOutcome::kRefusedHung))
              .find("hung") != std::string::npos);
    CHECK(std::string(bbx::d3d12::PresentOutcomeName(PresentOutcome::kPaced)).find("hung") ==
          std::string::npos);
}

TEST(GpuWatchASecondDeviceStartsWithACleanWatch) {
    // Device::Create calls Configure, not Reset, because the watch is a member and
    // a mutex makes it non-assignable. A latch from the first device must not
    // survive into the second one: the new queue has never wedged.
    GpuProgressWatch watch;
    (void)watch.Sample(0, 10, 0);
    (void)watch.Sample(2000, 10, 0);
    CHECK(watch.Hung());
    CHECK(!watch.Gate(2000).present);

    GpuHealthConfig tighter{};
    tighter.stall_ms = 100;
    tighter.hang_ms = 400;
    watch.Configure(tighter);
    CHECK(!watch.Hung());
    CHECK(watch.Health() == GpuHealth::kIdle);
    CHECK(watch.config().stall_ms == 100 && watch.config().hang_ms == 400);

    // ... and the new thresholds are the ones enforced: 150 ms is a stall here,
    // where the default watch would still call it healthy.
    (void)watch.Sample(5000, 11, 10);
    const auto stalled = watch.Sample(5150, 12, 10);
    CHECK(stalled.health == GpuHealth::kStalled);
    CHECK(stalled.gate.present && stalled.gate.do_not_wait);
    CHECK(watch.Sample(5400, 12, 10).health == GpuHealth::kHung);
}

TEST(GpuWatchACompletedFenceAheadOfTheSubmissionIsNotAHang) {
    // A fresh device's fence starts at zero and the first sample can see the
    // completed value ahead of the submitted one (a signal raced the sample, or a
    // new device reused the watch). That is an empty queue, never silence.
    GpuProgressWatch watch;
    const auto sample = watch.Sample(0, 3, 7);
    CHECK(sample.outstanding == 0);
    CHECK(sample.health == GpuHealth::kIdle);
    CHECK(sample.gate.present);
    CHECK(watch.Sample(9000, 3, 7).health == GpuHealth::kIdle);
}

TEST(GpuWatchDefaultHangThresholdStaysTightAt700Ms) {
    GpuProgressWatch watch;
    CHECK_EQ(watch.config().stall_ms, std::uint64_t{250});
    CHECK_EQ(watch.config().hang_ms, std::uint64_t{700});
}

TEST(GpuSubmitRingKeepsLast64InOrderAndMarksInFlight) {
    bbx::d3d12::GpuSubmitRing ring;
    CHECK_EQ(ring.TotalRecorded(), std::uint64_t{0});

    std::uint64_t first_seq = 0;
    for (std::uint64_t i = 1; i <= 70; ++i) {
        bbx::d3d12::GpuSubmitRecord meta{};
        // The distinctive entries live in the NEWEST window: the dump prints
        // only the last 16 submits, newest first, so fixture data older than
        // that is deliberately absent from Format()'s output.
        if (i == 64) {
            meta.kind = bbx::d3d12::GpuSubmitKind::kUntile;
            meta.dispatch_x = 240;
            meta.dispatch_y = 135;
            meta.dispatch_z = 1;
            meta.bytes = 8294400;
            meta.ops = 1;
        } else if (i == 65) {
            meta.kind = bbx::d3d12::GpuSubmitKind::kUpload;
            meta.bytes = 2097152;
            meta.slab = 7;
            meta.ops = 4;
        } else if (i == 66) {
            meta.kind = bbx::d3d12::GpuSubmitKind::kPresent;
            meta.ops = 12;
        } else {
            meta.kind = bbx::d3d12::GpuSubmitKind::kCompute;
            meta.dispatch_x = static_cast<std::uint32_t>(i);
            meta.dispatch_y = 1;
            meta.dispatch_z = 1;
        }
        const std::uint64_t seq = ring.Begin(meta, 6960 + i, 80000 + i * 10);
        if (i == 1) first_seq = seq;
        if (i < 70) {
            ring.Complete(seq, static_cast<std::uint32_t>(i * 3));
        }
    }
    // Completing an already-evicted entry must not overwrite the record that
    // now sits in seq 1's old slot (seq 65, capacity 64).
    ring.Complete(first_seq, 999);

    CHECK_EQ(ring.TotalRecorded(), std::uint64_t{70});
    std::array<bbx::d3d12::GpuSubmitRecord, bbx::d3d12::GpuSubmitRing::kCapacity> snap{};
    const std::size_t n = ring.Snapshot(snap);
    CHECK_EQ(n, std::size_t{64});
    CHECK_EQ(snap[0].seq, std::uint64_t{7});   // seq 1-6 evicted at capacity 64
    CHECK_EQ(snap[63].seq, std::uint64_t{70}); // newest still in flight
    CHECK_EQ(snap[2].submit_ms, std::uint32_t{27});  // seq 9 untouched by stale Complete(1)
    CHECK_EQ(snap[63].submit_ms, bbx::d3d12::GpuSubmitRecord::kInFlight);

    const std::string text = ring.Format(/*completed_fence=*/7020);
    CHECK(text.find("type=untile dispatch=(240,135,1) bytes=8294400 slab=none") != std::string::npos);
    CHECK(text.find("fence=7020") != std::string::npos);
    CHECK(text.find("[done]") != std::string::npos);
    CHECK(text.find("type=upload dispatch=(0,0,0) bytes=2097152 slab=7 ops=4") != std::string::npos);
    CHECK(text.find("fence=7026 type=present") != std::string::npos);
    CHECK(text.find("cpu=IN_SUBMIT") != std::string::npos);
    CHECK(text.find("[PENDING]") != std::string::npos);
    // Newest first, and only the newest 16: the entries that led to a stall
    // must survive the fixed-size buffer no matter how full the ring is.
    // Dump labels are snapshot positions: 64 kept, newest 16 = [63]..[48].
    const std::size_t newest_line = text.find("submit[63]");
    const std::size_t window_end = text.find("submit[48]");
    const std::size_t dropped = text.find("submit[47]");
    CHECK(newest_line != std::string::npos);
    CHECK(window_end != std::string::npos);
    CHECK(newest_line < window_end);
    CHECK(dropped == std::string::npos);
    CHECK(text.find("newest->oldest") != std::string::npos);
}

TEST(GpuSubmitRingDumpTriggersOnHangOrSlowPresentOver200Ms) {
    GpuFrameDiag diag{};
    diag.health = GpuHealth::kOk;
    diag.present = PresentOutcome::kPresented;
    diag.end_frame_ms = 200;
    CHECK(!bbx::d3d12::GpuSubmitRingDumpWanted(diag));

    diag.end_frame_ms = 201;
    CHECK(bbx::d3d12::GpuSubmitRingDumpWanted(diag));

    diag.end_frame_ms = 0;
    diag.present = PresentOutcome::kPaced;
    CHECK(!bbx::d3d12::GpuSubmitRingDumpWanted(diag));

    diag.present = PresentOutcome::kRefusedHung;
    CHECK(bbx::d3d12::GpuSubmitRingDumpWanted(diag));

    diag.present = PresentOutcome::kPresented;
    diag.health = GpuHealth::kHung;
    CHECK(bbx::d3d12::GpuSubmitRingDumpWanted(diag));

    diag.health = GpuHealth::kOk;
    diag.removed_reason = 0x887A0005L;
    CHECK(bbx::d3d12::GpuSubmitRingDumpWanted(diag));
}

TEST(GpuFrameDiagIncludesEndFrameSplitWhenProvided) {
    GpuFrameDiag diag{};
    diag.frame = 6037;
    diag.end_frame_ms = 529;
    CHECK(FormatGpuFrameDiag(diag).find("end_frame split") == std::string::npos);
    diag.submit_ms = 412;
    diag.dxgi_present_ms = 117;
    const std::string line = FormatGpuFrameDiag(diag);
    CHECK(line.find("end_frame split submit 412 ms + dxgi 117 ms") != std::string::npos);
}

TEST(GpuWatchSampleNonBlockingLatchesAndFormatsToStack) {
    GpuProgressWatch watch(GpuHealthConfig{/*stall_ms=*/250, /*hang_ms=*/1500});
    CHECK(!watch.HungLockFree());

    const auto s0 = watch.SampleNonBlocking(/*now_ms=*/1000, /*submitted=*/10, /*completed=*/10);
    CHECK(s0.health == GpuHealth::kIdle);
    CHECK(!watch.HungLockFree());

    const auto s1 = watch.SampleNonBlocking(/*now_ms=*/1100, /*submitted=*/11, /*completed=*/10);
    CHECK(s1.health == GpuHealth::kOk);
    CHECK(s1.outstanding == 1u);

    const auto s2 = watch.SampleNonBlocking(/*now_ms=*/1400, /*submitted=*/11, /*completed=*/10);
    CHECK(s2.health == GpuHealth::kStalled);
    CHECK(s2.silent_ms == 300u);
    CHECK(!watch.HungLockFree());

    const auto s3 = watch.SampleNonBlocking(/*now_ms=*/2650, /*submitted=*/11, /*completed=*/10);
    CHECK(s3.health == GpuHealth::kHung);
    CHECK(s3.latched);
    CHECK(watch.HungLockFree());

    // Sticky across both locked and non-blocking reads even if fence moves later.
    const auto s4 = watch.Sample(/*now_ms=*/2800, /*submitted=*/11, /*completed=*/11);
    CHECK(s4.health == GpuHealth::kHung);
    CHECK(s4.latched);

    char buf[256]{};
    const std::size_t n = watch.FormatDescribeTo(buf, sizeof(buf), /*non_blocking=*/true);
    CHECK(n > 0 && n < sizeof(buf));
    const std::string text(buf);
    CHECK(text.find("hung") != std::string::npos);
    CHECK(text.find("latched") != std::string::npos);
    CHECK(text.find("hang 1500") != std::string::npos);

    // Tiny output buffer clamps cleanly without overflowing.
    char tiny[12]{};
    const std::size_t tn = watch.FormatDescribeTo(tiny, sizeof(tiny), /*non_blocking=*/true);
    CHECK(tn == sizeof(tiny) - 1);
    CHECK(tiny[sizeof(tiny) - 1] == '\0');
    CHECK(watch.FormatDescribeTo(nullptr, 16, true) == 0u);
    CHECK(watch.FormatDescribeTo(tiny, 0, true) == 0u);

    watch.Reset();
    CHECK(!watch.HungLockFree());
}

TEST(EvaluateUiPresentWatchdogThresholdsAndArming) {
    using bbx::d3d12::EvaluateUiPresentWatchdog;
    using bbx::d3d12::kUiPresentWatchdogMs;

    CHECK(kUiPresentWatchdogMs == 3000u);

    // Unprimed zero timestamps must not stall.
    const auto unprimed = EvaluateUiPresentWatchdog(50000, 0, 0, 0);
    CHECK(!unprimed.stalled);

    // Healthy steady heartbeats & presents.
    const auto healthy = EvaluateUiPresentWatchdog(45500, 45480, 45460, 10000);
    CHECK(!healthy.stalled);
    CHECK(healthy.ui_silent_ms == 20u);
    CHECK(healthy.present_silent_ms == 40u);

    // Exactly at the 3,000 ms boundary does not trigger (strictly > 3,000 ms).
    const auto boundary = EvaluateUiPresentWatchdog(48500, 45500, 45500, 10000);
    CHECK(!boundary.stalled);
    CHECK(boundary.ui_silent_ms == 3000u);
    CHECK(boundary.present_silent_ms == 3000u);

    // UI loop stalled > 3,000 ms while present somehow fresher.
    const auto ui_only = EvaluateUiPresentWatchdog(48501, 45500, 48400, 10000);
    CHECK(ui_only.stalled);
    CHECK(ui_only.ui_stalled);
    CHECK(!ui_only.present_stalled);
    CHECK(ui_only.ui_silent_ms == 3001u);

    // UI loop spinning (e.g. DXGI_ERROR_WAS_STILL_DRAWING) with no present > 3,000 ms.
    const auto present_only = EvaluateUiPresentWatchdog(48501, 48490, 45500, 10000);
    CHECK(present_only.stalled);
    CHECK(!present_only.ui_stalled);
    CHECK(present_only.present_stalled);
    CHECK(present_only.present_silent_ms == 3001u);

    // Resuming from Xbox Guide (stale pre-suspend timestamps floored by armed_since_ms).
    const auto resumed = EvaluateUiPresentWatchdog(102000, 45500, 45500, 100000);
    CHECK(!resumed.stalled);
    CHECK(resumed.ui_silent_ms == 2000u);
    CHECK(resumed.present_silent_ms == 2000u);

    // If still wedged > 3,000 ms after re-arming, it DOES trip.
    const auto stuck_after_resume = EvaluateUiPresentWatchdog(103001, 45500, 45500, 100000);
    CHECK(stuck_after_resume.stalled);
    CHECK(stuck_after_resume.ui_stalled);
    CHECK(stuck_after_resume.present_stalled);

    // Backward clock cannot underflow.
    const auto rewind = EvaluateUiPresentWatchdog(1000, 5000, 5000, 0);
    CHECK(!rewind.stalled);
    CHECK(rewind.ui_silent_ms == 0u);
    CHECK(rewind.present_silent_ms == 0u);
}

TEST(GpuWatchSampleNonBlockingConcurrentStress) {
    GpuProgressWatch watch(GpuHealthConfig{/*stall_ms=*/250, /*hang_ms=*/1500});
    (void)watch.Sample(/*now_ms=*/100, /*submitted=*/5, /*completed=*/4);

    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        std::uint64_t t = 100;
        while (!stop.load(std::memory_order_acquire)) {
            t += 1;
            if (t > 1200) t = 100;
            (void)watch.Sample(t, /*submitted=*/5, /*completed=*/4);
            (void)watch.Describe();
        }
    });

    char buf[256]{};
    for (int i = 0; i < 400; ++i) {
        (void)watch.SampleNonBlocking(/*now_ms=*/500, /*submitted=*/5, /*completed=*/4);
        const std::size_t n = watch.FormatDescribeTo(buf, sizeof(buf), /*non_blocking=*/true);
        CHECK(n > 0 && n < sizeof(buf));
    }
    // Now advance past hang_ms: SampleNonBlocking MUST latch without deadlocking.
    const auto hung = watch.SampleNonBlocking(/*now_ms=*/5000, /*submitted=*/5, /*completed=*/4);
    CHECK(hung.health == GpuHealth::kHung);
    CHECK(hung.latched);
    CHECK(watch.HungLockFree());

    stop.store(true, std::memory_order_release);
    writer.join();
    CHECK(watch.Hung());
}

TEST(GpuFrameDiagIncludesQueueMutexAndRawDxgiSplit) {
    GpuFrameDiag diag{};
    diag.frame = 964;
    diag.end_frame_ms = 1694;
    diag.submit_ms = 58;
    diag.dxgi_present_ms = 1635;
    diag.queue_mutex_wait_ms = 12;
    diag.dxgi_call_ms = 1623;
    const std::string line = FormatGpuFrameDiag(diag);
    CHECK(line.find("end_frame split submit 58 ms + dxgi 1635 ms (qmu 12 ms + call 1623 ms)") !=
          std::string::npos);
}

TEST(EvaluateUiPresentWatchdogIdleCeiling) {
    using bbx::d3d12::EvaluateUiPresentWatchdog;

    // The evaluator is threshold-agnostic; the policy lives in main.cpp:
    // busy GPU = 3,000 ms (fast-die wedge class), GPU idle = 6,000 ms
    // (raised from 3,500 with run-D/G evidence: idle compositor stalls
    // recover at 3.6-4.1 s and the old ceiling killed at the recovery
    // edge). This test pins the boundary math at a 3,500 ms threshold:
    // at the ceiling is allowed; one millisecond over MUST trip cleanly
    // (the class first seen live as the 3,656 ms PrewarmShaders stall).
    const auto at_ceiling = EvaluateUiPresentWatchdog(46000, 46000, 42500, 10000, 3500);
    CHECK(!at_ceiling.stalled);
    CHECK(at_ceiling.present_silent_ms == 3500u);

    const auto over_ceiling = EvaluateUiPresentWatchdog(46001, 46001, 42500, 10000, 3500);
    CHECK(over_ceiling.stalled);
    CHECK(!over_ceiling.ui_stalled);
    CHECK(over_ceiling.present_stalled);
    CHECK(over_ceiling.present_silent_ms == 3501u);

    // With shader-cache I/O and PSO compilation outside gpu_mutex, a brief
    // 25 ms try_lock_for skip followed by immediate next-frame present stays
    // orders of magnitude below 3,500 ms.
    const auto next_frame = EvaluateUiPresentWatchdog(42542, 42542, 42500, 10000, 3500);
    CHECK(!next_frame.stalled);
    CHECK(next_frame.present_silent_ms == 42u);
}

