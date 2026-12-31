// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
struct RuntimeTextureTable;
}

namespace Vulkan {

class Device;
class Scheduler;

/// The texture and sampler tables shaders index themselves, as a descriptor set shared by every
/// pipeline that declares them the same way. Games that use them have tens of thousands of
/// entries and change a few per frame, so only the changed ones are passed on and written.
class RuntimeTextureSet {
public:
    /// One descriptor array: a view of the texture table, or the sampler table
    struct Binding {
        VkShaderStageFlags stage;
        bool is_sampler;
        Shader::TextureType type;
        uint32_t count;

        bool operator==(const Binding&) const = default;
    };

    explicit RuntimeTextureSet(const Device& device, Scheduler& scheduler,
                               DescriptorPool& descriptor_pool, std::vector<Binding> bindings);

    /// Takes the state of the table for the commands recorded from now on. GPU thread only.
    void Update(TextureCache& texture_cache, const VideoCommon::RuntimeTextureTable& table);

    /// Returns the set with the entries of the last recorded update. Scheduler worker only.
    [[nodiscard]] VkDescriptorSet Commit(uint64_t tick);

    [[nodiscard]] VkDescriptorSetLayout Layout() const noexcept {
        return *m_layout;
    }

    [[nodiscard]] std::span<const Binding> Bindings() const noexcept {
        return m_bindings;
    }

    /// Rescaling flag of each texture binding
    [[nodiscard]] std::span<const uint8_t> Scales() const noexcept {
        return m_scales;
    }

private:
    struct Change {
        uint32_t index;
        uint64_t handle;
    };

    void WriteChanges(VkDescriptorSet set, uint64_t known_version);

    const Device& m_device;
    Scheduler& m_scheduler;
    std::vector<Binding> m_bindings;
    vk::DescriptorSetLayout m_layout;
    DescriptorAllocator m_allocator;

    // GPU thread
    std::vector<uint64_t> m_serials; ///< View in each texture element, by its serial
    std::vector<uint8_t> m_rescaled; ///< Whether that view is of a rescaled image
    std::vector<uint32_t> m_num_rescaled;
    std::vector<VideoCommon::SamplerId> m_sampler_ids;
    std::vector<uint8_t> m_scales;
    uint64_t m_table_version{};
    bool m_initialized{};

    // Scheduler worker
    std::vector<VkDescriptorImageInfo> m_descriptors;
    std::vector<uint64_t> m_changed_version; ///< Version that last changed each descriptor
    std::vector<uint64_t> m_set_versions;    ///< Version each set of the allocator was written with
    uint64_t m_version{};
    VkDescriptorSet m_set{};
    size_t m_set_index{};
    uint64_t m_set_version{};
};

class RuntimeTextureSets {
public:
    explicit RuntimeTextureSets(const Device& device, Scheduler& scheduler,
                                DescriptorPool& descriptor_pool);

    /// Returns the set for these bindings, creating it on first use. Can be called from any thread.
    [[nodiscard]] RuntimeTextureSet* Get(std::vector<RuntimeTextureSet::Binding> bindings);

private:
    const Device& m_device;
    Scheduler& m_scheduler;
    DescriptorPool& m_descriptor_pool;
    std::mutex m_mutex;
    std::vector<std::unique_ptr<RuntimeTextureSet>> m_sets;
};

} // namespace Vulkan
