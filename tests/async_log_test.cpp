// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for Landmine #63: gameplay `AsyncLogRing` (`kDebug`,
// `kInfo`, `kWarn`) must never block the caller on a slow/stalled USB flush,
// while emergency exit (`EmergencyHaltAndDrain`) must flush 100% of buffered
// lines in exact chronological order.
#include "harness.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "src/host/core/bbx_async_log_ring.h"

namespace {

struct SlowUsbSink {
    std::mutex mu;
    std::condition_variable cv;
    bool block_usb = false;
    bool worker_entered_usb = false;
    std::atomic<std::uint32_t> flush_calls{0};
    std::atomic<std::uint32_t> worker_init_calls{0};
    std::string written_loader;
    std::string written_errors;

    static void OnWorkerInit(void* user) {
        static_cast<SlowUsbSink*>(user)->worker_init_calls.fetch_add(1, std::memory_order_relaxed);
    }

    static void OnWriteBatch(void* user, const char* loader_data, std::size_t loader_len,
                             const char* errors_data, std::size_t errors_len, bool flush_now) {
        auto& sink = *static_cast<SlowUsbSink*>(user);
        {
            std::lock_guard<std::mutex> lk(sink.mu);
            if (loader_len > 0) sink.written_loader.append(loader_data, loader_len);
            if (errors_len > 0) sink.written_errors.append(errors_data, errors_len);
        }
        if (flush_now) {
            sink.flush_calls.fetch_add(1, std::memory_order_relaxed);
        }
        std::unique_lock<std::mutex> lk(sink.mu);
        if (sink.block_usb) {
            sink.worker_entered_usb = true;
            sink.cv.notify_all();
            sink.cv.wait(lk, [&sink]() { return !sink.block_usb; });
        }
    }
};

}  // namespace

TEST(AsyncLogGameplayEnqueueNeverBlocksOnSlowUsbFlush) {
    SlowUsbSink sink{};
    sink.block_usb = true;

    bbx::core::AsyncLogRing ring;
    ring.Start(&SlowUsbSink::OnWriteBatch, &sink, &SlowUsbSink::OnWorkerInit,
               bbx::core::AsyncLogRing::kDefaultCapacity, /*flush_interval_ms=*/20u);

    // Trigger first batch and wait until background worker is parked inside the
    // simulated slow USB flush.
    const std::string seed = "[  1.000 I] seed line\n";
    CHECK(ring.Enqueue(seed.data(), seed.size(), /*also_errors=*/false));
    {
        std::unique_lock<std::mutex> lk(sink.mu);
        const bool entered = sink.cv.wait_for(lk, std::chrono::milliseconds(500),
                                              [&sink]() { return sink.worker_entered_usb; });
        CHECK(entered);
    }

    // While the USB flush is completely stalled, 64 gameplay lines on `ui-main`
    // must enqueue non-blockingly in RAM (< 50 ms total, typically < 0.2 ms).
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 64; ++i) {
        char line[96];
        const int n = std::snprintf(line, sizeof(line), "[ 58.%03d I] frame tick %d\n", i, i);
        CHECK(n > 0);
        CHECK(ring.Enqueue(line, static_cast<std::size_t>(n), /*also_errors=*/(i % 8 == 0)));
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    CHECK(elapsed_ms < 50);
    CHECK_EQ(ring.DroppedBytesTotal(), std::uint64_t{0});

    // Release the simulated USB stall and verify 100% of lines flush cleanly.
    {
        std::lock_guard<std::mutex> lk(sink.mu);
        sink.block_usb = false;
    }
    sink.cv.notify_all();
    ring.FlushSync();
    ring.Stop(/*flush_remaining=*/true);

    CHECK_EQ(sink.worker_init_calls.load(), 1u);
    CHECK(sink.written_loader.find("seed line") != std::string::npos);
    CHECK(sink.written_loader.find("frame tick 0\n") != std::string::npos);
    CHECK(sink.written_loader.find("frame tick 63\n") != std::string::npos);
    CHECK(sink.written_errors.find("frame tick 56\n") != std::string::npos);
}

TEST(AsyncLogEmergencyExitFlushes100PercentOfBufferedLines) {
    SlowUsbSink sink{};
    sink.block_usb = true;

    bbx::core::AsyncLogRing ring;
    // Long 5,000 ms periodic flush interval so buffered lines remain in the RAM
    // ring until EmergencyHaltAndDrain runs.
    ring.Start(&SlowUsbSink::OnWriteBatch, &sink, &SlowUsbSink::OnWorkerInit,
               bbx::core::AsyncLogRing::kDefaultCapacity, /*flush_interval_ms=*/5000u);

    std::string expected_loader;
    std::string expected_errors;
    for (int i = 0; i < 100; ++i) {
        char line[96];
        const int n =
            std::snprintf(line, sizeof(line), "[ 58.%03d I] pre-hang breadcrumb %03d\n", i, i);
        CHECK(n > 0);
        expected_loader.append(line, static_cast<std::size_t>(n));
        const bool warn = (i % 10 == 0);
        if (warn) expected_errors.append(line, static_cast<std::size_t>(n));
        CHECK(ring.Enqueue(line, static_cast<std::size_t>(n), warn));
    }

    // Emergency exit drains 100% of pending ring bytes immediately in RAM even
    // while `sink.block_usb` is true.
    std::string drained_loader;
    std::string drained_errors;
    ring.EmergencyHaltAndDrain(&drained_loader, &drained_errors);

    std::string combined_loader;
    std::string combined_errors;
    {
        std::lock_guard<std::mutex> lk(sink.mu);
        combined_loader = sink.written_loader + drained_loader;
        combined_errors = sink.written_errors + drained_errors;
        sink.block_usb = false;
    }
    sink.cv.notify_all();
    ring.Stop(/*flush_remaining=*/false);

    CHECK_EQ(combined_loader, expected_loader);
    CHECK_EQ(combined_errors, expected_errors);
}

TEST(AsyncLogTryDrainBuffersIsCrashSafeAndZeroAlloc) {
    SlowUsbSink sink{};
    sink.block_usb = true;

    bbx::core::AsyncLogRing ring;
    ring.Start(&SlowUsbSink::OnWriteBatch, &sink, &SlowUsbSink::OnWorkerInit,
               bbx::core::AsyncLogRing::kDefaultCapacity, /*flush_interval_ms=*/5000u);

    const std::string line1 = "[  2.100 I] boot milestone: PrewarmShaders ok\n";
    const std::string line2 = "[  2.200 E] guest draw refusal: bad_target\n";
    CHECK(ring.Enqueue(line1.data(), line1.size(), /*also_errors=*/false));
    CHECK(ring.Enqueue(line2.data(), line2.size(), /*also_errors=*/true));

    char loader_buf[512]{};
    char errors_buf[512]{};
    std::size_t loader_n = 0;
    std::size_t errors_n = 0;
    CHECK(ring.TryDrainBuffers(/*force_unlock=*/false, loader_buf, sizeof(loader_buf), &loader_n,
                               errors_buf, sizeof(errors_buf), &errors_n));
    CHECK_EQ(std::string(loader_buf, loader_n), line1 + line2);
    CHECK_EQ(std::string(errors_buf, errors_n), line2);

    {
        std::lock_guard<std::mutex> lk(sink.mu);
        sink.block_usb = false;
    }
    sink.cv.notify_all();
    ring.Stop(/*flush_remaining=*/false);
}

