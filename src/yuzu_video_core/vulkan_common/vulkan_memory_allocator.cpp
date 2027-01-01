// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <optional>
#include <vector>

#include "common/alignment.h"
#include <array>
#include <cstdint>
#include "common/literals.h"
#include "common/polyfill_ranges.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_video_core/vulkan_common/vma.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
namespace {
struct Range {
    uint64_t begin;
    uint64_t end;

    [[nodiscard]] bool Contains(uint64_t iterator, uint64_t size) const noexcept {
        return iterator < end && begin < iterator + size;
    }
};

[[nodiscard]] uint64_t AllocationChunkSize(uint64_t required_size) {
    static constexpr std::array<uint64_t, 13> sizes{
        0x1000ULL << 10,  0x1400ULL << 10,  0x1800ULL << 10,  0x1c00ULL << 10, 0x2000ULL << 10,
        0x3200ULL << 10,  0x4000ULL << 10,  0x6000ULL << 10,  0x8000ULL << 10, 0xA000ULL << 10,
        0x10000ULL << 10, 0x18000ULL << 10, 0x20000ULL << 10,
    };
    static_assert(std::is_sorted(sizes.begin(), sizes.end()));

    const std::array<uint64_t, 13>::const_iterator it = std::ranges::lower_bound(sizes, required_size);
    return it != sizes.end() ? *it : Common::AlignUp(required_size, 4ULL << 20);
}

[[nodiscard]] VkMemoryPropertyFlags MemoryUsagePropertyFlags(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
        return VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    case MemoryUsage::Upload:
        return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    case MemoryUsage::Download:
        return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
               VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    case MemoryUsage::Stream:
        return VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
    ASSERT_MSG(false, "Invalid memory usage={}", usage);
    return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

[[nodiscard]] VkMemoryPropertyFlags MemoryUsagePreferredVmaFlags(MemoryUsage usage) {
    return usage != MemoryUsage::DeviceLocal ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                             : VkMemoryPropertyFlagBits{};
}

[[nodiscard]] VmaAllocationCreateFlags MemoryUsageVmaFlags(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::Upload:
    case MemoryUsage::Stream:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT |
               VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    case MemoryUsage::Download:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    case MemoryUsage::DeviceLocal:
        return {};
    }
    return {};
}

[[nodiscard]] VmaMemoryUsage MemoryUsageVma(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
    case MemoryUsage::Stream:
        return VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    case MemoryUsage::Upload:
    case MemoryUsage::Download:
        return VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    }
    return VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
}

/// What stays in the video memory when it is full, for the allocations with memory of their own.
/// The shared blocks hold a bit of everything and get the default of the specification, 0.5.
constexpr float PRIORITY_WRITTEN = 1.0f; ///< Every frame the GPU draws goes through these
constexpr float PRIORITY_READ = 0.5f;    ///< Textures: the GPU can read them from further away
constexpr float PRIORITY_HOST = 0.0f;    ///< Already in the memory of the host, or soon copied

[[nodiscard]] float ImagePriority(VkImageUsageFlags usage) {
    constexpr VkImageUsageFlags Written = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                          VK_IMAGE_USAGE_STORAGE_BIT;
    return (usage & Written) != 0 ? PRIORITY_WRITTEN : PRIORITY_READ;
}

[[nodiscard]] float BufferPriority(MemoryUsage usage) {
    return usage == MemoryUsage::Upload || usage == MemoryUsage::Download ? PRIORITY_HOST
                                                                          : PRIORITY_WRITTEN;
}

} // Anonymous namespace

class MemoryAllocation {
public:
    explicit MemoryAllocation(MemoryAllocator* const allocator_, vk::DeviceMemory memory_,
                              VkMemoryPropertyFlags properties, uint64_t allocation_size_, uint32_t type)
        : allocator{allocator_}, memory{std::move(memory_)}, allocation_size{allocation_size_},
          property_flags{properties}, shifted_memory_type{1U << type} {}

    MemoryAllocation& operator=(const MemoryAllocation&) = delete;
    MemoryAllocation(const MemoryAllocation&) = delete;

    MemoryAllocation& operator=(MemoryAllocation&&) = delete;
    MemoryAllocation(MemoryAllocation&&) = delete;

