#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <vulkan/vulkan.h>

namespace owned_guest_memory {

// A fixed physical window and its CPU view live as long as the Vulkan buffer.
// Cached descriptors may still reference pages from an earlier recording.
class Transfers {
public:
    static constexpr std::uint64_t budget = 768ull << 20;

    bool fits(std::uint64_t bytes) {
        const std::lock_guard lock(mutex_);
        return bytes <= budget - allocated_;
    }

    bool add(VkBuffer buffer, void* guest, void* gpu, std::uint64_t size, std::uint64_t allocation) {
        const std::lock_guard lock(mutex_);
        try {
            Buffer info{static_cast<std::byte*>(guest), static_cast<std::byte*>(gpu), size, allocation, {}};
            info.pages.resize((size + page_size - 1) / page_size);
            if (!buffers_.emplace(buffer, std::move(info)).second) return false;
        } catch (const std::bad_alloc&) {
            return false;
        }
        allocated_ += allocation;
        return true;
    }

    bool remove(VkBuffer buffer) {
        const std::lock_guard lock(mutex_);
        const auto it = buffers_.find(buffer);
        if (it == buffers_.end()) return false;
        allocated_ -= it->second.allocation;
        buffers_.erase(it);
        return true;
    }

    void reference(VkBuffer buffer, std::uint64_t start, std::uint64_t bytes) {
        const std::lock_guard lock(mutex_);
        const auto it = buffers_.find(buffer);
        if (it == buffers_.end() || !bytes || start >= it->second.size) return;
        auto& b = it->second;
        const auto end = start + std::min(bytes, b.size - start);
        std::fill(b.pages.begin() + start / page_size, b.pages.begin() + (end + page_size - 1) / page_size, std::uint8_t{1});
    }

    // Called with the recording complete and before any GPU work can read
    // the mappings. Retain the CPU values submitted with this work so later
    // guest stores are never mistaken for GPU writes.
    bool prepare() {
        const std::lock_guard lock(mutex_);
        discard();
        std::size_t bytes = 0;
        try {
            for (auto& [handle, b] : buffers_) {
                for (std::size_t p = 0; p < b.pages.size();) {
                    if (!b.pages[p]) {
                        ++p;
                        continue;
                    }
                    const auto start = p * page_size;
                    do { ++p; } while (p < b.pages.size() && b.pages[p]);
                    const auto count = std::min<std::uint64_t>(p * page_size, b.size) - start;
                    pending_.push_back({b.guest + start, b.gpu + start, bytes, static_cast<std::size_t>(count)});
                    bytes += count;
                }
            }
            baseline_.resize(bytes);
        } catch (const std::bad_alloc&) {
            discard();
            return false;
        }
        for (const auto& slice : pending_) {
            auto* before = baseline_.data() + slice.position;
            std::memcpy(before, slice.guest, slice.size);
            if (std::memcmp(slice.gpu, before, slice.size) != 0)
                std::memcpy(slice.gpu, before, slice.size);
        }
        return true;
    }

    // A Vulkan fence and the recording's device-to-host barrier have
    // completed. Preserve CPU stores to unrelated words while committing
    // writes to labels and buffers. A simultaneous CPU store to the very
    // same word wins the race.
    void publish() {
        for (const auto& slice : pending_) {
            const auto* before = baseline_.data() + slice.position;
            constexpr std::size_t block = 256;
            for (std::size_t start = 0; start < slice.size; start += block) {
                const auto count = std::min(block, slice.size - start);
                if (std::memcmp(before + start, slice.gpu + start, count) == 0) continue;
                merge(slice.guest + start, slice.gpu + start, before + start, count);
            }
        }
        discard();
    }

    void discard() {
        pending_.clear();
        baseline_.clear();
    }

private:
    static constexpr std::size_t page_size = 4096;

    static void merge(std::byte* guest, const std::byte* gpu, const std::byte* before, std::size_t count) {
        std::size_t i = 0;
        for (; count - i >= sizeof(std::uint32_t); i += sizeof(std::uint32_t)) {
            std::uint32_t initial, updated;
            std::memcpy(&initial, before + i, sizeof(initial));
            std::memcpy(&updated, gpu + i, sizeof(updated));
            if (initial == updated) continue;
            auto& word = *reinterpret_cast<std::uint32_t*>(guest + i);
            std::atomic_ref<std::uint32_t>(word).compare_exchange_strong(initial, updated, std::memory_order_release,
                                                                        std::memory_order_relaxed);
        }
        for (; i < count; ++i) {
            if (before[i] == gpu[i]) continue;
            auto initial = before[i];
            std::atomic_ref<std::byte>(guest[i]).compare_exchange_strong(initial, gpu[i], std::memory_order_release,
                                                                       std::memory_order_relaxed);
        }
    }

    struct Buffer {
        std::byte* guest;
        std::byte* gpu;
        std::uint64_t size;
        std::uint64_t allocation;
        std::vector<std::uint8_t> pages;
    };

    struct Slice {
        std::byte* guest;
        std::byte* gpu;
        std::size_t position;
        std::size_t size;
    };

    std::mutex mutex_;
    std::map<VkBuffer, Buffer> buffers_;
    std::vector<Slice> pending_;
    std::vector<std::byte> baseline_;
    std::uint64_t allocated_ = 0;
};

}  // namespace owned_guest_memory
