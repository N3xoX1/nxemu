// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "video_settings.h"
#include <cstdint>
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/descriptor_limits.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/shader_resources.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

using Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS;

// Returns the primitives that reach rasterization: the output of the last stage before it.
inline Shader::OutputTopology GetRasterizationOutputTopology(
    VideoCommon::IR::Topology input, bool tessellation,
    bool tessellation_isolines, std::optional<Shader::OutputTopology> geometry) {
    if (geometry) {
        return *geometry;
    }
    if (tessellation) {
        return tessellation_isolines ? Shader::OutputTopology::LineStrip
                                     : Shader::OutputTopology::TriangleStrip;
    }
    using Topology = VideoCommon::IR::Topology;
    switch (input) {
    case Topology::Points:
    case Topology::Patches:
        // Patches without tessellation shaders are drawn as points.
        return Shader::OutputTopology::PointList;
    case Topology::Lines:
    case Topology::LineStrip:
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return Shader::OutputTopology::LineStrip;
    default:
        return Shader::OutputTopology::TriangleStrip;
    }
}

// Triangles drawn with the line polygon mode are rasterized as lines too.
inline bool RasterizesLines(Shader::OutputTopology output,
                            VideoCommon::IR::PolygonMode polygon_mode) {
    return output == Shader::OutputTopology::LineStrip ||
           (output == Shader::OutputTopology::TriangleStrip &&
            polygon_mode == VideoCommon::IR::PolygonMode::Line);
}

// Direct texture descriptors are bound through the texture table set instead.
/// Smallest descriptor array handled as a bindless array
constexpr uint32_t LARGE_IMAGE_ARRAY_SIZE = 64;

template <typename StageInfo>
inline uint32_t NumCombinedSamplers(const StageInfo& info) {
    uint32_t num{};
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        num += desc.is_direct ? 0U : desc.count;
    }
    return num;
}

/// Number of combined samplers bound in descriptor set 1 instead of set 0
inline uint32_t NumTableSetCombinedSamplers(const Shader::Info& info) {
    uint32_t num{};
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        num += desc.in_table_set ? desc.count : 0U;
    }
    return num;
}

/// Number of combined samplers read through slots of the global bindless set
template <typename StageInfo>
inline uint32_t NumBindlessCombinedSamplers(const StageInfo& info) {
    uint32_t num{};
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        num += desc.is_bindless ? desc.count : 0U;
    }
    return num;
}

inline size_t NumDescriptorUpdateEntries(const Device& device, const Shader::Info& info) {
    const size_t texel_buffers{size_t{Shader::NumDescriptors(info.texture_buffer_descriptors)} +
                               Shader::NumDescriptors(info.image_buffer_descriptors)};
    return size_t{Shader::NumDescriptors(info.constant_buffer_descriptors)} +
           Shader::NumDescriptors(info.storage_buffers_descriptors) +
           texel_buffers * device.GetTexelBufferViews() + NumCombinedSamplers(info) -
           NumTableSetCombinedSamplers(info) - NumBindlessCombinedSamplers(info) +
           Shader::NumDescriptors(info.image_descriptors) +
           (info.runtime_image_write_mask_words != 0 ? 1U : 0U) +
           (info.write_tracking_slots != 0 ? 1U : 0U) +
           static_cast<size_t>(std::popcount(info.input_attachment_mask));
}

class DescriptorLayoutBuilder {
public:
    DescriptorLayoutBuilder(const Device& device_, VkShaderStageFlags storage_buffer_stages_ = 0,
                            uint32_t color_attachments_ = 0)
        : device{&device_}, storage_buffer_stages{storage_buffer_stages_},
          color_attachments{color_attachments_} {}

    bool CanUsePushDescriptor() const noexcept {
        return device->IsKhrPushDescriptorSupported() &&
               num_descriptors <= device->MaxPushDescriptors();
    }

    void ReserveGlobalSet() noexcept {
        bindless = true;
    }

    /// Index of the per-draw descriptor set in the pipeline layout
    uint32_t DescriptorSetIndex() const noexcept {
        return bindless ? 1U : 0U;
    }

    /// True when a stage indexes the texture and sampler tables with runtime handles.
    bool HasTextureTable() const noexcept {
        return !table_bindings.empty();
    }

