// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>

#include "yuzu_video_core/renderer_vulkan/quad_index_table.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"

#include "common/alignment.h"
#include "common/asserts.h"
#include <cstdint>
#include "common/div_ceil.h"
#include "common/vector_math.h"
#include "yuzu_video_core/host_shaders/astc_decoder_comp_spv.h"
#include "yuzu_video_core/host_shaders/bc7_encoder_comp_spv.h"
#include "yuzu_video_core/host_shaders/bc_encoder_comp_spv.h"
#include "yuzu_video_core/host_shaders/convert_msaa_to_non_msaa_comp_spv.h"
#include "yuzu_video_core/host_shaders/convert_non_msaa_to_msaa_comp_spv.h"
#include "yuzu_video_core/host_shaders/queries_prefix_scan_sum_comp_spv.h"
#include "yuzu_video_core/host_shaders/queries_prefix_scan_sum_nosubgroups_comp_spv.h"
#include "yuzu_video_core/host_shaders/resolve_conditional_render_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_quad_indexed_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_block_linear_unswizzle_2d_buffer_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_readback_delta_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_tracked_readback_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_uint8_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_depth_stencil_pack_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_indirect_count_comp_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_vtg_indirect_comp_spv.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/texture_cache/accelerated_swizzle.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/textures/decoders.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {

constexpr uint32_t ASTC_BINDING_INPUT_BUFFER = 0;
constexpr uint32_t ASTC_BINDING_OUTPUT_IMAGE = 1;
constexpr size_t ASTC_NUM_BINDINGS = 2;

template <size_t size>
inline constexpr VkPushConstantRange COMPUTE_PUSH_CONSTANT_RANGE{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = static_cast<uint32_t>(size),
};

constexpr std::array<VkDescriptorSetLayoutBinding, 2> INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS{{
    {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
}};

constexpr std::array<VkDescriptorSetLayoutBinding, 3> QUERIES_SCAN_DESCRIPTOR_SET_BINDINGS{{
    {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = 2,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
}};

constexpr DescriptorBankInfo INPUT_OUTPUT_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 2,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 0,
    .score = 2,
};

constexpr std::array<VkDescriptorSetLayoutBinding, 4> READBACK_DELTA_BINDINGS{{
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
}};
constexpr std::array<VkDescriptorUpdateTemplateEntry, 4> READBACK_DELTA_TEMPLATES{{
    {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0 * sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)},
    {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 * sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)},
    {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)},
    {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)},
}};
constexpr DescriptorBankInfo READBACK_DELTA_BANK{
    .uniform_buffers = 0, .storage_buffers = 4, .texture_buffers = 0,
    .image_buffers = 0, .textures = 0, .images = 0, .score = 4,
};

constexpr DescriptorBankInfo QUERIES_SCAN_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 3,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 0,
    .score = 3,
};

constexpr std::array<VkDescriptorSetLayoutBinding, ASTC_NUM_BINDINGS> ASTC_DESCRIPTOR_SET_BINDINGS{{
    {
        .binding = ASTC_BINDING_INPUT_BUFFER,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = ASTC_BINDING_OUTPUT_IMAGE,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
}};

constexpr DescriptorBankInfo ASTC_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 1,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 1,
    .score = 2,
};

constexpr std::array<VkDescriptorSetLayoutBinding, ASTC_NUM_BINDINGS> MSAA_DESCRIPTOR_SET_BINDINGS{{
    {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
}};

constexpr DescriptorBankInfo MSAA_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 0,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 2,
    .score = 2,
};

constexpr VkDescriptorUpdateTemplateEntry INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 2,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    .offset = 0,
    .stride = sizeof(DescriptorUpdateEntry),
};

constexpr VkDescriptorUpdateTemplateEntry QUERIES_SCAN_DESCRIPTOR_UPDATE_TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 3,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    .offset = 0,
    .stride = sizeof(DescriptorUpdateEntry),
};

constexpr VkDescriptorUpdateTemplateEntry MSAA_DESCRIPTOR_UPDATE_TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 2,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    .offset = 0,
    .stride = sizeof(DescriptorUpdateEntry),
};

constexpr std::array<VkDescriptorUpdateTemplateEntry, ASTC_NUM_BINDINGS>
    ASTC_PASS_DESCRIPTOR_UPDATE_TEMPLATE_ENTRY{{
        {
            .dstBinding = ASTC_BINDING_INPUT_BUFFER,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .offset = ASTC_BINDING_INPUT_BUFFER * sizeof(DescriptorUpdateEntry),
            .stride = sizeof(DescriptorUpdateEntry),
        },
        {
            .dstBinding = ASTC_BINDING_OUTPUT_IMAGE,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .offset = ASTC_BINDING_OUTPUT_IMAGE * sizeof(DescriptorUpdateEntry),
            .stride = sizeof(DescriptorUpdateEntry),
        },
    }};

struct AstcPushConstants {
    std::array<uint32_t, 2> blocks_dims;
    uint32_t layer_stride;
    uint32_t block_size;
    uint32_t x_shift;
    uint32_t block_height;
    uint32_t block_height_mask;
    uint32_t is_srgb;
};

