// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "yuzu_video_core/texture_cache/tile_changes.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MasterSemaphore;

/// A value of a timeline semaphore for a submission to wait for, or nothing
struct TimelinePoint {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    uint64_t value = 0;
};

/// The memory of an image with tiles
struct TiledImage {
    VkImage image = VK_NULL_HANDLE;
    VideoCommon::TileLayout layout;
    uint32_t memory_type_bits = 0;
    /// Memory of the levels too small for tiles, or null
    VmaAllocation tail = nullptr;
    /// Memory of each tile, or null
    std::vector<VmaAllocation> pages;
};

/// Gives device memory to the tiles of images, with sparse binding.
class TileMemory {
public:
    /// What to bind before a submission
    struct Binds {
        std::vector<VideoCommon::TileChanges<VkImage, VmaAllocation>::Change> tiles;
        std::vector<std::pair<VkImage, VkSparseMemoryBind>> tails;

        [[nodiscard]] bool Empty() const noexcept {
            return tiles.empty() && tails.empty();
        }
    };

    explicit TileMemory(const Device& device, MasterSemaphore& master_semaphore);
    ~TileMemory();

    /// Creates `image`. Null when the host does not cut this kind of image into tiles.
    [[nodiscard]] std::unique_ptr<TiledImage> CreateImage(VkImageCreateInfo ci, vk::Image& image);

    /// Gives a tile the memory it was about to lose. False when it has none any more.
    [[nodiscard]] bool TakeBack(TiledImage& image, uint32_t index);

    /// Finds memory for a tile. False when there is none. The tile gets it with Map.
    [[nodiscard]] bool AllocateTile(TiledImage& image, uint32_t index);

    /// The tile gets its new memory before the submission being recorded. It holds anything: the
    /// commands that clear it must be in the same submission.
    void Map(const TiledImage& image, uint32_t index, const VideoCommon::ImageTile& tile);

    /// The commands of the tick being recorded can still read the tile
    void Unmap(TiledImage& image, uint32_t index, const VideoCommon::ImageTile& tile,
               uint64_t tick);

    /// The image will not be used any more, and is destroyed after the tick being recorded: no
    /// tile can lose its memory after it
    void KeepTiles(TiledImage& image);

    /// The image is about to be destroyed
    void Release(TiledImage& image, uint64_t tick);

    /// Binds to do before the submission `tick`, once its commands are all recorded
    [[nodiscard]] Binds Take(uint64_t tick);

    /// Sends the binds to the graphics queue, after the submission `tick - 1`. The submission
    /// `tick` must wait for the returned point. The mutex of the queue must be held.
    [[nodiscard]] TimelinePoint Submit(const Binds& binds, uint64_t tick);

private:
    [[nodiscard]] VmaAllocation Allocate(const VkMemoryRequirements& requirements) const;

    const Device& device;
    MasterSemaphore& master_semaphore;
    vk::Semaphore semaphore;
    /// Only used by the thread that submits
    uint64_t last_value = 0;
    VideoCommon::TileChanges<VkImage, VmaAllocation> changes;
    std::mutex tails_mutex;
    std::vector<std::pair<VkImage, VkSparseMemoryBind>> tails;
};

} // namespace Vulkan
