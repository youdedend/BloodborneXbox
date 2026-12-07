// SPDX-License-Identifier: GPL-3.0-or-later
// Portable Xbox resource-cap helpers: strict CPU core partitioning (reserving
// lowest cores for Xbox OS, DWM, UI/Present, and the hardware watchdog), guest
// affinity clamping, heavy guest worker thread-pool classification, and the
// DXGI Present latency cooldown/abort tripwire.
//
// Zero Win32 dependencies so every edge case runs in host unit tests.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace bbx::core {

inline constexpr std::uint32_t kDefaultReserveOsCores = 2u;
inline constexpr std::uint32_t kDefaultGuestMaxCores = 4u;
inline constexpr std::uint32_t kDefaultMaxCpBacklog = 2u;
inline constexpr std::uint64_t kDefaultMaxPresentMsAbort = 1800u;
inline constexpr std::uint64_t kDefaultPresentWarnMs = 500u;
inline constexpr std::uint64_t kDefaultPresentConsecutiveAbortMs = 1000u;
inline constexpr std::uint32_t kDefaultPresentCooldownMs = 50u;

struct CpuAffinityPartition {
    std::uint64_t process_mask = 0;
    std::uint64_t os_ui_mask = 0;
    std::uint64_t watchdog_mask = 0;
    std::uint64_t ui_mask = 0;
    std::uint64_t guest_core_mask = 0;
    std::uint32_t total_cores = 0;
    std::uint32_t reserved_cores = 0;
    std::uint32_t guest_cores = 0;
};

[[nodiscard]] inline std::uint32_t Popcount64(std::uint64_t bits) {
    std::uint32_t n = 0;
    while (bits != 0) {
        bits &= (bits - 1u);
        ++n;
    }
    return n;
}

// Partition `process_mask` into dedicated OS/UI/Watchdog cores (the lowest set
// bits) and a strictly disjoint `guest_core_mask` capped at `guest_max_cores`.
//
// Rules:
// - When total_cores <= 1: no split is possible; all masks equal process_mask.
// - When total_cores <= 4: at most 1 OS core is reserved (so guest keeps 3).
// - When total_cores >= 5: up to `reserve_os_cores` (default 2, leaving >= 1
//   for guest) lowest set bits are reserved for OS / DWM / UI / Watchdog.
// - `watchdog_mask` gets the 1st lowest set bit (Core 0); `ui_mask` gets the
//   2nd lowest set bit (Core 1) when >= 2 cores are reserved (or Core 0 when
//   only 1 is reserved).
// - `guest_core_mask` takes up to `guest_max_cores` lowest remaining bits from
//   `process_mask & ~os_ui_mask` (never touching reserved OS/UI/watchdog bits).
[[nodiscard]] inline CpuAffinityPartition ComputeCpuAffinityPartition(
    std::uint64_t process_mask, std::uint32_t reserve_os_cores = kDefaultReserveOsCores,
    std::uint32_t guest_max_cores = kDefaultGuestMaxCores) {
    CpuAffinityPartition out{};
    out.process_mask = process_mask;
    out.total_cores = Popcount64(process_mask);
    if (out.total_cores == 0) return out;

    if (guest_max_cores == 0) guest_max_cores = 1u;

    // Extract set core bit positions in ascending order (0..63).
    std::uint64_t bits[64]{};
    std::uint32_t count = 0;
    std::uint64_t rem = process_mask;
    while (rem != 0 && count < 64u) {
        const std::uint64_t lsb = rem & (~rem + 1u);
        bits[count++] = lsb;
        rem ^= lsb;
    }

    if (count == 1u) {
        out.os_ui_mask = bits[0];
        out.watchdog_mask = bits[0];
        out.ui_mask = bits[0];
        out.guest_core_mask = bits[0];
        out.reserved_cores = 0;
        out.guest_cores = 1u;
        return out;
    }

    const std::uint32_t max_reserve = (count <= 4u) ? 1u : (count - 1u);
    const std::uint32_t eff_reserve = std::min(reserve_os_cores, max_reserve);
    out.reserved_cores = eff_reserve;

    for (std::uint32_t i = 0; i < eff_reserve; ++i) {
        out.os_ui_mask |= bits[i];
    }
    if (eff_reserve >= 2u) {
        out.watchdog_mask = bits[0];
        out.ui_mask = bits[1];
    } else if (eff_reserve == 1u) {
        out.watchdog_mask = bits[0];
        out.ui_mask = bits[0];
    } else {
        out.watchdog_mask = bits[0];
        out.ui_mask = bits[1];
    }

    const std::uint32_t guest_start = eff_reserve;
    for (std::uint32_t i = guest_start; i < count && out.guest_cores < guest_max_cores; ++i) {
        out.guest_core_mask |= bits[i];
        ++out.guest_cores;
    }
    return out;
}

