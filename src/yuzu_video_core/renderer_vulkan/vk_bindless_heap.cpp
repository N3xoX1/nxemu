// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <vector>

#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_video_core/renderer_vulkan/vk_bindless_heap.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {
constexpr VkDescriptorBindingFlags BINDING_FLAGS = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                                   VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                                   VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;

VideoCommon::Bindless::DeviceSupport Support(const Device& device) {
    const VkPhysicalDeviceDescriptorIndexingFeatures& features =
        device.DescriptorIndexingFeatures();
    const VkPhysicalDeviceDescriptorIndexingProperties& properties =
        device.DescriptorIndexingProperties();
    return VideoCommon::Bindless::DeviceSupport{
        .sampled_image_update_after_bind =
            features.descriptorBindingSampledImageUpdateAfterBind != VK_FALSE,
        .partially_bound = features.descriptorBindingPartiallyBound != VK_FALSE,
        .update_unused_while_pending =
            features.descriptorBindingUpdateUnusedWhilePending != VK_FALSE,
        .sampled_image_array_non_uniform_indexing =
            features.shaderSampledImageArrayNonUniformIndexing != VK_FALSE,
        .runtime_descriptor_array = features.runtimeDescriptorArray != VK_FALSE,
        .max_update_after_bind_sampled_images =
            properties.maxDescriptorSetUpdateAfterBindSampledImages,
        .max_update_after_bind_samplers = properties.maxDescriptorSetUpdateAfterBindSamplers,
        .max_per_stage_update_after_bind_sampled_images =
            properties.maxPerStageDescriptorUpdateAfterBindSampledImages,
        .max_per_stage_update_after_bind_samplers =
            properties.maxPerStageDescriptorUpdateAfterBindSamplers,
        .max_per_stage_update_after_bind_resources = properties.maxPerStageUpdateAfterBindResources,
        .max_update_after_bind_descriptors_in_all_pools =
            properties.maxUpdateAfterBindDescriptorsInAllPools,
    };
}
} // Anonymous namespace

std::optional<VideoCommon::Bindless::Capacity> BindlessHeap::Choose(const Device& device) {
    VideoCommon::Bindless::Mode mode =
        VideoCommon::Bindless::ParseMode(std::getenv("NXEMU_BINDLESS"));
    // MoltenVK marks every slot of the global set resident at each render pass, which costs more
    // than writing per-draw descriptors
    const bool slow_global_set = device.GetDriverID() == VK_DRIVER_ID_MOLTENVK;
    if (mode == VideoCommon::Bindless::Mode::Auto && slow_global_set) {
        mode = VideoCommon::Bindless::Mode::Off;
    }
    const VideoCommon::Bindless::DeviceSupport support = Support(device);
    const std::optional<VideoCommon::Bindless::Capacity> capacity =
        VideoCommon::Bindless::Resolve(mode, support);
    if (mode == VideoCommon::Bindless::Mode::Off && slow_global_set) {
        LOG_INFO(Render_Vulkan, "Bindless textures off on MoltenVK, NXEMU_BINDLESS=1 turns them on");
    } else if (mode == VideoCommon::Bindless::Mode::Off) {
        LOG_INFO(Render_Vulkan, "Bindless textures disabled by NXEMU_BINDLESS=0");
    } else if (!capacity) {
        LOG_INFO(Render_Vulkan, "Bindless textures unavailable on this device, using per-draw "
                                "texture descriptors");
    } else {
        LOG_INFO(Render_Vulkan, "Bindless textures: {} image slots per kind, {} sampler slots",
                 capacity->images, capacity->samplers);
    }
    return capacity;
}

