// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_resource_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class DescriptorAllocator;
class DescriptorPool;
class Device;

/// The guest texture and sampler tables as one descriptor set, shared by the pipelines whose
/// shaders declare them the same way. Its descriptors only change with the guest tables.
class RuntimeTextureSet {
public:
    /// What the shader stages declare, in the order of their bindings
    struct Array {
        Shader::TextureType type;
        uint32_t stage;
        uint32_t num_images; ///< 0 for a sampler array
        uint32_t num_samplers;

        std::strong_ordering operator<=>(const Array&) const = default;
    };
    using Arrays = std::vector<Array>;

    /// What a draw binds. The entries never change once recorded.
    struct Contents {
        std::shared_ptr<const std::vector<VkDescriptorImageInfo>> entries;
        uint64_t version{};
    };

    explicit RuntimeTextureSet(Arrays arrays);
    ~RuntimeTextureSet();

    /// Appends the arrays of one shader stage
    template <typename StageInfo>
    static void AddStage(Arrays& arrays, uint32_t stage, const StageInfo& info) {
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (desc.is_direct) {
                arrays.push_back({desc.type, stage, desc.count, 0});
            }
        }
        if (info.runtime_sampler_count != 0) {
            arrays.push_back({{}, stage, 0, info.runtime_sampler_count});
        }
    }

    // GPU thread

    void Update(TextureCache& texture_cache, const VideoCommon::RuntimeTextureTable& table);

    [[nodiscard]] const Contents& Current() const noexcept {
        return contents;
    }
    /// One value per texture array
    [[nodiscard]] std::span<const uint8_t> Scales() const noexcept {
        return scales;
    }

    // Threads building pipelines

    void CreateAllocator(DescriptorPool& descriptor_pool, VkDescriptorSetLayout layout,
                         std::span<const VkDescriptorSetLayoutBinding> bindings);

    // Scheduler worker

    /// Returns a set holding the contents, kept alive for the submission `tick`
    [[nodiscard]] VkDescriptorSet Set(const vk::Device& device, const Contents& recorded,
                                      uint64_t tick);

private:
    void WriteImage(TextureCache& texture_cache, std::vector<VkDescriptorImageInfo>& entries,
                    const Array& array, size_t first, uint32_t index,
                    VideoCommon::ImageViewId view_id, VkImageView null_view, uint8_t& scale) const;

    const Arrays arrays;
    size_t num_entries{};
    Contents contents;
    std::vector<uint8_t> scales;

    std::once_flag allocator_flag;
    std::unique_ptr<DescriptorAllocator> allocator;
    std::vector<VkDescriptorSetLayoutBinding> bindings;

    VkDescriptorSet set{};
    size_t set_index{};
    uint64_t set_version{};
};

class RuntimeTextureSets {
public:
    /// The set lives as long as this object
    RuntimeTextureSet& Get(const RuntimeTextureSet::Arrays& arrays);

private:
    std::mutex mutex;
    std::map<RuntimeTextureSet::Arrays, std::unique_ptr<RuntimeTextureSet>> sets;
};

} // namespace Vulkan
