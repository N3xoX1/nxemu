// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <utility>

#include "module_common/log.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/renderer_vulkan/vk_tile_memory.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vma.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {
VmaAllocationInfo InfoOf(VmaAllocator allocator, VmaAllocation allocation) {
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(allocator, allocation, &info);
    return info;
}
} // Anonymous namespace

TileMemory::TileMemory(const Device& device_, MasterSemaphore& master_semaphore_)
    : device{device_}, master_semaphore{master_semaphore_} {
    if (!device.IsSparseResidencySupported()) {
        return;
    }
    static constexpr VkSemaphoreTypeCreateInfo type_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = nullptr,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    semaphore = device.GetLogical().CreateSemaphore({
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type_ci,
        .flags = 0,
    });
}

TileMemory::~TileMemory() {
    changes.ReclaimAll([this](VmaAllocation allocation) {
        vmaFreeMemory(device.GetImageAllocator(), allocation);
    });
}

std::unique_ptr<TiledImage> TileMemory::CreateImage(VkImageCreateInfo ci, vk::Image& created) {
    if (!semaphore || !device.SupportsSparseImage(ci)) {
        return nullptr;
    }
    // A 3D image with tiles cannot have 2D views
    ci.flags &= ~VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    ci.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
    const vk::Device& logical = device.GetLogical();
    vk::Image image = logical.TryCreateSparseImage(ci, device.GetImageAllocator());
    if (!image) {
        return nullptr;
    }
    const VkMemoryRequirements requirements = logical.GetImageMemoryRequirements(*image);
    const std::vector<VkSparseImageMemoryRequirements> sparse_requirements =
        logical.GetImageSparseMemoryRequirements(*image);
    // More than one is for depth-stencil images, and for hosts that need memory for metadata
    if (sparse_requirements.size() != 1 || sparse_requirements[0].formatProperties.aspectMask !=
                                               VK_IMAGE_ASPECT_COLOR_BIT) {
        return nullptr;
    }
    const VkSparseImageMemoryRequirements& sparse = sparse_requirements[0];
    if (sparse.imageMipTailFirstLod == 0) {
        return nullptr;
    }
    std::unique_ptr<TiledImage> tiled = std::make_unique<TiledImage>();
    const VkExtent3D& granularity = sparse.formatProperties.imageGranularity;
    tiled->layout = {
        .tile{granularity.width, granularity.height, granularity.depth},
        .tile_bytes = static_cast<uint32_t>(requirements.alignment),
        .first_tail_level =
            static_cast<int32_t>(std::min(sparse.imageMipTailFirstLod, ci.mipLevels)),
    };
    tiled->memory_type_bits = requirements.memoryTypeBits;
    if (sparse.imageMipTailFirstLod < ci.mipLevels) {
        const bool is_shared =
            (sparse.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;
        const uint32_t num_tails = is_shared ? 1 : ci.arrayLayers;
        tiled->tail = Allocate({
            .size = sparse.imageMipTailSize * num_tails,
            .alignment = requirements.alignment,
            .memoryTypeBits = requirements.memoryTypeBits,
        });
        if (tiled->tail == nullptr) {
            return nullptr;
        }
        const VmaAllocationInfo info = InfoOf(device.GetImageAllocator(), tiled->tail);
        std::scoped_lock lock{tails_mutex};
        for (uint32_t i = 0; i < num_tails; ++i) {
            tails.push_back({*image,
                             {
                                 .resourceOffset = sparse.imageMipTailOffset +
                                                   sparse.imageMipTailStride * i,
                                 .size = sparse.imageMipTailSize,
                                 .memory = info.deviceMemory,
                                 .memoryOffset = info.offset + sparse.imageMipTailSize * i,
                                 .flags = 0,
                             }});
        }
    }
    tiled->image = *image;
    created = std::move(image);
    return tiled;
}

VmaAllocation TileMemory::Allocate(const VkMemoryRequirements& requirements) const {
    const VmaAllocationCreateInfo ci{
        .flags = 0,
        .usage = VMA_MEMORY_USAGE_UNKNOWN,
        .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        .preferredFlags = 0,
        .memoryTypeBits = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
        .priority = 0.f,
    };
    VmaAllocation allocation{};
    const VkResult result =
        vmaAllocateMemory(device.GetImageAllocator(), &requirements, &ci, &allocation, nullptr);
    if (result != VK_SUCCESS) {
        static uint32_t logged{};
        if (logged++ < 32) {
            LOG_ERROR(Render_Vulkan, "No memory for a part of a sparse image: {}",
                      string_VkResult(result));
        }
        return nullptr;
    }
    return allocation;
}

bool TileMemory::TakeBack(TiledImage& image, uint32_t index) {
    const std::optional<VmaAllocation> kept = changes.TakeBack(image.image, index);
    if (!kept) {
        return false;
    }
    image.pages[index] = *kept;
    return true;
}

bool TileMemory::AllocateTile(TiledImage& image, uint32_t index) {
    image.pages[index] = Allocate({
        .size = image.layout.tile_bytes,
        .alignment = image.layout.tile_bytes,
        .memoryTypeBits = image.memory_type_bits,
    });
    return image.pages[index] != nullptr;
}

void TileMemory::Map(const TiledImage& image, uint32_t index, const VideoCommon::ImageTile& tile) {
    changes.Map(image.image, index, tile, image.pages[index]);
}

void TileMemory::Unmap(TiledImage& image, uint32_t index, const VideoCommon::ImageTile& tile,
                       uint64_t tick) {
    changes.Unmap(image.image, index, tile, std::exchange(image.pages[index], nullptr), tick);
}

void TileMemory::KeepTiles(TiledImage& image) {
    changes.TakeBackAll(image.image, [&image](uint32_t index, VmaAllocation memory) {
        image.pages[index] = memory;
    });
}

void TileMemory::Release(TiledImage& image, uint64_t tick) {
    std::vector<VmaAllocation> memories = std::move(image.pages);
    memories.push_back(image.tail);
    std::erase(memories, nullptr);
    changes.Forget(image.image, memories, tick);
    std::scoped_lock lock{tails_mutex};
    std::erase_if(tails, [&](const auto& tail) { return tail.first == image.image; });
}

TileMemory::Binds TileMemory::Take(uint64_t tick) {
    if (!semaphore) {
        return {};
    }
    changes.Reclaim([this](uint64_t used) { return master_semaphore.IsFree(used); },
                    [this](VmaAllocation allocation) {
                        vmaFreeMemory(device.GetImageAllocator(), allocation);
                    });
    Binds binds{.tiles = changes.Take(tick), .tails{}};
    std::scoped_lock lock{tails_mutex};
    binds.tails.swap(tails);
    return binds;
}

TimelinePoint TileMemory::Submit(const Binds& binds, uint64_t tick) {
    if (binds.Empty()) {
        return {};
    }
    const VmaAllocator allocator = device.GetImageAllocator();
    struct ImageBinds {
        VkImage image;
        std::vector<VkSparseImageMemoryBind> tiles;
    };
    std::vector<ImageBinds> images;
    for (const VideoCommon::TileChanges<VkImage, VmaAllocation>::Change& change : binds.tiles) {
        std::vector<ImageBinds>::iterator it =
            std::ranges::find(images, change.image, &ImageBinds::image);
        if (it == images.end()) {
            it = images.insert(it, {change.image, {}});
        }
        const VmaAllocationInfo info =
            change.is_mapped ? InfoOf(allocator, change.memory) : VmaAllocationInfo{};
        const VideoCommon::ImageTile& tile = change.tile;
        it->tiles.push_back({
            .subresource{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = static_cast<uint32_t>(tile.level),
                .arrayLayer = static_cast<uint32_t>(tile.layer),
            },
            .offset{tile.offset.x, tile.offset.y, tile.offset.z},
            .extent{tile.extent.width, tile.extent.height, tile.extent.depth},
            .memory = info.deviceMemory,
            .memoryOffset = info.offset,
            .flags = 0,
        });
    }
    std::vector<VkSparseImageMemoryBindInfo> image_infos;
    image_infos.reserve(images.size());
    for (const ImageBinds& image : images) {
        image_infos.push_back({
            .image = image.image,
            .bindCount = static_cast<uint32_t>(image.tiles.size()),
            .pBinds = image.tiles.data(),
        });
    }
    std::vector<VkSparseImageOpaqueMemoryBindInfo> tail_infos;
    tail_infos.reserve(binds.tails.size());
    for (const auto& [image, bind] : binds.tails) {
        tail_infos.push_back({.image = image, .bindCount = 1, .pBinds = &bind});
    }

    const VkSemaphore previous_work = master_semaphore.TimelineSemaphore();
    const uint64_t previous_tick = tick - 1;
    const VkSemaphore done = *semaphore;
    const uint64_t done_value = ++last_value;
    const VkTimelineSemaphoreSubmitInfo timeline_info{
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &previous_tick,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &done_value,
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = &timeline_info,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &previous_work,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = static_cast<uint32_t>(tail_infos.size()),
        .pImageOpaqueBinds = tail_infos.data(),
        .imageBindCount = static_cast<uint32_t>(image_infos.size()),
        .pImageBinds = image_infos.data(),
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &done,
    };
    VkResult result = device.GetGraphicsQueue().BindSparse(bind_info);
    if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        // The driver can reuse what the submissions before needed
        master_semaphore.Wait(previous_tick);
        result = device.GetGraphicsQueue().BindSparse(bind_info);
    }
    if (result != VK_SUCCESS) {
        // Nothing will signal the semaphore. A lost device is found by the submission.
        LOG_ERROR(Render_Vulkan, "vkQueueBindSparse returned {}: {} tiles are not updated",
                  string_VkResult(result), binds.tiles.size());
        // The images still use the memory that some tiles should have lost
        changes.KeepMemory(binds.tiles);
        --last_value;
        return {};
    }
    return {done, done_value};
}

} // namespace Vulkan