constexpr std::array<VkDescriptorSetLayoutBinding, 2> BC_ENCODER_DESCRIPTOR_SET_BINDINGS{{
    {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
    {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    },
}};

constexpr std::array<VkDescriptorUpdateTemplateEntry, 2> BC_ENCODER_DESCRIPTOR_UPDATE_TEMPLATE{{
    {
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .offset = 0,
        .stride = sizeof(DescriptorUpdateEntry),
    },
    {
        .dstBinding = 1,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .offset = sizeof(DescriptorUpdateEntry),
        .stride = sizeof(DescriptorUpdateEntry),
    },
}};

struct BcEncoderPushConstants {
    uint32_t blocks_x;
    uint32_t blocks_y;
    uint32_t width;
    uint32_t height;
    uint32_t bc3;
    uint32_t out_offset; // In units of 8 bytes
};

struct QueriesPrefixScanPushConstants {
    uint32_t min_accumulation_base;
    uint32_t max_accumulation_base;
    uint32_t accumulation_limit;
    uint32_t buffer_offset;
};
} // Anonymous namespace

ComputePass::ComputePass(const Device& device_, DescriptorPool& descriptor_pool,
                         vk::Span<VkDescriptorSetLayoutBinding> bindings,
                         vk::Span<VkDescriptorUpdateTemplateEntry> templates,
                         const DescriptorBankInfo& bank_info,
                         vk::Span<VkPushConstantRange> push_constants, std::span<const uint32_t> code,
                         std::optional<uint32_t> optional_subgroup_size)
    : device{device_} {
    descriptor_set_layout = device.GetLogical().CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = bindings.size(),
        .pBindings = bindings.data(),
    });
    layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = descriptor_set_layout.address(),
        .pushConstantRangeCount = push_constants.size(),
        .pPushConstantRanges = push_constants.data(),
    });
    if (!templates.empty()) {
        descriptor_template = device.GetLogical().CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = templates.size(),
            .pDescriptorUpdateEntries = templates.data(),
            .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
            .descriptorSetLayout = *descriptor_set_layout,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .pipelineLayout = *layout,
            .set = 0,
        });
        descriptor_allocator = descriptor_pool.Allocator(*descriptor_set_layout, bank_info);
    }
    if (code.empty()) {
        return;
    }
    module = device.GetLogical().CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = static_cast<uint32_t>(code.size_bytes()),
        .pCode = code.data(),
    });
    device.SaveShader(code);
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .requiredSubgroupSize = optional_subgroup_size ? *optional_subgroup_size : 32U,
    };
    bool use_setup_size = device.CanRequestComputeSubgroupSize() && optional_subgroup_size;
    pipeline = device.GetLogical().CreateComputePipeline({
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stage{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = use_setup_size ? &subgroup_size_ci : nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = *module,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        .layout = *layout,
        .basePipelineHandle = nullptr,
        .basePipelineIndex = 0,
    });
}

ComputePass::~ComputePass() = default;

IndirectCountPass::IndirectCountPass(const Device& device_, Scheduler& scheduler_,
                                       DescriptorPool& pool)
    : ComputePass(device_, pool, QUERIES_SCAN_DESCRIPTOR_SET_BINDINGS,
                  QUERIES_SCAN_DESCRIPTOR_UPDATE_TEMPLATE, QUERIES_SCAN_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<4 * sizeof(uint32_t)>, VULKAN_INDIRECT_COUNT_COMP_SPV),
      scheduler{scheduler_} {}

void IndirectCountPass::Convert(VkBuffer source, uint64_t source_offset, VkBuffer count,
                                uint64_t count_offset, VkBuffer destination, uint64_t destination_offset,
                                uint32_t max_draws, uint32_t stride) {
    const uint64_t alignment = device.GetStorageBufferAlignment();
    const uint64_t source_base = source_offset - source_offset % alignment;
    const uint64_t count_base = count_offset - count_offset % alignment;
    const std::array<VkDescriptorBufferInfo, 3> descriptors{{
        {source, source_base, source_offset - source_base + uint64_t{stride} * (max_draws - 1) + 20},
        {count, count_base, count_offset - count_base + sizeof(uint32_t)},
        {destination, destination_offset, uint64_t{max_draws} * 20},
    }};
    const std::array<uint32_t, 4> parameters{
        static_cast<uint32_t>((source_offset - source_base) / 4),
        static_cast<uint32_t>((count_offset - count_base) / 4), max_draws, stride / 4};
    scheduler.RecordWithUploadBuffer([this, descriptors, parameters](vk::CommandBuffer,
                                                                    vk::CommandBuffer upload) {
        // Include previous submissions, even when guest barriers are recorded
        // later in the main buffer. The caller excludes current-context writes.
        std::array<VkBufferMemoryBarrier, 2> before{};
        for (size_t index = 0; index < before.size(); ++index) {
            before[index] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
                             VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                             descriptors[index].buffer, descriptors[index].offset,
                             descriptors[index].range};
        }
        upload.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, {}, before, {});
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors.data());
        upload.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        upload.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        upload.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
        upload.Dispatch(Common::DivCeil(parameters[2], 64U), 1, 1);
        const VkBufferMemoryBarrier after{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            descriptors[2].buffer, descriptors[2].offset, descriptors[2].range};
        upload.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, {}, after, {});
    });
}

VtgIndirectPass::VtgIndirectPass(const Device& device_, DescriptorPool& pool)
    : ComputePass(device_, pool, READBACK_DELTA_BINDINGS, READBACK_DELTA_TEMPLATES,
                  READBACK_DELTA_BANK, COMPUTE_PUSH_CONSTANT_RANGE<5 * sizeof(uint32_t)>,
                  VULKAN_VTG_INDIRECT_COMP_SPV) {}

