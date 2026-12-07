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
template <class FenceOwner>
[[nodiscard]] bool WaitForRetirement(FenceOwner& owner, std::uint64_t required) {
    if (owner.DeviceLost()) return false;
    const auto completed = owner.CompletedValue();
    if (completed == kFenceDeviceRemoved) return false;
    if (!FenceReached(completed, required) && !owner.WaitFor(required)) return false;
    return !owner.DeviceLost() && FenceReached(owner.CompletedValue(), required);
}

}  // namespace bbx::d3d12