    [[nodiscard]] std::optional<MemoryCommit> Commit(VkDeviceSize size, VkDeviceSize alignment) {
        const std::optional<uint64_t> alloc = FindFreeRegion(size, alignment);
        if (!alloc) {
            // Signal out of memory, it'll try to do more allocations.
            return std::nullopt;
        }
        const Range range{
            .begin = *alloc,
            .end = *alloc + size,
        };
        commits.insert(std::ranges::upper_bound(commits, *alloc, {}, &Range::begin), range);
        return std::make_optional<MemoryCommit>(this, *memory, *alloc, *alloc + size);
    }

    void Free(uint64_t begin) {
        const std::vector<Range>::iterator it = std::ranges::find(commits, begin, &Range::begin);
        ASSERT_MSG(it != commits.end(), "Invalid commit");
        commits.erase(it);
        if (commits.empty()) {
            // Do not call any code involving 'this' after this call, the object will be destroyed
            allocator->ReleaseMemory(this);
        }
    }

    [[nodiscard]] std::span<uint8_t> Map() {
        if (memory_mapped_span.empty()) {
            uint8_t* const raw_pointer = memory.Map(0, allocation_size);
            memory_mapped_span = std::span<uint8_t>(raw_pointer, allocation_size);
        }
        return memory_mapped_span;
    }

    /// Returns whether this allocation is compatible with the arguments.
    [[nodiscard]] bool IsCompatible(VkMemoryPropertyFlags flags, uint32_t type_mask) const {
        return (flags & property_flags) == flags && (type_mask & shifted_memory_type) != 0;
    }

private:
    [[nodiscard]] static constexpr uint32_t ShiftType(uint32_t type) {
        return 1U << type;
    }

    [[nodiscard]] std::optional<uint64_t> FindFreeRegion(uint64_t size, uint64_t alignment) noexcept {
        ASSERT(std::has_single_bit(alignment));
        const uint64_t alignment_log2 = std::countr_zero(alignment);
        std::optional<uint64_t> candidate;
        uint64_t iterator = 0;
        std::vector<Range>::iterator commit = commits.begin();
        while (iterator + size <= allocation_size) {
            candidate = candidate.value_or(iterator);
            if (commit == commits.end()) {
                break;
            }
            if (commit->Contains(*candidate, size)) {
                candidate = std::nullopt;
            }
            iterator = Common::AlignUpLog2(commit->end, alignment_log2);
            ++commit;
        }
        return candidate;
    }

    MemoryAllocator* const allocator;           ///< Parent memory allocation.
    const vk::DeviceMemory memory;              ///< Vulkan memory allocation handler.
    const uint64_t allocation_size;                  ///< Size of this allocation.
    const VkMemoryPropertyFlags property_flags; ///< Vulkan memory property flags.
    const uint32_t shifted_memory_type;              ///< Shifted Vulkan memory type.
    std::vector<Range> commits;                 ///< All commit ranges done from this allocation.
    std::span<uint8_t> memory_mapped_span; ///< Memory mapped span. Empty if not queried before.
};

MemoryCommit::MemoryCommit(MemoryAllocation* allocation_, VkDeviceMemory memory_, uint64_t begin_,
                           uint64_t end_) noexcept
    : allocation{allocation_}, memory{memory_}, begin{begin_}, end{end_} {}

MemoryCommit::~MemoryCommit() {
    Release();
}

MemoryCommit& MemoryCommit::operator=(MemoryCommit&& rhs) noexcept {
    Release();
    allocation = std::exchange(rhs.allocation, nullptr);
    memory = rhs.memory;
    begin = rhs.begin;
    end = rhs.end;
    span = std::exchange(rhs.span, std::span<uint8_t>{});
    return *this;
}

MemoryCommit::MemoryCommit(MemoryCommit&& rhs) noexcept
    : allocation{std::exchange(rhs.allocation, nullptr)}, memory{rhs.memory}, begin{rhs.begin},
      end{rhs.end}, span{std::exchange(rhs.span, std::span<uint8_t>{})} {}

std::span<uint8_t> MemoryCommit::Map() {
    if (span.empty()) {
        span = allocation->Map().subspan(begin, end - begin);
    }
    return span;
}

void MemoryCommit::Release() {
    if (allocation) {
        allocation->Free(begin);
    }
}

