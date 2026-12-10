// SPDX-License-Identifier: GPL-3.0-or-later
// A byte-budget throttle for host file reads: the game's storage intake is
// paced to a configurable MB/s so the Xbox storage stack (and everything else
// sharing the device) keeps headroom — the I/O half of the #18 "leave the OS
// room to breathe" rule, which until now covered CPU cores, thread priorities
// and the DXGI Present tripwire but no storage traffic at all.
//
// Token bucket: Configure() grants one second of burst; Take() reports how
// many milliseconds the caller must wait before performing a read of that many
// bytes. Configure(0) — the default — disables it, so every existing run is
// bit-for-bit unchanged until the knob is turned.
//
// Zero Win32 dependencies so every edge case runs in host unit tests.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace bbx::core {

class IoReadThrottle {
 public:
    using Clock = std::chrono::steady_clock;

    // bytes_per_sec == 0 disables the throttle. Any non-zero value resets the
    // bucket to a full second of burst, so re-applying settings never leaves a
    // half-drained bucket behind.
    void Configure(std::uint64_t bytes_per_sec) {
        std::lock_guard<std::mutex> lock(mu_);
        rate_bps_ = bytes_per_sec;
        tokens_ = bytes_per_sec;
        last_refill_ = Clock::now();
    }

    // Milliseconds the caller must sleep BEFORE issuing a read of `bytes`.
    // Disabled (or within budget) returns 0.
    [[nodiscard]] std::uint64_t Take(std::uint64_t bytes) {
        std::lock_guard<std::mutex> lock(mu_);
        if (rate_bps_ == 0 || bytes == 0) return 0;
        const auto now = Clock::now();
        const auto elapsed_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_refill_).count();
        if (elapsed_ns > 0) {
            // Credit at most one second per call: a long idle must not mint an
            // unbounded token pile (and elapsed_ns * rate cannot overflow).
            const auto capped_ns =
                static_cast<std::uint64_t>(std::min<std::int64_t>(elapsed_ns, 1'000'000'000));
            const std::uint64_t add = capped_ns * rate_bps_ / 1'000'000'000ull;
            tokens_ = std::min(tokens_ + add, rate_bps_);
            last_refill_ = now;
        }
        if (tokens_ >= bytes) {
            tokens_ -= bytes;
            return 0;
        }
        const std::uint64_t need = bytes - tokens_;
        // ceil(need * 1000 / rate) ms — rounding up keeps the budget honest.
        const std::uint64_t wait_ms = (need * 1000ull + rate_bps_ - 1) / rate_bps_;
        tokens_ = 0;
        return wait_ms;
    }

    [[nodiscard]] std::uint64_t RateBytesPerSec() const {
        std::lock_guard<std::mutex> lock(mu_);
        return rate_bps_;
    }

 private:
    mutable std::mutex mu_;
    std::uint64_t rate_bps_ = 0;
    std::uint64_t tokens_ = 0;
    Clock::time_point last_refill_ = Clock::now();
};

}  // namespace bbx::core
