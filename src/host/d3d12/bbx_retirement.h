// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "src/host/d3d12/bbx_fence.h"
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace bbx::d3d12 {
[[nodiscard]] constexpr bool DescriptorRegionsOverlap(std::uint32_t a, std::uint32_t an,
                                                       std::uint32_t b, std::uint32_t bn) {
    return an != 0 && bn != 0 && std::uint64_t{a} < std::uint64_t{b} + bn &&
           std::uint64_t{b} < std::uint64_t{a} + an;
}
// Own the payload (including its budget charge) until actual fence completion.
// Failed waits are deliberately not an input. Removal is not completion.
template<class T> class FenceRetirement {
public:
    void Retire(std::uint64_t fence, T payload) { entries_.push_back({fence, std::move(payload)}); }
    std::size_t Collect(std::uint64_t completed, bool lost = false) {
        if (lost || completed == kFenceDeviceRemoved) return 0;
        std::size_t n = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (FenceReached(completed, it->fence)) { it = entries_.erase(it); ++n; }
            else ++it;
        }
        return n;
    }
    template<class Predicate> bool Any(Predicate predicate) const {
        for (const auto& entry : entries_) if (predicate(entry.payload)) return true;
        return false;
    }
    bool empty() const { return entries_.empty(); }
    std::size_t size() const { return entries_.size(); }
private:
    struct Entry { std::uint64_t fence; T payload; };
    std::vector<Entry> entries_;
};

// Copy-on-write space3 descriptor tables. A recorded, not yet submitted list
// pins its version just as strongly as an in-flight submission. One guest queue
// records at a time; the session flushes the other recorder before switching.
class GuestTableVersions {
public:
    static constexpr std::uint32_t kCount = 8;
    static constexpr std::uint32_t kUnavailable = ~0u;
    void Reference() { slots_[current_].recorded = true; }
    void Submitted(std::uint64_t fence) {
        for (auto& slot : slots_) if (slot.recorded) {
            slot.fence = fence > slot.fence ? fence : slot.fence;
            slot.recorded = false;
        }
    }
    std::uint32_t Writable(std::uint64_t completed, bool lost) const {
        if (lost || completed == kFenceDeviceRemoved) return kUnavailable;
        // Do not mutate a table even if the fence completed while another list
        // still has a recorded reference to it.
        for (std::uint32_t n = 0; n < kCount; ++n) {
            const auto i = (current_ + n) % kCount;
            if (!slots_[i].recorded && FenceReached(completed, slots_[i].fence)) return i;
        }
        return kUnavailable;
    }
    std::uint64_t LastFence() const {
        std::uint64_t last = 0;
        for (const auto& slot : slots_) if (slot.fence > last) last = slot.fence;
        return last;
    }
    bool HasRecorded() const {
        for (const auto& slot : slots_) if (slot.recorded) return true;
        return false;
    }
    void Publish(std::uint32_t slot) { current_ = slot; }
    std::uint32_t current() const { return current_; }
private:
    struct Slot { std::uint64_t fence = 0; bool recorded = false; };
    std::array<Slot, kCount> slots_{};
    std::uint32_t current_ = 0;
};
} // namespace bbx::d3d12