MemoryAllocator::MemoryAllocator(const Device& device_)
    : device{device_}, allocator{device.GetAllocator()},
      properties{device_.GetPhysical().GetMemoryProperties().memoryProperties},
      buffer_image_granularity{
          device_.GetPhysical().GetProperties().limits.bufferImageGranularity} {
    // GPUs not supporting rebar may only have a region with less than 256MB host visible/device
    // local memory. In that case, opening 2 RenderDoc captures side-by-side is not possible due to
    // the heap running out of memory. With RenderDoc attached and only a small host/device region,
    // only allow the stream buffer in this memory heap.
    if (device.HasDebuggingToolAttached()) {
        using namespace Common::Literals;
        ForEachDeviceLocalHostVisibleHeap(device, [this](size_t index, VkMemoryHeap& heap) {
            if (heap.size <= 256_MiB) {
                valid_memory_types &= ~(1u << index);
            }
        });
    }
}

MemoryAllocator::~MemoryAllocator() = default;

vk::Image MemoryAllocator::CreateImage(const VkImageCreateInfo& ci, bool dedicated) const {
    vk::Image image;
    vk::Check(AllocateImage(ci, dedicated, image));
    return image;
}

vk::Image MemoryAllocator::TryCreateImage(const VkImageCreateInfo& ci) const {
    vk::Image image;
    const VkResult result = AllocateImage(ci, false, image);
    if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
        vk::Check(result);
    }
    return image;
}

VkResult MemoryAllocator::AllocateImage(const VkImageCreateInfo& ci, bool dedicated,
                                        vk::Image& image) const {
    const VmaAllocator image_allocator = device.GetImageAllocator();
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT |
                 (dedicated ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0U),
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        .memoryTypeBits = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
        .priority = ImagePriority(ci.usage),
    };

    VkImage handle{};
    VmaAllocation allocation{};

    // An integrated GPU's host visible memory types are device local too, so this pass would place
    // images in staging blocks, which then stay held for as long as the image lives.
    if (!dedicated && !device.IsIntegrated()) {
        // Prefer free space in existing blocks before VMA considers a driver-
        // preferred dedicated allocation. Required dedicated allocations and
        // exhausted blocks still use the normal budget-aware fallback below.
        VmaAllocationCreateInfo reuse_ci = alloc_ci;
        reuse_ci.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
        // Do not prefer spare host-memory upload blocks over fresh device memory.
        reuse_ci.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const VkResult result =
            vmaCreateImage(image_allocator, &ci, &reuse_ci, &handle, &allocation, nullptr);
        if (result == VK_SUCCESS) {
            image = vk::Image(handle, *device.GetLogical(), image_allocator, allocation,
                              device.GetDispatchLoader());
            return VK_SUCCESS;
        }
        if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_FEATURE_NOT_PRESENT) {
            return result;
        }
    }
    const VkResult result =
        vmaCreateImage(image_allocator, &ci, &alloc_ci, &handle, &allocation, nullptr);
    if (result != VK_SUCCESS) {
        return result;
    }
    image = vk::Image(handle, *device.GetLogical(), image_allocator, allocation,
                      device.GetDispatchLoader());
    return VK_SUCCESS;
}

vk::Image MemoryAllocator::CreateTransientImage(const VkImageCreateInfo& ci) const {
    const VmaAllocator image_allocator = device.GetImageAllocator();
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags =
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
        .memoryTypeBits = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
        .priority = PRIORITY_WRITTEN,
    };
    VkImage handle{};
    VmaAllocation allocation{};

    vk::Check(vmaCreateImage(image_allocator, &ci, &alloc_ci, &handle, &allocation, nullptr));

    return vk::Image(handle, *device.GetLogical(), image_allocator, allocation,
                     device.GetDispatchLoader());
}

vk::Buffer MemoryAllocator::CreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) const {
    vk::Buffer buffer;
    vk::Check(AllocateBuffer(ci, usage, buffer));
    return buffer;
}

vk::Buffer MemoryAllocator::TryCreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) const {
    vk::Buffer buffer;
    const VkResult result = AllocateBuffer(ci, usage, buffer);
    if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
        vk::Check(result);
    }
    return buffer;
}

