// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/renderer_vulkan/vk_runtime_texture_table.h"

#include "yuzu_video_core/renderer_vulkan/pipeline_helper.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"

namespace Vulkan {

RuntimeTextureSet::RuntimeTextureSet(Arrays arrays_) : arrays{std::move(arrays_)} {
    for (const Array& array : arrays) {
        num_entries += array.num_images + array.num_samplers;
    }
}

RuntimeTextureSet::~RuntimeTextureSet() = default;

void RuntimeTextureSet::WriteImage(TextureCache& texture_cache,
                                   std::vector<VkDescriptorImageInfo>& entries, const Array& array,
                                   size_t first, uint32_t index, VideoCommon::ImageViewId view_id,
                                   VkImageView null_view, uint8_t& scale) const {
    VkDescriptorImageInfo& entry = entries[first + index];
    entry.imageView = null_view;
    if (view_id == VideoCommon::NULL_IMAGE_VIEW_ID) {
        return;
    }
    const ImageView& view = texture_cache.GetImageView(view_id);
    const VkImageView handle = view.Handle(array.type);
    // Entries that the image type of the shader cannot view keep the null view
    if (handle != VK_NULL_HANDLE && !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
        entry.imageView = handle;
        scale |= static_cast<uint8_t>(texture_cache.IsRescaling(view));
    }
}

void RuntimeTextureSet::Update(TextureCache& texture_cache,
                               const VideoCommon::RuntimeTextureTable& table) {
    if (contents.entries && contents.version == table.version) {
        return;
    }
    // Scaled images are found by looking at every entry
    const bool only_changes = contents.entries && contents.version == table.changed_since &&
                              !videoSettings.resolution_info.active;
    // The worker can still read the entries of the last version
    std::shared_ptr<std::vector<VkDescriptorImageInfo>> entries;
    if (only_changes) {
        entries = std::make_shared<std::vector<VkDescriptorImageInfo>>(*contents.entries);
    } else {
        entries = std::make_shared<std::vector<VkDescriptorImageInfo>>(num_entries);
    }
    std::vector<uint8_t> new_scales;
    size_t first = 0;
    for (const Array& array : arrays) {
        if (array.num_images != 0) {
            uint8_t scale{};
            const VkImageView null_view =
                texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID).Handle(array.type);
            if (only_changes) {
                for (const uint32_t index : table.changed_entries) {
                    if (index < array.num_images) {
                        WriteImage(texture_cache, *entries, array, first, index,
                                   table.views[index], null_view, scale);
                    }
                }
            } else {
                for (uint32_t index = 0; index < array.num_images; ++index) {
                    (*entries)[first + index] = {
                        .sampler = VK_NULL_HANDLE,
                        .imageView = null_view,
                        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                    };
                }
                for (const auto& [index, id] : table.images) {
                    if (index >= array.num_images) {
                        break;
                    }
                    WriteImage(texture_cache, *entries, array, first, index, id, null_view, scale);
                }
            }
            new_scales.push_back(scale);
            first += array.num_images;
            continue;
        }
        if (!only_changes) {
            for (uint32_t index = 0; index < array.num_samplers; ++index) {
                const Sampler& sampler = texture_cache.GetSampler(
                    index < table.samplers.size() ? table.samplers[index]
                                                  : VideoCommon::NULL_SAMPLER_ID);
                // The sampled image is unknown here, so the guest anisotropy is kept as is
                (*entries)[first + index] = {
                    .sampler = sampler.HasAddedAnisotropy() ? sampler.HandleWithDefaultAnisotropy()
                                                            : sampler.Handle(),
                    .imageView = VK_NULL_HANDLE,
                    .imageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                };
            }
        }
        first += array.num_samplers;
    }
    contents = {std::move(entries), table.version};
    scales = std::move(new_scales);
}

void RuntimeTextureSet::CreateAllocator(
    DescriptorPool& descriptor_pool, VkDescriptorSetLayout layout,
    std::span<const VkDescriptorSetLayoutBinding> table_bindings) {
    // Pipelines sharing this object declare identical layouts, whose sets are compatible
    std::call_once(allocator_flag, [&] {
        bindings.assign(table_bindings.begin(), table_bindings.end());
        allocator = std::make_unique<DescriptorAllocator>(
            descriptor_pool.Allocator(layout, TextureTableBankInfo(table_bindings)));
    });
}

VkDescriptorSet RuntimeTextureSet::Set(const vk::Device& device, const Contents& recorded,
                                       uint64_t tick) {
    if (set == VK_NULL_HANDLE || set_version != recorded.version) {
        set = allocator->Commit(set_index);
        WriteTextureTableSet(device, set, bindings, *recorded.entries);
        set_version = recorded.version;
    }
    allocator->MarkUsed(set_index, tick);
    return set;
}

RuntimeTextureSet& RuntimeTextureSets::Get(const RuntimeTextureSet::Arrays& arrays) {
    std::scoped_lock lock{mutex};
    std::unique_ptr<RuntimeTextureSet>& set = sets[arrays];
    if (!set) {
        set = std::make_unique<RuntimeTextureSet>(arrays);
    }
    return *set;
}

} // namespace Vulkan