void VtgIndirectPass::Record(vk::CommandBuffer cmdbuf,
                             const std::array<VkDescriptorBufferInfo, 4>& buffers,
                             const std::array<uint32_t, 5>& parameters) {
    const VkDescriptorSet set = descriptor_allocator.Commit();
    device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, buffers.data());
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
    cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters),
                         parameters.data());
    cmdbuf.Dispatch(1, 1, 1);
}

ReadbackDeltaPass::ReadbackDeltaPass(const Device& device_, Scheduler& scheduler_,
                                   DescriptorPool& pool, ComputePassDescriptorQueue& queue_)
    : ComputePass(device_, pool, READBACK_DELTA_BINDINGS, READBACK_DELTA_TEMPLATES,
                  READBACK_DELTA_BANK, COMPUTE_PUSH_CONSTANT_RANGE<8 * sizeof(uint32_t)>,
                  VULKAN_READBACK_DELTA_COMP_SPV), scheduler{scheduler_}, queue{queue_} {}

void ReadbackDeltaPass::Copy(VkBuffer source, VkBuffer reference, VkBuffer destination,
                            VkBuffer flags, uint64_t source_offset, uint64_t destination_offset,
                            uint64_t size, uint64_t flag_offset, uint64_t flags_size,
                            const std::array<uint32_t, 4>& valid_mask) {
    const uint64_t alignment = device.GetStorageBufferAlignment();
    const uint64_t src_aligned = Common::AlignDown(source_offset, alignment);
    const uint64_t dst_aligned = Common::AlignDown(destination_offset, alignment);
    queue.Acquire(4);
    queue.AddBuffer(source, src_aligned, size + source_offset - src_aligned);
    queue.AddBuffer(reference, src_aligned, size + source_offset - src_aligned);
    queue.AddBuffer(destination, dst_aligned, size + destination_offset - dst_aligned);
    queue.AddBuffer(flags, 0, flags_size);
    const void* descriptors = queue.UpdateData();
    const std::array<uint32_t, 8> parameters{
        static_cast<uint32_t>(size / 4), static_cast<uint32_t>((source_offset - src_aligned) / 4),
        static_cast<uint32_t>((destination_offset - dst_aligned) / 4), static_cast<uint32_t>(flag_offset / 4),
        valid_mask[0], valid_mask[1], valid_mask[2], valid_mask[3],
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, descriptors, parameters](vk::CommandBuffer cb) {
        // Serialize reference reads/updates across queued epochs, and make every
        // original producer visible. Source usage tracking still prevents upload reorder.
        const VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                    VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
        cb.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, before);
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
        cb.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cb.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        cb.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
        cb.Dispatch(Common::DivCeil(parameters[0], 16384U), 1, 1);
        const VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                   VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                       VK_ACCESS_HOST_READ_BIT};
        cb.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, after);
    });
}

TrackedReadbackPass::TrackedReadbackPass(const Device& device_, Scheduler& scheduler_,
                                         DescriptorPool& pool, ComputePassDescriptorQueue& queue_)
    : ComputePass(device_, pool, READBACK_DELTA_BINDINGS, READBACK_DELTA_TEMPLATES,
                  READBACK_DELTA_BANK, COMPUTE_PUSH_CONSTANT_RANGE<7 * sizeof(uint32_t)>,
                  VULKAN_TRACKED_READBACK_COMP_SPV), scheduler{scheduler_}, queue{queue_} {}

void TrackedReadbackPass::Copy(VkBuffer source, VkBuffer destination, VkBuffer flags,
                               VkBuffer bitmap, uint64_t source_offset, uint64_t destination_offset,
                               uint64_t size, uint64_t flag_offset, uint64_t flags_size, uint64_t bitmap_size,
                               uint64_t device_addr) {
    static constexpr uint64_t PAGE_SIZE = 4096;
    static constexpr uint32_t MAX_GROUPS = 65535;
    const uint64_t alignment = device.GetStorageBufferAlignment();
    const uint64_t src_aligned = Common::AlignDown(source_offset, alignment);
    const uint64_t dst_aligned = Common::AlignDown(destination_offset, alignment);
    queue.Acquire(4);
    queue.AddBuffer(source, src_aligned, size + source_offset - src_aligned);
    queue.AddBuffer(destination, dst_aligned, size + destination_offset - dst_aligned);
    queue.AddBuffer(flags, 0, flags_size);
    queue.AddBuffer(bitmap, 0, bitmap_size);
    const void* descriptors = queue.UpdateData();
    const uint64_t head = device_addr % PAGE_SIZE;
    const uint32_t pages = static_cast<uint32_t>(Common::DivCeil(head + size, PAGE_SIZE));
    const std::array<uint32_t, 7> parameters{
        static_cast<uint32_t>(size / 4), static_cast<uint32_t>((source_offset - src_aligned) / 4),
        static_cast<uint32_t>((destination_offset - dst_aligned) / 4), static_cast<uint32_t>(flag_offset / 4),
        static_cast<uint32_t>(device_addr / PAGE_SIZE), static_cast<uint32_t>(head / 4), 0,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    // The caller records the barriers around all the tracked readbacks of a commit. Their copies,
    // flags and bits never overlap, and pages shared by two copies keep their bits.
    scheduler.Record([this, descriptors, parameters, pages](vk::CommandBuffer cb) {
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
        cb.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cb.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        for (uint32_t base = 0; base < pages; base += MAX_GROUPS) {
            std::array<uint32_t, 7> chunk = parameters;
            chunk[6] = base;
            cb.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(chunk), &chunk);
            cb.Dispatch(std::min(pages - base, MAX_GROUPS), 1, 1);
        }
    });
}

