// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <span>
#include <vector>
#include <cstdint>
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

VK_DEFINE_HANDLE(VmaAllocator)

namespace Vulkan {

class Device;
class MemoryMap;
class MemoryAllocation;

/// Hints and requirements for the backing memory type of a commit
enum class MemoryUsage {
    DeviceLocal, ///< Requests device local host visible buffer, falling back to device local
                 ///< memory.
    Upload,      ///< Requires a host visible memory type optimized for CPU to GPU uploads
    Download,    ///< Requires a host visible memory type optimized for GPU to CPU readbacks
    Stream,      ///< Requests device local host visible buffer, falling back host memory.
};

template <typename F>
void ForEachDeviceLocalHostVisibleHeap(const Device& device, F&& f) {
    VkPhysicalDeviceMemoryProperties memory_props = device.GetPhysical().GetMemoryProperties().memoryProperties;
    for (size_t i = 0; i < memory_props.memoryTypeCount; i++) {
        VkMemoryType& memory_type = memory_props.memoryTypes[i];
        if ((memory_type.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            (memory_type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            f(memory_type.heapIndex, memory_props.memoryHeaps[memory_type.heapIndex]);
        }
    }
}

/// Ownership handle of a memory commitment.
/// Points to a subregion of a memory allocation.
class MemoryCommit {
public:
    explicit MemoryCommit() noexcept = default;
    explicit MemoryCommit(MemoryAllocation* allocation_, VkDeviceMemory memory_, uint64_t begin_,
                          uint64_t end_) noexcept;
    ~MemoryCommit();

    MemoryCommit& operator=(MemoryCommit&&) noexcept;
    MemoryCommit(MemoryCommit&&) noexcept;

    MemoryCommit& operator=(const MemoryCommit&) = delete;
    MemoryCommit(const MemoryCommit&) = delete;

    /// Returns a host visible memory map.
    /// It will map the backing allocation if it hasn't been mapped before.
    std::span<uint8_t> Map();

    /// Returns the Vulkan memory handler.
    VkDeviceMemory Memory() const {
        return memory;
    }

    /// Returns the start position of the commit relative to the allocation.
    VkDeviceSize Offset() const {
        return static_cast<VkDeviceSize>(begin);
    }

private:
    void Release();

    MemoryAllocation* allocation{}; ///< Pointer to the large memory allocation.
    VkDeviceMemory memory{};        ///< Vulkan device memory handler.
    uint64_t begin{};                    ///< Beginning offset in bytes to where the commit exists.
    uint64_t end{};                      ///< Offset in bytes where the commit ends.
    std::span<uint8_t> span;             ///< Host visible memory span. Empty if not queried before.
};

/// Memory allocator container.
/// Allocates and releases memory allocations on demand.
class MemoryAllocator {
    friend MemoryAllocation;

public:
    /**
     * Construct memory allocator
     *
     * @param device_             Device to allocate from
     *
     * @throw vk::Exception on failure
     */
    explicit MemoryAllocator(const Device& device_);
    ~MemoryAllocator();

    MemoryAllocator& operator=(const MemoryAllocator&) = delete;
    MemoryAllocator(const MemoryAllocator&) = delete;

    /// Dedicated images bypass the allocator's shared memory blocks.
    vk::Image CreateImage(const VkImageCreateInfo& ci, bool dedicated = false) const;

    /// CreateImage, but a null image instead of an exception when there is no memory for it.
    vk::Image TryCreateImage(const VkImageCreateInfo& ci) const;

    vk::Image CreateTransientImage(const VkImageCreateInfo& ci) const;

    vk::Buffer CreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) const;

    /// Device memory of an integrated GPU, mapped so that the host can read it in place
    vk::Buffer TryCreateMappedBuffer(const VkBufferCreateInfo& ci) const;

    /// CreateBuffer, but a null buffer instead of an exception when there is no memory for it.
    vk::Buffer TryCreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) const;

    /// Creates an image for short use in device memory of its own, so that the memory in use that
    /// the driver reports rises and falls by exactly its size. Adds that size to counted_bytes.
    /// Null when there is no memory for it
    vk::Image TryCreateTemporaryImage(const VkImageCreateInfo& ci, uint64_t& counted_bytes) const;

    /// The same for a buffer
    vk::Buffer TryCreateTemporaryBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                        uint64_t& counted_bytes) const;

    /// Sets the counted bytes of all temporary images and buffers that exist now
    void SetTemporaryMemory(uint64_t bytes) {
        temporary_memory = bytes;
    }

    /// Memory in use as the driver reports it, without the temporary images and buffers
    uint64_t GetLastingMemoryUsage() const;

    /**
     * Commits a memory with the specified requirements.
     *
     * @param requirements Requirements returned from a Vulkan call.
     * @param usage        Indicates how the memory will be used.
     *
     * @returns A memory commit.
     */
    MemoryCommit Commit(const VkMemoryRequirements& requirements, MemoryUsage usage);

    /// Commits memory required by the buffer and binds it.
    MemoryCommit Commit(const vk::Buffer& buffer, MemoryUsage usage);

private:
    /// CreateBuffer's body; the buffer is left null when the result is an error.
    VkResult AllocateImage(const VkImageCreateInfo& ci, bool dedicated, vk::Image& image) const;

    VkResult AllocateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage, vk::Buffer& buffer,
                            VkFlags extra_flags = 0,
                            VkMemoryPropertyFlags required_flags = 0) const;

    /// Bytes of an allocation if the device's memory usage counts its heap, else 0
    uint64_t CountedBytes(uint32_t memory_type, VkDeviceSize size) const;

    /// Tries to allocate a chunk of memory.
    bool TryAllocMemory(VkMemoryPropertyFlags flags, uint32_t type_mask, uint64_t size);

    /// Releases a chunk of memory.
    void ReleaseMemory(MemoryAllocation* alloc);

    /// Tries to allocate a memory commit.
    std::optional<MemoryCommit> TryCommit(const VkMemoryRequirements& requirements,
                                          VkMemoryPropertyFlags flags);

    /// Returns the fastest compatible memory property flags from the wanted flags.
    VkMemoryPropertyFlags MemoryPropertyFlags(uint32_t type_mask, VkMemoryPropertyFlags flags) const;

    /// Returns index to the fastest memory type compatible with the passed requirements.
    std::optional<uint32_t> FindType(VkMemoryPropertyFlags flags, uint32_t type_mask) const;

    const Device& device;                                       ///< Device handle.
    VmaAllocator allocator;                                     ///< Vma allocator.
    const VkPhysicalDeviceMemoryProperties properties;          ///< Physical device properties.
    uint64_t temporary_memory = 0; ///< Bytes that GetLastingMemoryUsage leaves out
    std::vector<std::unique_ptr<MemoryAllocation>> allocations; ///< Current allocations.
    VkDeviceSize buffer_image_granularity; // The granularity for adjacent offsets between buffers
                                           // and optimal images
    uint32_t valid_memory_types{~0u};
};

} // namespace Vulkan