    std::span<const VkDescriptorSetLayoutBinding> TextureTableBindings() const noexcept {
        return {table_bindings.data(), table_bindings.size()};
    }

    /// Layout of descriptor set 1, holding the texture and sampler tables.
    vk::DescriptorSetLayout CreateTextureTableSetLayout() const {
        return device->GetLogical().CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = device->UsesUpdateAfterBindDescriptorSets()
                         ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0U,
            .bindingCount = static_cast<uint32_t>(table_bindings.size()),
            .pBindings = table_bindings.data(),
        });
    }

    /// Throws when the bindings exceed the limits of the device.
    void CheckDescriptorLimits(bool use_push_descriptor) const {
        boost::container::small_vector<VkDescriptorSetLayoutBinding, 36> all_bindings{
            bindings.begin(), bindings.end()};
        all_bindings.insert(all_bindings.end(), table_bindings.begin(), table_bindings.end());
        // Push descriptors retain the ordinary limits even when set 1 uses
        // MoltenVK argument buffers with the larger update-after-bind limits.
        if (use_push_descriptor && device->UsesUpdateAfterBindDescriptorSets()) {
            if (const char* violation = DescriptorLimitViolation(
                    device->DescriptorLimits(), std::span{bindings.data(), bindings.size()},
                    color_attachments)) {
                throw Shader::NotImplementedException("{}", violation);
            }
        }
        if (const char* violation = DescriptorLimitViolation(
                (use_push_descriptor && table_bindings.empty())
                    ? device->DescriptorLimits() : device->DescriptorSetLimits(),
                std::span{all_bindings.data(), all_bindings.size()}, color_attachments)) {
            throw Shader::NotImplementedException("{}", violation);
        }
    }

    vk::DescriptorSetLayout CreateDescriptorSetLayout(bool use_push_descriptor) const {
        CheckDescriptorLimits(use_push_descriptor);
        // Set 1 needs a set 0 layout, even when it is empty.
        if (bindings.empty() && table_bindings.empty()) {
            return nullptr;
        }
        // The layout flag selects the argument-buffer resource limits. Bindings
        // retain normal update synchronization; no updates after binding are needed.
        VkDescriptorSetLayoutCreateFlags flags{};
        if (use_push_descriptor) {
            flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        } else if (device->UsesUpdateAfterBindDescriptorSets()) {
            flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        }
        return device->GetLogical().CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = flags,
            .bindingCount = static_cast<uint32_t>(bindings.size()),
            .pBindings = bindings.data(),
        });
    }

    static bool IsLargeImageArray(const VkDescriptorUpdateTemplateEntry& entry) {
        return entry.descriptorCount >= 64 &&
               (entry.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                entry.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                entry.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                entry.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER);
    }

    std::span<const VkDescriptorUpdateTemplateEntry> TemplateEntries() const {
        return entries;
    }

    vk::DescriptorUpdateTemplate CreateTemplate(VkDescriptorSetLayout descriptor_set_layout,
                                                VkPipelineLayout pipeline_layout,
                                                bool use_push_descriptor,
                                                bool exclude_large_images = false,
                                                const VkDescriptorUpdateTemplateEntry* single = nullptr) const {
        boost::container::small_vector<VkDescriptorUpdateTemplateEntry, 32> template_entries;
        if (single) {
            template_entries.push_back(*single);
            template_entries.front().offset = 0;
        } else {
            template_entries = entries;
        }
        if (exclude_large_images) {
            template_entries.erase(
                std::remove_if(template_entries.begin(), template_entries.end(), IsLargeImageArray),
                template_entries.end());
        }
        if (template_entries.empty()) {
            return nullptr;
        }
        const VkDescriptorUpdateTemplateType type =
            use_push_descriptor ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR
                                : VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
        return device->GetLogical().CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<uint32_t>(template_entries.size()),
            .pDescriptorUpdateEntries = template_entries.data(),
            .templateType = type,
            .descriptorSetLayout = descriptor_set_layout,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .pipelineLayout = pipeline_layout,
            .set = DescriptorSetIndex(),
        });
    }

    vk::PipelineLayout CreatePipelineLayout(
        VkDescriptorSetLayout descriptor_set_layout,
        VkDescriptorSetLayout texture_table_set_layout = VK_NULL_HANDLE,
        VkDescriptorSetLayout bindless_set_layout = VK_NULL_HANDLE) const {
        using Shader::Backend::SPIRV::GRAPHICS_PUSH_CONSTANTS_SIZE;
        using Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS;
        using Shader::Backend::SPIRV::WRITE_TRACK_OFFSET;
        const uint32_t compute_size = WRITE_TRACK_OFFSET + MAX_WRITE_TRACK_SLOTS * 2 * sizeof(uint32_t);
        // Graphics: the rescaling data, the render area and the pointer windows
        const VkPushConstantRange range{
            .stageFlags = static_cast<VkShaderStageFlags>(
                is_compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS),
            .offset = 0,
            .size = is_compute ? compute_size : GRAPHICS_PUSH_CONSTANTS_SIZE,
        };
        // Bindless pipelines put the global set first: it stays bound across their layouts
        const std::array set_layouts{bindless_set_layout, descriptor_set_layout,
                                     texture_table_set_layout};
        const uint32_t num_sets = DescriptorSetIndex() + (texture_table_set_layout ? 2U :
                                                      descriptor_set_layout ? 1U : 0U);
        return device->GetLogical().CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = num_sets,
            .pSetLayouts = num_sets != 0 ? set_layouts.data() + (bindless ? 0 : 1) : nullptr,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
    }

    /// The layouts of the pipelines with these bindings, made for the first one.
    const PipelineLayoutCache::Entry& GetLayouts(
        PipelineLayoutCache& cache, bool use_push_descriptor,
        VkDescriptorSetLayout bindless_set_layout = VK_NULL_HANDLE) const {
        // The limits also depend on the color attachments, which layouts do not hold
        CheckDescriptorLimits(use_push_descriptor);
        return cache.Get(PipelineLayoutCache::MakeKey(
                             use_push_descriptor, is_compute, bindless_set_layout,
                             std::span{bindings.data(), bindings.size()}, TextureTableBindings()),
                         [&] {
                             PipelineLayoutCache::Entry entry;
                             entry.set = CreateDescriptorSetLayout(use_push_descriptor);
                             if (HasTextureTable()) {
                                 entry.texture_table_set = CreateTextureTableSetLayout();
                             }
                             entry.pipeline = CreatePipelineLayout(
                                 *entry.set, *entry.texture_table_set, bindless_set_layout);
                             return entry;
                         });
    }

    void Add(const Shader::Info& info, VkShaderStageFlags stage) {
        is_compute |= (stage & VK_SHADER_STAGE_COMPUTE_BIT) != 0;

        Add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, stage, info.constant_buffer_descriptors);
        if (info.storage_buffer_array) {
            const uint32_t count{Shader::NumDescriptors(info.storage_buffers_descriptors)};
            Add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stage, count);
            // The bindings after the array keep their numbers
            binding += count - 1;
        } else {
            Add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stage, info.storage_buffers_descriptors);
        }
        const uint32_t texel_buffer_views{device->GetTexelBufferViews()};
        Add(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, stage, info.texture_buffer_descriptors,
            texel_buffer_views);
        Add(VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, stage, info.image_buffer_descriptors,
            texel_buffer_views);
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (desc.is_bindless) {
                continue;
            }
            if (desc.is_direct) {
                AddTable(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, stage, desc.count);
            } else if (desc.in_table_set) {
                AddTable(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, stage, desc.count);
            } else {
                Add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, stage, desc.count);
            }
        }
        Add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, stage, info.image_descriptors);
        if (info.runtime_sampler_count != 0) {
            AddTable(VK_DESCRIPTOR_TYPE_SAMPLER, stage, info.runtime_sampler_count);
        }
        if (info.runtime_image_write_mask_words != 0) {
            const std::array mask_descriptor{Shader::StorageBufferDescriptor{.count = 1}};
            Add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stage, mask_descriptor);
        }
        if (info.write_tracking_slots != 0) {
            const std::array bitmap_descriptor{Shader::StorageBufferDescriptor{.count = 1}};
            Add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stage, bitmap_descriptor);
        }
        for (uint32_t mask = info.input_attachment_mask; mask != 0; mask &= mask - 1) {
            Add(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, stage, 1U);
        }
    }

