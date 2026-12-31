// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <utility>
#include <vector>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#include "common/literals.h"
#include <cstdint>

using namespace Common::Literals;

namespace
{

int failures;

void Require(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

struct MemoryObject
{
    uint64_t size;
    uint32_t type;
    float priority{-1.0f}; ///< Negative without the extension
};

// A driver that hands out handles and keeps no memory. The integrated GPU has the Intel UHD's
// layout: one heap, every memory type device local, images allowed in all of them.
struct FakeDriver
{
    bool integrated{};
    bool out_of_memory{};
    VkPhysicalDeviceMemoryProperties properties{};
    uint64_t next_handle{1};
    std::map<uint64_t, uint64_t> resource_sizes;
    std::map<uint64_t, bool> prefers_dedicated;
    std::map<uint64_t, MemoryObject> memory;

    uint64_t HeldBytes() const
    {
        uint64_t bytes{};
        for (const std::pair<const uint64_t, MemoryObject> & object : memory)
        {
            bytes += object.second.size;
        }
        return bytes;
    }
};

FakeDriver driver;
uint8_t dispatchable_handle;

void AddMemoryType(VkMemoryPropertyFlags flags, uint32_t heap)
{
    VkPhysicalDeviceMemoryProperties & properties = driver.properties;
    properties.memoryTypes[properties.memoryTypeCount++] = {flags, heap};
}

void MakeIntegratedGpu()
{
    driver = FakeDriver{};
    driver.integrated = true;
    driver.properties.memoryHeapCount = 1;
    driver.properties.memoryHeaps[0] = {12_GiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    AddMemoryType(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    AddMemoryType(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                  0);
    AddMemoryType(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                  0);
}

void MakeDiscreteGpu()
{
    driver = FakeDriver{};
    driver.properties.memoryHeapCount = 2;
    driver.properties.memoryHeaps[0] = {8_GiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    driver.properties.memoryHeaps[1] = {16_GiB, 0};
    AddMemoryType(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    AddMemoryType(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    AddMemoryType(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                  1);
    AddMemoryType(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                  0);
}

template <typename Handle>
Handle NewHandle()
{
    return reinterpret_cast<Handle>(static_cast<uintptr_t>(driver.next_handle++));
}

template <typename Handle>
uint64_t Key(Handle handle)
{
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
}

uint64_t ImageSize(const VkImageCreateInfo & ci)
{
    const uint64_t bytes_per_texel = ci.format == VK_FORMAT_R8G8B8A8_UNORM ? 4 : 8;
    uint64_t size{};
    for (uint32_t level = 0; level < ci.mipLevels; ++level)
    {
        const uint64_t width = std::max<uint64_t>(1, ci.extent.width >> level);
        const uint64_t height = std::max<uint64_t>(1, ci.extent.height >> level);
        size += width * height * bytes_per_texel;
    }
    return size;
}

uint32_t AllTypes()
{
    return (1U << driver.properties.memoryTypeCount) - 1;
}

VkMemoryRequirements Requirements(uint64_t key, VkDeviceSize alignment)
{
    return VkMemoryRequirements{driver.resource_sizes.at(key), alignment, AllTypes()};
}

void FillDedicated(void * next, uint64_t key)
{
    VkBaseOutStructure * structure = static_cast<VkBaseOutStructure *>(next);
    for (; structure != nullptr; structure = structure->pNext)
    {
        if (structure->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS)
        {
            VkMemoryDedicatedRequirements * dedicated =
                reinterpret_cast<VkMemoryDedicatedRequirements *>(structure);
            dedicated->prefersDedicatedAllocation = driver.prefers_dedicated[key];
            dedicated->requiresDedicatedAllocation = VK_FALSE;
        }
    }
}

void VKAPI_PTR GetPhysicalDeviceProperties(VkPhysicalDevice,
                                           VkPhysicalDeviceProperties * properties)
{
    *properties = {};
    properties->apiVersion = VK_API_VERSION_1_1;
    properties->deviceType = driver.integrated ? VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
                                               : VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    properties->limits.maxMemoryAllocationCount = 4096;
    properties->limits.bufferImageGranularity = 1;
    properties->limits.nonCoherentAtomSize = 64;
}

void VKAPI_PTR GetPhysicalDeviceMemoryProperties(VkPhysicalDevice,
                                                 VkPhysicalDeviceMemoryProperties * properties)
{
    *properties = driver.properties;
}

void VKAPI_PTR GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice,
                                                  VkPhysicalDeviceMemoryProperties2 * properties)
{
    properties->memoryProperties = driver.properties;
}

VkResult VKAPI_PTR AllocateMemory(VkDevice, const VkMemoryAllocateInfo * info,
                                  const VkAllocationCallbacks *, VkDeviceMemory * memory)
{
    if (driver.out_of_memory)
    {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *memory = NewHandle<VkDeviceMemory>();
    MemoryObject object{info->allocationSize, info->memoryTypeIndex};
    for (const VkBaseInStructure * next = static_cast<const VkBaseInStructure *>(info->pNext);
         next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT)
        {
            object.priority =
                reinterpret_cast<const VkMemoryPriorityAllocateInfoEXT *>(next)->priority;
        }
    }
    driver.memory[Key(*memory)] = object;
    return VK_SUCCESS;
}

void VKAPI_PTR FreeMemory(VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks *)
{
    driver.memory.erase(Key(memory));
}

VkResult VKAPI_PTR MapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                             VkMemoryMapFlags, void ** data)
{
    // Only offsets are taken from the mapping; nothing writes through it.
    *data = reinterpret_cast<void *>(static_cast<uintptr_t>(1_GiB));
    return VK_SUCCESS;
}

void VKAPI_PTR UnmapMemory(VkDevice, VkDeviceMemory)
{
}

VkResult VKAPI_PTR MappedRanges(VkDevice, uint32_t, const VkMappedMemoryRange *)
{
    return VK_SUCCESS;
}

VkResult VKAPI_PTR BindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize)
{
    return VK_SUCCESS;
}

VkResult VKAPI_PTR BindImageMemory(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize)
{
    return VK_SUCCESS;
}

VkResult VKAPI_PTR BindBufferMemory2(VkDevice, uint32_t, const VkBindBufferMemoryInfo *)
{
    return VK_SUCCESS;
}

VkResult VKAPI_PTR BindImageMemory2(VkDevice, uint32_t, const VkBindImageMemoryInfo *)
{
    return VK_SUCCESS;
}

VkResult VKAPI_PTR CreateBuffer(VkDevice, const VkBufferCreateInfo * ci,
                                const VkAllocationCallbacks *, VkBuffer * buffer)
{
    *buffer = NewHandle<VkBuffer>();
    driver.resource_sizes[Key(*buffer)] = ci->size;
    return VK_SUCCESS;
}

void VKAPI_PTR DestroyBuffer(VkDevice, VkBuffer buffer, const VkAllocationCallbacks *)
{
    driver.resource_sizes.erase(Key(buffer));
}

VkResult VKAPI_PTR CreateImage(VkDevice, const VkImageCreateInfo * ci,
                               const VkAllocationCallbacks *, VkImage * image)
{
    *image = NewHandle<VkImage>();
    driver.resource_sizes[Key(*image)] = ImageSize(*ci);
    // Like a desktop driver: render targets would rather have their own memory.
    driver.prefers_dedicated[Key(*image)] =
        !driver.integrated && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    return VK_SUCCESS;
}

void VKAPI_PTR DestroyImage(VkDevice, VkImage image, const VkAllocationCallbacks *)
{
    driver.resource_sizes.erase(Key(image));
    driver.prefers_dedicated.erase(Key(image));
}

void VKAPI_PTR GetBufferMemoryRequirements(VkDevice, VkBuffer buffer,
                                           VkMemoryRequirements * requirements)
{
    *requirements = Requirements(Key(buffer), 256);
}

void VKAPI_PTR GetImageMemoryRequirements(VkDevice, VkImage image,
                                          VkMemoryRequirements * requirements)
{
    *requirements = Requirements(Key(image), 4096);
}

void VKAPI_PTR GetBufferMemoryRequirements2(VkDevice, const VkBufferMemoryRequirementsInfo2 * info,
                                            VkMemoryRequirements2 * requirements)
{
    requirements->memoryRequirements = Requirements(Key(info->buffer), 256);
    FillDedicated(requirements->pNext, Key(info->buffer));
}

void VKAPI_PTR GetImageMemoryRequirements2(VkDevice, const VkImageMemoryRequirementsInfo2 * info,
                                           VkMemoryRequirements2 * requirements)
{
    requirements->memoryRequirements = Requirements(Key(info->image), 4096);
    FillDedicated(requirements->pNext, Key(info->image));
}

void VKAPI_PTR CmdCopyBuffer(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *)
{
}

struct NamedFunction
{
    const char * name;
    PFN_vkVoidFunction function;
};

template <typename Function>
NamedFunction Fake(const char * name, Function function)
{
    return NamedFunction{name, reinterpret_cast<PFN_vkVoidFunction>(function)};
}

const NamedFunction FakeFunctions[] = {
    Fake("vkGetPhysicalDeviceProperties", &GetPhysicalDeviceProperties),
    Fake("vkGetPhysicalDeviceMemoryProperties", &GetPhysicalDeviceMemoryProperties),
    Fake("vkGetPhysicalDeviceMemoryProperties2", &GetPhysicalDeviceMemoryProperties2),
    Fake("vkAllocateMemory", &AllocateMemory),
    Fake("vkFreeMemory", &FreeMemory),
    Fake("vkMapMemory", &MapMemory),
    Fake("vkUnmapMemory", &UnmapMemory),
    Fake("vkFlushMappedMemoryRanges", &MappedRanges),
    Fake("vkInvalidateMappedMemoryRanges", &MappedRanges),
    Fake("vkBindBufferMemory", &BindBufferMemory),
    Fake("vkBindImageMemory", &BindImageMemory),
    Fake("vkBindBufferMemory2", &BindBufferMemory2),
    Fake("vkBindImageMemory2", &BindImageMemory2),
    Fake("vkCreateBuffer", &CreateBuffer),
    Fake("vkDestroyBuffer", &DestroyBuffer),
    Fake("vkCreateImage", &CreateImage),
    Fake("vkDestroyImage", &DestroyImage),
    Fake("vkGetBufferMemoryRequirements", &GetBufferMemoryRequirements),
    Fake("vkGetImageMemoryRequirements", &GetImageMemoryRequirements),
    Fake("vkGetBufferMemoryRequirements2", &GetBufferMemoryRequirements2),
    Fake("vkGetImageMemoryRequirements2", &GetImageMemoryRequirements2),
    Fake("vkCmdCopyBuffer", &CmdCopyBuffer),
};

PFN_vkVoidFunction FindFunction(const char * name)
{
    for (const NamedFunction & entry : FakeFunctions)
    {
        if (std::strcmp(entry.name, name) == 0)
        {
            return entry.function;
        }
    }
    return nullptr;
}

PFN_vkVoidFunction VKAPI_PTR GetInstanceProcAddr(VkInstance, const char * name)
{
    return FindFunction(name);
}

PFN_vkVoidFunction VKAPI_PTR GetDeviceProcAddr(VkDevice, const char * name)
{
    return FindFunction(name);
}

} // Anonymous namespace

namespace Vulkan
{
namespace vk
{

struct DeviceDispatch
{
};

void Check(VkResult result)
{
    Require(result == VK_SUCCESS, "every allocation succeeds");
}

class Image
{
public:
    Image() = default;
    Image(VkImage handle_, VkDevice, VmaAllocator allocator_, VmaAllocation allocation_,
          const DeviceDispatch &) :
        handle{handle_},
        allocator{allocator_},
        allocation{allocation_}
    {
    }
    Image(Image && rhs) noexcept :
        handle{std::exchange(rhs.handle, nullptr)},
        allocator{rhs.allocator},
        allocation{rhs.allocation}
    {
    }
    Image & operator=(Image && rhs) noexcept
    {
        std::swap(handle, rhs.handle);
        std::swap(allocator, rhs.allocator);
        std::swap(allocation, rhs.allocation);
        return *this;
    }
    ~Image()
    {
        if (handle != nullptr)
        {
            vmaDestroyImage(allocator, handle, allocation);
        }
    }

    VkImage handle{};
    VmaAllocator allocator{};
    VmaAllocation allocation{};
};

class Buffer
{
public:
    Buffer() = default;
    Buffer(VkBuffer handle_, VkDevice, VmaAllocator allocator_, VmaAllocation allocation_,
           std::span<uint8_t> mapped_, bool, const DeviceDispatch &) :
        handle{handle_},
        allocator{allocator_},
        allocation{allocation_},
        mapped{!mapped_.empty()}
    {
    }
    Buffer(Buffer && rhs) noexcept :
        handle{std::exchange(rhs.handle, nullptr)},
        allocator{rhs.allocator},
        allocation{rhs.allocation},
        mapped{rhs.mapped}
    {
    }
    Buffer & operator=(Buffer && rhs) noexcept
    {
        std::swap(handle, rhs.handle);
        std::swap(allocator, rhs.allocator);
        std::swap(allocation, rhs.allocation);
        std::swap(mapped, rhs.mapped);
        return *this;
    }
    ~Buffer()
    {
        if (handle != nullptr)
        {
            vmaDestroyBuffer(allocator, handle, allocation);
        }
    }

    VkBuffer handle{};
    VmaAllocator allocator{};
    VmaAllocation allocation{};
    bool mapped{};
};

} // namespace vk

enum class MemoryUsage
{
    DeviceLocal,
    Upload,
    Download,
    Stream,
};

struct FakeLogicalDevice
{
    VkDevice operator*() const
    {
        return reinterpret_cast<VkDevice>(&dispatchable_handle);
    }
};

class Device
{
public:
    explicit Device(bool integrated, bool memory_priority = false, bool resizable_bar = true) :
        instance{reinterpret_cast<VkInstance>(&dispatchable_handle)},
        physical{reinterpret_cast<VkPhysicalDevice>(&dispatchable_handle)},
        is_integrated{integrated}, extensions{memory_priority}
    {
        if (integrated)
        {
            MakeIntegratedGpu();
        }
        else
        {
            MakeDiscreteGpu();
        }
        if (!resizable_bar)
        {
            --driver.properties.memoryTypeCount;
        }
        VmaVulkanFunctions functions{};
        functions.vkGetInstanceProcAddr = &GetInstanceProcAddr;
        functions.vkGetDeviceProcAddr = &GetDeviceProcAddr;
#include "allocator_create_info.inc"
        vk::Check(vmaCreateAllocator(&allocator_info, &allocator));
    }
    ~Device()
    {
        vmaDestroyAllocator(allocator);
    }

    VmaAllocator GetAllocator() const
    {
        return allocator;
    }
    VmaAllocator GetImageAllocator() const
    {
        return allocator;
    }
    const FakeLogicalDevice & GetLogical() const
    {
        return logical;
    }
    const vk::DeviceDispatch & GetDispatchLoader() const
    {
        return dld;
    }
    bool IsIntegrated() const
    {
        return is_integrated;
    }

private:
    VkInstance instance;
    VkPhysicalDevice physical;
    FakeLogicalDevice logical;
    vk::DeviceDispatch dld;
    bool is_integrated;
    struct
    {
        bool memory_priority;
    } extensions;
    VmaAllocator allocator{};
};

namespace
{
#include "memory_usage.inc"
} // Anonymous namespace

class MemoryAllocator
{
public:
    explicit MemoryAllocator(const Device & device_) :
        device{device_},
        allocator{device_.GetAllocator()}
    {
    }

    vk::Image CreateImage(const VkImageCreateInfo & ci, bool dedicated = false) const;
    vk::Image TryCreateImage(const VkImageCreateInfo & ci) const;
    vk::Buffer CreateBuffer(const VkBufferCreateInfo & ci, MemoryUsage usage) const;
    vk::Buffer TryCreateMappedBuffer(const VkBufferCreateInfo & ci) const;

private:
    VkResult AllocateImage(const VkImageCreateInfo & ci, bool dedicated, vk::Image & image) const;
    VkResult AllocateBuffer(const VkBufferCreateInfo & ci, MemoryUsage usage,
                            vk::Buffer & buffer, VkFlags extra_flags = 0,
                            VkMemoryPropertyFlags required_flags = 0) const;

    const Device & device;
    VmaAllocator allocator;
    uint32_t valid_memory_types{~0u};
};

#include "memory_allocator.inc"

} // namespace Vulkan

namespace
{

using Vulkan::MemoryAllocator;
using Vulkan::MemoryUsage;

VkImageCreateInfo Texture(uint32_t size)
{
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {size, size, 1};
    ci.mipLevels = 1;
    while ((size >> ci.mipLevels) != 0)
    {
        ++ci.mipLevels;
    }
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return ci;
}

VkImageCreateInfo RenderTarget(uint32_t width, uint32_t height)
{
    VkImageCreateInfo ci = Texture(1);
    ci.extent = {width, height, 1};
    ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    return ci;
}

VkBufferCreateInfo BufferInfo(uint64_t size)
{
    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    return ci;
}

VmaAllocationInfo2 AllocationInfo(const Vulkan::Device & device, VmaAllocation allocation)
{
    VmaAllocationInfo2 info{};
    vmaGetAllocationInfo2(device.GetAllocator(), allocation, &info);
    return info;
}

uint64_t LiveBytes(const Vulkan::Device & device)
{
    VmaTotalStatistics statistics{};
    vmaCalculateStatistics(device.GetAllocator(), &statistics);
    return statistics.total.statistics.allocationBytes;
}

// Scenes of textures uploaded through staging buffers, where one texture in eight outlives its
// scene, as shared assets do.
void LoadAndDropScenes(const MemoryAllocator & allocator, std::vector<Vulkan::vk::Image> & kept)
{
    for (uint32_t scene = 0; scene < 3; ++scene)
    {
        std::vector<Vulkan::vk::Image> scene_images;
        std::vector<Vulkan::vk::Buffer> staging;
        for (uint32_t index = 0; index < 48; ++index)
        {
            staging.push_back(allocator.CreateBuffer(BufferInfo(2_MiB), MemoryUsage::Upload));
            Vulkan::vk::Image image = allocator.CreateImage(Texture(index % 2 == 0 ? 512 : 1024));
            if (index % 8 == 0)
            {
                kept.push_back(std::move(image));
            }
            else
            {
                scene_images.push_back(std::move(image));
            }
        }
    }
}

void GivesFreedSceneMemoryBack()
{
    Vulkan::Device device{true};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Buffer stream_buffer =
        allocator.CreateBuffer(BufferInfo(64_MiB), MemoryUsage::Stream);
    std::vector<Vulkan::vk::Image> kept;
    LoadAndDropScenes(allocator, kept);

    const uint64_t live = LiveBytes(device);
    const uint64_t held = driver.HeldBytes();
    std::printf("integrated GPU after the scenes: %llu MiB held, %llu MiB live\n",
                static_cast<unsigned long long>(held / 1_MiB),
                static_cast<unsigned long long>(live / 1_MiB));
    Require(held <= 2 * live,
            "an integrated GPU gives the memory of freed textures and staging buffers back");
}

void KeepsImagesOutOfStagingMemory()
{
    Vulkan::Device device{true};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Buffer staging = allocator.CreateBuffer(BufferInfo(1_MiB),
                                                              MemoryUsage::Upload);
    const Vulkan::vk::Image image = allocator.CreateImage(Texture(256));
    const uint32_t type = AllocationInfo(device, image.allocation).allocationInfo.memoryType;
    Require((driver.properties.memoryTypes[type].propertyFlags &
             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0,
            "an image on an integrated GPU does not share a block with staging buffers");
}

void DiscreteGpusUseMediumBlocks()
{
    Vulkan::Device device{false};
    const MemoryAllocator allocator{device};
    std::vector<Vulkan::vk::Image> images;
    for (uint32_t index = 0; index < 160; ++index)
    {
        images.push_back(allocator.CreateImage(Texture(512)));
    }
    const uint64_t live = driver.HeldBytes();
    uint64_t largest = 0;
    for (const std::pair<const uint64_t, MemoryObject> & object : driver.memory)
    {
        largest = std::max(largest, object.second.size);
    }
    Require(largest == 32_MiB, "textures share blocks of 32 MiB on a discrete GPU");
    Require(driver.memory.size() <= 10, "and do not take one memory object each");
    // A few textures stay, in blocks apart from each other
    for (uint32_t index = 0; index < 160; ++index)
    {
        if (index % 64 != 0)
        {
            images[index] = Vulkan::vk::Image{};
        }
    }
    Require(driver.HeldBytes() <= live / 2 + 32_MiB, "blocks go back to the card when a scene ends");
}

void DiscreteGpusFillBlocksBeforeDedicatedMemory()
{
    Vulkan::Device device{false};
    const MemoryAllocator allocator{device};
    // The first blocks are smaller: these textures leave a full size one behind
    std::vector<Vulkan::vk::Image> images;
    for (uint32_t index = 0; index < 40; ++index)
    {
        images.push_back(allocator.CreateImage(Texture(512)));
    }
    // Oldest first: clear() frees in the order of the standard library, and that decides which
    // empty block stays
    for (Vulkan::vk::Image & image : images)
    {
        image = Vulkan::vk::Image{};
    }
    Require(driver.HeldBytes() == 32_MiB, "one empty block stays for the next images");
    const Vulkan::vk::Image target = allocator.CreateImage(RenderTarget(1280, 720));
    Require(!AllocationInfo(device, target.allocation).dedicatedMemory,
            "a discrete GPU places a render target in free block space before dedicated memory");
}

float Priority(const Vulkan::Device & device, VmaAllocation allocation)
{
    return driver.memory.at(Key(AllocationInfo(device, allocation).allocationInfo.deviceMemory))
        .priority;
}

void WhatTheGpuWritesKeepsItsMemoryLongest()
{
    Vulkan::Device device{false, true};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Image target = allocator.CreateImage(RenderTarget(1920, 1080), true);
    const Vulkan::vk::Image texture = allocator.CreateImage(Texture(2048), true);
    const Vulkan::vk::Image small = allocator.CreateImage(Texture(64));
    Require(Priority(device, target.allocation) > Priority(device, texture.allocation),
            "a full video memory lets go of textures before render targets");
    Require(Priority(device, small.allocation) == 0.5f,
            "the shared blocks have the default priority");
}

void NoPriorityWithoutTheExtension()
{
    Vulkan::Device device{false};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Image target = allocator.CreateImage(RenderTarget(1920, 1080), true);
    Require(Priority(device, target.allocation) < 0.0f,
            "a device without memory priorities is not given any");
}

void ReportsImagesWithoutMemory()
{
    for (const bool integrated : {true, false})
    {
        Vulkan::Device device{integrated};
        const MemoryAllocator allocator{device};
        driver.out_of_memory = true;
        Require(allocator.TryCreateImage(Texture(512)).handle == nullptr,
                "an image without memory is null, so that the caller can free some and retry");
        driver.out_of_memory = false;
        Require(allocator.TryCreateImage(Texture(512)).handle != nullptr,
                "the retry succeeds once there is memory");
    }
}

void MapsGuestBuffersOfIntegratedGpus()
{
    Vulkan::Device device{true};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Buffer buffer = allocator.TryCreateMappedBuffer(BufferInfo(1_MiB));
    const uint32_t type = AllocationInfo(device, buffer.allocation).allocationInfo.memoryType;
    const VkMemoryPropertyFlags flags = driver.properties.memoryTypes[type].propertyFlags;
    Require(buffer.mapped && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
                (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0,
            "the host can read a guest buffer of an integrated GPU");
    Require((flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) == 0,
            "a guest buffer stays out of memory that slows the GPU down");
    Require((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0,
            "the host reads a guest buffer without asking for its memory first");
}

void KeepsGuestBuffersInDeviceMemory()
{
    // Here the host only reaches memory that the GPU reads slowly
    Vulkan::Device device{false, false, false};
    const MemoryAllocator allocator{device};
    const Vulkan::vk::Buffer buffer = allocator.TryCreateMappedBuffer(BufferInfo(1_MiB));
    Require(buffer.handle == nullptr, "a guest buffer does not go to slow memory to be readable");
}

} // Anonymous namespace

int main()
{
    ReportsImagesWithoutMemory();
    MapsGuestBuffersOfIntegratedGpus();
    KeepsGuestBuffersInDeviceMemory();
    GivesFreedSceneMemoryBack();
    KeepsImagesOutOfStagingMemory();
    DiscreteGpusUseMediumBlocks();
    DiscreteGpusFillBlocksBeforeDedicatedMemory();
    WhatTheGpuWritesKeepsItsMemoryLongest();
    NoPriorityWithoutTheExtension();
    if (failures != 0)
    {
        return 1;
    }
    std::puts("integrated GPU VMA blocks: OK");
    return 0;
}