DepthStencilPackPass::DepthStencilPackPass(
    const Device& device_, Scheduler& scheduler_, DescriptorPool& descriptor_pool_,
    ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(device_, descriptor_pool_, INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS,
                  INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE, INPUT_OUTPUT_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<sizeof(uint32_t) * 3>,
                  VULKAN_DEPTH_STENCIL_PACK_COMP_SPV),
      scheduler{scheduler_}, compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

void DepthStencilPackPass::Pack(VkBuffer buffer, VkDeviceSize depth_offset,
                                VkDeviceSize stencil_offset, VkDeviceSize texels,
                                bool float_depth, bool stencil_low) {
    // A workgroup packs 64 lanes of 4 texels. Dispatches stay within the guaranteed group count
    // and storage buffer range; the stencil plane of a chunk starts on a 4-texel boundary.
    static constexpr VkDeviceSize TEXELS_PER_GROUP = 64 * 4;
    static constexpr VkDeviceSize MAX_GROUPS = 65535;
    const VkDeviceSize alignment = std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), 4);
    const VkDeviceSize limit = Common::AlignDown(
        std::min<VkDeviceSize>(device.GetMaxStorageBufferRange() / 4, MAX_GROUPS * TEXELS_PER_GROUP),
        std::max<VkDeviceSize>(alignment, TEXELS_PER_GROUP));
    ASSERT(limit != 0);
    for (VkDeviceSize base = 0; base < texels; base += limit) {
        const VkDeviceSize count = std::min(texels - base, limit);
        compute_pass_descriptor_queue.Acquire(2);
        compute_pass_descriptor_queue.AddBuffer(buffer, depth_offset + base * 4, count * 4);
        compute_pass_descriptor_queue.AddBuffer(buffer, stencil_offset + base,
                                                Common::AlignUp(count, VkDeviceSize{4}));
        const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};
        const std::array<uint32_t, 3> constants{static_cast<uint32_t>(count), float_depth ? 1U : 0U,
                                           stencil_low ? 1U : 0U};
        const uint32_t groups = static_cast<uint32_t>(Common::DivCeil(count, TEXELS_PER_GROUP));
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([this, descriptor_data, constants, groups](vk::CommandBuffer cmdbuf) {
            static constexpr VkMemoryBarrier COPY_TO_SHADER{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            static constexpr VkMemoryBarrier SHADER_TO_COPY{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, COPY_TO_SHADER);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
            cmdbuf.Dispatch(groups, 1, 1);
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, SHADER_TO_COPY);
        });
    }
}

Uint8Pass::Uint8Pass(const Device& device_, Scheduler& scheduler_, DescriptorPool& descriptor_pool,
                     StagingBufferPool& staging_buffer_pool_,
                     ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(device_, descriptor_pool, INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS,
                  INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE, INPUT_OUTPUT_BANK_INFO, {},
                  VULKAN_UINT8_COMP_SPV),
      scheduler{scheduler_}, staging_buffer_pool{staging_buffer_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

Uint8Pass::~Uint8Pass() = default;

std::pair<VkBuffer, VkDeviceSize> Uint8Pass::Assemble(uint32_t num_vertices, VkBuffer src_buffer,
                                                      uint32_t src_offset) {
    const uint32_t staging_size = static_cast<uint32_t>(num_vertices * sizeof(uint16_t));
    const StagingBufferRef staging = staging_buffer_pool.Request(staging_size, MemoryUsage::DeviceLocal);

    compute_pass_descriptor_queue.Acquire(2);
    compute_pass_descriptor_queue.AddBuffer(src_buffer, src_offset, num_vertices);
    compute_pass_descriptor_queue.AddBuffer(staging.buffer, staging.offset, staging_size);
    const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, descriptor_data, num_vertices](vk::CommandBuffer cmdbuf) {
        static constexpr uint32_t DISPATCH_SIZE = 1024;
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_INDEX_READ_BIT,
        };
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        cmdbuf.Dispatch(Common::DivCeil(num_vertices, DISPATCH_SIZE), 1, 1);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, WRITE_BARRIER);
    });
    return {staging.buffer, staging.offset};
}