private:
    template <typename Descriptors>
    void Add(VkDescriptorType type, VkShaderStageFlags stage, const Descriptors& descriptors,
             uint32_t views_per_descriptor = 1) {
        if (type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && storage_buffer_stages != 0) {
            stage = storage_buffer_stages;
        }
        for (const auto& desc : descriptors) {
            Add(type, stage, desc.count * views_per_descriptor);
        }
    }

    void Add(VkDescriptorType type, VkShaderStageFlags stage, uint32_t count) {
        bindings.push_back({
            .binding = binding,
            .descriptorType = type,
            .descriptorCount = count,
            .stageFlags = stage,
            .pImmutableSamplers = nullptr,
        });
        entries.push_back({
            .dstBinding = binding,
            .dstArrayElement = 0,
            .descriptorCount = count,
            .descriptorType = type,
            .offset = offset,
            .stride = sizeof(DescriptorUpdateEntry),
        });
        ++binding;
        num_descriptors += count;
        offset += sizeof(DescriptorUpdateEntry) * count;
    }

    void AddTable(VkDescriptorType type, VkShaderStageFlags stage, uint32_t count) {
        table_bindings.push_back({
            .binding = static_cast<uint32_t>(table_bindings.size()),
            .descriptorType = type,
            .descriptorCount = count,
            .stageFlags = stage,
            .pImmutableSamplers = nullptr,
        });
    }

    const Device* device{};
    VkShaderStageFlags storage_buffer_stages{};
    uint32_t color_attachments{};
    bool is_compute{};
    bool bindless{};
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 32> bindings;
    boost::container::small_vector<VkDescriptorUpdateTemplateEntry, 32> entries;
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 4> table_bindings;
    uint32_t binding{};
    uint32_t num_descriptors{};
    size_t offset{};
};

