// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "yuzu_video_core/renderer_vulkan/vk_runtime_texture_set.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/texture_cache_base.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

RuntimeTextureSet::RuntimeTextureSet(const Device& device, Scheduler& scheduler,
                                     DescriptorPool& descriptor_pool,
                                     std::vector<Binding> bindings)
    : m_device{device}, m_scheduler{scheduler}, m_bindings{std::move(bindings)} {
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
    DescriptorBankInfo bank{};
    for (const Binding& binding : m_bindings) {
        layout_bindings.push_back({
            .binding = static_cast<uint32_t>(layout_bindings.size()),
            .descriptorType = binding.is_sampler ? VK_DESCRIPTOR_TYPE_SAMPLER
                                                 : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = binding.count,
            .stageFlags = binding.stage,
            .pImmutableSamplers = nullptr,
        });
        (binding.is_sampler ? bank.samplers : bank.sampled_images) += binding.count;
        m_descriptors.resize(m_descriptors.size() + binding.count,
                             VkDescriptorImageInfo{
                                 .imageLayout = binding.is_sampler ? VK_IMAGE_LAYOUT_UNDEFINED
                                                                   : VK_IMAGE_LAYOUT_GENERAL,
                             });
        if (!binding.is_sampler) {
            m_scales.push_back(0);
        }
    }
    bank.score = static_cast<int32_t>(bank.sampled_images + bank.samplers);
    // One set can take megabytes, and only the frames in flight need their own
    bank.sets_per_pool = 1;
    m_serials.resize(m_descriptors.size());
    m_rescaled.resize(m_descriptors.size());
    m_num_rescaled.resize(m_scales.size());
    m_changed_version.resize(m_descriptors.size());
    // Must match DescriptorLayoutBuilder::CreateTextureTableSetLayout
    m_layout = device.GetLogical().CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = device.UsesUpdateAfterBindDescriptorSets()
                     ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT
                     : 0U,
        .bindingCount = static_cast<uint32_t>(layout_bindings.size()),
        .pBindings = layout_bindings.data(),
    });
    m_allocator = descriptor_pool.Allocator(*m_layout, bank);
}

void RuntimeTextureSet::Update(TextureCache& texture_cache,
                               const VideoCommon::RuntimeTextureTable& table) {
    if (m_initialized && m_table_version == table.version) {
        return;
    }
    std::vector<Change> changes;
    const bool samplers_changed = !m_initialized || m_sampler_ids != table.samplers;
    const ImageView& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    uint32_t start = 0;
    size_t texture_binding = 0;
    for (const Binding& binding : m_bindings) {
        if (binding.is_sampler) {
            for (uint32_t index = 0; samplers_changed && index < binding.count; ++index) {
                const Sampler& sampler = texture_cache.GetSampler(
                    index < table.samplers.size() ? table.samplers[index]
                                                  : VideoCommon::NULL_SAMPLER_ID);
                // The sampled image is unknown here, so the guest anisotropy is kept as is
                const VkSampler handle = sampler.HasAddedAnisotropy()
                                             ? sampler.HandleWithDefaultAnisotropy()
                                             : sampler.Handle();
                changes.push_back({start + index, reinterpret_cast<uint64_t>(handle)});
            }
            start += binding.count;
            continue;
        }
        const uint64_t null_handle = reinterpret_cast<uint64_t>(null_view.Handle(binding.type));
        uint32_t& num_rescaled = m_num_rescaled[texture_binding];
        // Most entries stay the same, and reading their views would miss the cache
        const auto set_view = [&](uint32_t index, VideoCommon::ImageViewId id, uint64_t serial) {
            const uint32_t element = start + index;
            if (m_serials[element] == serial) {
                return;
            }
            m_serials[element] = serial;
            const ImageView& view = texture_cache.GetImageView(id);
            uint64_t handle = reinterpret_cast<uint64_t>(view.Handle(binding.type));
            bool is_rescaled = false;
            if (handle == 0 || VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                // Entries that the image type of the shader cannot view keep the null view
                handle = null_handle;
            } else {
                is_rescaled = id != VideoCommon::NULL_IMAGE_VIEW_ID && texture_cache.IsRescaling(view);
            }
            num_rescaled += static_cast<uint32_t>(is_rescaled) - m_rescaled[element];
            m_rescaled[element] = is_rescaled;
            changes.push_back({element, handle});
        };
        uint32_t next = 0;
        for (const VideoCommon::RuntimeTextureTable::Entry& image : table.images) {
            if (image.index >= binding.count) {
                break;
            }
            for (; next < image.index; ++next) {
                set_view(next, VideoCommon::NULL_IMAGE_VIEW_ID, null_view.serial);
            }
            set_view(next++, image.view, image.serial);
        }
        for (; next < binding.count; ++next) {
            set_view(next, VideoCommon::NULL_IMAGE_VIEW_ID, null_view.serial);
        }
        m_scales[texture_binding++] = num_rescaled != 0;
        start += binding.count;
    }
    if (samplers_changed) {
        m_sampler_ids = table.samplers;
    }
    m_table_version = table.version;
    m_initialized = true;
    if (changes.empty()) {
        return;
    }
    m_scheduler.Record([this, changes = std::move(changes)](vk::CommandBuffer) {
        ++m_version;
        for (const Change& change : changes) {
            VkDescriptorImageInfo& descriptor = m_descriptors[change.index];
            if (descriptor.imageLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                descriptor.sampler = reinterpret_cast<VkSampler>(change.handle);
            } else {
                descriptor.imageView = reinterpret_cast<VkImageView>(change.handle);
            }
            m_changed_version[change.index] = m_version;
        }
    });
}