BindlessHeap::BindlessHeap(const Device& device_, Scheduler& scheduler_,
                           VideoCommon::Bindless::Capacity capacity)
    : device{device_}, scheduler{scheduler_}, images{capacity.images},
      samplers{capacity.samplers},
      per_draw_room{VideoCommon::Bindless::PerDrawRoom(Support(device_), capacity)} {
    std::array<VkDescriptorSetLayoutBinding, NUM_IMAGE_KINDS + 1> bindings{};
    std::array<VkDescriptorBindingFlags, NUM_IMAGE_KINDS + 1> flags{};
    for (uint32_t binding = 0; binding < NUM_IMAGE_KINDS + 1; ++binding) {
        const bool is_sampler = binding == SAMPLER_BINDING;
        bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType =
                is_sampler ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = is_sampler ? capacity.samplers : capacity.images,
            .stageFlags = device.GraphicsShaderStages(),
            .pImmutableSamplers = nullptr,
        };
        flags[binding] = BINDING_FLAGS;
    }
    const VkDescriptorSetLayoutBindingFlagsCreateInfo flags_ci{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .pNext = nullptr,
        .bindingCount = static_cast<uint32_t>(flags.size()),
        .pBindingFlags = flags.data(),
    };
    set_layout = device.GetLogical().CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flags_ci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = static_cast<uint32_t>(bindings.size()),
        .pBindings = bindings.data(),
    });
    // The push constant range of the graphics pipelines: layouts compatible for set 0 share it
    const VkPushConstantRange push_range{
        .stageFlags = device.GraphicsShaderStages(),
        .offset = 0,
        .size = Shader::Backend::SPIRV::GRAPHICS_PUSH_CONSTANTS_SIZE,
    };
    const VkDescriptorSetLayout global_layout = *set_layout;
    bind_layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = &global_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });
    const std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {
            .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = capacity.images * NUM_IMAGE_KINDS,
        },
        {
            .type = VK_DESCRIPTOR_TYPE_SAMPLER,
            .descriptorCount = capacity.samplers,
        },
    }};
    pool = device.GetLogical().CreateDescriptorPool({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = static_cast<uint32_t>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });
    const VkDescriptorSetLayout layout = *set_layout;
    sets = pool.Allocate({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = *pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &layout,
    });
    set = sets.data()[0];
}

BindlessHeap::~BindlessHeap() = default;

void BindlessHeap::Bind(vk::CommandBuffer cmdbuf) const {
    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *bind_layout, 0, set, nullptr);
}

void BindlessHeap::Reclaim() {
    const uint64_t completed = scheduler.GetMasterSemaphore().KnownGpuTick();
    images.Reclaim(completed);
    samplers.Reclaim(completed);
}

void BindlessHeap::ReportMiss() {
    if (reported_misses != 0) {
        return;
    }
    reported_misses = Misses();
    LOG_WARNING(Render_Vulkan, "No bindless slot left ({} images, {} samplers): a texture reads null",
                images.Allocator().Capacity(), samplers.Allocator().Capacity());
}

void BindlessHeap::ReleaseImageView(uint32_t view_index, bool immediate) {
    // A render-target lookup can retire a view after the current draw resolved it.
    // Deferred views stay alive and that draw still needs its queued write.
    if (immediate) {
        VideoCommon::Bindless::CancelImageWrites(writes, images.SlotOf(view_index));
    }
    images.Release(view_index, scheduler.CurrentTick());
}

void BindlessHeap::SetNullDescriptors(const std::array<VkImageView, NUM_IMAGE_KINDS>& views,
                                      VkSampler sampler) {
    for (uint32_t kind = 0; kind < NUM_IMAGE_KINDS; ++kind) {
        if (views[kind] == VK_NULL_HANDLE && !device.HasNullDescriptor()) {
            continue;
        }
        writes.push_back(Write{
            .image_view = views[kind],
            .sampler = VK_NULL_HANDLE,
            .binding = kind,
            .slot = VideoCommon::Bindless::NULL_SLOT,
        });
    }
    writes.push_back(Write{
        .image_view = VK_NULL_HANDLE,
        .sampler = sampler,
        .binding = SAMPLER_BINDING,
        .slot = VideoCommon::Bindless::NULL_SLOT,
    });
    has_null_descriptors = true;
}

void BindlessHeap::Apply(const Writes& pending) {
    if (pending.empty()) {
        return;
    }
    infos.resize(pending.size());
    descriptor_writes.resize(pending.size());
    for (size_t index = 0; index < pending.size(); ++index) {
        const Write& write = pending[index];
        const bool is_sampler = write.binding == SAMPLER_BINDING;
        infos[index] = VkDescriptorImageInfo{
            .sampler = write.sampler,
            .imageView = write.image_view,
            .imageLayout = is_sampler ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
        };
        descriptor_writes[index] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = set,
            .dstBinding = write.binding,
            .dstArrayElement = write.slot,
            .descriptorCount = 1,
            .descriptorType =
                is_sampler ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = &infos[index],
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
    }
    device.GetLogical().UpdateDescriptorSets(descriptor_writes, {});
}

} // namespace Vulkan