using RescalingPushConstant = VideoCommon::Bindings::RescalingMasks;

class RenderAreaPushConstant {
public:
    bool uses_render_area{};
    std::array<float, 4> words{};
};

[[nodiscard]] inline bool UsesDimensionsStorage(const Shader::TextureDescriptor& desc,
                                                bool vertex_stage) {
    return vertex_stage && desc.dimensions_only && !desc.is_bindless && !desc.is_depth &&
           !desc.is_multisample && desc.type == Shader::TextureType::Color2D;
}

template <typename StageInfo>
inline void PushImageDescriptors(TextureCache& texture_cache,
                                 GuestDescriptorQueue& guest_descriptor_queue,
                                 const StageInfo& info, RescalingPushConstant& rescaling,
                                 const VideoCommon::SamplerId*& samplers,
                                 const VideoCommon::ImageViewInOut*& views,
                                 std::vector<VkDescriptorImageInfo>* texture_table = nullptr,
                                 std::span<const uint8_t>* cached_table_scales = nullptr,
                                 BindlessHeap* bindless_heap = nullptr,
                                 std::span<uint32_t>* bindless_words = nullptr,
                                 bool vertex_stage = false) {
    const uint32_t num_texture_buffers = Shader::NumDescriptors(info.texture_buffer_descriptors);
    const uint32_t num_image_buffers = Shader::NumDescriptors(info.image_buffer_descriptors);
    views += num_texture_buffers;
    views += num_image_buffers;
    const bool rescaling_active = videoSettings.resolution_info.active;
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        bool is_rescaled{};
        if (desc.is_direct) {
            if (cached_table_scales) {
                rescaling.PushTexture(cached_table_scales->front() != 0);
                *cached_table_scales = cached_table_scales->subspan(1);
                continue;
            }
            // Every table entry is bound, whatever it holds. Entries that the image type of
            // the shader cannot view are replaced by the null image view.
            ImageView& null_view{texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID)};
            for (uint32_t index = 0; index < desc.count; ++index) {
                ImageView& image_view{texture_cache.GetImageView((views++)->id)};
                VkImageView vk_image_view{image_view.Handle(desc.type)};
                if (vk_image_view == VK_NULL_HANDLE ||
                    VideoCore::Surface::IsPixelFormatInteger(image_view.format)) {
                    vk_image_view = null_view.Handle(desc.type);
                } else if (rescaling_active && !is_rescaled) {
                    is_rescaled = texture_cache.IsRescaling(image_view);
                }
                texture_table->push_back({
                    .sampler = VK_NULL_HANDLE,
                    .imageView = vk_image_view,
                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                });
            }
            rescaling.PushTexture(is_rescaled);
            continue;
        }
        bool has_prev{};
        VideoCommon::ImageViewId prev_view_id{};
        VideoCommon::SamplerId prev_sampler_id{};
        VkImageView prev_vk_image_view{};
        VkSampler prev_vk_sampler{};
        uint32_t prev_slots{};
        const auto resolve_combined = [&](VideoCommon::ImageViewId image_view_id,
                                          VideoCommon::SamplerId sampler_id) {
            if (!has_prev || image_view_id != prev_view_id || sampler_id != prev_sampler_id) {
                ImageView& image_view{texture_cache.GetImageView(image_view_id)};
                if (desc.samples_from_binding) [[unlikely]] {
                    VideoCommon::CheckQueriedTextureSamples(
                        desc.is_multisample, static_cast<uint32_t>(image_view.Samples()));
                }
                Sampler& sampler{texture_cache.GetSampler(sampler_id)};
                const VideoCommon::Bindless::SamplerVariant variant{sampler.VariantFor(image_view)};
                if (desc.is_bindless) {
                    const VideoCommon::Bindless::ImageKind kind =
                        VideoCommon::Bindless::KindOf(desc.type, desc.is_multisample);
                    const uint16_t bit = static_cast<uint16_t>(1U << static_cast<uint32_t>(kind));
                    if (!(image_view.bindless_written_mask & bit)) [[unlikely]] {
                        image_view.bindless_slot = bindless_heap->ImageSlot(
                            image_view_id.index, kind, image_view.Handle(desc.type));
                        if (image_view.bindless_slot) {
                            image_view.bindless_written_mask |= bit;
                        }
                    }
                    uint32_t& slot = sampler.bindless_slots[static_cast<size_t>(variant)];
                    if (!slot) [[unlikely]] {
                        slot = bindless_heap->SamplerSlot(
                            sampler_id.index, variant, sampler.Handle(variant));
                    }
                    prev_slots = VideoCommon::Bindless::PackSlots(image_view.bindless_slot, slot);
                } else {
                    prev_vk_image_view =
                        UsesDimensionsStorage(desc, vertex_stage) && image_view.image_id &&
                                texture_cache.IsBoundRenderTarget(image_view.image_id)
                            ? image_view.DimensionsView(texture_cache.GetRuntime())
                            : image_view.Handle(desc.type);
                    prev_vk_sampler = sampler.Handle(variant);
                }
                if (rescaling_active && !is_rescaled) {
                    is_rescaled = texture_cache.IsRescaling(image_view);
                }
                prev_view_id = image_view_id;
                prev_sampler_id = sampler_id;
                has_prev = true;
            }
        };
        if (desc.is_bindless) {
            for (uint32_t index = 0; index < desc.count; ++index) {
                resolve_combined((views++)->id, *(samplers++));
                bindless_words->front() = prev_slots;
                *bindless_words = bindless_words->subspan(1);
            }
        } else if (desc.in_table_set) {
            for (uint32_t index = 0; index < desc.count; ++index) {
                resolve_combined((views++)->id, *(samplers++));
                texture_table->push_back({
                    .sampler = prev_vk_sampler,
                    .imageView = prev_vk_image_view,
                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                });
            }
        } else {
            for (uint32_t index = 0; index < desc.count; ++index) {
                resolve_combined((views++)->id, *(samplers++));
                guest_descriptor_queue.AddSampledImage(prev_vk_image_view, prev_vk_sampler);
            }
        }
        // SPIR-V allocates one scaling bit per descriptor, including array descriptors.
        rescaling.PushTexture(is_rescaled);
    }
    for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
        bool is_rescaled{};
        for (uint32_t index = 0; index < desc.count; ++index) {
            ImageView& image_view{texture_cache.GetImageView((views++)->id)};
            if (desc.is_written && !desc.is_direct) {
                texture_cache.MarkModification(image_view.image_id);
            }
            const VkImageView vk_image_view{image_view.StorageView(desc.type, desc.format)};
            guest_descriptor_queue.AddImage(vk_image_view);
            is_rescaled |= texture_cache.IsRescaling(image_view);
        }
        rescaling.PushImage(is_rescaled);
    }
    if (cached_table_scales) {
        return;
    }
    // Only graphics shaders without a cached table come here. They bind the whole sampler table.
    for (uint32_t index = 0; index < info.runtime_sampler_count; ++index) {
        const Sampler& sampler{texture_cache.GetSampler(texture_cache.GetGraphicsSamplerId(index))};
        // The sampled image is unknown here, so the guest anisotropy is kept as is.
        texture_table->push_back({
            .sampler = sampler.HasAddedAnisotropy() ? sampler.HandleWithDefaultAnisotropy()
                                                    : sampler.Handle(),
            .imageView = VK_NULL_HANDLE,
            .imageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
    }
}

// Counts the descriptors of a texture table set for its allocator
inline DescriptorBankInfo TextureTableBankInfo(
    std::span<const VkDescriptorSetLayoutBinding> bindings) {
    DescriptorBankInfo bank{};
    for (const VkDescriptorSetLayoutBinding& binding : bindings) {
        switch (binding.descriptorType) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            bank.samplers += binding.descriptorCount;
            break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            bank.textures += binding.descriptorCount;
            break;
        default:
            bank.sampled_images += binding.descriptorCount;
            break;
        }
    }
    bank.score = static_cast<int32_t>(bank.textures + bank.sampled_images + bank.samplers);
    return bank;
}

