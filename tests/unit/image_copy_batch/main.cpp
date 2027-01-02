// SPDX-License-Identifier: GPL-2.0-or-later

// Copies between aliases of an image, merged between one pair of barriers: no copy of a batch may
// see what another one writes, and the texels must be those of the copies made one by one.

#include <array>
#include <cstdio>
#include <map>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/vk_image_copy_batch.h"

namespace {
constexpr uint32_t Images = 7;
constexpr uint32_t Size = 8;
constexpr uint32_t Levels = 2;
constexpr uint32_t Layers = 3;

using Memory = std::vector<uint32_t>;

struct Copy {
    uint32_t dst;
    uint32_t src;
    bool has_blocks;
    std::vector<VkImageCopy> regions;
};

VkImage Handle(uint32_t index) {
    return reinterpret_cast<VkImage>(static_cast<uintptr_t>(index + 1));
}

uint32_t Index(VkImage image) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(image)) - 1;
}

size_t Texel(uint32_t image, uint32_t level, uint32_t layer, uint32_t x, uint32_t y) {
    return (((size_t{image} * Levels + level) * Layers + layer) * Size + y) * Size + x;
}

void Execute(const Memory& from, Memory& to, uint32_t dst, uint32_t src, const VkImageCopy& copy) {
    for (uint32_t layer = 0; layer < copy.srcSubresource.layerCount; ++layer) {
        for (uint32_t y = 0; y < copy.extent.height; ++y) {
            for (uint32_t x = 0; x < copy.extent.width; ++x) {
                to[Texel(dst, copy.dstSubresource.mipLevel, copy.dstSubresource.baseArrayLayer + layer,
                         copy.dstOffset.x + x, copy.dstOffset.y + y)] =
                    from[Texel(src, copy.srcSubresource.mipLevel,
                               copy.srcSubresource.baseArrayLayer + layer, copy.srcOffset.x + x,
                               copy.srcOffset.y + y)];
            }
        }
    }
}

Vulkan::ImageCopyBatch MakeBatch(const Copy& copy) {
    Vulkan::ImageCopyBatch batch;
    batch.jobs.push_back(
        {Handle(copy.dst), Handle(copy.src), 0, copy.regions.size(), copy.has_blocks});
    batch.regions.assign(copy.regions.begin(), copy.regions.end());
    return batch;
}

VkImageCopy Flat(uint32_t width, uint32_t height) {
    return VkImageCopy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                       .srcOffset = {},
                       .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                       .dstOffset = {},
                       .extent = {width, height, 1}};
}
} // namespace

int main() {
    unsigned failures{};
    const auto check = [&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    };

    // A target and its smaller sizes, each copied from the size above
    {
        Vulkan::ImageCopyBatch batch = MakeBatch({1, 0, false, {Flat(7, 7)}});
        bool merged = true;
        for (uint32_t i = 2; i < Images; ++i) {
            Vulkan::ImageCopyBatch next = MakeBatch({i, i - 1, false, {Flat(8 - i, 8 - i)}});
            merged &= batch.TryAppend(next);
        }
        check(merged, "a chain of sizes takes one batch");
        bool original = true;
        for (const Vulkan::ImageCopyBatch::Job& job : batch.jobs) {
            original &= job.src_image == Handle(0);
        }
        check(original, "every copy of the chain reads the original");
    }
    // What the earlier copy did not write comes from the image itself
    {
        Vulkan::ImageCopyBatch batch = MakeBatch({1, 0, false, {Flat(4, 4)}});
        Vulkan::ImageCopyBatch next = MakeBatch({2, 1, false, {Flat(5, 4)}});
        check(!batch.TryAppend(next), "a copy of more than what was written waits");
    }
    {
        Vulkan::ImageCopyBatch batch = MakeBatch({1, 0, true, {Flat(4, 4)}});
        Vulkan::ImageCopyBatch next = MakeBatch({2, 1, false, {Flat(4, 4)}});
        check(!batch.TryAppend(next), "texel blocks keep their own source");
    }
    {
        Vulkan::ImageCopyBatch batch = MakeBatch({1, 0, false, {Flat(4, 4)}});
        Vulkan::ImageCopyBatch next = MakeBatch({0, 1, false, {Flat(4, 4)}});
        check(!batch.TryAppend(next), "a copy back to the source waits");
    }

    std::mt19937 random{20270101};
    const auto pick = [&](uint32_t limit) { return static_cast<uint32_t>(random() % limit); };
    size_t batches = 0;
    size_t total = 0;
    for (int round = 0; round < 4000; ++round) {
        Memory serial(size_t{Images} * Levels * Layers * Size * Size);
        for (uint32_t& texel : serial) {
            texel = random();
        }
        Memory merged = serial;
        std::vector<Vulkan::ImageCopyBatch> list;
        for (int i = 0; i < 12; ++i) {
            Copy copy{pick(Images), pick(Images), pick(8) == 0, {}};
            const uint32_t regions = pick(6) == 0 ? 2 : 1;
            const uint32_t src_level = pick(4) == 0 ? 1 : 0;
            const uint32_t dst_level = copy.src == copy.dst ? 1 - src_level : pick(4) == 0 ? 1 : 0;
            for (uint32_t r = 0; r < regions; ++r) {
                const uint32_t layers = regions == 2 ? 1 : 1 + pick(2);
                const VkExtent3D extent{1 + pick(Size), 1 + pick(Size), 1};
                const bool origin = pick(3) != 0;
                const auto offset = [&](uint32_t used) {
                    return origin ? 0 : static_cast<int32_t>(pick(Size - used + 1));
                };
                const uint32_t dst_layer = regions == 2 ? r : pick(Layers - layers + 1);
                copy.regions.push_back(VkImageCopy{
                    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src_level,
                                       pick(Layers - layers + 1), layers},
                    .srcOffset = {offset(extent.width), offset(extent.height), 0},
                    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst_level, dst_layer, layers},
                    .dstOffset = {offset(extent.width), offset(extent.height), 0},
                    .extent = extent});
            }
            const Memory before = serial;
            for (const VkImageCopy& region : copy.regions) {
                Execute(before, serial, copy.dst, copy.src, region);
            }
            Vulkan::ImageCopyBatch next = MakeBatch(copy);
            if (list.empty() || !list.back().TryAppend(next)) {
                list.push_back(std::move(next));
            }
            ++total;
        }
        for (const Vulkan::ImageCopyBatch& batch : list) {
            // Nothing orders the copies of a batch: all of them read what was there before it
            const Memory before = merged;
            for (const Vulkan::ImageCopyBatch::Job& job : batch.jobs) {
                for (size_t i = job.first; i < job.first + job.count; ++i) {
                    Execute(before, merged, Index(job.dst_image), Index(job.src_image),
                            batch.regions[i]);
                }
            }
        }
        batches += list.size();
        if (serial != merged) {
            check(false, "merged copies give the same texels");
            break;
        }
    }
    check(batches < total, "some copies are merged");
    std::printf("%zu copies in %zu batches\n", total, batches);
    return failures ? 1 : 0;
}
