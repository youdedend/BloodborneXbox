// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the host-read byte-budget throttle
// (`src/host/core/bbx_io_throttle.h`): disabled-by-default, burst absorption,
// paced wait once the bucket drains, and reconfigure-to-off.
#include "harness.h"
#include "src/host/core/bbx_io_throttle.h"

#include <cstdint>

using bbx::core::IoReadThrottle;

TEST(IoThrottleDisabledByDefault) {
    IoReadThrottle t;
    CHECK(t.RateBytesPerSec() == 0u);
    CHECK(t.Take(4u << 20) == 0u);
    CHECK(t.Take(0) == 0u);
}

TEST(IoThrottleWithinBurstIsFree) {
    IoReadThrottle t;
    t.Configure(32u << 20);  // 32 MB/s; the bucket starts with 1 s of burst
    CHECK(t.RateBytesPerSec() == (32u << 20));
    CHECK(t.Take(1u << 20) == 0u);
    CHECK(t.Take(16u << 20) == 0u);
    CHECK(t.Take(15u << 20) == 0u);  // 32 MiB burst fully absorbed
}

TEST(IoThrottlePacesAfterBucketDrains) {
    IoReadThrottle t;
    t.Configure(8u << 20);          // 8 MB/s
    CHECK(t.Take(8u << 20) == 0u);  // drains the 1 s burst
    // 4 MiB at 8 MB/s = 512 ms, rounded up; tiny slack for the clock tick
    // that may elapse between the two Takes.
    const std::uint64_t wait = t.Take(4u << 20);
    CHECK(wait >= 500u);
    CHECK(wait <= 520u);
}

TEST(IoThrottleReconfigureToZeroDisables) {
    IoReadThrottle t;
    t.Configure(1u << 20);
    t.Configure(0);
    CHECK(t.RateBytesPerSec() == 0u);
    CHECK(t.Take(64u << 20) == 0u);
}