inline void WriteTextureTableSet(const vk::Device& device, VkDescriptorSet set,
                                 std::span<const VkDescriptorSetLayoutBinding> bindings,
                                 std::span<const VkDescriptorImageInfo> table) {
    boost::container::small_vector<VkWriteDescriptorSet, 4> writes;
    const VkDescriptorImageInfo* entries{table.data()};
    for (const VkDescriptorSetLayoutBinding& binding : bindings) {
        writes.push_back({
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = set,
            .dstBinding = binding.binding,
            .dstArrayElement = 0,
            .descriptorCount = binding.descriptorCount,
            .descriptorType = binding.descriptorType,
            .pImageInfo = entries,
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        });
        entries += binding.descriptorCount;
    }
    device.UpdateDescriptorSets(writes, {});
}

// Appends the entries of one stage in the order its shader declares them: the direct textures,
// then the runtime samplers. scales gets one value per direct texture.
template <typename StageInfo>
void AppendRuntimeTextureTable(TextureCache& texture_cache, const StageInfo& info,
                               const VideoCommon::RuntimeTextureTable& table,
                               std::vector<VkDescriptorImageInfo>& entries,
                               std::vector<uint8_t>& scales) {
    ImageView& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (!desc.is_direct) {
            continue;
        }
        const size_t start = entries.size();
        entries.resize(start + desc.count, VkDescriptorImageInfo{
                                                .imageView = null_view.Handle(desc.type),
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            });
        bool is_rescaled = false;
        for (const auto& [index, id] : table.images) {
            if (index >= desc.count) {
                break;
            }
            const ImageView& view = texture_cache.GetImageView(id);
            const VkImageView handle = view.Handle(desc.type);
            // Entries that the image type of the shader cannot view keep the null view
            if (handle != VK_NULL_HANDLE &&
                !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                entries[start + index].imageView = handle;
                is_rescaled |= texture_cache.IsRescaling(view);
            }
        }
        scales.push_back(is_rescaled);
    }
    for (uint32_t index = 0; index < info.runtime_sampler_count; ++index) {
        const VideoCommon::SamplerId id = index < table.samplers.size() ? table.samplers[index]
                                                      : VideoCommon::NULL_SAMPLER_ID;
        const Sampler& sampler = texture_cache.GetSampler(id);
        // The sampled image is unknown here, so the guest anisotropy is kept as is
        entries.push_back({
            .sampler = sampler.HasAddedAnisotropy() ? sampler.HandleWithDefaultAnisotropy()
                                                    : sampler.Handle(),
            .imageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
    }
}

} // namespace Vulkan