// Clamp any guest-requested affinity mask into `guest_core_mask`. If the
// intersection is empty (e.g. a guest thread tries to pin itself onto Core 0
// or Core 1), fall back to the full `guest_core_mask`.
[[nodiscard]] inline std::uint64_t ClampGuestAffinityMask(std::uint64_t requested_mask,
                                                          std::uint64_t guest_core_mask) {
    if (guest_core_mask == 0) return requested_mask;
    const std::uint64_t clipped = requested_mask & guest_core_mask;
    return clipped != 0 ? clipped : guest_core_mask;
}

// Classify Bloodborne's heavy background worker pools that should be demoted
// to THREAD_PRIORITY_LOWEST on Xbox Series X|S so they cannot preempt audio,
// rendering control, or the OS. Never matches host threads (`ui-main`,
// `watchdog`, `deadman`, `telemetry`, etc.).
[[nodiscard]] inline bool IsHeavyGuestWorkerThreadName(const char* name) {
    if (name == nullptr || name[0] == '\0') return false;
    static constexpr const char* kPrefixes[] = {
        "HavokWorkerThread",
        "SpClothVertexUpdate",
        "EzWorkPool",
        "Core.Res.PostProcessor",
        "NexusRevolution",
    };
    for (const char* prefix : kPrefixes) {
        const std::size_t len = std::strlen(prefix);
        if (std::strncmp(name, prefix, len) == 0) return true;
    }
    return false;
}

struct PresentLatencyAction {
    bool warn = false;
    bool cooldown = false;
    bool abort = false;
    std::uint32_t cooldown_ms = 0;
    std::uint32_t consecutive_slow = 0;
    std::uint64_t latency_ms = 0;
    const char* abort_reason = nullptr;
};

// Watches frame present latency (max of end_frame_ms and dxgi_present_ms):
// - > 500 ms: emit warning and request a 50 ms cooldown pause so DWM / driver
//   can drain.
// - 2 consecutive frames > 1,000 ms: abort before the next frame hard-locks
//   the Xbox kernel.
// - Any single frame > `single_abort_ms` (default 1,800 ms, configurable via
//   `[xbox] max_present_ms_abort`): abort immediately.
class PresentLatencyTripwire {
public:
    explicit PresentLatencyTripwire(
        std::uint64_t single_abort_ms = kDefaultMaxPresentMsAbort,
        std::uint64_t warn_ms = kDefaultPresentWarnMs,
        std::uint64_t consecutive_abort_ms = kDefaultPresentConsecutiveAbortMs,
        std::uint32_t cooldown_ms = kDefaultPresentCooldownMs)
        : single_abort_ms_(single_abort_ms),
          warn_ms_(warn_ms),
          consecutive_abort_ms_(consecutive_abort_ms),
          cooldown_ms_(cooldown_ms) {}

    void Configure(std::uint64_t single_abort_ms) {
        single_abort_ms_ = single_abort_ms;
        consecutive_slow_ = 0;
    }

    void Reset() { consecutive_slow_ = 0; }

    [[nodiscard]] std::uint64_t SingleAbortMs() const { return single_abort_ms_; }
    [[nodiscard]] std::uint32_t ConsecutiveSlow() const { return consecutive_slow_; }

    PresentLatencyAction Observe(std::uint64_t end_frame_ms, std::uint64_t dxgi_present_ms) {
        PresentLatencyAction a{};
        const std::uint64_t latency =
            end_frame_ms > dxgi_present_ms ? end_frame_ms : dxgi_present_ms;
        a.latency_ms = latency;

        if (latency > consecutive_abort_ms_) {
            ++consecutive_slow_;
        } else {
            consecutive_slow_ = 0;
        }
        a.consecutive_slow = consecutive_slow_;

        if (latency > warn_ms_) {
            a.warn = true;
            a.cooldown = true;
            a.cooldown_ms = cooldown_ms_;
        }

        if (single_abort_ms_ > 0 && latency > single_abort_ms_) {
            a.abort = true;
            a.warn = true;
            a.cooldown = false;
            a.cooldown_ms = 0;
            a.abort_reason = "watchdog: single DXGI present exceeded max_present_ms_abort";
        } else if (consecutive_slow_ >= 2u) {
            a.abort = true;
            a.warn = true;
            a.cooldown = false;
            a.cooldown_ms = 0;
            a.abort_reason = "watchdog: 2 consecutive DXGI presents exceeded 1000 ms";
        }
        return a;
    }

private:
    std::uint64_t single_abort_ms_ = kDefaultMaxPresentMsAbort;
    std::uint64_t warn_ms_ = kDefaultPresentWarnMs;
    std::uint64_t consecutive_abort_ms_ = kDefaultPresentConsecutiveAbortMs;
    std::uint32_t cooldown_ms_ = kDefaultPresentCooldownMs;
    std::uint32_t consecutive_slow_ = 0;
};

}  // namespace bbx::core
