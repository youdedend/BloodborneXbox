#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace gpu {

// One shader-addressable range of GPU-owned guest memory. The cap keeps the
// offset within Dozen's shader-model-6.4 buffer address representation.
class GuestGpuPages {
public:
    static constexpr VkDeviceSize page_size = 64u << 10;
    static constexpr VkDeviceSize max_buffer_size = 1ull << 30;

    struct Range {
        VkDeviceSize offset;
        VkDeviceSize size;
    };
    struct Transfer {
        Range guest;
        VkDeviceSize staging_offset;
    };
    enum class Direction { Upload, Readback };

    GuestGpuPages() = default;
    GuestGpuPages(const GuestGpuPages&) = delete;
    GuestGpuPages& operator=(const GuestGpuPages&) = delete;

    // The device must outlive the range.
    ~GuestGpuPages() {
        if (!buffer_) return;
        device_idle_(device_);
        destroy_buffer_(device_, buffer_, nullptr);
        for (const auto& block : live_) free_(device_, block.memory, nullptr);
        if (!evicting_)
            for (const auto& block : pending_) free_(device_, block.memory, nullptr);
    }

    VkResult reserve(VkDevice device, PFN_vkGetDeviceProcAddr get_proc,
                     const VkPhysicalDeviceMemoryProperties& memory, VkDeviceSize size,
                     VkDeviceSize budget) {
        if (buffer_ || !device || !get_proc || !size || size > max_buffer_size || !aligned(size) ||
            !aligned(budget) || !budget || budget > size) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        device_ = device;
#define GUEST_PROC(member, name) member = reinterpret_cast<PFN_##name>(get_proc(device, #name)); if (!member) return VK_ERROR_FEATURE_NOT_PRESENT
        GUEST_PROC(create_buffer_, vkCreateBuffer);
        GUEST_PROC(destroy_buffer_, vkDestroyBuffer);
        GUEST_PROC(requirements_, vkGetBufferMemoryRequirements);
        GUEST_PROC(get_address_, vkGetBufferDeviceAddress);
        GUEST_PROC(allocate_, vkAllocateMemory);
        GUEST_PROC(free_, vkFreeMemory);
        GUEST_PROC(bind_sparse_, vkQueueBindSparse);
        GUEST_PROC(fence_status_, vkGetFenceStatus);
        GUEST_PROC(device_idle_, vkDeviceWaitIdle);
        GUEST_PROC(copy_buffer_, vkCmdCopyBuffer);
        GUEST_PROC(barrier_, vkCmdPipelineBarrier);
#undef GUEST_PROC

        live_.reserve(static_cast<std::size_t>(budget / page_size));
        resident_.assign(static_cast<std::size_t>(size / page_size), 0);
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
        info.size = size;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        VkBuffer candidate = VK_NULL_HANDLE;
        const auto result = create_buffer_(device, &info, nullptr, &candidate);
        if (result != VK_SUCCESS) return result;
        buffer_ = candidate;

        VkMemoryRequirements requirements{};
        requirements_(device, buffer_, &requirements);
        VkBufferDeviceAddressInfo address_info{};
        address_info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        address_info.buffer = buffer_;
        address_ = get_address_(device, &address_info);
        bool local = false;
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) &&
                (memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                memory_type_ = i;
                local = true;
                break;
            }
        }
        if (!local || !address_ || requirements.alignment != page_size) {
            destroy_buffer_(device, std::exchange(buffer_, VK_NULL_HANDLE), nullptr);
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        size_ = size;
        budget_ = budget;
        return VK_SUCCESS;
    }

    // The caller owns queue synchronization and supplies an unsignaled fence.
    // The fence must remain valid until finish() observes completion.
    VkResult make_resident(VkQueue queue, VkFence fence, std::span<const Range> ranges) {
        if (pending_fence_) return VK_NOT_READY;
        if (!buffer_ || !queue || !fence) return VK_ERROR_INITIALIZATION_FAILED;

        // Compute the unique pages for this request before reserving memory.
        auto covered = resident_;
        auto remaining = budget_ - resident_bytes_;
        bool needed = false;
        for (const auto range : ranges) {
            if (!valid(range) || !aligned(range.offset) || !aligned(range.size))
                return VK_ERROR_INITIALIZATION_FAILED;
            for (auto page = range.offset / page_size; page < (range.offset + range.size) / page_size; ++page) {
                if (covered[page]) continue;
                if (remaining < page_size) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                remaining -= page_size;
                covered[page] = 2;
                needed = true;
            }
        }
        if (!needed) return VK_SUCCESS;
        if (fence_status_(device_, fence) != VK_NOT_READY) return VK_ERROR_INITIALIZATION_FAILED;

        // Group adjacent pages into heaps while keeping individual allocations
        // modest enough for reuse and eviction on a tight console budget.
        constexpr VkDeviceSize max_pages_per_allocation = (4u << 20) / page_size;
        std::vector<Range> missing;
        for (std::size_t page = 0; page < covered.size();) {
            if (covered[page] != 2) {
                ++page;
                continue;
            }
            const auto first = page;
            do { ++page; } while (page < covered.size() && covered[page] == 2 &&
                                  page - first < max_pages_per_allocation);
            missing.push_back({first * page_size, (page - first) * page_size});
        }
        std::vector<Block> allocations;
        std::vector<VkSparseMemoryBind> bindings;
        allocations.reserve(missing.size());
        bindings.reserve(missing.size());
        VkMemoryAllocateFlagsInfo flags{};
        flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        auto result = VK_SUCCESS;
        for (const auto range : missing) {
            VkMemoryAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            info.pNext = &flags;
            info.allocationSize = range.size;
            info.memoryTypeIndex = memory_type_;
            VkDeviceMemory backing = VK_NULL_HANDLE;
            result = allocate_(device_, &info, nullptr, &backing);
            if (result != VK_SUCCESS) break;
            allocations.push_back({range, backing});
            bindings.push_back({range.offset, range.size, backing, 0, 0});
        }
        if (result == VK_SUCCESS) result = bind(queue, fence, bindings);
        if (result != VK_SUCCESS) {
            for (const auto& block : allocations) free_(device_, block.memory, nullptr);
            return result;
        }
        pending_ = std::move(allocations);
        pending_fence_ = fence;
        return VK_SUCCESS;
    }

    // The caller retires earlier GPU work and writes dirty bytes back before
    // releasing complete backing blocks. Their heap lives until the unbind fence.
    VkResult release(VkQueue queue, VkFence fence, Range range) {
        if (pending_fence_) return VK_NOT_READY;
        if (!buffer_ || !queue || !fence || !valid(range) || !aligned(range.offset) || !aligned(range.size))
            return VK_ERROR_INITIALIZATION_FAILED;
        std::vector<Block> released;
        std::vector<VkSparseMemoryBind> bindings;
        for (const auto& block : live_) {
            const auto begin = block.range.offset;
            const auto end = begin + block.range.size;
            if (end <= range.offset || begin >= range.offset + range.size) continue;
            if (begin < range.offset || end > range.offset + range.size) return VK_ERROR_INITIALIZATION_FAILED;
            released.push_back(block);
            bindings.push_back({begin, block.range.size, VK_NULL_HANDLE, 0, 0});
        }
        if (released.empty()) return VK_SUCCESS;
        if (fence_status_(device_, fence) != VK_NOT_READY) return VK_ERROR_INITIALIZATION_FAILED;
        const auto result = bind(queue, fence, bindings);
        if (result != VK_SUCCESS) return result;
        pending_ = std::move(released);
        pending_fence_ = fence;
        evicting_ = true;
        return VK_SUCCESS;
    }

    VkResult finish() {
        if (!pending_fence_) return VK_SUCCESS;
        const auto result = fence_status_(device_, pending_fence_);
        if (result != VK_SUCCESS) return result;
        for (const auto& block : pending_) {
            const auto first = block.range.offset / page_size;
            const auto pages = block.range.size / page_size;
            std::fill_n(resident_.begin() + first, pages, evicting_ ? 0 : 1);
            if (evicting_) {
                std::erase_if(live_, [&](const Block& live) { return live.memory == block.memory; });
                free_(device_, block.memory, nullptr);
                resident_bytes_ -= block.range.size;
            } else {
                live_.push_back(block);
                resident_bytes_ += block.range.size;
            }
        }
        evicting_ = false;
        pending_fence_ = VK_NULL_HANDLE;
        pending_.clear();
        return VK_SUCCESS;
    }

    VkDeviceAddress address(Range range) const {
        if (!valid(range) || evicting_) return 0;
        for (auto page = range.offset / page_size; page <= (range.offset + range.size - 1) / page_size; ++page)
            if (!resident_[page]) return 0;
        return address_ + range.offset;
    }
    // Record staged transfers outside a render pass. The submission fence
    // owns the staging allocation until the caller consumes the results.
    VkResult record_transfers(VkCommandBuffer command, VkBuffer staging, VkDeviceSize staging_size,
                              Direction direction, std::span<const Transfer> transfers) const {
        if (!command || !staging || staging == buffer_ || !buffer_) return VK_ERROR_INITIALIZATION_FAILED;
        if (transfers.empty()) return VK_SUCCESS;
        const bool upload = direction == Direction::Upload;
        std::vector<VkBufferCopy> copies;
        copies.reserve(transfers.size());
        for (const auto& transfer : transfers) {
            if (!address(transfer.guest) || transfer.staging_offset >= staging_size ||
                transfer.guest.size > staging_size - transfer.staging_offset)
                return VK_ERROR_INITIALIZATION_FAILED;
            const auto source = upload ? transfer.staging_offset : transfer.guest.offset;
            const auto destination = upload ? transfer.guest.offset : transfer.staging_offset;
            copies.push_back({source, destination, transfer.guest.size});
        }

        VkMemoryBarrier before{};
        before.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        before.srcAccessMask = upload ? VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_MEMORY_WRITE_BIT;
        before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        const VkPipelineStageFlags previous = upload ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT :
                                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        barrier_(command, previous, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
        copy_buffer_(command, upload ? staging : buffer_, upload ? buffer_ : staging,
                     static_cast<std::uint32_t>(copies.size()), copies.data());
        VkMemoryBarrier after{};
        after.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after.dstAccessMask = upload ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_HOST_READ_BIT;
        barrier_(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 upload ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_HOST_BIT,
                 0, 1, &after, 0, nullptr, 0, nullptr);
        return VK_SUCCESS;
    }

    // Publish the dirty pieces of a completed readback to one writable CPU
    // view of the guest backing. A transfer can include padding for staging,
    // but only the selected byte ranges are written here.
    VkResult write_back(VkFence submitted, const void* staging, VkDeviceSize staging_size, void* guest_view,
                        Range mapped_guest, std::span<const Transfer> written) const {
        if (!submitted || !staging || !guest_view || !valid(mapped_guest)) return VK_ERROR_INITIALIZATION_FAILED;
        const auto status = fence_status_(device_, submitted);
        if (status != VK_SUCCESS) return status;
        for (const auto& dirty : written) {
            if (!valid(dirty.guest) || dirty.guest.offset < mapped_guest.offset ||
                dirty.guest.offset - mapped_guest.offset >= mapped_guest.size ||
                dirty.guest.size > mapped_guest.size - (dirty.guest.offset - mapped_guest.offset) ||
                dirty.staging_offset >= staging_size || dirty.guest.size > staging_size - dirty.staging_offset)
                return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto* read = static_cast<const std::uint8_t*>(staging);
        auto* write = static_cast<std::uint8_t*>(guest_view);
        for (const auto& dirty : written)
            std::memcpy(write + (dirty.guest.offset - mapped_guest.offset), read + dirty.staging_offset, dirty.guest.size);
        return VK_SUCCESS;
    }

    VkBuffer buffer() const { return buffer_; }
    VkDeviceSize resident_bytes() const { return resident_bytes_; }
    bool pending() const { return pending_fence_ != VK_NULL_HANDLE; }

private:
    struct Block {
        Range range;
        VkDeviceMemory memory;
    };

    static bool aligned(VkDeviceSize bytes) { return (bytes & (page_size - 1)) == 0; }
    bool valid(Range range) const {
        return range.size && range.offset < size_ && range.size <= size_ - range.offset;
    }
    VkResult bind(VkQueue queue, VkFence fence, std::span<const VkSparseMemoryBind> bindings) {
        const VkSparseBufferMemoryBindInfo buffer_binding{buffer_, static_cast<std::uint32_t>(bindings.size()), bindings.data()};
        VkBindSparseInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
        info.bufferBindCount = 1;
        info.pBufferBinds = &buffer_binding;
        return bind_sparse_(queue, 1, &info, fence);
    }

    VkDevice device_ = VK_NULL_HANDLE;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceAddress address_ = 0;
    VkDeviceSize size_ = 0, budget_ = 0, resident_bytes_ = 0;
    std::uint32_t memory_type_ = 0;
    std::vector<std::uint8_t> resident_;
    std::vector<Block> live_, pending_;
    VkFence pending_fence_ = VK_NULL_HANDLE;
    bool evicting_ = false;
    PFN_vkCreateBuffer create_buffer_ = nullptr;
    PFN_vkDestroyBuffer destroy_buffer_ = nullptr;
    PFN_vkGetBufferMemoryRequirements requirements_ = nullptr;
    PFN_vkGetBufferDeviceAddress get_address_ = nullptr;
    PFN_vkAllocateMemory allocate_ = nullptr;
    PFN_vkFreeMemory free_ = nullptr;
    PFN_vkQueueBindSparse bind_sparse_ = nullptr;
    PFN_vkGetFenceStatus fence_status_ = nullptr;
    PFN_vkDeviceWaitIdle device_idle_ = nullptr;
    PFN_vkCmdCopyBuffer copy_buffer_ = nullptr;
    PFN_vkCmdPipelineBarrier barrier_ = nullptr;
};

// Offline smoke check for the device-owned path: two distant tiles,
// pressure at the physical cap, and ordered unbind/rebind.
inline VkResult probe_guest_gpu_pages(VkDevice device, PFN_vkGetDeviceProcAddr get_proc, std::uint32_t family,
                               const VkPhysicalDeviceMemoryProperties& types) {
#define PROC(name) const auto name = reinterpret_cast<PFN_##name>(get_proc(device, #name))
    PROC(vkGetDeviceQueue);
    PROC(vkCreateFence);
    PROC(vkDestroyFence);
    PROC(vkWaitForFences);
    PROC(vkResetFences);
#undef PROC
    if (!vkGetDeviceQueue || !vkCreateFence || !vkDestroyFence || !vkWaitForFences || !vkResetFences)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);
    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (const auto result = vkCreateFence(device, &fence_info, nullptr, &fence); result != VK_SUCCESS) return result;
    const auto exercise = [&] {
        constexpr auto tile = GuestGpuPages::page_size;
        constexpr auto second = 224ull << 20;
        const GuestGpuPages::Range spans[]{{0, tile}, {second, tile}, {0, tile}};
        const GuestGpuPages::Range third{second + tile, tile};
        GuestGpuPages storage;
        auto result = storage.reserve(device, get_proc, types, 1ull << 30, 2 * tile);
        if (result != VK_SUCCESS) return result;
        if (storage.address(spans[0]) || storage.resident_bytes()) return VK_ERROR_UNKNOWN;
        result = storage.make_resident(queue, fence, spans);
        if (result != VK_SUCCESS) return result;
        if (!storage.pending() || storage.address(spans[0]) ||
            storage.make_resident(queue, fence, {&third, 1}) != VK_NOT_READY) return VK_ERROR_UNKNOWN;
        const auto publish = [&] {
            const auto completed = vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull);
            if (completed != VK_SUCCESS) return completed;
            const auto finished = storage.finish();
            if (finished != VK_SUCCESS) return finished;
            return vkResetFences(device, 1, &fence);
        };
        if ((result = publish()) != VK_SUCCESS) return result;
        const auto base = storage.address(spans[0]);
        if (!base || storage.address(spans[1]) != base + second ||
            storage.address(third) || storage.resident_bytes() != 2 * tile) return VK_ERROR_UNKNOWN;
        if (storage.make_resident(queue, fence, {&third, 1}) != VK_ERROR_OUT_OF_DEVICE_MEMORY ||
            storage.resident_bytes() != 2 * tile || storage.pending()) return VK_ERROR_UNKNOWN;

        result = storage.release(queue, fence, spans[1]);
        if (result != VK_SUCCESS) return result;
        if (storage.resident_bytes() != 2 * tile || storage.address(spans[1])) return VK_ERROR_UNKNOWN;
        if ((result = publish()) != VK_SUCCESS) return result;
        if (storage.resident_bytes() != tile || storage.address(spans[1])) return VK_ERROR_UNKNOWN;
        result = storage.make_resident(queue, fence, {&third, 1});
        if (result != VK_SUCCESS) return result;
        if ((result = publish()) != VK_SUCCESS) return result;
        if (storage.address(spans[0]) != base || storage.address(third) != base + third.offset ||
            storage.resident_bytes() != 2 * tile) return VK_ERROR_UNKNOWN;
        return VK_SUCCESS;
    };
    const auto result = exercise();
    vkDestroyFence(device, fence, nullptr);
    return result;
}

} // namespace gpu