QuadIndexedPass::QuadIndexedPass(const Device& device_, Scheduler& scheduler_,
                                 DescriptorPool& descriptor_pool_,
                                 StagingBufferPool& staging_buffer_pool_,
                                 ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(device_, descriptor_pool_, INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS,
                  INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE, INPUT_OUTPUT_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<sizeof(uint32_t) * 4>, VULKAN_QUAD_INDEXED_COMP_SPV),
      scheduler{scheduler_}, staging_buffer_pool{staging_buffer_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

QuadIndexedPass::~QuadIndexedPass() = default;

std::pair<VkBuffer, VkDeviceSize> QuadIndexedPass::Assemble(
    VideoCommon::IR::IndexFormat index_format, uint32_t num_vertices, uint32_t first_index,
    VkBuffer src_buffer, uint32_t src_offset, uint32_t src_size, bool is_strip, bool provoking_last) {
    const uint32_t index_shift = [index_format] {
        switch (index_format) {
        case VideoCommon::IR::IndexFormat::U8:
            return 0;
        case VideoCommon::IR::IndexFormat::U16:
            return 1;
        case VideoCommon::IR::IndexFormat::U32:
            return 2;
        }
        ASSERT(false);
        return 2;
    }();
    // The shader reads whole words
    const uint32_t input_size = Common::AlignUp(
        static_cast<uint32_t>(std::min<uint64_t>(
            (uint64_t{first_index} + num_vertices) << index_shift, src_size)),
        static_cast<uint32_t>(sizeof(uint32_t)));
    const uint32_t num_tri_vertices = QuadCount(num_vertices, is_strip) * 6;
    if (num_tri_vertices == 0 || input_size == 0) {
        return {VK_NULL_HANDLE, 0};
    }

    const std::size_t staging_size = num_tri_vertices * sizeof(uint32_t);
    const StagingBufferRef staging = staging_buffer_pool.Request(staging_size, MemoryUsage::DeviceLocal);

    compute_pass_descriptor_queue.Acquire(2);
    compute_pass_descriptor_queue.AddBuffer(src_buffer, src_offset, input_size);
    compute_pass_descriptor_queue.AddBuffer(staging.buffer, staging.offset, staging_size);
    const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};

    scheduler.RequestOutsideRenderPassOperationContext();
    const std::array<uint32_t, 4> push_constants{
        first_index, index_shift, QuadStep(is_strip),
        PackQuadCorners(QuadCorners(is_strip, provoking_last))};
    scheduler.Record([this, descriptor_data, num_tri_vertices,
                      push_constants](vk::CommandBuffer cmdbuf) {
        static constexpr uint32_t DISPATCH_SIZE = 1024;
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_INDEX_READ_BIT,
        };
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push_constants),
                             &push_constants);
        cmdbuf.Dispatch(Common::DivCeil(num_tri_vertices, DISPATCH_SIZE), 1, 1);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, WRITE_BARRIER);
    });
    return {staging.buffer, staging.offset};
}

ConditionalRenderingResolvePass::ConditionalRenderingResolvePass(
    const Device& device_, Scheduler& scheduler_, DescriptorPool& descriptor_pool_,
    ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(device_, descriptor_pool_, INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS,
                  INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE, INPUT_OUTPUT_BANK_INFO, nullptr,
                  RESOLVE_CONDITIONAL_RENDER_COMP_SPV),
      scheduler{scheduler_}, compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

void ConditionalRenderingResolvePass::Resolve(VkBuffer dst_buffer, VkBuffer src_buffer,
                                              uint32_t src_offset, bool compare_to_zero) {
    const size_t compare_size = compare_to_zero ? 8 : 24;

    compute_pass_descriptor_queue.Acquire(2);
    compute_pass_descriptor_queue.AddBuffer(src_buffer, src_offset, compare_size);
    compute_pass_descriptor_queue.AddBuffer(dst_buffer, 0, sizeof(uint32_t));
    const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, descriptor_data](vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier read_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        static constexpr VkMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT,
        };
        const VkDescriptorSet set = descriptor_allocator.Commit();
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);

        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, read_barrier);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        cmdbuf.Dispatch(1, 1, 1);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT, 0, write_barrier);
    });
}

QueriesPrefixScanPass::QueriesPrefixScanPass(
    const Device& device_, Scheduler& scheduler_, DescriptorPool& descriptor_pool_,
    ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(
          device_, descriptor_pool_, QUERIES_SCAN_DESCRIPTOR_SET_BINDINGS,
          QUERIES_SCAN_DESCRIPTOR_UPDATE_TEMPLATE, QUERIES_SCAN_BANK_INFO,
          COMPUTE_PUSH_CONSTANT_RANGE<sizeof(QueriesPrefixScanPushConstants)>,
          device_.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_BASIC_BIT) &&
                  device_.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) &&
                  device_.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_BIT) &&
                  device_.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT)
              ? std::span<const uint32_t>(QUERIES_PREFIX_SCAN_SUM_COMP_SPV)
              : std::span<const uint32_t>(QUERIES_PREFIX_SCAN_SUM_NOSUBGROUPS_COMP_SPV)),
      scheduler{scheduler_}, compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

void QueriesPrefixScanPass::Run(VkBuffer accumulation_buffer, VkBuffer dst_buffer,
                                VkBuffer src_buffer, size_t number_of_sums,
                                size_t min_accumulation_limit, size_t max_accumulation_limit) {
    size_t current_runs = number_of_sums;
    size_t offset = 0;
    while (current_runs != 0) {
        static constexpr size_t DISPATCH_SIZE = 2048U;
        size_t runs_to_do = std::min<size_t>(current_runs, DISPATCH_SIZE);
        current_runs -= runs_to_do;
        compute_pass_descriptor_queue.Acquire(QUERIES_SCAN_DESCRIPTOR_SET_BINDINGS.size());
        compute_pass_descriptor_queue.AddBuffer(src_buffer, 0, number_of_sums * sizeof(uint64_t));
        compute_pass_descriptor_queue.AddBuffer(dst_buffer, 0, number_of_sums * sizeof(uint64_t));
        compute_pass_descriptor_queue.AddBuffer(accumulation_buffer, 0, sizeof(uint64_t));
        const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};
        size_t used_offset = offset;
        offset += runs_to_do;

        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([this, descriptor_data, min_accumulation_limit, max_accumulation_limit,
                          runs_to_do, used_offset](vk::CommandBuffer cmdbuf) {
            static constexpr VkMemoryBarrier read_barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            static constexpr VkMemoryBarrier write_barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                 VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                                 VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                                 VK_ACCESS_UNIFORM_READ_BIT |
                                 VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT,
            };
            const QueriesPrefixScanPushConstants uniforms{
                .min_accumulation_base = static_cast<uint32_t>(min_accumulation_limit),
                .max_accumulation_base = static_cast<uint32_t>(max_accumulation_limit),
                .accumulation_limit = static_cast<uint32_t>(runs_to_do - 1),
                .buffer_offset = static_cast<uint32_t>(used_offset),
            };
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);

            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, read_barrier);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, uniforms);
            cmdbuf.Dispatch(1, 1, 1);
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                   write_barrier);
        });
    }
}

