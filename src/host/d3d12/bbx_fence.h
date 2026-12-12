// SPDX-License-Identifier: GPL-3.0-or-later
// Shared fence-retirement policy, independent of the Windows SDK.
#pragma once

#include <cstdint>

namespace bbx::d3d12 {

// ID3D12Fence::GetCompletedValue returns UINT64_MAX on device removal. That
// sentinel must never retire every live allocation/descriptor as if it finished.
inline constexpr std::uint64_t kFenceDeviceRemoved = ~std::uint64_t{0};

[[nodiscard]] constexpr bool FenceReached(std::uint64_t completed, std::uint64_t required) {
    return completed != kFenceDeviceRemoved && completed >= required;
}

[[nodiscard]] constexpr std::uint64_t FenceForReclamation(std::uint64_t completed) {
    return completed == kFenceDeviceRemoved ? 0 : completed;
}

// A wait failure is not permission to reset a ring cursor, overwrite upload
// bytes or recycle a descriptor. Re-read after success: the event/wait result
// alone is not proof of completion. Device supplies bounded waits and logging;
// tests exercise the same policy with deterministic fault injection.
// Lock-free owner reads only (Halted()/CompletedValueLockFree()): this runs on
// the MemWrite submit path under gpu_mutex, and live fence queries
// (DeviceLost()/CompletedValue() -> GetCompletedValue) block forever inside a
// wedged driver - run-H's owner=MemWrite freeze. The cached completed value is
// <=250 ms stale and never ahead of the real fence, so the policy stays
// conservative; owner.WaitFor() is the bounded event wait.
template <class FenceOwner>
[[nodiscard]] bool WaitForRetirement(FenceOwner& owner, std::uint64_t required) {
    if (owner.Halted()) return false;
    const auto completed = owner.CompletedValueLockFree();
    if (completed == kFenceDeviceRemoved) return false;
    if (!FenceReached(completed, required) && !owner.WaitFor(required)) return false;
    return !owner.Halted() && FenceReached(owner.CompletedValueLockFree(), required);
}

}  // namespace bbx::d3d12