VkDescriptorSet RuntimeTextureSet::Commit(uint64_t tick) {
    if (m_set_version != m_version) {
        m_set = m_allocator.Commit(m_set_index);
        if (m_set_index >= m_set_versions.size()) {
            m_set_versions.resize(m_set_index + 1);
        }
        WriteChanges(m_set, m_set_versions[m_set_index]);
        m_set_versions[m_set_index] = m_version;
        m_set_version = m_version;
    }
    // The set is reused while its entries stay the same
    m_allocator.MarkUsed(m_set_index, tick);
    return m_set;
}

void RuntimeTextureSet::WriteChanges(VkDescriptorSet set, uint64_t known_version) {
    std::vector<VkWriteDescriptorSet> writes;
    uint32_t start = 0;
    for (uint32_t binding_index = 0; binding_index < m_bindings.size(); ++binding_index) {
        const Binding& binding = m_bindings[binding_index];
        const uint64_t* const versions = m_changed_version.data() + start;
        for (uint32_t index = 0; index < binding.count;) {
            if (versions[index] <= known_version) {
                ++index;
                continue;
            }
            const uint32_t first = index;
            while (index < binding.count && versions[index] > known_version) {
                ++index;
            }
            writes.push_back({
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = set,
                .dstBinding = binding_index,
                .dstArrayElement = first,
                .descriptorCount = index - first,
                .descriptorType = binding.is_sampler ? VK_DESCRIPTOR_TYPE_SAMPLER
                                                     : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = m_descriptors.data() + start + first,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            });
        }
        start += binding.count;
    }
    if (!writes.empty()) {
        m_device.GetLogical().UpdateDescriptorSets(writes, {});
    }
}

RuntimeTextureSets::RuntimeTextureSets(const Device& device, Scheduler& scheduler,
                                       DescriptorPool& descriptor_pool)
    : m_device{device}, m_scheduler{scheduler}, m_descriptor_pool{descriptor_pool} {}

RuntimeTextureSet* RuntimeTextureSets::Get(std::vector<RuntimeTextureSet::Binding> bindings) {
    std::scoped_lock lock{m_mutex};
    const auto it = std::ranges::find_if(m_sets, [&bindings](const auto& set) {
        return std::ranges::equal(set->Bindings(), bindings);
    });
    if (it != m_sets.end()) {
        return it->get();
    }
    return m_sets
        .emplace_back(std::make_unique<RuntimeTextureSet>(m_device, m_scheduler, m_descriptor_pool,
                                                          std::move(bindings)))
        .get();
}

} // namespace Vulkan