namespace {
/// Each invocation decodes one block, and neighbouring blocks often take different paths. AMD runs
/// compute shaders with 64 invocations in a subgroup by default; with 32 fewer of them wait for
/// each other.
std::optional<uint32_t> AstcDecoderSubgroupSize(const Device& device) {
    switch (device.GetDriverID()) {
    case VK_DRIVER_ID_MESA_RADV:
    case VK_DRIVER_ID_AMD_PROPRIETARY:
    case VK_DRIVER_ID_AMD_OPEN_SOURCE:
        return 32U;
    default:
        return std::nullopt;
    }
}
} // Anonymous namespace

ASTCDecoderPass::ASTCDecoderPass(const Device& device_, Scheduler& scheduler_,
                                 DescriptorPool& descriptor_pool_,
                                 StagingBufferPool& staging_buffer_pool_,
                                 ComputePassDescriptorQueue& compute_pass_descriptor_queue_,
                                 MemoryAllocator& memory_allocator_)
    : ComputePass(device_, descriptor_pool_, ASTC_DESCRIPTOR_SET_BINDINGS,
                  ASTC_PASS_DESCRIPTOR_UPDATE_TEMPLATE_ENTRY, ASTC_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<sizeof(AstcPushConstants)>, ASTC_DECODER_COMP_SPV,
                  AstcDecoderSubgroupSize(device_)),
      scheduler{scheduler_}, staging_buffer_pool{staging_buffer_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_}, memory_allocator{
                                                                         memory_allocator_} {}

ASTCDecoderPass::~ASTCDecoderPass() = default;

struct BlockLinearUnswizzle2DBufferPushConstants {
    uint32_t src_word_offset;
    uint32_t row_words;
    uint32_t height;
    uint32_t layer_stride;
    uint32_t block_size;
    uint32_t x_shift;
    uint32_t block_height;
    uint32_t block_height_mask;
};
static_assert(sizeof(BlockLinearUnswizzle2DBufferPushConstants) <= 128);

BlockLinearUnswizzle2DBufferPass::BlockLinearUnswizzle2DBufferPass(
    const Device& device_, Scheduler& scheduler_, DescriptorPool& pool,
    StagingBufferPool& staging, ComputePassDescriptorQueue& queue)
    : ComputePass(device_, pool, INPUT_OUTPUT_DESCRIPTOR_SET_BINDINGS,
                  INPUT_OUTPUT_DESCRIPTOR_UPDATE_TEMPLATE, INPUT_OUTPUT_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<sizeof(BlockLinearUnswizzle2DBufferPushConstants)>,
                  VULKAN_BLOCK_LINEAR_UNSWIZZLE_2D_BUFFER_COMP_SPV),
      scheduler{scheduler_}, staging_buffer_pool{staging}, descriptor_queue{queue} {}

BlockLinearUnswizzle2DBufferPass::~BlockLinearUnswizzle2DBufferPass() = default;

bool BlockLinearUnswizzle2DBufferPass::IsSupported(const Image& image) {
    const VideoCommon::ImageInfo& info = image.info;
    if (info.type != VideoCommon::ImageType::e2D || info.num_samples != 1 ||
        VideoCore::Surface::GetFormatType(info.format) !=
            VideoCore::Surface::SurfaceType::ColorTexture ||
        VideoCore::Surface::DefaultBlockWidth(info.format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(info.format) != 1 ||
        True(image.flags & VideoCommon::ImageFlagBits::Converted) ||
        True(image.flags & VideoCommon::ImageFlagBits::Rescaled)) {
        return false;
    }
    const uint32_t bytes_per_block = VideoCore::Surface::BytesPerBlock(info.format);
    for (const VideoCommon::SwizzleParameters& swizzle : VideoCommon::FullUploadSwizzles(info)) {
        if ((swizzle.num_tiles.width * bytes_per_block) % 4 != 0 ||
            swizzle.num_tiles.depth != 1 || swizzle.num_tiles.height == 0) {
            return false;
        }
    }
    return true;
}

std::pair<VkBuffer, boost::container::small_vector<VkBufferImageCopy, 16>>
BlockLinearUnswizzle2DBufferPass::Unswizzle(Image& image, VkBuffer src_buffer,
                                            VkDeviceSize src_offset) {
    const VideoCommon::ImageInfo& info = image.info;
    const boost::container::small_vector<VideoCommon::SwizzleParameters, 16> swizzles = VideoCommon::FullUploadSwizzles(info);
    const uint32_t bytes_per_block = VideoCore::Surface::BytesPerBlock(info.format);
    const uint32_t layers = static_cast<uint32_t>(info.resources.layers);
    const VkDeviceSize alignment = std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), 4);

    VkDeviceSize total_size{};
    for (const VideoCommon::SwizzleParameters& swizzle : swizzles) {
        total_size = Common::AlignUp(total_size, alignment);
        total_size += VkDeviceSize{swizzle.num_tiles.width} * bytes_per_block *
                      swizzle.num_tiles.height * layers;
    }
    const StagingBufferRef linear = staging_buffer_pool.Request(total_size, MemoryUsage::DeviceLocal);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_SHADER_READ_BIT};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
    });

    boost::container::small_vector<VkBufferImageCopy, 16> copies;
    VkDeviceSize linear_offset{};
    for (const VideoCommon::SwizzleParameters& swizzle : swizzles) {
        linear_offset = Common::AlignUp(linear_offset, alignment);
        const VideoCommon::Accelerated::BlockLinearSwizzle2DParams params = VideoCommon::Accelerated::MakeBlockLinearSwizzle2DParams(swizzle, info);
        const uint32_t row_words = swizzle.num_tiles.width * bytes_per_block / 4;
        const uint32_t height = swizzle.num_tiles.height;
        const VkDeviceSize level_size = VkDeviceSize{row_words} * sizeof(uint32_t) * height * layers;
        const VkDeviceSize level_src = src_offset + swizzle.buffer_offset;
        const VkDeviceSize aligned_src = level_src & ~(alignment - 1);
        const VkDeviceSize src_size = image.guest_size_bytes - swizzle.buffer_offset +
                                      level_src - aligned_src;

        descriptor_queue.Acquire(2);
        descriptor_queue.AddBuffer(src_buffer, aligned_src, src_size);
        descriptor_queue.AddBuffer(linear.buffer, linear.offset + linear_offset, level_size);
        const void* descriptor_data = descriptor_queue.UpdateData();
        const BlockLinearUnswizzle2DBufferPushConstants push{
            .src_word_offset = static_cast<uint32_t>((level_src - aligned_src) / sizeof(uint32_t)),
            .row_words = row_words,
            .height = height,
            .layer_stride = params.layer_stride,
            .block_size = params.block_size,
            .x_shift = params.x_shift,
            .block_height = params.block_height,
            .block_height_mask = params.block_height_mask,
        };
        scheduler.Record([this, descriptor_data, push, layers](vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, push);
            cmdbuf.Dispatch(Common::DivCeil(push.row_words, 64U), push.height, layers);
        });
        copies.push_back(VkBufferImageCopy{
            .bufferOffset = linear.offset + linear_offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(swizzle.level), 0, layers},
            .imageOffset{0, 0, 0},
            .imageExtent{swizzle.num_tiles.width, height, 1},
        });
        linear_offset += level_size;
    }

    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                      VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
    });
    return {linear.buffer, std::move(copies)};
}