vk::Buffer MemoryAllocator::TryCreateMappedBuffer(const VkBufferCreateInfo& ci) const {
    // "Sequential write" keeps the memory type the GPU prefers. Memory the host caches would make
    // small reads faster, but every GPU access may then have to look into the host's caches.
    // Without room in such memory, the buffer is better off in memory that only the GPU reaches.
    vk::Buffer buffer;
    const VkResult result = AllocateBuffer(ci, MemoryUsage::DeviceLocal, buffer,
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT |
                                               VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY &&
        result != VK_ERROR_FEATURE_NOT_PRESENT) {
        vk::Check(result);
    }
    return buffer;
}

static constexpr VmaAllocationCreateInfo TEMPORARY_ALLOCATION{
    .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
    .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    .requiredFlags = 0,
    .preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
    .memoryTypeBits = 0,
    .pool = VK_NULL_HANDLE,
    .pUserData = nullptr,
    .priority = 0.f,
};

static bool IsOutOfMemory(VkResult result) {
    return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
}

vk::Image MemoryAllocator::TryCreateTemporaryImage(const VkImageCreateInfo& ci,
                                                   uint64_t& counted_bytes) const {
    const VmaAllocator image_allocator = device.GetImageAllocator();
    VkImage handle{};
    VmaAllocation allocation{};
    VmaAllocationInfo alloc_info{};
    const VkResult result = vmaCreateImage(image_allocator, &ci, &TEMPORARY_ALLOCATION, &handle,
                                           &allocation, &alloc_info);
    if (IsOutOfMemory(result)) {
        return {};
    }
    vk::Check(result);
    counted_bytes += CountedBytes(alloc_info.memoryType, alloc_info.size);
    return vk::Image(handle, *device.GetLogical(), image_allocator, allocation,
                     device.GetDispatchLoader());
}

vk::Buffer MemoryAllocator::TryCreateTemporaryBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                                     uint64_t& counted_bytes) const {
    const VkBufferCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer handle{};
    VmaAllocation allocation{};
    VmaAllocationInfo alloc_info{};
    const VkResult result = vmaCreateBuffer(allocator, &ci, &TEMPORARY_ALLOCATION, &handle,
                                            &allocation, &alloc_info);
    if (IsOutOfMemory(result)) {
        return {};
    }
    vk::Check(result);
    counted_bytes += CountedBytes(alloc_info.memoryType, alloc_info.size);
    return vk::Buffer(handle, *device.GetLogical(), allocator, allocation, std::span<uint8_t>{},
                      false, device.GetDispatchLoader());
}

uint64_t MemoryAllocator::CountedBytes(uint32_t memory_type, VkDeviceSize size) const {
    const uint32_t heap = properties.memoryTypes[memory_type].heapIndex;
    // Drivers count whole pages
    return device.CountsMemoryHeap(heap) ? Common::AlignUp(size, 4096) : 0;
}

uint64_t MemoryAllocator::GetLastingMemoryUsage() const {
    const uint64_t usage = device.GetDeviceMemoryUsage();
    return usage - std::min(usage, temporary_memory);
}

VkResult MemoryAllocator::AllocateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage,
                                         vk::Buffer& buffer, VkFlags extra_flags,
                                         VkMemoryPropertyFlags required_flags) const {
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | MemoryUsageVmaFlags(usage) |
                 extra_flags,
        .usage = MemoryUsageVma(usage),
        .requiredFlags = required_flags,
        .preferredFlags = MemoryUsagePreferredVmaFlags(usage),
        .memoryTypeBits = usage == MemoryUsage::Stream ? 0u : valid_memory_types,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
        .priority = BufferPriority(usage),
    };

    VkBuffer handle{};
    VmaAllocationInfo alloc_info{};
    VmaAllocation allocation{};
    VkMemoryPropertyFlags property_flags{};

    const VkResult result =
        vmaCreateBuffer(allocator, &ci, &alloc_ci, &handle, &allocation, &alloc_info);
    if (result != VK_SUCCESS) {
        return result;
    }
    vmaGetAllocationMemoryProperties(allocator, allocation, &property_flags);

    uint8_t* data = reinterpret_cast<uint8_t*>(alloc_info.pMappedData);
    const std::span<uint8_t> mapped_data = data ? std::span<uint8_t>{data, ci.size} : std::span<uint8_t>{};
    const bool is_coherent = property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    buffer = vk::Buffer(handle, *device.GetLogical(), allocator, allocation, mapped_data,
                        is_coherent, device.GetDispatchLoader());
    return VK_SUCCESS;
}