void ASTCDecoderPass::Assemble(Image& image, const StagingBufferRef& map,
                               std::span<const VideoCommon::SwizzleParameters> swizzles) {
    boost::container::small_vector<VkImageView, 16> views;
    for (const VideoCommon::SwizzleParameters& swizzle : swizzles) {
        views.push_back(image.StorageImageView(swizzle.level));
    }
    const Target target{
        .image = image.Handle(),
        .aspect_mask = image.AspectMask(),
        .is_initialized = image.ExchangeInitialization(),
        .views = views,
    };
    AssembleInto(image.info, image.guest_size_bytes, target, map, swizzles);
}

void ASTCDecoderPass::AssembleInto(const VideoCommon::ImageInfo& info, size_t guest_size_bytes,
                                   const Target& target, const StagingBufferRef& map,
                                   std::span<const VideoCommon::SwizzleParameters> swizzles) {
    using namespace VideoCommon::Accelerated;
    const std::array<uint32_t, 2> block_dims{
        VideoCore::Surface::DefaultBlockWidth(info.format),
        VideoCore::Surface::DefaultBlockHeight(info.format),
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    const VkPipeline vk_pipeline = *pipeline;
    const VkImageAspectFlags aspect_mask = target.aspect_mask;
    const VkImage vk_image = target.image;
    const bool is_initialized = target.is_initialized;
    scheduler.Record([vk_pipeline, vk_image, aspect_mask,
                      is_initialized](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier image_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = static_cast<VkAccessFlags>(is_initialized ? VK_ACCESS_SHADER_WRITE_BIT
                                                                       : VK_ACCESS_NONE),
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = is_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(is_initialized ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                              : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, image_barrier);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, vk_pipeline);
    });
    size_t index = 0;
    for (const VideoCommon::SwizzleParameters& swizzle : swizzles) {
        const size_t input_offset = swizzle.buffer_offset + map.offset;
        const uint32_t num_dispatches_x = Common::DivCeil(swizzle.num_tiles.width, 8U);
        const uint32_t num_dispatches_y = Common::DivCeil(swizzle.num_tiles.height, 8U);
        const uint32_t num_dispatches_z = info.resources.layers;

        compute_pass_descriptor_queue.Acquire(2);
        compute_pass_descriptor_queue.AddBuffer(map.buffer, input_offset,
                                                guest_size_bytes - swizzle.buffer_offset);
        compute_pass_descriptor_queue.AddImage(target.views[index++]);
        const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};

        const VideoCommon::Accelerated::BlockLinearSwizzle2DParams params = MakeBlockLinearSwizzle2DParams(swizzle, info);
        ASSERT(params.origin == (std::array<uint32_t, 3>{0, 0, 0}));
        ASSERT(params.destination == (std::array<int32_t, 3>{0, 0, 0}));
        ASSERT(params.bytes_per_block_log2 == 4);
        const uint32_t is_srgb = VideoCore::Surface::IsPixelFormatSRGB(info.format) ? 1 : 0;
        scheduler.Record([this, num_dispatches_x, num_dispatches_y, num_dispatches_z, block_dims,
                          params, descriptor_data, is_srgb](vk::CommandBuffer cmdbuf) {
            const AstcPushConstants uniforms{
                .blocks_dims = block_dims,
                .layer_stride = params.layer_stride,
                .block_size = params.block_size,
                .x_shift = params.x_shift,
                .block_height = params.block_height,
                .block_height_mask = params.block_height_mask,
                .is_srgb = is_srgb,
            };
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, uniforms);
            cmdbuf.Dispatch(num_dispatches_x, num_dispatches_y, num_dispatches_z);
        });
    }
    scheduler.Record([vk_image, aspect_mask](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier image_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, image_barrier);
    });
}

BcEncoderPass::BcEncoderPass(const Device& device_, Scheduler& scheduler_,
                             DescriptorPool& descriptor_pool_,
                             ComputePassDescriptorQueue& compute_pass_descriptor_queue_, bool bc7)
    : ComputePass(device_, descriptor_pool_, BC_ENCODER_DESCRIPTOR_SET_BINDINGS,
                  BC_ENCODER_DESCRIPTOR_UPDATE_TEMPLATE, ASTC_BANK_INFO,
                  COMPUTE_PUSH_CONSTANT_RANGE<sizeof(BcEncoderPushConstants)>,
                  bc7 ? std::span<const uint32_t>{BC7_ENCODER_COMP_SPV}
                      : std::span<const uint32_t>{BC_ENCODER_COMP_SPV}),
      scheduler{scheduler_}, compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {}

BcEncoderPass::~BcEncoderPass() = default;

void BcEncoderPass::Encode(VkImageView source, uint32_t width, uint32_t height, uint32_t layers,
                           bool bc3, VkBuffer buffer, VkDeviceSize buffer_size,
                           VkDeviceSize out_offset) {
    scheduler.RequestOutsideRenderPassOperationContext();
    compute_pass_descriptor_queue.Acquire(2);
    compute_pass_descriptor_queue.AddImage(source);
    compute_pass_descriptor_queue.AddBuffer(buffer, 0, buffer_size);
    const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};
    const BcEncoderPushConstants uniforms{
        .blocks_x = Common::DivCeil(width, 4U),
        .blocks_y = Common::DivCeil(height, 4U),
        .width = width,
        .height = height,
        .bc3 = bc3 ? 1U : 0U,
        .out_offset = static_cast<uint32_t>(out_offset / 8),
    };
    const VkPipeline vk_pipeline = *pipeline;
    scheduler.Record(
        [this, vk_pipeline, uniforms, layers, descriptor_data](vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, vk_pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, uniforms);
            cmdbuf.Dispatch(Common::DivCeil(uniforms.blocks_x, 8U),
                            Common::DivCeil(uniforms.blocks_y, 8U), layers);
        });
}

MSAACopyPass::MSAACopyPass(const Device& device_, Scheduler& scheduler_,
                           DescriptorPool& descriptor_pool_,
                           StagingBufferPool& staging_buffer_pool_,
                           ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : ComputePass(device_, descriptor_pool_, MSAA_DESCRIPTOR_SET_BINDINGS,
                  MSAA_DESCRIPTOR_UPDATE_TEMPLATE, MSAA_BANK_INFO, {},
                  CONVERT_NON_MSAA_TO_MSAA_COMP_SPV),
      scheduler{scheduler_}, staging_buffer_pool{staging_buffer_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_} {
    const auto make_msaa_pipeline = [this](size_t i, std::span<const uint32_t> code) {
        modules[i] = device.GetLogical().CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = static_cast<uint32_t>(code.size_bytes()),
            .pCode = code.data(),
        });
        pipelines[i] = device.GetLogical().CreateComputePipeline({
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *modules[i],
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = *layout,
            .basePipelineHandle = nullptr,
            .basePipelineIndex = 0,
        });
    };
    make_msaa_pipeline(0, CONVERT_NON_MSAA_TO_MSAA_COMP_SPV);
    make_msaa_pipeline(1, CONVERT_MSAA_TO_NON_MSAA_COMP_SPV);
}

MSAACopyPass::~MSAACopyPass() = default;

void MSAACopyPass::CopyImage(Image& dst_image, Image& src_image,
                             std::span<const VideoCommon::ImageCopy> copies,
                             bool msaa_to_non_msaa) {
    const VkPipeline msaa_pipeline = *pipelines[msaa_to_non_msaa ? 1 : 0];
    scheduler.RequestOutsideRenderPassOperationContext();
    for (const VideoCommon::ImageCopy& copy : copies) {
        ASSERT(copy.src_subresource.base_layer == 0);
        ASSERT(copy.src_subresource.num_layers == 1);
        ASSERT(copy.dst_subresource.base_layer == 0);
        ASSERT(copy.dst_subresource.num_layers == 1);

        compute_pass_descriptor_queue.Acquire(2);
        compute_pass_descriptor_queue.AddImage(
            src_image.StorageImageView(copy.src_subresource.base_level));
        compute_pass_descriptor_queue.AddImage(
            dst_image.StorageImageView(copy.dst_subresource.base_level));
        const void* const descriptor_data{compute_pass_descriptor_queue.UpdateData()};

        const Common::Vec3<uint32_t> num_dispatches = {
            Common::DivCeil(copy.extent.width, 8U),
            Common::DivCeil(copy.extent.height, 8U),
            copy.extent.depth,
        };

        scheduler.Record([this, dst = dst_image.Handle(), msaa_pipeline, num_dispatches,
                          descriptor_data](vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, msaa_pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.Dispatch(num_dispatches.x, num_dispatches.y, num_dispatches.z);
            const VkImageMemoryBarrier write_barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst,
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, write_barrier);
        });
    }
}

} // namespace Vulkan