MemoryCommit MemoryAllocator::Commit(const VkMemoryRequirements& requirements, MemoryUsage usage) {
    // Find the fastest memory flags we can afford with the current requirements
    const uint32_t type_mask = requirements.memoryTypeBits;
    const VkMemoryPropertyFlags usage_flags = MemoryUsagePropertyFlags(usage);
    const VkMemoryPropertyFlags flags = MemoryPropertyFlags(type_mask, usage_flags);
    if (std::optional<MemoryCommit> commit = TryCommit(requirements, flags)) {
        return std::move(*commit);
    }
    // Commit has failed, allocate more memory.
    const uint64_t chunk_size = AllocationChunkSize(requirements.size);
    if (!TryAllocMemory(flags, type_mask, chunk_size)) {
        // TODO(Rodrigo): Handle out of memory situations in some way like flushing to guest memory.
        throw vk::Exception(VK_ERROR_OUT_OF_DEVICE_MEMORY);
    }
    // Commit again, this time it won't fail since there's a fresh allocation above.
    // If it does, there's a bug.
    return TryCommit(requirements, flags).value();
}

bool MemoryAllocator::TryAllocMemory(VkMemoryPropertyFlags flags, uint32_t type_mask, uint64_t size) {
    const uint32_t type = FindType(flags, type_mask).value();
    vk::DeviceMemory memory = device.GetLogical().TryAllocateMemory({
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = nullptr,
        .allocationSize = size,
        .memoryTypeIndex = type,
    });
    if (!memory) {
        if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            // Try to allocate non device local memory
            return TryAllocMemory(flags & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type_mask, size);
        } else {
            // RIP
            return false;
        }
    }
    allocations.push_back(
        std::make_unique<MemoryAllocation>(this, std::move(memory), flags, size, type));
    return true;
}

void MemoryAllocator::ReleaseMemory(MemoryAllocation* alloc) {
    const std::vector<std::unique_ptr<MemoryAllocation>>::iterator it = std::ranges::find(allocations, alloc, &std::unique_ptr<MemoryAllocation>::get);
    ASSERT(it != allocations.end());
    allocations.erase(it);
}

std::optional<MemoryCommit> MemoryAllocator::TryCommit(const VkMemoryRequirements& requirements,
                                                       VkMemoryPropertyFlags flags) {
    for (std::unique_ptr<MemoryAllocation>& allocation : allocations) {
        if (!allocation->IsCompatible(flags, requirements.memoryTypeBits)) {
            continue;
        }
        if (std::optional<MemoryCommit> commit = allocation->Commit(requirements.size, requirements.alignment)) {
            return commit;
        }
    }
    if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
        // Look for non device local commits on failure
        return TryCommit(requirements, flags & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    return std::nullopt;
}

VkMemoryPropertyFlags MemoryAllocator::MemoryPropertyFlags(uint32_t type_mask,
                                                           VkMemoryPropertyFlags flags) const {
    if (FindType(flags, type_mask)) {
        // Found a memory type with those requirements
        return flags;
    }
    if ((flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0) {
        // Remove host cached bit in case it's not supported
        return MemoryPropertyFlags(type_mask, flags & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
    if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
        // Remove device local, if it's not supported by the requested resource
        return MemoryPropertyFlags(type_mask, flags & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    ASSERT_MSG(false, "No compatible memory types found");
    return 0;
}

std::optional<uint32_t> MemoryAllocator::FindType(VkMemoryPropertyFlags flags, uint32_t type_mask) const {
    for (uint32_t type_index = 0; type_index < properties.memoryTypeCount; ++type_index) {
        const VkMemoryPropertyFlags type_flags = properties.memoryTypes[type_index].propertyFlags;
        if ((type_mask & (1U << type_index)) != 0 && (type_flags & flags) == flags) {
            // The type matches in type and in the wanted properties.
            return type_index;
        }
    }
    // Failed to find index
    return std::nullopt;
}

} // namespace Vulkan
