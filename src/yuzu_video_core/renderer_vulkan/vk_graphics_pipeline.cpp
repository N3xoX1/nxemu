// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/shader_profile_runtime.h"
#include <algorithm>
#include "yuzu_video_core/shader_profile_metrics.h"
#include <atomic>
#include <bit>
#include <cstring>
#include <span>
#include "yuzu_video_core/renderer_vulkan/present/scale_trace.h"

#include <boost/container/static_vector.hpp>

#include "yuzu_video_core/renderer_vulkan/pipeline_helper.h"

#include "common/alignment.h"
#include "common/bit_field.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "common/div_ceil.h"
#include "yuzu_video_core/renderer_vulkan/graphics_dynamic_states.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/pipeline_statistics.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_draw_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_rasterizer.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/texture_cache/texture_cache.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "nxemu-video/video_settings.h"

#if defined(_MSC_VER) && defined(NDEBUG)
#define LAMBDA_FORCEINLINE [[msvc::forceinline]]
#else
#define LAMBDA_FORCEINLINE
#endif

namespace Vulkan {
namespace Timing = VideoCommon::ShaderProfile::Timing;
namespace {
using boost::container::static_vector;
using Shader::ImageBufferDescriptor;
using Shader::Backend::SPIRV::RENDERAREA_LAYOUT_OFFSET;
using Shader::Backend::SPIRV::RESCALING_LAYOUT_ATTACHMENT_READS_OFFSET;
using Shader::Backend::SPIRV::RESCALING_LAYOUT_DOWN_FACTOR_OFFSET;
using Shader::Backend::SPIRV::RESCALING_LAYOUT_WORDS_OFFSET;
using Tegra::Texture::TexturePair;
using VideoCore::Surface::PixelFormat;
using VideoCore::Surface::PixelFormatFromDepthFormat;
using VideoCore::Surface::PixelFormatFromRenderTargetFormat;

constexpr size_t NUM_STAGES = Maxwell::MaxShaderStage;
constexpr size_t INLINE_IMAGE_ELEMENTS = 64;

constexpr std::array<VkPipelineStageFlagBits, NUM_STAGES> PIPELINE_STAGE_FLAGS{
    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
    VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT,
    VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT,
    VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT,
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
};

// The stage of a program: Switch 2 task and mesh programs sit in the vertex and tessellation slots.
VkShaderStageFlagBits StageFlag(const Shader::Info& info, size_t slot) {
    return info.is_task   ? VK_SHADER_STAGE_TASK_BIT_EXT
           : info.is_mesh ? VK_SHADER_STAGE_MESH_BIT_EXT
                          : MaxwellToVK::ShaderStage(Shader::StageFromIndex(slot));
}

// Mesh pipelines have no vertex input or input assembly
bool IsVertexInputState(VkDynamicState state) {
    return state == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT ||
           state == VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT ||
           state == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT ||
           state == VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT;
}

DescriptorLayoutBuilder MakeBuilder(const Device& device, std::span<const Shader::Info> infos,
                                    uint32_t num_color_attachments, bool reserve_global) {
    static constexpr std::array stages{
        VK_SHADER_STAGE_VERTEX_BIT,
        VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
        VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
        VK_SHADER_STAGE_GEOMETRY_BIT,
        VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkShaderStageFlags storage_buffer_stages{};
    if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
        // MoltenVK can lose the resource usage of a storage buffer reused across shader stages
        // (KhronosGroup/MoltenVK#1870). Like Ryubing, make every storage buffer binding visible
        // to all graphics stages using descriptors, as long as the widened layout stays within
        // the per-stage limits.
        std::array<uint32_t, NUM_STAGES> stage_resources{};
        std::array<uint32_t, NUM_STAGES> stage_storage_buffers{};
        uint32_t num_storage_buffers{};
        for (size_t index = 0; index < infos.size(); ++index) {
            const Shader::Info& info = infos[index];
            const uint32_t storage_buffers = Shader::NumDescriptors(info.storage_buffers_descriptors);
            const uint32_t resources = Shader::NumDescriptors(info.constant_buffer_descriptors) +
                                  storage_buffers +
                                  Shader::NumDescriptors(info.texture_buffer_descriptors) +
                                  Shader::NumDescriptors(info.image_buffer_descriptors) +
                                  Shader::NumDescriptors(info.texture_descriptors) +
                                  Shader::NumDescriptors(info.image_descriptors);
            stage_resources[index] = resources;
            stage_storage_buffers[index] = storage_buffers;
            num_storage_buffers += storage_buffers;
            if (resources != 0) {
                storage_buffer_stages |= stages.at(index);
            }
        }
        bool can_widen = num_storage_buffers != 0 &&
                         num_storage_buffers <= device.GetMaxPerStageStorageBuffers();
        for (size_t index = 0; can_widen && index < infos.size(); ++index) {
            if ((storage_buffer_stages & stages.at(index)) == 0) {
                continue;
            }
            uint32_t resources =
                stage_resources[index] - stage_storage_buffers[index] + num_storage_buffers;
            if (stages.at(index) == VK_SHADER_STAGE_FRAGMENT_BIT) {
                // Color attachments also count against maxPerStageResources.
                resources += num_color_attachments;
                const uint64_t storage_images =
                    uint64_t{Shader::NumDescriptors(infos[index].image_descriptors)} +
                    Shader::NumDescriptors(infos[index].image_buffer_descriptors);
                can_widen = storage_images + num_storage_buffers + num_color_attachments <=
                            device.DescriptorLimits().maxFragmentCombinedOutputResources;
            }
            can_widen &= resources <= device.GetMaxPerStageResources();
        }
        if (!can_widen) {
            storage_buffer_stages = 0;
        }
    }
    DescriptorLayoutBuilder builder{device, storage_buffer_stages, num_color_attachments};
    if (reserve_global) {
        builder.ReserveGlobalSet();
    }
    for (size_t index = 0; index < infos.size(); ++index) {
        builder.Add(infos[index], StageFlag(infos[index], index));
    }
    return builder;
}

template <class StencilFace>
VkStencilOpState GetStencilFaceState(const StencilFace& face) {
    return {
        .failOp = MaxwellToVK::StencilOp(face.ActionStencilFail()),
        .passOp = MaxwellToVK::StencilOp(face.ActionDepthPass()),
        .depthFailOp = MaxwellToVK::StencilOp(face.ActionDepthFail()),
        .compareOp = MaxwellToVK::ComparisonOp(face.TestFunc()),
        .compareMask = 0,
        .writeMask = 0,
        .reference = 0,
    };
}

bool SupportsPrimitiveRestart(VkPrimitiveTopology topology) {
    static constexpr std::array unsupported_topologies{
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_PATCH_LIST,
        // VK_PRIMITIVE_TOPOLOGY_QUAD_LIST_EXT,
    };
    return std::ranges::find(unsupported_topologies, topology) == unsupported_topologies.end();
}

VkViewportSwizzleNV UnpackViewportSwizzle(uint16_t swizzle) {
    union Swizzle {
        uint32_t raw;
        BitField<0, 3, Maxwell::ViewportSwizzle> x;
        BitField<4, 3, Maxwell::ViewportSwizzle> y;
        BitField<8, 3, Maxwell::ViewportSwizzle> z;
        BitField<12, 3, Maxwell::ViewportSwizzle> w;
    };
    const Swizzle unpacked{swizzle};
    return VkViewportSwizzleNV{
        .x = MaxwellToVK::ViewportSwizzle(unpacked.x),
        .y = MaxwellToVK::ViewportSwizzle(unpacked.y),
        .z = MaxwellToVK::ViewportSwizzle(unpacked.z),
        .w = MaxwellToVK::ViewportSwizzle(unpacked.w),
    };
}

PixelFormat DecodeFormat(uint8_t encoded_format) {
    const Tegra::RenderTargetFormat format{static_cast<Tegra::RenderTargetFormat>(encoded_format)};
    if (format == Tegra::RenderTargetFormat::NONE) {
        return PixelFormat::Invalid;
    }
    return PixelFormatFromRenderTargetFormat(format);
}

RenderPassKey MakeRenderPassKey(const Device& device, const FixedPipelineState& state) {
    RenderPassKey key;
    std::ranges::transform(state.color_formats, key.color_formats.begin(), DecodeFormat);
    if (state.depth_enabled != 0) {
        const Tegra::DepthFormat depth_format{static_cast<Tegra::DepthFormat>(state.depth_format.Value())};
        key.depth_format = PixelFormatFromDepthFormat(depth_format);
    } else {
        key.depth_format = PixelFormat::Invalid;
    }
    key.samples = device.SupportedSampleCount(MaxwellToVK::MsaaMode(state.msaa_mode));
    key.resolve_color = state.tir_resolve_color != 0;
    return key;
}

size_t NumAttachments(const FixedPipelineState& state) {
    size_t num{};
    for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
        const Tegra::RenderTargetFormat format{static_cast<Tegra::RenderTargetFormat>(state.color_formats[index])};
        if (format != Tegra::RenderTargetFormat::NONE) {
            num = index + 1;
        }
    }
    return num;
}

template <typename Spec>
bool Passes(const std::array<vk::ShaderModule, NUM_STAGES>& modules,
            const std::array<Shader::Info, NUM_STAGES>& stage_infos) {
    for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
        if (!Spec::enabled_stages[stage] && modules[stage]) {
            return false;
        }
        const Shader::Info& info{stage_infos[stage]};
        if constexpr (!Spec::has_storage_buffers) {
            if (!info.storage_buffers_descriptors.empty()) {
                return false;
            }
        }
        if constexpr (!Spec::has_texture_buffers) {
            if (!info.texture_buffer_descriptors.empty()) {
                return false;
            }
        }
        if constexpr (!Spec::has_image_buffers) {
            if (!info.image_buffer_descriptors.empty()) {
                return false;
            }
        }
        if constexpr (!Spec::has_images) {
            if (!info.image_descriptors.empty()) {
                return false;
            }
        }
    }
    return true;
}

using ConfigureFuncPtr = GraphicsPipeline* (*)(GraphicsPipeline*, bool, bool, bool);

template <typename Spec, typename... Specs>
ConfigureFuncPtr FindSpec(const std::array<vk::ShaderModule, NUM_STAGES>& modules,
                          const std::array<Shader::Info, NUM_STAGES>& stage_infos) {
    if constexpr (sizeof...(Specs) > 0) {
        if (!Passes<Spec>(modules, stage_infos)) {
            return FindSpec<Specs...>(modules, stage_infos);
        }
    }
    return &GraphicsPipeline::ConfigureSpec<Spec>;
}

struct SimpleVertexFragmentSpec {
    static constexpr std::array<bool, 5> enabled_stages{true, false, false, false, true};
    static constexpr bool has_storage_buffers = false;
    static constexpr bool has_texture_buffers = false;
    static constexpr bool has_image_buffers = false;
    static constexpr bool has_images = false;
};

struct SimpleVertexSpec {
    static constexpr std::array<bool, 5> enabled_stages{true, false, false, false, false};
    static constexpr bool has_storage_buffers = false;
    static constexpr bool has_texture_buffers = false;
    static constexpr bool has_image_buffers = false;
    static constexpr bool has_images = false;
};

struct SimpleStorageSpec {
    static constexpr std::array<bool, 5> enabled_stages{true, false, false, false, true};
    static constexpr bool has_storage_buffers = true;
    static constexpr bool has_texture_buffers = false;
    static constexpr bool has_image_buffers = false;
    static constexpr bool has_images = false;
};

struct SimpleImageSpec {
    static constexpr std::array<bool, 5> enabled_stages{true, false, false, false, true};
    static constexpr bool has_storage_buffers = false;
    static constexpr bool has_texture_buffers = false;
    static constexpr bool has_image_buffers = false;
    static constexpr bool has_images = true;
};

struct DefaultSpec {
    static constexpr std::array<bool, 5> enabled_stages{true, true, true, true, true};
    static constexpr bool has_storage_buffers = true;
    static constexpr bool has_texture_buffers = true;
    static constexpr bool has_image_buffers = true;
    static constexpr bool has_images = true;
};

ConfigureFuncPtr ConfigureFunc(const std::array<vk::ShaderModule, NUM_STAGES>& modules,
                               const std::array<Shader::Info, NUM_STAGES>& infos) {
    return FindSpec<SimpleVertexSpec, SimpleVertexFragmentSpec, SimpleStorageSpec, SimpleImageSpec,
                    DefaultSpec>(modules, infos);
}

class StageHandleReader {
public:
    using ConstBuffers = std::array<Tegra::Engines::ConstBufferInfo, Maxwell::MaxConstBuffers>;

    explicit StageHandleReader(Tegra::MemoryManager& gpu_memory_, const BufferCache& buffer_cache_,
                               size_t stage_, const ConstBuffers& cbufs_, bool via_header_index_)
        : gpu_memory{gpu_memory_}, buffer_cache{buffer_cache_}, stage{stage_}, cbufs{cbufs_},
          via_header_index{via_header_index_} {}

    template <typename Desc, typename Emit>
    void ForEach(const Desc& desc, Emit&& emit) {
        if (desc.count == 1) [[likely]] {
            const uint32_t bank = desc.cbuf_index;
            ASSERT(cbufs[bank].enabled);
            uint32_t uniform_offset{};
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf) [[unlikely]] {
                    const uint32_t idx_bank = desc.index_cbuf_index;
                    ASSERT(cbufs[idx_bank].enabled);
                    const uint32_t idx_size = cbufs[idx_bank].size;
                    if (idx_size < sizeof(uint32_t) || desc.index_cbuf_offset > idx_size - sizeof(uint32_t)) {
                        emit(TexturePair(0, via_header_index));
                        return;
                    }
                    uniform_offset = ReadWord(idx_bank, desc.index_cbuf_offset) << desc.index_shift;
                }
            }
            const uint32_t offset = desc.cbuf_offset + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (cbufs[bank].size < sizeof(uint32_t) || offset > cbufs[bank].size - sizeof(uint32_t))) {
                    emit(TexturePair(0, via_header_index));
                    return;
                }
            }
            uint32_t secondary_raw{};
            if constexpr (requires { desc.has_secondary; }) {
                if (desc.has_secondary) {
                    const uint32_t sec_bank = desc.secondary_cbuf_index;
                    ASSERT(cbufs[sec_bank].enabled);
                    secondary_raw = ReadWord(sec_bank, desc.secondary_cbuf_offset);
                }
            }
            uint32_t extra_or{};
            if constexpr (requires { desc.extra_terms; }) {
                if (!desc.extra_terms.empty()) [[unlikely]] {
                    for (const Shader::TextureHandleTerm& term : desc.extra_terms) {
                        ASSERT(cbufs[term.cbuf_index].enabled);
                        const uint32_t word = ReadWord(term.cbuf_index, term.cbuf_offset);
                        extra_or |= (word << term.shift_left) & term.mask;
                    }
                }
            }
            const uint32_t raw = ReadWord(bank, offset);
            emit(TexturePair(
                Tegra::Texture::ComposeTextureHandle(desc, raw, secondary_raw, extra_or),
                via_header_index));
            return;
        }
        const auto read_handle = Prepare(desc);
        for (uint32_t index = 0; index < desc.count; ++index) {
            emit(read_handle(index));
        }
    }

    auto Prepare(const auto& desc) {
        ASSERT(cbufs[desc.cbuf_index].enabled);
        const BoundBuffer primary = Bind(desc.cbuf_index, desc.count);
        uint32_t uniform_offset{};
        bool invalid_uniform_index{};
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                ASSERT(cbufs[desc.index_cbuf_index].enabled);
                const BoundBuffer index_buffer = Bind(desc.index_cbuf_index, 1);
                invalid_uniform_index = index_buffer.size < sizeof(uint32_t) ||
                    desc.index_cbuf_offset > index_buffer.size - sizeof(uint32_t);
                if (!invalid_uniform_index) {
                    uniform_offset = index_buffer.Read(desc.index_cbuf_offset) << desc.index_shift;
                }
            }
        }
        BoundBuffer secondary = primary;
        bool has_secondary{};
        uint32_t secondary_offset{};
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary) {
                ASSERT(cbufs[desc.secondary_cbuf_index].enabled);
                secondary = Bind(desc.secondary_cbuf_index, desc.count);
                has_secondary = true;
                secondary_offset = desc.secondary_cbuf_offset;
            }
        }
        uint32_t extra_or{};
        if constexpr (requires { desc.extra_terms; }) {
            if (!desc.extra_terms.empty()) [[unlikely]] {
                for (const Shader::TextureHandleTerm& term : desc.extra_terms) {
                    ASSERT(cbufs[term.cbuf_index].enabled);
                    const uint32_t word = Bind(term.cbuf_index, 1).Read(term.cbuf_offset);
                    extra_or |= (word << term.shift_left) & term.mask;
                }
            }
        }
        const uint32_t secondary_raw = has_secondary ? secondary.Read(secondary_offset) : 0;
        return [=, &desc, via_header_index = via_header_index](uint32_t index) {
            const uint32_t delta = index * desc.stride;
            const uint32_t offset = desc.cbuf_offset + delta + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (invalid_uniform_index || primary.size < sizeof(uint32_t) ||
                     offset > primary.size - sizeof(uint32_t))) {
                    return TexturePair(0, via_header_index);
                }
            }
            const uint32_t raw = primary.Read(offset);
            return TexturePair(
                Tegra::Texture::ComposeTextureHandle(desc, raw, secondary_raw, extra_or),
                via_header_index);
        };
    }

private:
    using BoundBuffer =
        DescriptorCbufReader<Maxwell::MaxConstBuffers>::BoundBuffer<Tegra::MemoryManager>;

    BoundBuffer Bind(uint32_t bank, uint32_t count) {
        return cbuf_reader.Bind(gpu_memory, bank, cbufs[bank].address, cbufs[bank].size, count);
    }

    [[nodiscard]] uint32_t ReadWord(uint32_t bank, uint32_t offset) {
        return cbuf_reader.ReadWord(
            gpu_memory, bank, cbufs[bank].address, cbufs[bank].size, offset,
            [this](uint32_t b, GPUVAddr addr, uint32_t off) noexcept {
                return buffer_cache.UniformBufferHostPage(stage, b, addr, off);
            });
    }

    Tegra::MemoryManager& gpu_memory;
    const BufferCache& buffer_cache;
    const size_t stage;
    const ConstBuffers& cbufs;
    const bool via_header_index;
    DescriptorCbufReader<Maxwell::MaxConstBuffers> cbuf_reader;
};

bool WritesStorageBuffers(const CompactStageInfo& info) {
    return std::ranges::any_of(info.storage_buffers_descriptors,
                               [](const auto& desc) { return desc.is_written; });
}
} // Anonymous namespace

VtgScratchAllocator::VtgScratchAllocator(const Device& device, Scheduler& scheduler_,
                                         StagingBufferPool& staging_pool_)
    : scheduler{scheduler_}, staging_pool{staging_pool_},
      alignment{std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), sizeof(uint32_t))} {}

std::pair<VkBuffer, VkDeviceSize> VtgScratchAllocator::Allocate(VkDeviceSize size) {
    static constexpr VkDeviceSize CHUNK_SIZE = 4ULL << 20;
    size = Common::AlignUp(size, alignment);
    const uint64_t current_tick{scheduler.CurrentTick()};
    if (tick != current_tick) {
        // A draw may be recorded on the tick following the one its stages ran on, the chunks are
        // kept from being reused until that tick completes
        for (StagingBufferRef& chunk : chunks) {
            staging_pool.FreeDeferred(chunk);
        }
        chunks.clear();
        buffer = VK_NULL_HANDLE;
        tick = current_tick;
    }
    if (buffer == VK_NULL_HANDLE || used + size > capacity) {
        capacity = std::max(CHUNK_SIZE, size);
        const StagingBufferRef ref{staging_pool.Request(capacity, MemoryUsage::DeviceLocal, true)};
        chunks.push_back(ref);
        buffer = ref.buffer;
        base = ref.offset;
        used = 0;
    }
    const VkDeviceSize offset{base + used};
    used += size;
    return {buffer, offset};
}

struct GraphicsPipeline::VtgState {
    struct Stage {
        /// Compile-time shader information including the storage buffers added to the stage;
        /// released once the compute pipeline has been built.
        std::unique_ptr<Shader::Info> build_info;
        /// Compact shader information of the resources bound by the guest
        CompactStageInfo guest_info;
        size_t num_descriptor_entries{};
        vk::ShaderModule module;
        vk::DescriptorSetLayout descriptor_set_layout;
        DescriptorAllocator descriptor_allocator;
        vk::PipelineLayout pipeline_layout;
        vk::DescriptorUpdateTemplate descriptor_update_template;
        vk::Pipeline pipeline;
    };
    struct Buffer {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkDeviceSize size;
    };

    std::array<Stage, VtgPipelineInfo::NUM_COMPUTE_STAGES> stages;
    Shader::VtgVertexBindings vertex_bindings;
    Shader::VtgGeometryBindings geometry_bindings;
    Shader::VtgTopology topology{};
    uint32_t vertex_stride{};
    uint32_t geometry_stride{};
    VtgScratchAllocator* scratch{};
    StagingBufferPool* staging_pool{};

    std::array<uint32_t, NUM_STAGES> uniform_masks{};
    VideoCommon::UniformBufferSizes uniform_sizes{};

    uint32_t instance_count{};
    VkBuffer index_buffer{};
    VkDeviceSize index_offset{};
    uint32_t index_count{};

    VtgIndirectPass* indirect_pass{};
    /// The next draw reads its arguments from the bound indirect buffer
    bool indirect{};
    uint32_t indirect_instance_mask{};
    /// Vertices the scratch buffers hold for such draws, grown from the feedback
    uint32_t indirect_capacity{1024};
    /// Largest number of vertices of the draws whose counts were known, which size the first
    /// draws reading their arguments from GPU memory
    uint64_t largest_draw{};
    bool has_largest_draw{};
    /// Largest number of vertices requested by such draws and whether one of them did not fit,
    /// written by the GPU
    StagingBufferRef feedback{};
    bool has_feedback{};
    /// Dispatch and draw commands of the last draw when it read its arguments from GPU memory
    std::optional<Buffer> indirect_commands;
};

struct GraphicsPipeline::XfbState {
    VtgState::Stage stage;
    Shader::VtgVertexBindings bindings;
    Shader::VtgTransformFeedback layout;
    VtgScratchAllocator* scratch{};
    StagingBufferPool* staging_pool{};
    uint32_t instance_count{};
};

GraphicsPipeline::~GraphicsPipeline() {
    if (vtg && vtg->has_feedback) {
        vtg->staging_pool->FreeDeferred(vtg->feedback);
    }
}

void GraphicsPipeline::SetVtgInstanceCount(uint32_t instance_count) noexcept {
    if (vtg) {
        vtg->instance_count = instance_count;
    }
    if (xfb) {
        xfb->instance_count = instance_count;
    }
}

bool GraphicsPipeline::CanDrawVtgIndirect() const noexcept {
    // The first draws read their counts on the CPU to size the buffers, and a pipeline goes back
    // to it once a draw did not fit: instances past the capacity are not drawn.
    if (!vtg || !vtg->indirect_pass || !vtg->has_largest_draw) {
        return false;
    }
    if (!vtg->has_feedback) {
        return true;
    }
    const uint32_t truncated{
        std::atomic_ref<uint32_t>(reinterpret_cast<uint32_t*>(vtg->feedback.mapped_span.data())[1])
            .load(std::memory_order_relaxed)};
    return truncated == 0;
}

void GraphicsPipeline::SetVtgIndirect(bool indirect, uint32_t instance_mask) noexcept {
    if (vtg) {
        vtg->indirect = indirect && vtg->indirect_pass;
        vtg->indirect_instance_mask = instance_mask;
    }
}

std::tuple<VkBuffer, VkDeviceSize, uint32_t> GraphicsPipeline::VtgDraw() const noexcept {
    return {vtg->index_buffer, vtg->index_offset, vtg->index_count};
}

std::optional<std::pair<VkBuffer, VkDeviceSize>> GraphicsPipeline::VtgIndirectDraw()
    const noexcept {
    if (!vtg->indirect_commands) {
        return std::nullopt;
    }
    // After the two dispatch commands
    return std::pair{vtg->indirect_commands->buffer,
                     vtg->indirect_commands->offset + 6 * sizeof(uint32_t)};
}

bool GraphicsPipeline::UsesDynamicTopology(const GraphicsPipelineCacheKey& key) noexcept {
    using Topology = Maxwell::PrimitiveTopology;
    const Topology topology{key.state.topology.Value()};
    // Primitive restart has to be dynamic too, since strips use it and lists may not
    return key.state.extended_dynamic_state != 0 && key.state.extended_dynamic_state_2 != 0 &&
           key.state.xfb_enabled == 0 && key.unique_hashes[2] == 0 && key.unique_hashes[3] == 0 &&
           key.unique_hashes[4] == 0 &&
           (topology == Topology::Triangles || topology == Topology::TriangleStrip ||
            topology == Topology::Lines || topology == Topology::LineStrip);
}

GraphicsPipelineCacheKey GraphicsPipeline::TopologyTwin(GraphicsPipelineCacheKey key) noexcept {
    using Topology = Maxwell::PrimitiveTopology;
    switch (key.state.topology.Value()) {
    case Topology::Triangles:
        key.state.topology.Assign(Topology::TriangleStrip);
        break;
    case Topology::TriangleStrip:
        key.state.topology.Assign(Topology::Triangles);
        break;
    case Topology::Lines:
        key.state.topology.Assign(Topology::LineStrip);
        break;
    case Topology::LineStrip:
        key.state.topology.Assign(Topology::Lines);
        break;
    default:
        break;
    }
    return key;
}

GraphicsPipeline::GraphicsPipeline(
    Scheduler& scheduler_, BufferCache& buffer_cache_, TextureCache& texture_cache_,
    vk::PipelineCache& pipeline_cache_, VideoCore::ShaderNotify* shader_notify,
    const Device& device_, DescriptorPool& descriptor_pool,
    RuntimeTextureSets& runtime_texture_sets,
    GuestDescriptorQueue& guest_descriptor_queue_, NativePipelineBuildQueue* worker_thread,
    PipelineStatistics* pipeline_statistics, RenderPassCache& render_pass_cache,
    const GraphicsPipelineCacheKey& key_, std::array<vk::ShaderModule, NUM_STAGES> stages,
    const std::array<const Shader::Info*, NUM_STAGES>& infos, bool rasterizes_lines_,
    std::unique_ptr<VtgPipelineInfo> vtg_info, bool urgent_build)
    : key_sig{ShaderSig(key_)}, device{device_}, texture_cache{texture_cache_},
      buffer_cache{buffer_cache_}, scheduler{scheduler_},
      guest_descriptor_queue{guest_descriptor_queue_},
      key_has_cbuf_sizes{key_.HasNonZeroCbufSizes()}, rasterizes_lines{rasterizes_lines_},
      key{key_}, pipeline_cache(pipeline_cache_), spv_modules{std::move(stages)} {
    if (shader_notify) {
        shader_notify->MarkShaderBuilding();
    }
    build_stage_infos = std::make_unique<std::array<Shader::Info, NUM_STAGES>>();
    size_t num_enabled_stages{};
    for (const Shader::Info* const info : infos) {
        num_enabled_stages += info != nullptr ? 1U : 0U;
    }
    stage_infos.reserve(num_enabled_stages);
    for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
        const Shader::Info* const info{infos[stage]};
        if (!info) {
            continue;
        }
        reads_draw_id |= info->loads[Shader::IR::Attribute::DrawID] ||
                         info->passthrough[Shader::IR::Attribute::DrawID];
        (*build_stage_infos)[stage] = *info;
        stage_slots[stage] = static_cast<uint8_t>(stage_infos.size());
        stage_infos.emplace_back(*info);
        enabled_stage_mask |= 1U << stage;
        handle_cbuf_masks[stage] = VideoCommon::Bindings::HandleConstBufferMask(*info);
        const auto is_written = [](const auto& desc) { return desc.is_written; };
        if (std::ranges::any_of(info->image_descriptors, is_written) ||
            std::ranges::any_of(info->image_buffer_descriptors, is_written)) {
            image_write_stages |= info->is_task   ? VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT
                                  : info->is_mesh ? VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT
                                                  : PIPELINE_STAGE_FLAGS[stage];
        }
        is_mesh |= info->is_task || info->is_mesh;
        enabled_uniform_buffer_masks[stage] = info->constant_buffer_mask;
        std::ranges::copy(info->constant_buffer_used_sizes, uniform_buffer_sizes[stage].begin());
        num_textures += NumCombinedSamplers(*info);
        uses_texture_table |= info->runtime_sampler_count != 0 ||
                              NumTableSetCombinedSamplers(*info) != 0;
        num_descriptor_entries += NumDescriptorUpdateEntries(device, *info);
        num_image_elements += Shader::NumDescriptors(info->texture_buffer_descriptors);
        num_image_elements += Shader::NumDescriptors(info->image_buffer_descriptors);
        num_image_elements += Shader::NumDescriptors(info->texture_descriptors);
        num_image_elements += Shader::NumDescriptors(info->image_descriptors);
    }
    descriptor_set_index = texture_cache.GetRuntime().Bindless() ? 1U : 0U;
    if (std::ranges::any_of(stage_infos, [](const CompactStageInfo& info) {
            return NumBindlessCombinedSamplers(info) != 0;
        })) {
        bindless_heap = texture_cache.GetRuntime().Bindless();
        ASSERT(bindless_heap != nullptr);
        uint32_t words{};
        for (const CompactStageInfo& info : stage_infos) {
            words += NumBindlessCombinedSamplers(info);
        }
        ASSERT(words <= pointer_windows.words.size());
        bindless_size = static_cast<uint32_t>(sizeof(Shader::Backend::SPIRV::GraphicsPushConstants) + words * sizeof(uint32_t));
    }
    has_dimensions_queries = std::ranges::any_of(
        StageInfo(0).texture_descriptors,
        [](const Shader::TextureDescriptor& desc) { return UsesDimensionsStorage(desc, true); });
    watched_slots.Build(VideoCommon::Bindings::Reads{
        .uniforms = enabled_uniform_buffer_masks,
        .handles = handle_cbuf_masks,
    });
    if (const Shader::Info* const frag = infos[NUM_STAGES - 1]) {
        for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            if (frag->stores_frag_color[index]) {
                fragment_color_write_mask |= static_cast<uint8_t>(1U << index);
            }
        }
    }
    if (const CompactStageInfo& frag_info = StageInfo(NUM_STAGES - 1); frag_info.input_attachment_mask != 0) {
        for (const Shader::TextureDescriptor& desc : frag_info.texture_descriptors) {
            if (desc.pixel_local_read != Shader::PixelLocalRead::None) {
                attachment_read_kinds.push_back(desc.pixel_local_read);
            }
        }
    }
    if (vtg_info && vtg_info->is_transform_feedback) {
        // The compute stage reuses the guest resources bound for the vertex stage
        const Shader::Info& info{vtg_info->infos[VtgPipelineInfo::VERTEX]};
        const Shader::Info& vertex{(*build_stage_infos)[0]};
        const auto same_count{[](const auto& lhs, const auto& rhs) {
            return Shader::NumDescriptors(lhs) == Shader::NumDescriptors(rhs);
        }};
        if (vtg_info->vertex_bindings.base == vertex.storage_buffers_descriptors.size() &&
            same_count(info.texture_buffer_descriptors, vertex.texture_buffer_descriptors) &&
            same_count(info.image_buffer_descriptors, vertex.image_buffer_descriptors) &&
            same_count(info.texture_descriptors, vertex.texture_descriptors) &&
            same_count(info.image_descriptors, vertex.image_descriptors) &&
            info.constant_buffer_mask == vertex.constant_buffer_mask) {
            xfb = std::make_unique<XfbState>();
            xfb->stage.build_info = std::make_unique<Shader::Info>(info);
            xfb->stage.num_descriptor_entries = NumDescriptorUpdateEntries(device, info);
            xfb->stage.guest_info = CompactStageInfo(info);
            xfb->stage.guest_info.storage_buffers_descriptors.resize(vtg_info->vertex_bindings.base);
            xfb->stage.module = std::move(vtg_info->modules[VtgPipelineInfo::VERTEX]);
            xfb->bindings = vtg_info->vertex_bindings;
            xfb->layout = vtg_info->transform_feedback;
            xfb->scratch = vtg_info->scratch;
            xfb->staging_pool = vtg_info->staging_pool;
        } else {
            LOG_ERROR(Render_Vulkan, "Transform feedback stage of pipeline {:016x} does not use the "
                                     "resources of its vertex stage", key.Hash());
        }
    } else if (vtg_info) {
        static constexpr std::array<size_t, VtgPipelineInfo::NUM_COMPUTE_STAGES> compute_stages{
            0, 3};
        const std::array<uint32_t, VtgPipelineInfo::NUM_COMPUTE_STAGES> guest_storage_buffers{
            vtg_info->vertex_bindings.base, vtg_info->geometry_bindings.base};
        vtg = std::make_unique<VtgState>();
        vtg->uniform_masks = enabled_uniform_buffer_masks;
        vtg->uniform_sizes = uniform_buffer_sizes;
        for (size_t index = 0; index < vtg->stages.size(); ++index) {
            VtgState::Stage& stage{vtg->stages[index]};
            const Shader::Info& stage_info{vtg_info->infos[index]};
            stage.build_info = std::make_unique<Shader::Info>(stage_info);
            stage.num_descriptor_entries = NumDescriptorUpdateEntries(device, stage_info);
            stage.guest_info = CompactStageInfo(stage_info);
            stage.guest_info.storage_buffers_descriptors.resize(guest_storage_buffers[index]);
            // The compute stages retain guest images absent from the generated vertex shader.
            num_textures += NumCombinedSamplers(stage.guest_info);
            num_image_elements += Shader::NumDescriptors(stage.guest_info.texture_buffer_descriptors);
            num_image_elements += Shader::NumDescriptors(stage.guest_info.image_buffer_descriptors);
            num_image_elements += Shader::NumDescriptors(stage.guest_info.texture_descriptors);
            num_image_elements += Shader::NumDescriptors(stage.guest_info.image_descriptors);
            stage.module = std::move(vtg_info->modules[index]);
            vtg->uniform_masks[compute_stages[index]] = stage_info.constant_buffer_mask;
            std::ranges::copy(stage_info.constant_buffer_used_sizes,
                              vtg->uniform_sizes[compute_stages[index]].begin());
        }
        vtg->vertex_bindings = vtg_info->vertex_bindings;
        vtg->geometry_bindings = vtg_info->geometry_bindings;
        vtg->topology = vtg_info->topology;
        vtg->vertex_stride = vtg_info->vertex_stride;
        vtg->geometry_stride = vtg_info->geometry_stride;
        vtg->scratch = vtg_info->scratch;
        vtg->staging_pool = vtg_info->staging_pool;
        vtg->indirect_pass = vtg_info->indirect_pass;
    }
    // Set 1 can be reused independently when all its bindings are indexed by
    // raw TIC/TSC indices, with no combined textures sourced from draw cbufs.
    if (!xfb && !vtg && uses_texture_table &&
        std::ranges::none_of(infos, [](const Shader::Info* info) {
            return info && NumTableSetCombinedSamplers(*info) != 0;
        })) {
        for (const CompactStageInfo& info : stage_infos) {
            runtime_sampler_count = std::max(runtime_sampler_count, info.runtime_sampler_count);
            for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
                if (desc.is_direct) {
                    runtime_image_count = std::max(runtime_image_count, desc.count);
                    num_runtime_image_elements += desc.count;
                }
            }
        }
        if (runtime_image_count != 0) {
            // Pipelines that declare the tables the same way share one set: the tables have tens
            // of thousands of entries and only a few change between draws
            std::vector<RuntimeTextureSet::Binding> bindings;
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                if (infos[stage]) {
                    AddRuntimeTextureBindings(bindings, *infos[stage],
                                              StageFlag(*infos[stage], stage));
                }
            }
            runtime_texture_set = runtime_texture_sets.Get(std::move(bindings));
        }
    }
    dynamic_topology = !vtg && UsesDynamicTopology(key);
    captures_outputs = key.state.xfb_enabled != 0;
    binds_only_uniform_buffers = std::ranges::all_of(stage_infos, [](const CompactStageInfo& info) {
        return VideoCommon::Bindings::BindsOnlyUniformBuffers(info);
    });
    uses_pointer_windows = std::ranges::any_of(
        stage_infos, [](const CompactStageInfo& info) { return info.uses_pointer_windows; });
    writes_storage = image_write_stages != 0 || xfb || vtg ||
                     std::ranges::any_of(stage_infos, WritesStorageBuffers);
    // Storage buffers and pointer windows are resolved again at every draw from published
    // bindings (the windows follow the tables' contents, which change from one draw to the next).
    // Written images are marked modified while their descriptors are pushed, so they resolve each
    // time.
    has_stable_bindings = image_write_stages == 0 &&
                          (!uses_texture_table || runtime_image_count != 0) && !xfb && !vtg;
    reuses_read_only_buffers =
        !binds_only_uniform_buffers && !writes_storage && !uses_pointer_windows;
    // Number of leading components the vertex shader may read from each attribute. Used to keep
    // vertex formats within their binding stride without discarding data the shader reads.
    const Shader::Info& vertex_info{(*build_stage_infos)[0]};
    if (!vtg && key.state.dynamic_vertex_input == 0 &&
        (device.GetMaxVertexInputAttributes() < Maxwell::NumVertexAttributes ||
         device.GetMaxVertexInputBindings() < Maxwell::NumVertexArrays)) {
        vertex_input_mapping = MakeVertexInputMapping(key.state, vertex_info.loads);
    }
    for (size_t index = 0; index < vertex_attribute_components.size(); ++index) {
        if (!vertex_info.loads.Generic(index)) {
            continue;
        }
        if (vertex_info.loads_indexed_attributes) {
            vertex_attribute_components[index] = 4;
            continue;
        }
        for (uint8_t component = 4; component != 0; --component) {
            if (vertex_info.loads.Generic(index, component - 1)) {
                vertex_attribute_components[index] = component;
                break;
            }
        }
    }
    // Collect descriptors whose numeric type was queried from the bound texture.
    {
        boost::container::small_vector<NumericTypeBinding, 4> bindings;
        uint32_t view_index{};
        if (vtg) {
            CollectNumericTypeBindings(vtg->stages[VtgPipelineInfo::VERTEX].guest_info, false,
                                       view_index, bindings);
            CollectNumericTypeBindings(vtg->stages[VtgPipelineInfo::GEOMETRY].guest_info, false,
                                       view_index, bindings);
            CollectNumericTypeBindings(StageInfo(NUM_STAGES - 1), false, view_index, bindings);
        } else {
            const bool skip_direct = runtime_image_count != 0;
            for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
                const size_t stage = static_cast<size_t>(std::countr_zero(mask));
                CollectNumericTypeBindings(StageInfo(stage), skip_direct, view_index, bindings);
            }
        }
        ASSERT(view_index == num_image_elements - num_runtime_image_elements);
        if (!bindings.empty()) {
            numeric_variants = std::make_unique<NumericVariants>();
            numeric_variants->bindings = std::move(bindings);
        }
    }
    // Select the configuration before queuing the native build. The worker can release the
    // SPIR-V modules as soon as pipeline creation completes, including on the failure path.
    if (vtg) {
        configure_func = [](GraphicsPipeline* pl, bool is_indexed, bool is_indirect,
                            bool reject_on_mismatch) {
            return pl->ConfigureVtg(is_indexed, is_indirect, reject_on_mismatch);
        };
    } else {
        configure_func = ConfigureFunc(spv_modules, *build_stage_infos);
    }
    auto func{[this, shader_notify, &render_pass_cache, &descriptor_pool, pipeline_statistics, runtime_event=VideoCommon::ShaderProfile::Runtime::current] {
        VideoCommon::ShaderProfile::Runtime::Span runtime_timer(runtime_event,VideoCommon::ShaderProfile::Runtime::Work::Native);
        bool success{};
        try {
            if (is_mesh && !device.IsExtMeshShaderSupported()) {
                throw std::runtime_error("task and mesh programs need VK_EXT_mesh_shader");
            }
            DescriptorLayoutBuilder builder{MakeBuilder(
                device, *build_stage_infos, static_cast<uint32_t>(NumAttachments(key.state)),
                descriptor_set_index != 0)};
            uses_push_descriptor = builder.CanUsePushDescriptor();
            descriptor_set_layout = builder.CreateDescriptorSetLayout(uses_push_descriptor);
            if (!uses_push_descriptor) {
                descriptor_allocator =
                    descriptor_pool.Allocator(*descriptor_set_layout, *build_stage_infos);
            }
            const VkDescriptorSetLayout set_layout{*descriptor_set_layout};
            if (builder.HasTextureTable() && !runtime_texture_set) {
                const std::span<const VkDescriptorSetLayoutBinding> table_bindings{builder.TextureTableBindings()};
                texture_table_bindings.assign(table_bindings.begin(), table_bindings.end());
                DescriptorBankInfo bank{};
                for (const VkDescriptorSetLayoutBinding& binding : table_bindings) {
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
                texture_table_set_layout = builder.CreateTextureTableSetLayout();
                texture_table_allocator =
                    descriptor_pool.Allocator(*texture_table_set_layout, bank);
            }
            pipeline_layout = builder.CreatePipelineLayout(
                set_layout,
                runtime_texture_set ? runtime_texture_set->Layout() : *texture_table_set_layout,
                descriptor_set_index ? texture_cache.GetRuntime().Bindless()->SetLayout()
                                     : VK_NULL_HANDLE);
            descriptor_update_template =
                builder.CreateTemplate(set_layout, *pipeline_layout, uses_push_descriptor);
            if (uses_push_descriptor && binds_only_uniform_buffers && !uses_texture_table &&
                !uses_pointer_windows && num_descriptor_entries > 1 &&
                std::ranges::none_of(stage_infos, [](const CompactStageInfo& info) {
                    return info.uses_render_area || info.input_attachment_mask != 0;
                })) {
                uniform_templates.resize(num_descriptor_entries);
                for (const VkDescriptorUpdateTemplateEntry& entry : builder.TemplateEntries()) {
                    if (entry.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                        entry.descriptorCount == 1) {
                        uniform_templates[entry.offset / sizeof(DescriptorUpdateEntry)] =
                            builder.CreateTemplate(set_layout, *pipeline_layout, true, false, &entry);
                    }
                }
            }
            if (!uses_push_descriptor && device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
                for (const VkDescriptorUpdateTemplateEntry& entry : builder.TemplateEntries()) {
                    if (DescriptorLayoutBuilder::IsLargeImageArray(entry)) {
                        large_image_entries.push_back(entry);
                    }
                }
                if (!large_image_entries.empty()) {
                    small_descriptor_update_template =
                        builder.CreateTemplate(set_layout, *pipeline_layout, false, true);
                }
            }

            const auto build_compute_stage{[&](VtgState::Stage& stage) {
                DescriptorLayoutBuilder stage_builder{device};
                stage_builder.Add(*stage.build_info, VK_SHADER_STAGE_COMPUTE_BIT);
                stage.descriptor_set_layout = stage_builder.CreateDescriptorSetLayout(false);
                stage.pipeline_layout =
                    stage_builder.CreatePipelineLayout(*stage.descriptor_set_layout);
                stage.descriptor_update_template = stage_builder.CreateTemplate(
                    *stage.descriptor_set_layout, *stage.pipeline_layout, false);
                stage.descriptor_allocator =
                    descriptor_pool.Allocator(*stage.descriptor_set_layout, *stage.build_info);
                stage.pipeline = Timing::Measure(Timing::current, Timing::Phase::NativeCompute, [&] { return device.GetLogical().CreateComputePipeline(
                    {
                        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .stage{
                            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                            .pNext = nullptr,
                            .flags = 0,
                            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                            .module = *stage.module,
                            .pName = "main",
                            .pSpecializationInfo = nullptr,
                        },
                        .layout = *stage.pipeline_layout,
                        .basePipelineHandle = 0,
                        .basePipelineIndex = 0,
                    },
                    *pipeline_cache); });
            }};
            if (xfb) {
                build_compute_stage(xfb->stage);
            }
            if (vtg) {
                for (VtgState::Stage& stage : vtg->stages) {
                    build_compute_stage(stage);
                }
            }
            const VkRenderPass render_pass{render_pass_cache.Get(MakeRenderPassKey(device, key.state))};
            Validate();
            MakePipeline(render_pass);
            if (pipeline_statistics) {
                pipeline_statistics->Collect(*pipeline);
            }

            success = true;
        } catch (const std::exception& exception) {
            LOG_ERROR(Render_Vulkan, "Graphics pipeline {:016x} build failed: {}", key.Hash(),
                      exception.what());
        }
        // Vulkan pipelines own their compiled shaders. These modules are no longer needed
        // once the synchronous vkCreate*Pipelines calls have returned, even with async builds.
        for (vk::ShaderModule& module : spv_modules) {
            module.reset();
        }
        build_stage_infos.reset();
        if (xfb) {
            xfb->stage.module.reset();
            xfb->stage.build_info.reset();
        }
        if (vtg) {
            for (VtgState::Stage& stage : vtg->stages) {
                stage.module.reset();
                stage.build_info.reset();
            }
        }
        VideoCommon::ShaderProfile::Runtime::NativeResult(runtime_event,success);
        {
            std::scoped_lock lock{build_mutex};
            is_built.store(success, std::memory_order_release);
            build_complete.store(true, std::memory_order_release);
        }
        build_condvar.notify_all();
        if (shader_notify) {
            shader_notify->MarkShaderComplete();
        }
    }};
    if (worker_thread) {
        build_queue = worker_thread;
        queued_build = worker_thread->QueueWork(std::move(func), urgent_build);
    } else {
        func();
    }
}

bool GraphicsPipeline::NumericTypesMatch(
    std::span<const VideoCommon::ImageViewInOut> views) const noexcept {
    return !numeric_variants || numeric_variants->Matches(
        [&](uint32_t index, Shader::TextureNumericType expected) noexcept {
            const VideoCommon::ImageViewId id = views[index].id;
            if (id == VideoCommon::NULL_IMAGE_VIEW_ID) {
                return expected;
            }
            return PixelFormatNumericType(texture_cache.GetImageView(id).format);
        });
}

GraphicsPipeline* GraphicsPipeline::ResolveNumericVariant(
    std::span<const VideoCommon::ImageViewInOut> views) {
    if (!numeric_variants->builder) {
        return this;
    }
    return numeric_variants->FindOrBuild(
        [&](uint32_t index, Shader::TextureNumericType expected) noexcept {
            const VideoCommon::ImageViewId id = views[index].id;
            if (id == VideoCommon::NULL_IMAGE_VIEW_ID) {
                return expected;
            }
            return PixelFormatNumericType(texture_cache.GetImageView(id).format);
        },
        [&] { return numeric_variants->builder(key); });
}

void GraphicsPipeline::ForwardDrawState(GraphicsPipeline& target) const noexcept {
    target.SetEngine(maxwell3d, gpu_memory);
    target.SetBlocks(*ir_draw);
    if (vtg) {
        target.SetVtgInstanceCount(vtg->instance_count);
        target.SetVtgIndirect(vtg->indirect, vtg->indirect_instance_mask);
    } else if (xfb) {
        target.SetVtgInstanceCount(xfb->instance_count);
    }
}

GraphicsPipeline* GraphicsPipeline::Configure(bool is_indexed, bool is_indirect) {
    if (numeric_variants && numeric_variants->active) [[unlikely]] {
        GraphicsPipeline* const active = numeric_variants->active;
        ForwardDrawState(*active);
        if (GraphicsPipeline* const result = active->ConfigureSelf(is_indexed, is_indirect, true)) {
            return result;
        }
        numeric_variants->active = nullptr;
    }
    return ConfigureSelf(is_indexed, is_indirect, false);
}

GraphicsPipeline* GraphicsPipeline::ConfigureSelf(bool is_indexed, bool is_indirect,
                                                  bool reject_on_mismatch) {
    if ((device.GetMaxVertexInputAttributes() < Maxwell::NumVertexAttributes ||
         device.GetMaxVertexInputBindings() < Maxwell::NumVertexArrays) &&
        buffer_cache.runtime.SetVertexBindingMap(vertex_input_mapping.bindings)) {
        // A new dense mapping changes host bindings even if the guest buffers stayed the same.
        maxwell3d->dirty.flags[VideoCommon::Dirty::VertexBuffers] = true;
        for (size_t index = 0; index < Maxwell::NumVertexArrays; ++index) {
            maxwell3d->dirty.flags[VideoCommon::Dirty::VertexBuffer0 + index] = true;
        }
    }
    const auto record_deps = [&]() {
        if (ir_draw == nullptr) {
            return;
        }
        const VideoCommon::IR::DepthStencilBlock& ds = *ir_draw->depth_stencil;
        buffer_cache.RecordGraphicsBufferAccesses(is_indexed, is_indirect,
                                                  ir_draw->transform_feedback->enable != 0);
        std::span<const VideoCommon::ImageViewInOut> views;
        bool unknown_views = runtime_image_count != 0;
        if (dependency_cache_hit) {
            views = *dependency_cache_hit;
            unknown_views |= views.empty();
        } else if (draw_cache) {
            views = draw_cache->descriptor_views;
        }
        texture_cache.RecordGraphicsImageAccesses(
            views, ColorWriteMask(), ds.depth_test != 0 || ds.stencil_test != 0,
            ds.depth_write != 0 || ds.stencil_test != 0, unknown_views);
    };
    const bool dep_tracking = buffer_cache.DependenciesEnabled();
    if (dep_tracking) [[unlikely]] {
        dependency_cache_hit = nullptr;
    }
    if (published && published->valid && ConfigurePublished(is_indexed, is_indirect)) {
        if (dep_tracking) [[unlikely]] {
            record_deps();
        }
        return this;
    }
    GraphicsPipeline* const result =
        configure_func(this, is_indexed, is_indirect, reject_on_mismatch);
    if (result == this && dep_tracking) [[unlikely]] {
        record_deps();
    }
    return result;
}

void GraphicsPipeline::EndDraw() noexcept {
    if (published && published->valid) {
        published->bound_record_epoch = scheduler.RecordEpoch();
        published->bound_rt_generation = texture_cache.RenderTargetsGeneration();
    }
}

void GraphicsPipeline::BuildIfQueued() {
    if (build_queue) {
        build_queue->Promote(queued_build);
        // Helping uses the same compiler limit as the background workers.
        build_queue->RunNow(queued_build);
    }
}

// A pipeline can be shared by several keys, so the transition is keyed explicitly.
void GraphicsPipeline::AddTransition(GraphicsPipeline* transition,
                                     const GraphicsPipelineCacheKey& transition_key) {
    transition_sigs.push_back(ShaderSig(transition_key));
    transition_has_cbuf_sizes.push_back(transition_key.HasNonZeroCbufSizes() ? 1U : 0U);
    transition_keys.push_back(transition_key);
    transitions.push_back(transition);
    transition_recipe_prefixes.push_back(0);
}

namespace {
[[nodiscard]] uint64_t QuickSig64(const uint8_t* data, size_t size, uint64_t h) noexcept {
    if (size >= 8) {
        uint64_t a, b, c;
        std::memcpy(&a, data, 8);
        std::memcpy(&b, data + (size >> 1) - 4, 8);
        std::memcpy(&c, data + size - 8, 8);
        h ^= a;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= b;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= c;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    } else if (size >= 4) {
        uint32_t a;
        std::memcpy(&a, data, 4);
        h ^= a;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

/// Tells a stage running as compute where the vertex attributes of the draw are
void DescribeAttributes(const VideoCommon::IR::DrawBlocks& blocks,
                        const std::array<uint32_t, Maxwell::NumVertexArrays>& misalignments,
                        std::array<uint32_t, Shader::VtgDrawInfo::NUM_WORDS>& words) {
    namespace DrawInfo = Shader::VtgDrawInfo;
    const VideoCommon::IR::VertexInputBlock& input{*blocks.vertex_input};
    for (size_t index = 0; index < DrawInfo::NUM_ATTRIBUTES; ++index) {
        const VideoCommon::IR::VertexInputBlock::Attribute& attribute{input.attributes[index]};
        const uint32_t stream{attribute.buffer};
        uint32_t* const attribute_words{&words[DrawInfo::ATTRIBUTES + index * DrawInfo::ATTRIBUTE_WORDS]};
        attribute_words[DrawInfo::ATTRIBUTE_OFFSET] = misalignments[stream] + attribute.offset;
        attribute_words[DrawInfo::ATTRIBUTE_STRIDE] = blocks.vertex_buffers->buffers[stream].stride;
        attribute_words[DrawInfo::ATTRIBUTE_INSTANCED] = (input.instanced_mask >> stream) & 1;
        attribute_words[DrawInfo::ATTRIBUTE_DIVISOR] = input.divisors[stream];
    }
}
} // namespace

uint64_t GraphicsPipeline::BindlessMisses() const noexcept {
    return bindless_heap ? bindless_heap->Misses() : 0;
}

template <typename Spec>
GraphicsPipeline* GraphicsPipeline::ConfigureImpl(bool is_indexed, bool is_indirect,
                                                  bool reject_on_mismatch) {
    // A texture that found no bindless slot read the null one: such a set is resolved again
    const uint64_t bindless_misses = BindlessMisses();
    // Before the draw marks what it writes
    const uint64_t pre_content_signal = buffer_cache.ContentSignal();
    const uint64_t pre_content_version = buffer_cache.ContentVersion();
    DrawCache& cache = EnsureDrawCache();
    boost::container::small_vector<VideoCommon::ImageViewInOut, 8>& views = cache.descriptor_views;
    boost::container::small_vector<VideoCommon::SamplerId, 8>& samplers = cache.descriptor_samplers;
    size_t view_index{};
    size_t sampler_index{};

    texture_cache.SynchronizeGraphicsDescriptors();

    boost::container::small_vector<uint32_t, 8>& sampler_handles = cache.sampler_handles;
    if (num_textures > INLINE_IMAGE_ELEMENTS) {
        if (!sampler_lookup) {
            sampler_lookup = std::make_unique<DrawDescriptorCache<VideoCommon::SamplerId>>();
        }
        sampler_lookup->Reset();
    }
    const bool memoize_samplers = sampler_lookup && sampler_lookup->Enabled();
    const auto lookup_sampler = [&](uint32_t index) {
        return texture_cache.GetGraphicsSamplerId(index);
    };

    buffer_cache.SetUniformBuffersState(enabled_uniform_buffer_masks, &uniform_buffer_sizes);
    if (uses_pointer_windows) {
        UpdatePointerWindows();
    }

    const bool via_header_index{HasLinkedSamplers()};
    size_t attachment_read_slot{};

    const bool use_large_cache = !Spec::has_texture_buffers && !Spec::has_image_buffers &&
                                 !Spec::has_images && views.size() > 64 && !xfb && !vtg &&
                                 image_write_stages == 0 && attachment_read_kinds.empty() &&
                                 !ScaleTrace::Active() && !numeric_variants;
    // Pipelines with large descriptor arrays reuse the descriptors of an earlier draw of the same
    // frame that read the same texture handles, with the same tables, images and render targets.
    if (use_large_cache && !cache.large_cache) {
        cache.large_cache = std::make_unique<DrawCache::LargeCache>();
        DrawCache::LargeCache& lc = *cache.large_cache;
        bool ok = true;
        const auto add_range = [&](size_t stage, uint32_t bank, uint32_t offset, uint32_t byte_size) {
            if (byte_size == 0 || lc.total_bytes + byte_size > DrawCache::LargeCache::MAX_BYTES) {
                ok = false;
                return;
            }
            lc.ranges.push_back({
                .stage = static_cast<uint8_t>(stage),
                .bank = static_cast<uint8_t>(bank),
                .offset = offset,
                .size = byte_size,
                .snapshot_offset = lc.total_bytes,
            });
            lc.total_bytes += byte_size;
        };
        const auto record_source = [&](size_t stage, const auto& source) {
            if constexpr (requires { source.has_index_cbuf; }) {
                if (source.has_index_cbuf) {
                    ok = false;
                    return;
                }
            }
            if constexpr (requires { source.extra_terms; }) {
                if (!source.extra_terms.empty()) {
                    ok = false;
                    return;
                }
            }
            if (source.count == 0) {
                return;
            }
            add_range(stage, source.cbuf_index, source.cbuf_offset,
                      (source.count - 1) * source.stride + sizeof(uint32_t));
            if constexpr (requires { source.has_secondary; }) {
                if (ok && source.has_secondary) {
                    add_range(stage, source.secondary_cbuf_index, source.secondary_cbuf_offset,
                              sizeof(uint32_t));
                }
            }
        };
        for (size_t stage = 0; ok && stage < NUM_STAGES; ++stage) {
            if (!Spec::enabled_stages[stage]) {
                continue;
            }
            for (const Shader::TextureDescriptor& desc : StageInfo(stage).texture_descriptors) {
                if (desc.is_direct) {
                    continue;
                }
                if (desc.sources.empty()) {
                    record_source(stage, desc);
                } else {
                    for (const Shader::TextureHandleSource& source : desc.sources) {
                        record_source(stage, source);
                        if (!ok) {
                            break;
                        }
                    }
                }
                if (!ok) {
                    break;
                }
            }
        }
        lc.supported = ok;
    }
    DrawCache::LargeCache* const large_cache =
        use_large_cache && cache.large_cache->supported ? cache.large_cache.get() : nullptr;

    DrawCache::LargeCacheEntry* large_cache_hit = nullptr;
    uint64_t cur_cbuf_hash = 0xcbf29ce484222325ULL;
    bool cbuf_ranges_valid = false;
    bool updated_render_targets = false;
    if (large_cache) {
        cbuf_ranges_valid = true;
        boost::container::small_vector<const uint8_t*, 8> range_ptrs;
        range_ptrs.reserve(large_cache->ranges.size());
        for (const DrawCache::HandleRange& range : large_cache->ranges) {
            const Tegra::Engines::ConstBufferInfo& cbuf =
                maxwell3d->state.shader_stages[range.stage].const_buffers[range.bank];
            if (!cbuf.enabled || range.offset > cbuf.size || range.size > cbuf.size - range.offset) {
                cbuf_ranges_valid = false;
                break;
            }
            // The hash only filters entries, the bytes are compared in full below
            const uint8_t* guest = gpu_memory->GetSpan(cbuf.address + range.offset, range.size);
            range_ptrs.push_back(guest);
            if (guest) {
                cur_cbuf_hash = QuickSig64(guest, range.size, cur_cbuf_hash);
            }
        }
        if (cbuf_ranges_valid && texture_cache.RuntimeTablesTracked()) {
            // Entries hold views of the tracked tables. Moving or shrinking them retracks
            // and bumps the runtime table epoch, so no entry can hit.
            texture_cache.EnsureRuntimeDescriptorTracking(0, 0);
        }
        if (cbuf_ranges_valid && texture_cache.RuntimeTablesTracked()) {
            // Update the render targets first, so the first draw of a pass can hit
            if (maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets]) {
                texture_cache.UpdateRenderTargets(false);
                updated_render_targets = true;
            }
            const VideoCommon::RenderTargets& cur_rts = texture_cache.CurrentRenderTargets();
            const size_t tracked_tics = texture_cache.RuntimeTrackedTicCount();
            const size_t tracked_tscs = texture_cache.RuntimeTrackedTscCount();
            const uint64_t rt_epoch = texture_cache.RuntimeTableEpoch();
            const uint64_t iv_epoch = texture_cache.ImageViewEpoch();
            const uint64_t f_tick = texture_cache.FrameTick();
            const uint64_t cpu_epoch = texture_cache.CpuModifiedEpoch();
            const uint64_t struct_epoch = texture_cache.ImageStructureEpoch();
            const uint64_t alias_epoch = texture_cache.AliasDirtyEpoch();
            const bool rescaling_active = videoSettings.resolution_info.active;
            for (DrawCache::LargeCacheEntry& entry : large_cache->entries) {
                if (!entry.valid || entry.cbuf_hash != cur_cbuf_hash ||
                    entry.via_header != via_header_index ||
                    entry.rescaling_active != rescaling_active ||
                    entry.max_tic >= tracked_tics || entry.max_tsc >= tracked_tscs ||
                    entry.runtime_table_epoch != rt_epoch || entry.image_view_epoch != iv_epoch ||
                    entry.frame_tick != f_tick || entry.cpu_modified_epoch != cpu_epoch ||
                    entry.structure_epoch != struct_epoch ||
                    entry.alias_dirty_epoch != alias_epoch ||
                    !(entry.render_targets == cur_rts) ||
                    texture_cache.AnyAliasesDirty(entry.aliased_images)) {
                    continue;
                }
                bool bytes_match = true;
                for (size_t ri = 0; ri < large_cache->ranges.size() && bytes_match; ++ri) {
                    const DrawCache::HandleRange& range = large_cache->ranges[ri];
                    const uint8_t* expected = entry.cbuf_bytes.data() + range.snapshot_offset;
                    if (const uint8_t* guest = range_ptrs[ri]) {
                        bytes_match = std::memcmp(guest, expected, range.size) == 0;
                    } else {
                        const Tegra::Engines::ConstBufferInfo& cbuf =
                            maxwell3d->state.shader_stages[range.stage].const_buffers[range.bank];
                        bytes_match = gpu_memory->MatchesBlockUnsafe(cbuf.address + range.offset,
                                                                     {expected, range.size});
                    }
                }
                if (bytes_match) {
                    large_cache_hit = &entry;
                    break;
                }
            }
            if (large_cache_hit && runtime_image_count != 0) {
                const uint64_t view_epoch = texture_cache.ImageViewEpoch();
                const VideoCommon::RuntimeTextureTable& table = texture_cache.PrepareGraphicsTextureTable(
                    runtime_image_count, runtime_sampler_count);
                UpdateRuntimeTextureTable(table);
                if (view_epoch != texture_cache.ImageViewEpoch() ||
                    large_cache_hit->runtime_table_version != runtime_table_version) {
                    large_cache_hit = nullptr;
                }
            }
            if (large_cache_hit) {
                large_cache_hit->lru_use = ++large_cache->lru_clock;
            }
        }
    }

    if (large_cache_hit) {
        if (large_cache->dependency_views) [[unlikely]] {
            const size_t slot = static_cast<size_t>(large_cache_hit - large_cache->entries.data());
            dependency_cache_hit = &(*large_cache->dependency_views)[slot];
        }
        const auto bind_storage{[&](size_t stage) LAMBDA_FORCEINLINE {
            if constexpr (Spec::has_storage_buffers) {
                BindStorageBuffers(stage);
            } else {
                buffer_cache.UnbindGraphicsStorageBuffers(stage);
            }
        }};
        if constexpr (Spec::enabled_stages[0]) bind_storage(0);
        if constexpr (Spec::enabled_stages[1]) bind_storage(1);
        if constexpr (Spec::enabled_stages[2]) bind_storage(2);
        if constexpr (Spec::enabled_stages[3]) bind_storage(3);
        if constexpr (Spec::enabled_stages[4]) bind_storage(4);
    } else {
    const auto config_stage{[&](size_t stage) LAMBDA_FORCEINLINE {
        const CompactStageInfo& info{StageInfo(stage)};
        if constexpr (Spec::has_storage_buffers) {
            BindStorageBuffers(stage);
        } else {
            buffer_cache.UnbindGraphicsStorageBuffers(stage);
        }
        StageHandleReader handles{*gpu_memory, buffer_cache, stage,
                                  maxwell3d->state.shader_stages[stage].const_buffers,
                                  via_header_index};
        const auto add_image{[&](const auto& desc, bool blacklist) LAMBDA_FORCEINLINE {
            handles.ForEach(desc, [&](std::pair<uint32_t, uint32_t> handle) {
                views[view_index++] = {
                    .index = handle.first,
                    .blacklist = blacklist,
                    .id = {},
                };
            });
        }};
        if constexpr (Spec::has_texture_buffers) {
            for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
                if (desc.sources.empty())
                    add_image(desc, false);
                else
                    for (const Shader::TextureHandleSource & source : desc.sources)
                        add_image(source, false);
            }
        }
        if constexpr (Spec::has_image_buffers) {
            for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
                add_image(desc, false);
            }
        }
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (desc.is_direct) {
                if (runtime_image_count != 0) {
                    continue;
                }
                // The shader indexes the texture table itself
                for (uint32_t index = 0; index < desc.count; ++index) {
                    views[view_index++] = {.index = index, .is_table = true};
                }
                continue;
            }
            if (stage == NUM_STAGES - 1 && !attachment_read_kinds.empty() &&
                desc.pixel_local_read != Shader::PixelLocalRead::None) {
                attachment_read_views[attachment_read_slot++] = view_index;
            }
            const auto add_texture = [&](const auto & source) {
                handles.ForEach(source, [&](std::pair<uint32_t, uint32_t> handle) {
                    views[view_index++] = {.index = handle.first,
                                           .dimensions_only = desc.dimensions_only,
                                           .uses_dimensions_storage = UsesDimensionsStorage(desc, stage == 0)};
                    sampler_handles[sampler_index++] = handle.second;
                });
            };
            if (desc.sources.empty())
                add_texture(desc);
            else
                for (const Shader::TextureHandleSource & source : desc.sources)
                    add_texture(source);
        }
        if constexpr (Spec::has_images)
        {
            for (const Shader::ImageDescriptor & desc : info.image_descriptors)
            {
                add_image(desc, desc.is_written);
            }
        }
    }};
    if constexpr (Spec::enabled_stages[0]) {
        config_stage(0);
    }
    if constexpr (Spec::enabled_stages[1]) {
        config_stage(1);
    }
    if constexpr (Spec::enabled_stages[2]) {
        config_stage(2);
    }
    if constexpr (Spec::enabled_stages[3]) {
        config_stage(3);
    }
    if constexpr (Spec::enabled_stages[4]) {
        config_stage(4);
    }
    ASSERT(view_index == views.size());
    ASSERT(sampler_index == samplers.size());
    // With the same handles and view_binding signal, the previous draw's views and samplers are
    // still resolved; if only view_content changed, prepare them without re-reading tables.
    const bool tables_tracked = texture_cache.GraphicsTablesTracked();
    const uint64_t cur_view_binding = texture_cache.ViewBindingSignal();
    const uint64_t cur_view_content = texture_cache.ViewContentSignal();
    bool reuse_descriptors = tables_tracked && cur_view_binding == cached_view_binding &&
                             cache.cached_view_indices.size() == views.size() &&
                             cache.cached_sampler_handles.size() == samplers.size();
    for (size_t i = 0; reuse_descriptors && i < views.size(); ++i) {
        reuse_descriptors = views[i].index == cache.cached_view_indices[i];
    }
    for (size_t i = 0; reuse_descriptors && i < samplers.size(); ++i) {
        reuse_descriptors = sampler_handles[i] == cache.cached_sampler_handles[i];
    }
    if (reuse_descriptors) {
        for (size_t i = 0; i < views.size(); ++i) {
            views[i].id = cache.cached_view_ids[i];
        }
        if (cur_view_content != cached_view_content) {
            texture_cache.PrepareImageViewsForSample(
                std::span(views.data(), views.size()),
                maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets]);
            if (texture_cache.ViewBindingSignal() != cur_view_binding) {
                reuse_descriptors = false;
            } else {
                cached_view_content = cur_view_content;
            }
        }
    }
    if (reuse_descriptors) {
        if constexpr (Spec::has_images) {
            texture_cache.ResetBlacklistedScaleRatings(std::span(views.data(), views.size()));
        }
        std::ranges::copy(cache.cached_samplers, samplers.begin());
    } else {
        for (size_t i = 0; i < samplers.size(); ++i) {
            samplers[i] = memoize_samplers ? sampler_lookup->Get(sampler_handles[i], lookup_sampler)
                                           : lookup_sampler(sampler_handles[i]);
        }
        texture_cache.FillGraphicsImageViews<Spec::has_images>(std::span(views.data(), views.size()));
        cache.cached_view_indices.resize(views.size());
        cache.cached_view_ids.resize(views.size());
        for (size_t i = 0; i < views.size(); ++i) {
            cache.cached_view_indices[i] = views[i].index;
            cache.cached_view_ids[i] = views[i].id;
        }
        cache.cached_sampler_handles.assign(sampler_handles.begin(), sampler_handles.end());
        cache.cached_samplers.assign(samplers.begin(), samplers.end());
        cached_view_binding = texture_cache.ViewBindingSignal();
        cached_view_content = texture_cache.ViewContentSignal();
    }
    const bool resolve_targets = !attachment_read_kinds.empty() || has_dimensions_queries;
    if (resolve_targets || runtime_image_count != 0) {
        constexpr uint32_t max_resolve_attempts = 4;
        bool settled = false;
        for (uint32_t attempt = 0; attempt < max_resolve_attempts; ++attempt) {
            const uint64_t view_epoch = texture_cache.ImageViewEpoch();
            if (resolve_targets) {
                texture_cache.UpdateRenderTargets(false);
                updated_render_targets = true;
            }
            const VideoCommon::RuntimeTextureTable* table{};
            if (runtime_image_count != 0) {
                table = &texture_cache.PrepareGraphicsTextureTable(runtime_image_count,
                                                                   runtime_sampler_count);
            }
            if (views.empty() || view_epoch == texture_cache.ImageViewEpoch()) {
                if (table != nullptr) {
                    UpdateRuntimeTextureTable(*table);
                }
                settled = true;
                break;
            }
            // Scaling an attachment or resolving a table can retire regular views.
            texture_cache.FillGraphicsImageViews<Spec::has_images>(views);
            cached_view_binding = 0;
        }
        if (!settled) [[unlikely]] {
            // A depth or scaled target scales every target up, and a written view of one scales
            // it back down, so the targets and the views can retire each other forever. Settle
            // the views and the table without the targets, as compute does, and bind the targets
            // after the descriptors like draws that read no attachment.
            updated_render_targets = false;
            for (;;) {
                const uint64_t view_epoch = texture_cache.ImageViewEpoch();
                const VideoCommon::RuntimeTextureTable* table{};
                if (runtime_image_count != 0) {
                    table = &texture_cache.PrepareGraphicsTextureTable(runtime_image_count,
                                                                       runtime_sampler_count);
                }
                if (views.empty() || view_epoch == texture_cache.ImageViewEpoch()) {
                    if (table != nullptr) {
                        UpdateRuntimeTextureTable(*table);
                    }
                    break;
                }
                texture_cache.FillGraphicsImageViews<Spec::has_images>(views);
            }
        }
    }
    if (numeric_variants) [[unlikely]] {
        // The binding is cleared when the views were resolved again after the cached ones
        if (!reuse_descriptors || cached_view_binding == 0 ||
            !numeric_variants->verified_cached_views) {
            if (!NumericTypesMatch(views)) {
                numeric_variants->verified_cached_views = false;
                if (reject_on_mismatch) {
                    return nullptr;
                }
                if (!numeric_variants->is_variant) {
                    GraphicsPipeline* const variant = ResolveNumericVariant(views);
                    if (!variant || variant->IsFailed()) {
                        return nullptr;
                    }
                    if (variant != this) {
                        // A variant built from newer handles is not the one to try first
                        numeric_variants->active = variant->NumericTypesMatch(views) ? variant : nullptr;
                        ForwardDrawState(*variant);
                        return variant->ConfigureSelf(is_indexed, is_indirect, false);
                    }
                }
            } else {
                numeric_variants->verified_cached_views = cached_view_binding != 0;
            }
        }
    }
    }
    if (!attachment_read_kinds.empty()) {
        attachment_reads = SelectAttachmentReads(std::span(views.data(), views.size()));
    }

    const VideoCommon::ImageViewInOut* texture_buffer_it{views.data()};
    const auto bind_stage_buffers = [&](size_t stage) LAMBDA_FORCEINLINE {
        if constexpr (Spec::has_texture_buffers || Spec::has_image_buffers) {
            BindTextureBuffers(stage, texture_buffer_it);
        } else {
            buffer_cache.UnbindGraphicsTextureBuffers(stage);
        }
    };
    if constexpr (Spec::enabled_stages[0]) {
        bind_stage_buffers(0);
    }
    if constexpr (Spec::enabled_stages[1]) {
        bind_stage_buffers(1);
    }
    if constexpr (Spec::enabled_stages[2]) {
        bind_stage_buffers(2);
    }
    if constexpr (Spec::enabled_stages[3]) {
        bind_stage_buffers(3);
    }
    if constexpr (Spec::enabled_stages[4]) {
        bind_stage_buffers(4);
    }

    buffer_cache.UpdateGraphicsBuffers(is_indexed);
    buffer_cache.SetGraphicsStateOwner(this);
    buffer_cache.BindHostGeometryBuffers(is_indexed);
    if (xfb) {
        ConfigureTransformFeedback(is_indexed);
    }

    guest_descriptor_queue.Acquire(num_descriptor_entries);
    texture_table_scratch.clear();
    std::span<uint32_t> bindless_words{pointer_windows.words};

    RescalingPushConstant rescaling;
    RenderAreaPushConstant render_area;
    const VideoCommon::SamplerId* samplers_it{samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{views.data()};
    std::span<const uint8_t> cached_table_scales{runtime_table_scales};
    std::array<std::pair<uint32_t, uint32_t>, NUM_STAGES> miss_stage_slices{};
    const auto prepare_stage{[&](size_t stage) LAMBDA_FORCEINLINE {
        uniform_entries[stage] = static_cast<uint32_t>(guest_descriptor_queue.Entries().size());
        buffer_cache.BindHostStageBuffers(stage);
        image_entries[stage] = static_cast<uint32_t>(guest_descriptor_queue.Entries().size());
        const CompactStageInfo& info{StageInfo(stage)};
        if (large_cache_hit) {
            guest_descriptor_queue.AddEntries(large_cache_hit->stage_entries[stage]);
        } else {
            PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling,
                                 samplers_it, views_it, &texture_table_scratch,
                                 runtime_image_count != 0 ? &cached_table_scales : nullptr,
                                 bindless_heap, &bindless_words, stage == 0);
            if (use_large_cache) {
                const uint32_t end = static_cast<uint32_t>(guest_descriptor_queue.Entries().size());
                miss_stage_slices[stage] = {image_entries[stage], end - image_entries[stage]};
            }
        }
        image_entries_end[stage] = static_cast<uint32_t>(guest_descriptor_queue.Entries().size());
        if (info.uses_render_area) {
            render_area.uses_render_area = true;
            const VkExtent2D extent{GuestRenderArea()};
            render_area.words = {static_cast<float>(extent.width),
                                 static_cast<float>(extent.height)};
        }
    }};
    if constexpr (Spec::enabled_stages[0]) {
        prepare_stage(0);
    }
    if constexpr (Spec::enabled_stages[1]) {
        prepare_stage(1);
    }
    if constexpr (Spec::enabled_stages[2]) {
        prepare_stage(2);
    }
    if constexpr (Spec::enabled_stages[3]) {
        prepare_stage(3);
    }
    if constexpr (Spec::enabled_stages[4]) {
        prepare_stage(4);
        PushInputAttachments();
    }
    const uint64_t pre_rt_view_content = texture_cache.ViewContentSignal();
    if (!updated_render_targets) {
        texture_cache.UpdateRenderTargets(false);
    }
    if (large_cache_hit) {
        rescaling = RescalingPushConstant(large_cache_hit->rescaling);
        if (uses_texture_table && runtime_image_count == 0) {
            texture_table_scratch = large_cache_hit->texture_table;
        }
    } else if (large_cache && cbuf_ranges_valid) {
        // Pick an invalid slot or the least-recently-used slot.
        DrawCache::LargeCacheEntry* victim = &large_cache->entries[0];
        for (DrawCache::LargeCacheEntry& entry : large_cache->entries) {
            if (!entry.valid) {
                victim = &entry;
                break;
            }
            if (entry.lru_use < victim->lru_use) {
                victim = &entry;
            }
        }
        uint32_t max_tic = 0;
        uint32_t max_tsc = 0;
        texture_cache.CollectBoundRenderTargetViews(views, victim->rt_views, max_tic);
        texture_cache.CollectAliasedViewImages(views, victim->aliased_images);
        for (const uint32_t h : sampler_handles) {
            max_tsc = std::max(max_tsc, h);
        }
        texture_cache.EnsureRuntimeDescriptorTracking(static_cast<size_t>(max_tic) + 1,
                                                      static_cast<size_t>(max_tsc) + 1);
        if (texture_cache.RuntimeTablesTracked() &&
            max_tic < texture_cache.RuntimeTrackedTicCount() &&
            max_tsc < texture_cache.RuntimeTrackedTscCount()) {
            if (buffer_cache.DependenciesEnabled()) [[unlikely]] {
                if (!large_cache->dependency_views) {
                    large_cache->dependency_views = std::make_unique<DrawCache::LargeCache::DependencyViews>();
                }
                const size_t slot = static_cast<size_t>(victim - large_cache->entries.data());
                (*large_cache->dependency_views)[slot].assign(views.begin(), views.end());
            } else if (large_cache->dependency_views) {
                large_cache->dependency_views.reset();
            }
            victim->cbuf_bytes.resize(large_cache->total_bytes);
            for (const DrawCache::HandleRange& range : large_cache->ranges) {
                const Tegra::Engines::ConstBufferInfo& cbuf =
                    maxwell3d->state.shader_stages[range.stage].const_buffers[range.bank];
                gpu_memory->ReadBlockUnsafe(cbuf.address + range.offset,
                                            victim->cbuf_bytes.data() + range.snapshot_offset,
                                            range.size);
            }
            const std::span<const DescriptorUpdateEntry> all = guest_descriptor_queue.Entries();
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                const auto [off, cnt] = miss_stage_slices[stage];
                if (cnt != 0) {
                    const std::span<const DescriptorUpdateEntry> slice = all.subspan(off, cnt);
                    victim->stage_entries[stage].assign(slice.begin(), slice.end());
                } else {
                    victim->stage_entries[stage].clear();
                }
            }
            victim->cbuf_hash = cur_cbuf_hash;
            victim->via_header = via_header_index;
            victim->rescaling_active = videoSettings.resolution_info.active;
            victim->runtime_table_epoch = texture_cache.RuntimeTableEpoch();
            victim->image_view_epoch = texture_cache.ImageViewEpoch();
            victim->frame_tick = texture_cache.FrameTick();
            victim->cpu_modified_epoch = texture_cache.CpuModifiedEpoch();
            victim->structure_epoch = texture_cache.ImageStructureEpoch();
            victim->alias_dirty_epoch = texture_cache.AliasDirtyEpoch();
            victim->runtime_table_version = runtime_table_version;
            victim->max_tic = max_tic;
            victim->max_tsc = max_tsc;
            victim->rescaling = rescaling.Data();
            victim->render_targets = texture_cache.CurrentRenderTargets();
            if (uses_texture_table && runtime_image_count == 0) {
                victim->texture_table = texture_table_scratch;
            }
            victim->lru_use = ++large_cache->lru_clock;
            victim->valid = true;
        } else {
            victim->valid = false;
        }
    }
    if (ScaleTrace::Active())
    {
        std::ofstream & log = ScaleTrace::output;
        const Framebuffer * fb = texture_cache.GetFramebuffer();
        const VkExtent2D extent = fb->RenderArea();
        log << "DRAW " << std::dec << ++ScaleTrace::draw << " frame=" << (2 - ScaleTrace::remaining)
            << " frag=" << std::hex << key.unique_hashes[5] << " pipeline=" << key.Hash()
            << std::dec << " extent=" << extent.width << 'x' << extent.height
            << " scaled=" << fb->IsRescaled() << " depth=" << (ir_draw->depth_stencil->depth_test != 0)
            << '\n';
        const std::array<VkImage, 9> images = fb->Images();
        for (uint32_t i = 0; i < fb->NumImages(); ++i)
            log << " RT " << i << ' ' << images[i] << '\n';
        for (size_t i = 0; i < views.size(); ++i)
        {
            ImageView & view = texture_cache.GetImageView(views[i].id);
            log << " TEX " << i << ' ' << view.ImageHandle() << " guest=" << std::hex << view.GpuAddr()
                << std::dec << " size=" << view.size.width << 'x' << view.size.height
                << " scaled=" << view.IsRescaled() << '\n';
        }
    }
    if (!large_cache_hit) {
        texture_cache.CheckFeedbackLoop(views);
    } else if (!large_cache_hit->rt_views.empty()) {
        texture_cache.CheckFeedbackLoop(large_cache_hit->rt_views);
    }
    if (ScaleTrace::Active() && ScaleTrace::capture_fragment &&
        key.unique_hashes[5] == ScaleTrace::capture_fragment && ImageWriteStages() == 0) {
        ScaleTrace::capture_inputs.clear();
        for (unsigned slot = 0; slot < views.size(); ++slot) {
            ImageView& view = texture_cache.GetImageView(views[slot].id);
            if (!view.ImageHandle() || view.Samples() != VK_SAMPLE_COUNT_1_BIT ||
                VideoCore::Surface::GetFormatType(view.format) != VideoCore::Surface::SurfaceType::ColorTexture ||
                VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                continue;
            }
            if (const VkImageView handle = view.Handle(Shader::TextureType::Color2D)) {
                ScaleTrace::capture_inputs.push_back({slot, view.ImageHandle(), handle});
            }
        }
        ScaleTrace::capture_pending = true;
    }
    ConfigureDraw(rescaling, render_area);

    // Only a view_binding change (image created, deleted, or rescaled by the RT lookup)
    // invalidates the resolved Vulkan image views; marking an aliased RT dirty only bumps
    // view_content, which the next draw handles via PrepareImageViewsForSample.
    if (CanPublish() && !large_cache_hit &&
        texture_cache.ViewBindingSignal() == cached_view_binding &&
        BindlessMisses() == bindless_misses) {
        PublishBindings(rescaling.Data(), pre_rt_view_content, pre_content_signal,
                        pre_content_version);
    } else {
        UnpublishBindings();
    }
    return this;
}

void GraphicsPipeline::BindStorageBuffers(size_t stage) {
    buffer_cache.UnbindGraphicsStorageBuffers(stage);
    size_t ssbo_index{};
    for (const Shader::StorageBufferDescriptor& desc : StageInfo(stage).storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        if (desc.is_pointer_window) {
            // UpdatePointerWindows checked the range, so every stage binds what the push
            // constants describe; an unused window is a null binding searched with a zero size
            const VideoCommon::PointerWindowRange& window{pointer_windows.ranges[desc.cbuf_offset]};
            const auto [bound_addr, bound_size] = buffer_cache.BindGraphicsStorageBufferRange(
                stage, ssbo_index, window.gpu_addr, window.size, desc.is_written && window.size != 0);
            if (bound_size != window.size) {
                // The mapping changed under the window: the shader must not search a null buffer
                pointer_windows.words[desc.cbuf_offset * Shader::Backend::SPIRV::NUM_POINTER_WINDOW_WORDS + 2] = 0;
            }
        } else {
            buffer_cache.BindGraphicsStorageBuffer(stage, ssbo_index, desc.cbuf_index,
                                                   desc.cbuf_offset, desc.is_written,
                                                   desc.untracked_writes_only, desc.indirect_offset);
        }
        ++ssbo_index;
    }
}

void GraphicsPipeline::UpdatePointerWindows() {
    VideoCommon::PointerWindowBuilder::StageTables tables{};
    for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
        tables[stage] = StageInfo(stage).pointer_table_descriptors;
    }
    pointer_window_builder.Build(*gpu_memory, *maxwell3d, tables,
                                 static_cast<uint32_t>(buffer_cache.runtime.GetStorageBufferAlignment()),
                                 pointer_windows);
}

void GraphicsPipeline::BindTextureBuffers(size_t stage,
                                          const VideoCommon::ImageViewInOut*& views_it) {
    buffer_cache.UnbindGraphicsTextureBuffers(stage);
    size_t index{};
    const auto add_buffer{[&](const auto& desc) {
        constexpr bool is_image = std::is_same_v<decltype(desc), const ImageBufferDescriptor&>;
        for (uint32_t i = 0; i < desc.count; ++i) {
            ImageView& image_view{texture_cache.GetImageView(views_it->id)};
            VideoCore::Surface::PixelFormat format{image_view.format};
            bool is_written{false};
            if constexpr (is_image) {
                is_written = desc.is_written;
                if (desc.is_integer) {
                    format = VideoCore::Surface::UnsignedFormat32(format);
                }
            }
            buffer_cache.BindGraphicsTextureBuffer(stage, index, image_view.GpuAddr(),
                                                   image_view.BufferSize(), format, is_written);
            ++index;
            ++views_it;
        }
    }};
    const CompactStageInfo& info{StageInfo(stage)};
    for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
        add_buffer(desc);
    }
    for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        add_buffer(desc);
    }
    if (runtime_image_count != 0) {
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (!desc.is_direct) {
                views_it += desc.count;
            }
        }
    } else {
        views_it += Shader::NumDescriptors(info.texture_descriptors);
    }
    views_it += Shader::NumDescriptors(info.image_descriptors);
}

VideoCommon::Bindings::Stamp GraphicsPipeline::CurrentStamp() const {
    return VideoCommon::Bindings::Stamp{
        .channel = maxwell3d,
        .undeclared = maxwell3d->UndeclaredEffects(),
        .mapping = gpu_memory->MappingGeneration(),
        .buffer_binding = buffer_cache.BindingSignal(),
        .buffer_content = buffer_cache.ContentSignal(),
        .engine_write = buffer_cache.EngineWriteSignal(),
        .view_binding =
            texture_cache.GraphicsTablesTracked() ? texture_cache.ViewBindingSignal() : 0,
        .view_content = texture_cache.ViewContentSignal(),
        .tick = scheduler.CurrentTick(),
        .guest_sync = buffer_cache.GuestSyncSignal(),
        .linked_samplers = HasLinkedSamplers(),
    };
}

void GraphicsPipeline::InitBindlessNullDescriptors() {
    static constexpr std::array<Shader::TextureType, BindlessHeap::NUM_IMAGE_KINDS> kind_types{
        Shader::TextureType::Color1D,      Shader::TextureType::ColorArray1D,
        Shader::TextureType::Color2D,      Shader::TextureType::ColorArray2D,
        Shader::TextureType::Color3D,      Shader::TextureType::ColorCube,
        Shader::TextureType::ColorArrayCube, Shader::TextureType::Color2D,
        Shader::TextureType::ColorArray2D,
    };
    const ImageView& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    std::array<VkImageView, BindlessHeap::NUM_IMAGE_KINDS> views{};
    for (uint32_t kind = 0; kind < BindlessHeap::NUM_IMAGE_KINDS; ++kind) {
        const bool multisample =
            kind >= static_cast<uint32_t>(VideoCommon::Bindless::ImageKind::e2DMultisample);
        // The placeholder views are single-sampled: multisampled arrays need null descriptors
        views[kind] = multisample ? VK_NULL_HANDLE : null_view.Handle(kind_types[kind]);
    }
    const VkSampler sampler = texture_cache.GetSampler(VideoCommon::NULL_SAMPLER_ID).Handle();
    bindless_heap->SetNullDescriptors(views, sampler);
}

bool GraphicsPipeline::CanPublish() const noexcept {
    // Draws that write memory, read their attachments or index texture tables resolve each time.
    // A draw from published bindings may bind no pipeline: it must be built.
    return has_stable_bindings && attachment_read_kinds.empty() && !ScaleTrace::Active() &&
           IsBuilt();
}

void GraphicsPipeline::PublishBindings(
    const std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>& rescaling,
    uint64_t resolved_view_content, uint64_t pre_content_signal, uint64_t pre_content_version) {
    if (!published) {
        published = std::make_unique<PublishedBindings>();
    }
    PublishedBindings& pub = *published;
    const std::span<const DescriptorUpdateEntry> entries = guest_descriptor_queue.Entries();
    pub.entries.assign(entries.begin(), entries.end());
    watched_slots.SetUniformEntryOffsets(uniform_entries);
    pub.stamp = CurrentStamp();
    pub.stamp.view_content = resolved_view_content;
    pub.uniforms.Take(
        watched_slots, maxwell3d->UniformSignals(), pub.stamp.mapping,
        [&](size_t stage, uint32_t slot) noexcept {
            const Tegra::Engines::ConstBufferInfo& cb =
                maxwell3d->state.shader_stages[stage].const_buffers[slot];
            return buffer_cache.UniformBufferDeviceRange(stage, slot, cb.enabled, cb.size);
        },
        [&](size_t stage, uint32_t slot, DAddr begin, DAddr end) noexcept {
            return buffer_cache.WatchedUniformBuffer(stage, slot, begin, end);
        });
    // Refresh all uniforms once per submission tick so MarkUsage/TouchBuffer/HoldInPlaceRead stay
    // current while filtering unrelated buffer_content writes per-buffer within the tick.
    pub.streamed_uniform_mask = ~uint64_t{0};
    // Only GPU writes raise the signal while a draw binds: uploads bring guest bytes, which a
    // copy already has. The draw bound every uniform.
    if (buffer_cache.ContentSignal() != pre_content_signal &&
        ExpireWrittenEphemeralUniforms(pre_content_version, ~uint64_t{0})) [[unlikely]] {
        pub.stamp.buffer_content = pre_content_signal;
    }
    pub.rescaling = rescaling;
    pub.bound_record_epoch = 0;
    pub.alias_sync_count = texture_cache.AliasSyncCount();
    pub.read_only_buffers_valid = false;
    pub.valid = true;
}

bool GraphicsPipeline::ExpireWrittenEphemeralUniforms(uint64_t pre_content_version,
                                                      uint64_t rebound) noexcept {
    PublishedBindings& pub = *published;
    const size_t count = std::min(watched_slots.slots.size(), pub.uniforms.slots.size());
    bool expired = false;
    for (size_t i = 0; i < count; ++i) {
        const VideoCommon::Bindings::WatchedSlot w = watched_slots.slots[i];
        if ((w.flags & VideoCommon::Bindings::WatchedSlot::FLAG_UNIFORM) == 0 ||
            !buffer_cache.UniformContentChangedSince(w.stage, w.slot, pre_content_version)) {
            continue;
        }
        // The last bind of the slot is this draw's when it bound it again; an earlier draw's
        // bind is not known and counts as a copy
        if (i < 64 && ((rebound >> i) & 1) != 0 &&
            !buffer_cache.IsUniformEphemeral(w.stage, w.slot)) {
            continue;
        }
        // Write versions only grow: the next draw finds this one changed and binds the slot
        --pub.uniforms.slots[i].write_version;
        expired = true;
    }
    return expired;
}

void GraphicsPipeline::PushInputAttachments() {
    for (uint32_t mask = StageInfo(NUM_STAGES - 1).input_attachment_mask; mask != 0; mask &= mask - 1) {
        const VideoCommon::ImageViewId id{
            texture_cache.ColorBufferViewId(static_cast<size_t>(std::countr_zero(mask)))};
        const ImageView& image_view{texture_cache.GetImageView(id)};
        guest_descriptor_queue.AddImage(id ? image_view.RenderTarget()
                                           : image_view.Handle(Shader::TextureType::Color2D));
    }
}

bool GraphicsPipeline::ConfigurePublished(bool is_indexed, bool is_indirect) {
    if (!CanPublish()) {
        return false;
    }
    // A vertex size query may need a substitute view only while its image is bound.
    if (has_dimensions_queries &&
        (maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets] ||
         published->bound_rt_generation != texture_cache.RenderTargetsGeneration())) {
        return false;
    }
    // Moved or resized descriptor tables raise the view binding signal
    texture_cache.SynchronizeGraphicsDescriptors();
    if (runtime_image_count != 0) {
        const uint64_t view_epoch = texture_cache.ImageViewEpoch();
        const VideoCommon::RuntimeTextureTable& table =
            texture_cache.PrepareGraphicsTextureTable(runtime_image_count, runtime_sampler_count);
        if ((!runtime_texture_set && !texture_table_data) ||
            table.version != runtime_table_version ||
            view_epoch != texture_cache.ImageViewEpoch()) {
            return false;
        }
    }
    PublishedBindings& pub = *published;
    const uint64_t bindless_misses = BindlessMisses();
    const VideoCommon::Bindings::Stamp now = CurrentStamp();
    const uint64_t pre_content_version = buffer_cache.ContentVersion();
    VideoCommon::Bindings::Changes changes = VideoCommon::Bindings::CompareWatched(
        pub.stamp, pub.uniforms, now, maxwell3d->UniformSignals(), watched_slots,
        pub.streamed_uniform_mask,
        [&](uint32_t buffer_index, DAddr begin, DAddr end) noexcept {
            return buffer_cache.WatchedWriteVersion(buffer_index, begin, end);
        },
        [&](DAddr begin, DAddr end) noexcept {
            return buffer_cache.HasUnreportedCpuWrites(begin, end);
        });
    if (changes.replace_all) {
        return false;
    }
    DrawCache& cache = EnsureDrawCache();
    const bool had_view_content_change = changes.prepare_views;
    if (changes.prepare_views && !changes.textures) {
        texture_cache.PrepareImageViewsForSample(
            std::span(cache.descriptor_views.data(), cache.descriptor_views.size()));
        if (texture_cache.ViewBindingSignal() != now.view_binding) {
            return false;
        }
        changes.prepare_views = false;
    }
    // Storage buffers are resolved again from their descriptors: the draw skips recording only
    // when they resolve to the ranges of the last one and nothing wrote them since
    // A clear may have looked up other targets: the render area, rescaling and input attachments
    // of the set would be stale
    const bool still_bound = pub.bound_record_epoch != 0 &&
                             pub.bound_record_epoch == scheduler.RecordEpoch() &&
                             !maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets] &&
                             pub.bound_rt_generation == texture_cache.RenderTargetsGeneration();
    const bool unchanged = changes.None() && still_bound;
    if (unchanged && (binds_only_uniform_buffers || ReuseReadOnlyBuffers(now.tick))) {
        // Nothing was recorded since the last draw of the set: its pipeline, descriptor set and
        // push constants are still bound. Only the draw range changes.
        buffer_cache.UpdateGeometryBuffers(is_indexed, is_indirect, captures_outputs);
        if (buffer_cache.BindingSignal() != now.buffer_binding) {
            return false;
        }
        buffer_cache.BindHostGeometryBuffers(is_indexed);
        const uint64_t pre_rt_view_content = texture_cache.ViewContentSignal();
        if (had_view_content_change && !texture_cache.AreRenderTargetsClean()) {
            texture_cache.UpdateRenderTargets(false);
            if (texture_cache.ViewBindingSignal() != now.view_binding) {
                return false;
            }
        } else {
            texture_cache.MarkRenderTargetsModified();
        }
        texture_cache.CheckFeedbackLoop(cache.descriptor_views);
        // A feedback loop barrier or an 8-bit index conversion ends the render pass
        RequestRenderPass();
        // Buffer uploads or an alias copy may have invalidated all graphics state
        if (!scheduler.IsGraphicsPipelineBound(this)) {
            return false;
        }
        if (dynamic_topology) {
            // List and strip draws share the pipeline and its bindings
            const VkPrimitiveTopology topology{MaxwellToVK::PrimitiveTopology(device, DrawTopology())};
            if (topology != bound_topology) {
                bound_topology = topology;
                scheduler.Record([topology](vk::CommandBuffer cmdbuf) {
                    cmdbuf.SetPrimitiveTopologyEXT(topology);
                });
            }
        }
        pub.stamp = now;
        pub.stamp.view_content = pre_rt_view_content;
        maxwell3d->UniformSignals().ObserveWrites();
        pub.uniforms.bind_epoch = maxwell3d->UniformSignals().BindEpoch();
        pub.uniforms.write_seq = maxwell3d->UniformSignals().WriteSeq();
        return true;
    }

    // The binding state of the buffer cache is still this pipeline's unless another draw set it
    const bool owns_buffer_state =
        binds_only_uniform_buffers && buffer_cache.IsGraphicsStateOwner(this);
    if (!owns_buffer_state) {
        buffer_cache.SetUniformBuffersState(enabled_uniform_buffer_masks, &uniform_buffer_sizes);
    }
    bool push_images = false;
    if (changes.textures) {
        const bool prepare_all = changes.view_binding || had_view_content_change;
        const TextureRefresh refresh = RefreshTextures(prepare_all, changes.view_binding);
        if (refresh == TextureRefresh::Failed) {
            return false;
        }
        if ((refresh == TextureRefresh::Changed || changes.view_binding) && numeric_variants)
            [[unlikely]] {
            if (!NumericTypesMatch(cache.descriptor_views)) {
                numeric_variants->verified_cached_views = false;
                UnpublishBindings();
                return false;
            }
            numeric_variants->verified_cached_views = true;
        }
        // The same view may have another host handle, after a rescale
        push_images = refresh == TextureRefresh::Changed || changes.view_binding;
    }
    if (owns_buffer_state) {
        buffer_cache.UpdateGeometryBuffers(is_indexed, is_indirect, captures_outputs);
        for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
            const size_t stage = static_cast<size_t>(std::countr_zero(mask));
            if (changes.uniforms[stage] != 0) {
                buffer_cache.UpdateUniformBuffersMask(stage, changes.uniforms[stage]);
            }
        }
    } else {
        // Storage and texture buffers are resolved at each draw
        if (uses_pointer_windows) {
            UpdatePointerWindows();
        }
        const VideoCommon::ImageViewInOut* texture_buffer_it{cache.descriptor_views.data()};
        for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
            const size_t stage = static_cast<size_t>(std::countr_zero(mask));
            BindStorageBuffers(stage);
            BindTextureBuffers(stage, texture_buffer_it);
        }
        buffer_cache.UpdateGraphicsBuffers(is_indexed);
        buffer_cache.SetGraphicsStateOwner(this);
    }
    if (buffer_cache.BindingSignal() != now.buffer_binding) {
        // A buffer the set binds may be gone
        return false;
    }
    buffer_cache.BindHostGeometryBuffers(is_indexed);

    const boost::container::small_vector<DescriptorUpdateEntry, 32>& entries = pub.entries;
    RescalingPushConstant rescaling;
    RenderAreaPushConstant render_area;
    VkDescriptorUpdateTemplate single_uniform{};
    const VideoCommon::Bindings::UniformSignals& usig = maxwell3d->UniformSignals();
    const size_t slot_count = watched_slots.slots.size();
    const bool incremental = slot_count <= 64 && pub.uniforms.source == &usig &&
                             pub.uniforms.slots.size() == slot_count;
    if (still_bound && owns_buffer_state && !push_images && incremental &&
        std::has_single_bit(changes.updated_uniform_slots_mask) && !uniform_templates.empty() &&
        !had_view_content_change && pub.alias_sync_count == texture_cache.AliasSyncCount() &&
        (!dynamic_topology || MaxwellToVK::PrimitiveTopology(device, DrawTopology()) == bound_topology)) {
        const VideoCommon::Bindings::WatchedSlot slot =
            watched_slots.slots[std::countr_zero(changes.updated_uniform_slots_mask)];
        single_uniform = *uniform_templates[slot.entry_index];
        if (single_uniform) {
            guest_descriptor_queue.Acquire(1);
            (void)buffer_cache.BindHostUniformBuffer(slot.stage, slot.slot);
        }
    }
    if (!single_uniform) {
        guest_descriptor_queue.Acquire(num_descriptor_entries);
        std::span<uint32_t> bindless_words{pointer_windows.words};
        const VideoCommon::SamplerId* samplers_it{cache.descriptor_samplers.data()};
        const VideoCommon::ImageViewInOut* views_it{cache.descriptor_views.data()};
        std::span<const uint8_t> cached_table_scales{runtime_table_scales};
        for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
            const size_t stage = static_cast<size_t>(std::countr_zero(mask));
            const uint32_t changed_uniforms = changes.uniforms[stage];
            size_t entry = uniform_entries[stage];
            for (uint32_t slots = enabled_uniform_buffer_masks[stage]; slots != 0;
                 slots &= slots - 1, ++entry) {
                const uint32_t slot = static_cast<uint32_t>(std::countr_zero(slots));
                if (((changed_uniforms >> slot) & 1) != 0) {
                    (void)buffer_cache.BindHostUniformBuffer(stage, slot);
                } else {
                    guest_descriptor_queue.AddEntry(entries[entry]);
                }
            }
            if (!binds_only_uniform_buffers) {
                buffer_cache.BindHostStageStorageAndTextureBuffers(stage);
            }
            const CompactStageInfo& info{StageInfo(stage)};
            if (push_images) {
                PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling,
                                     samplers_it, views_it, nullptr,
                                     runtime_image_count != 0 ? &cached_table_scales : nullptr,
                                     bindless_heap, &bindless_words, stage == 0);
            } else {
                const size_t begin = image_entries[stage];
                const size_t end = image_entries_end[stage];
                if (begin < end) {
                    guest_descriptor_queue.AddEntries(std::span{entries.data() + begin, end - begin});
                }
            }
            if (info.uses_render_area) {
                render_area.uses_render_area = true;
                const VkExtent2D extent{GuestRenderArea()};
                render_area.words = {static_cast<float>(extent.width),
                                     static_cast<float>(extent.height)};
            }
        }
        PushInputAttachments();
        ASSERT(guest_descriptor_queue.Entries().size() == entries.size());
    }
    const uint64_t view_binding = texture_cache.ViewBindingSignal();
    const uint64_t pre_rt_view_content = texture_cache.ViewContentSignal();
    // Unchanged targets were prepared by an earlier draw: only a dirty RT, new view,
    // dirty RT content, or an alias copy that may have caught up to an RT asks again.
    if (maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets] || changes.view_binding ||
        (had_view_content_change && !texture_cache.AreRenderTargetsClean()) ||
        pub.alias_sync_count != texture_cache.AliasSyncCount()) {
        texture_cache.UpdateRenderTargets(false);
    } else {
        texture_cache.MarkRenderTargetsModified();
    }
    texture_cache.CheckFeedbackLoop(cache.descriptor_views);
    const std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>
        draw_rescaling = push_images ? rescaling.Data() : pub.rescaling;
    if (single_uniform) {
        RequestRenderPass();
        // Buffer uploads or a feedback barrier may have invalidated all graphics state.
        if (!scheduler.IsGraphicsPipelineBound(this) ||
            texture_cache.ViewBindingSignal() != view_binding ||
            buffer_cache.BindingSignal() != now.buffer_binding) {
            return false;
        }
        scheduler.Record([this, single_uniform, data = guest_descriptor_queue.UpdateData()]
                         (vk::CommandBuffer cmdbuf) {
            cmdbuf.PushDescriptorSetWithTemplateKHR(single_uniform, *pipeline_layout,
                                                    descriptor_set_index, data);
        });
    } else {
        ConfigureDraw(RescalingPushConstant(draw_rescaling), render_area);
    }
    // Only a view_binding change invalidates the published Vulkan views; an aliased RT raising
    // view_content is stamped with pre_rt_view_content so the next draw prepares if needed.
    if (texture_cache.ViewBindingSignal() == view_binding && BindlessMisses() == bindless_misses) {
        const std::span<const DescriptorUpdateEntry> new_entries =
            guest_descriptor_queue.Entries();
        if (!binds_only_uniform_buffers || push_images || !incremental) {
            if (!binds_only_uniform_buffers || !changes.None() || push_images) {
                pub.entries.assign(new_entries.begin(), new_entries.end());
            }
        } else {
            for (uint64_t mask = changes.updated_uniform_slots_mask; mask != 0; mask &= mask - 1) {
                const size_t i = static_cast<size_t>(std::countr_zero(mask));
                const uint32_t entry_idx = watched_slots.slots[i].entry_index;
                pub.entries[entry_idx] = new_entries[single_uniform ? 0 : entry_idx];
            }
        }
        pub.stamp = now;
        pub.stamp.view_binding = texture_cache.GraphicsTablesTracked() ? view_binding : 0;
        pub.stamp.view_content = pre_rt_view_content;
        pub.stamp.buffer_binding = buffer_cache.BindingSignal();
        pub.stamp.buffer_content = buffer_cache.ContentSignal();
        pub.stamp.tick = scheduler.CurrentTick();
        if (incremental) {
            const VideoCommon::Bindings::UniformSignals::Versions& src = usig.Binding();
            for (uint64_t mask = changes.rebound_slots_mask; mask != 0; mask &= mask - 1) {
                const size_t i = static_cast<size_t>(std::countr_zero(mask));
                const VideoCommon::Bindings::WatchedSlot w = watched_slots.slots[i];
                VideoCommon::Bindings::WatchedSlotSnapshot& snap = pub.uniforms.slots[i];
                snap.bind_version = src[w.stage][w.slot];
                const Tegra::Engines::ConstBufferInfo& cb =
                    maxwell3d->state.shader_stages[w.stage].const_buffers[w.slot];
                const std::pair<DAddr, DAddr> r =
                    buffer_cache.UniformBufferDeviceRange(w.stage, w.slot, cb.enabled, cb.size);
                snap.range_begin = r.first;
                snap.range_end = r.second;
            }
            for (uint64_t mask = changes.dirty_slots_mask; mask != 0; mask &= mask - 1) {
                const size_t i = static_cast<size_t>(std::countr_zero(mask));
                const VideoCommon::Bindings::WatchedSlot w = watched_slots.slots[i];
                VideoCommon::Bindings::WatchedSlotSnapshot& snap = pub.uniforms.slots[i];
                const std::pair<uint32_t, uint32_t> watched = buffer_cache.WatchedUniformBuffer(
                    w.stage, w.slot, snap.range_begin, snap.range_end);
                snap.buffer_id = watched.first;
                snap.write_version = watched.second;
            }
            pub.uniforms.bind_epoch = usig.BindEpoch();
            usig.ObserveWrites();
            pub.uniforms.write_seq = usig.WriteSeq();
        } else {
            pub.uniforms.Take(
                watched_slots, usig, pub.stamp.mapping,
                [&](size_t stage, uint32_t slot) noexcept {
                    const Tegra::Engines::ConstBufferInfo& cb =
                        maxwell3d->state.shader_stages[stage].const_buffers[slot];
                    return buffer_cache.UniformBufferDeviceRange(stage, slot, cb.enabled, cb.size);
                },
                [&](size_t stage, uint32_t slot, DAddr begin, DAddr end) noexcept {
                    return buffer_cache.WatchedUniformBuffer(stage, slot, begin, end);
                });
        }
        if (buffer_cache.ContentSignal() != now.buffer_content &&
            ExpireWrittenEphemeralUniforms(
                pre_content_version,
                slot_count <= 64 ? changes.updated_uniform_slots_mask : uint64_t{0})) [[unlikely]] {
            pub.stamp.buffer_content = now.buffer_content;
        }
        pub.rescaling = draw_rescaling;
        pub.bound_record_epoch = 0;
        pub.alias_sync_count = texture_cache.AliasSyncCount();
        if (reuses_read_only_buffers) {
            pub.read_only_buffers_valid = buffer_cache.RecordReadOnlyGraphicsBuffers(
                enabled_stage_mask, pub.read_only_buffers);
            pub.storage_descriptors.clear();
            ForEachStorageDescriptor([&](GPUVAddr address, uint64_t gpu_addr, uint32_t size) {
                pub.storage_descriptors.push_back({address, gpu_addr, size});
                return true;
            });
            pub.read_only_binding_signal = buffer_cache.BindingSignal();
            pub.read_only_tick = scheduler.CurrentTick();
        }
    } else {
        UnpublishBindings();
    }
    return true;
}

template <typename Func>
bool GraphicsPipeline::ForEachStorageDescriptor(Func&& func) const {
    for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
        const size_t stage = static_cast<size_t>(std::countr_zero(mask));
        const Tegra::Engines::Maxwell3D::State::ShaderStageInfo& cbufs =
            maxwell3d->state.shader_stages[stage];
        for (const Shader::StorageBufferDescriptor& desc :
             StageInfo(stage).storage_buffers_descriptors) {
            // The words BufferCache::StorageBufferBinding reads: the address, then the size
            const GPUVAddr address = cbufs.const_buffers[desc.cbuf_index].address + desc.cbuf_offset;
            if (!func(address, gpu_memory->Read<uint64_t>(address), gpu_memory->Read<uint32_t>(address + 8))) {
                return false;
            }
        }
    }
    return true;
}

bool GraphicsPipeline::ReuseReadOnlyBuffers(uint64_t tick) {
    PublishedBindings& pub = *published;
    // Buffers are touched for eviction and marked used once per submission
    if (!reuses_read_only_buffers || !pub.read_only_buffers_valid || pub.read_only_tick != tick) {
        return false;
    }
    // The buffer cache still holds the bindings of the last draw, which was this one. They stay
    // right while the guest descriptors read the same words: a new mapping replaces the set.
    size_t index = 0;
    const bool same_descriptors =
        ForEachStorageDescriptor([&](GPUVAddr address, uint64_t gpu_addr, uint32_t size) {
            const PublishedBindings::StorageDescriptor& seen = pub.storage_descriptors[index++];
            return seen.address == address && seen.gpu_addr == gpu_addr && seen.size == size;
        });
    if (!same_descriptors) {
        return false;
    }
    return buffer_cache.ReuseReadOnlyGraphicsBuffers(enabled_stage_mask, pub.read_only_buffers,
                                                     pub.read_only_binding_signal);
}

GraphicsPipeline::TextureRefresh GraphicsPipeline::RefreshTextures(bool prepare_all,
                                                                   bool resolve_all) {
    DrawCache& cache = EnsureDrawCache();
    boost::container::small_vector<VideoCommon::ImageViewInOut, 8>& views = cache.descriptor_views;
    boost::container::small_vector<VideoCommon::SamplerId, 8>& samplers = cache.descriptor_samplers;
    boost::container::small_vector<uint32_t, 8>& sampler_handles = cache.sampler_handles;
    if (cache.cached_view_indices.size() != views.size() ||
        cache.cached_view_ids.size() != views.size() ||
        cache.cached_sampler_handles.size() != samplers.size() ||
        cache.cached_samplers.size() != samplers.size()) {
        return TextureRefresh::Failed;
    }
    const uint64_t view_binding = texture_cache.ViewBindingSignal();
    if (!ReadTextureHandles()) {
        return TextureRefresh::Failed;
    }
    if (prepare_all) {
        // The images may have to be prepared again, or the handles resolve to other views
        texture_cache.FillGraphicsImageViews<true>(std::span(views.data(), views.size()));
    } else {
        bool any_handle_changed = false;
        for (size_t i = 0; i < views.size(); ++i) {
            if (views[i].index == cache.cached_view_indices[i]) {
                views[i].id = cache.cached_view_ids[i];
            } else {
                any_handle_changed = true;
                texture_cache.FillGraphicsImageViews<true>(std::span(views.data() + i, 1));
            }
        }
        if (!any_handle_changed && !resolve_all) {
            bool any_sampler_changed = false;
            for (size_t i = 0; i < samplers.size(); ++i) {
                if (sampler_handles[i] != cache.cached_sampler_handles[i]) {
                    any_sampler_changed = true;
                    break;
                }
            }
            if (!any_sampler_changed) {
                std::ranges::copy(cache.cached_samplers, samplers.begin());
                return TextureRefresh::Same;
            }
        }
    }
    bool changed{};
    for (size_t i = 0; i < views.size(); ++i) {
        changed |= views[i].id != cache.cached_view_ids[i];
    }
    for (size_t i = 0; i < samplers.size(); ++i) {
        if (resolve_all || sampler_handles[i] != cache.cached_sampler_handles[i]) {
            samplers[i] = texture_cache.GetGraphicsSamplerId(sampler_handles[i]);
            changed |= samplers[i] != cache.cached_samplers[i];
        } else {
            samplers[i] = cache.cached_samplers[i];
        }
    }
    // A lookup that created, deleted or rescaled an image may have changed the other views
    if (texture_cache.ViewBindingSignal() != view_binding) {
        return TextureRefresh::Failed;
    }
    for (size_t i = 0; i < views.size(); ++i) {
        cache.cached_view_indices[i] = views[i].index;
        cache.cached_view_ids[i] = views[i].id;
    }
    std::copy_n(sampler_handles.begin(), samplers.size(), cache.cached_sampler_handles.begin());
    std::ranges::copy(samplers, cache.cached_samplers.begin());
    cached_view_binding = view_binding;
    cached_view_content = texture_cache.ViewContentSignal();
    return changed ? TextureRefresh::Changed : TextureRefresh::Same;
}

bool GraphicsPipeline::ReadTextureHandles() {
    DrawCache& cache = EnsureDrawCache();
    boost::container::small_vector<VideoCommon::ImageViewInOut, 8>& views = cache.descriptor_views;
    boost::container::small_vector<uint32_t, 8>& sampler_handles = cache.sampler_handles;
    const bool via_header_index{HasLinkedSamplers()};
    size_t view_index{};
    size_t sampler_index{};
    for (uint32_t mask = enabled_stage_mask; mask != 0; mask &= mask - 1) {
        const size_t stage = static_cast<size_t>(std::countr_zero(mask));
        const CompactStageInfo& info{StageInfo(stage)};
        StageHandleReader handles{*gpu_memory, buffer_cache, stage,
                                  maxwell3d->state.shader_stages[stage].const_buffers,
                                  via_header_index};
        const auto read_images = [&](const auto& desc, bool blacklist) {
            handles.ForEach(desc, [&](std::pair<uint32_t, uint32_t> handle) {
                views[view_index++] = {.index = handle.first, .blacklist = blacklist};
            });
        };
        const auto read_textures = [&](const auto& desc, bool dimensions_only, bool proxy) {
            handles.ForEach(desc, [&](std::pair<uint32_t, uint32_t> handle) {
                views[view_index++] = {.index = handle.first, .dimensions_only = dimensions_only,
                                       .uses_dimensions_storage = proxy};
                sampler_handles[sampler_index++] = handle.second;
            });
        };
        for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
            if (desc.sources.empty()) {
                read_images(desc, false);
            } else {
                for (const Shader::TextureHandleSource& source : desc.sources) {
                    read_images(source, false);
                }
            }
        }
        for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
            read_images(desc, false);
        }
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (desc.is_direct) {
                if (runtime_image_count != 0) {
                    continue;
                }
                return false;
            }
            if (desc.sources.empty()) {
                read_textures(desc, desc.dimensions_only, UsesDimensionsStorage(desc, stage == 0));
            } else {
                for (const Shader::TextureHandleSource& source : desc.sources) {
                    read_textures(source, desc.dimensions_only, UsesDimensionsStorage(desc, stage == 0));
                }
            }
        }
        for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
            read_images(desc, desc.is_written);
        }
    }
    return view_index == views.size() && sampler_index == cache.descriptor_samplers.size();
}

uint32_t GraphicsPipeline::SelectAttachmentReads(std::span<VideoCommon::ImageViewInOut> views) {
    using Shader::Backend::SPIRV::NO_ATTACHMENT_READS;
    const Framebuffer* const framebuffer{texture_cache.GetFramebuffer()};
    if (framebuffer->Samples() != VK_SAMPLE_COUNT_1_BIT) {
        return NO_ATTACHMENT_READS;
    }
    // Aliased attachments are drawn through scratch images unless written, and an attachment
    // sharing its image with another one written by the draw no longer holds what was sampled
    const uint32_t written{framebuffer->DuplicateColorAttachmentMask() != 0 ? ColorWriteMask() : 0};
    const uint32_t scratch{framebuffer->ColorScratchMask(written)};
    const bool lower_left{HasLowerLeftOrigin()};
    // The viewport maps the screen position varying to the texel of the pixel being shaded
    const std::optional<VkViewport> host{PlainViewport()};
    const auto covers{[&](const VideoCommon::Extent3D& size) {
        const float width{static_cast<float>(size.width)};
        const float height{static_cast<float>(size.height)};
        return host && host->x == 0.0f && host->width == width && host->y == height &&
               host->height == -height;
    }};
    const uint32_t mask{StageInfo(NUM_STAGES - 1).input_attachment_mask};
    uint32_t reads{NO_ATTACHMENT_READS};
    for (size_t slot = 0; slot < attachment_read_kinds.size(); ++slot) {
        if (lower_left &&
            attachment_read_kinds[slot] == Shader::PixelLocalRead::FragCoord) {
            // The reflected coordinate may read a different row than the current fragment.
            continue;
        }
        VideoCommon::ImageViewInOut& view{views[attachment_read_views[slot]]};
        if (!view.id) {
            continue;
        }
        const ImageView& sampled{texture_cache.GetImageView(view.id)};
        for (uint32_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            const VideoCommon::ImageViewId target_id{texture_cache.ColorBufferViewId(index)};
            if (((mask >> index) & 1) == 0 || !target_id) {
                continue;
            }
            const ImageView& target{texture_cache.GetImageView(target_id)};
            if (sampled.image_id != target.image_id || sampled.range.base != target.range.base ||
                sampled.ImageHandle() != target.ImageHandle() || target.range.extent.layers != 1 ||
                ((scratch >> index) & 1) != 0 ||
                (framebuffer->ColorAttachmentAliasMask(index) & written) != 0) {
                continue;
            }
            if (sampled.type == VideoCommon::ImageViewType::e2D &&
                sampled.range.extent.levels == 1 && sampled.range.extent.layers == 1 &&
                sampled.format == target.format && sampled.HasIdentitySwizzle() &&
                (attachment_read_kinds[slot] != Shader::PixelLocalRead::ScreenPosition ||
                 covers(sampled.size))) {
                const uint32_t shift{static_cast<uint32_t>(slot) * 4};
                reads = (reads & ~(0xFU << shift)) | (index << shift);
                // Sampling nothing, the read sees what earlier draws wrote to the attachment
                view.id = VideoCommon::NULL_IMAGE_VIEW_ID;
            }
            break;
        }
    }
    return reads;
}

GraphicsPipeline* GraphicsPipeline::ConfigureVtg(bool is_indexed, bool is_indirect,
                                                 bool reject_on_mismatch) {
    using Shader::VTG_LOCAL_SIZE;
    namespace DrawInfo = Shader::VtgDrawInfo;
    static constexpr size_t FRAGMENT_STAGE = 4;
    static constexpr uint32_t MAX_INVOCATIONS = 1U << 20;
    static constexpr VkDeviceSize MAX_SCRATCH_SIZE = 256ULL << 20;

    VtgState& state{*vtg};
    state.index_count = 0;
    state.indirect_commands.reset();
    const bool indirect{std::exchange(state.indirect, false) && !is_indexed};

    DrawCache& cache = EnsureDrawCache();
    boost::container::small_vector<VideoCommon::ImageViewInOut, 8>& views = cache.descriptor_views;
    boost::container::small_vector<VideoCommon::SamplerId, 8>& samplers = cache.descriptor_samplers;
    size_t sampler_index{};
    size_t view_index{};

    texture_cache.SynchronizeGraphicsDescriptors();

    buffer_cache.SetUniformBuffersState(state.uniform_masks, &state.uniform_sizes);

    // The guest resources of the stages running as compute are bound as the stages they replace
    const std::array<std::pair<size_t, const CompactStageInfo*>, 3> stages{{
        {0, &state.stages[VtgPipelineInfo::VERTEX].guest_info},
        {3, &state.stages[VtgPipelineInfo::GEOMETRY].guest_info},
        {FRAGMENT_STAGE, &StageInfo(FRAGMENT_STAGE)},
    }};
    const bool via_header_index{HasLinkedSamplers()};
    for (const auto& [stage, info_pointer] : stages) {
        const CompactStageInfo& info{*info_pointer};
        buffer_cache.UnbindGraphicsStorageBuffers(stage);
        size_t ssbo_index{};
        for (const Shader::StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
            ASSERT(desc.count == 1);
            buffer_cache.BindGraphicsStorageBuffer(stage, ssbo_index, desc.cbuf_index,
                                                   desc.cbuf_offset, desc.is_written,
                                                   desc.untracked_writes_only, desc.indirect_offset);
            ++ssbo_index;
        }
        const std::array<Tegra::Engines::ConstBufferInfo, Maxwell::MaxConstBuffers>& cbufs{maxwell3d->state.shader_stages[stage].const_buffers};
        const auto read_handle{[&](const auto& desc, uint32_t index) {
            ASSERT(cbufs[desc.cbuf_index].enabled);
            const uint32_t index_offset{index * desc.stride};
            uint32_t offset{desc.cbuf_offset + index_offset};
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf) {
                    ASSERT(cbufs[desc.index_cbuf_index].enabled);
                    const uint32_t index_size = cbufs[desc.index_cbuf_index].size;
                    if (index_size < sizeof(uint32_t) ||
                        desc.index_cbuf_offset > index_size - sizeof(uint32_t)) {
                        return TexturePair(0, via_header_index);
                    }
                    offset += gpu_memory->Read<uint32_t>(cbufs[desc.index_cbuf_index].address +
                                                    desc.index_cbuf_offset) << desc.index_shift;
                    const uint32_t size = cbufs[desc.cbuf_index].size;
                    if (size < sizeof(uint32_t) || offset > size - sizeof(uint32_t)) {
                        return TexturePair(0, via_header_index);
                    }
                }
            }
            const GPUVAddr addr{cbufs[desc.cbuf_index].address + offset};
            if constexpr (requires { desc.has_secondary; }) {
                uint32_t extra_or{};
                if constexpr (requires { desc.extra_terms; }) {
                    if (!desc.extra_terms.empty()) [[unlikely]] {
                        for (const Shader::TextureHandleTerm& term : desc.extra_terms) {
                            ASSERT(cbufs[term.cbuf_index].enabled);
                            const uint32_t word = gpu_memory->Read<uint32_t>(cbufs[term.cbuf_index].address +
                                                                   term.cbuf_offset);
                            extra_or |= (word << term.shift_left) & term.mask;
                        }
                    }
                }
                if (desc.has_secondary) {
                    ASSERT(cbufs[desc.secondary_cbuf_index].enabled);
                    const uint32_t second_offset{desc.secondary_cbuf_offset};
                    const GPUVAddr separate_addr{cbufs[desc.secondary_cbuf_index].address +
                                                 second_offset};
                    return TexturePair(Tegra::Texture::ComposeTextureHandle(
                                           desc, gpu_memory->Read<uint32_t>(addr),
                                           gpu_memory->Read<uint32_t>(separate_addr), extra_or),
                                       via_header_index);
                }
                return TexturePair(Tegra::Texture::ComposeTextureHandle(
                                       desc, gpu_memory->Read<uint32_t>(addr), 0, extra_or),
                                   via_header_index);
            }
            return TexturePair(gpu_memory->Read<uint32_t>(addr), via_header_index);
        }};
        const auto add_image{[&](const auto& desc, bool blacklist) {
            for (uint32_t index = 0; index < desc.count; ++index) {
                const std::pair<uint32_t, uint32_t> handle{read_handle(desc, index)};
                views[view_index++] = {
                    .index = handle.first,
                    .blacklist = blacklist,
                    .id = {},
                };
            }
        }};
        for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
            if (desc.sources.empty())
                add_image(desc, false);
            else
                for (const Shader::TextureHandleSource & source : desc.sources)
                    add_image(source, false);
        }
        for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
            add_image(desc, false);
        }
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (desc.is_direct) {
                for (uint32_t index = 0; index < desc.count; ++index) {
                    views[view_index++] = {.index = index, .is_table = true};
                }
                continue;
            }
            for (uint32_t index = 0; index < desc.count; ++index) {
                const std::pair<uint32_t, uint32_t> handle{desc.sources.empty() ? read_handle(desc, index) : read_handle(desc.sources[index], 0)};
                views[view_index++] = {handle.first};
                samplers[sampler_index++] = texture_cache.GetGraphicsSamplerId(handle.second);
            }
        }
        for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
            add_image(desc, desc.is_written);
        }
    }
    ASSERT(view_index == views.size());
    ASSERT(sampler_index == samplers.size());
    texture_cache.FillGraphicsImageViews<true>(std::span(views.data(), views.size()));
    if (numeric_variants && !NumericTypesMatch(views)) [[unlikely]] {
        if (reject_on_mismatch) {
            return nullptr;
        }
        if (!numeric_variants->is_variant) {
            GraphicsPipeline* const variant = ResolveNumericVariant(views);
            if (!variant || variant->IsFailed()) {
                return nullptr;
            }
            if (variant != this) {
                numeric_variants->active = variant->NumericTypesMatch(views) ? variant : nullptr;
                ForwardDrawState(*variant);
                return variant->ConfigureSelf(is_indexed, is_indirect, false);
            }
        }
    }

    VideoCommon::ImageViewInOut* texture_buffer_it{views.data()};
    for (const auto& [stage, info_pointer] : stages) {
        const CompactStageInfo& info{*info_pointer};
        size_t index{};
        const auto add_buffer{[&](const auto& desc) {
            constexpr bool is_image = std::is_same_v<decltype(desc), const ImageBufferDescriptor&>;
            for (uint32_t i = 0; i < desc.count; ++i) {
                ImageView& image_view{texture_cache.GetImageView(texture_buffer_it->id)};
                VideoCore::Surface::PixelFormat format{image_view.format};
                bool is_written{false};
                if constexpr (is_image) {
                    is_written = desc.is_written;
                    if (desc.is_integer) {
                        format = VideoCore::Surface::UnsignedFormat32(format);
                    }
                }
                buffer_cache.BindGraphicsTextureBuffer(stage, index, image_view.GpuAddr(),
                                                       image_view.BufferSize(), format, is_written);
                ++index;
                ++texture_buffer_it;
            }
        }};
        buffer_cache.UnbindGraphicsTextureBuffers(stage);
        for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
            add_buffer(desc);
        }
        for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
            add_buffer(desc);
        }
        texture_buffer_it += Shader::NumDescriptors(info.texture_descriptors);
        texture_buffer_it += Shader::NumDescriptors(info.image_descriptors);
    }

    buffer_cache.UpdateGraphicsBuffers(is_indexed);
    buffer_cache.BindHostGeometryBuffers(is_indexed);

    const VideoCommon::IR::DrawArgs& args{ir_draw->command.args};
    const uint32_t vertices_per_primitive{state.geometry_bindings.vertices_per_primitive};
    const uint32_t indices_per_primitive{state.geometry_bindings.indices_per_primitive};
    const auto scratch_fits{[&](uint64_t vertices, uint64_t primitives) {
        return vertices <= MAX_INVOCATIONS && primitives <= MAX_INVOCATIONS &&
               (vertices * state.vertex_stride +
                primitives * (uint64_t{vertices_per_primitive} * state.geometry_stride +
                              indices_per_primitive)) *
                       sizeof(uint32_t) <=
                   MAX_SCRATCH_SIZE;
    }};
    uint32_t vertex_count{};
    uint32_t instance_count{};
    uint32_t primitive_count{};
    uint64_t total_vertices{};
    uint64_t total_primitives{};
    if (indirect) {
        // The counts are only known on the GPU. The buffers are sized for twice the largest draw
        // seen with known counts or requested by earlier draws; a primitive uses at least one
        // vertex.
        if (!state.has_feedback) {
            state.feedback =
                state.staging_pool->Request(2 * sizeof(uint32_t), MemoryUsage::Download, true);
            std::memset(state.feedback.mapped_span.data(), 0, 2 * sizeof(uint32_t));
            state.has_feedback = true;
        }
        const uint32_t requested{
            std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(state.feedback.mapped_span.data()))
                .load(std::memory_order_relaxed)};
        const uint64_t largest{std::max<uint64_t>(state.largest_draw, requested)};
        state.indirect_capacity = static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(state.indirect_capacity, 2 * std::bit_ceil(largest)), MAX_INVOCATIONS));
        while (state.indirect_capacity > VTG_LOCAL_SIZE &&
               !scratch_fits(state.indirect_capacity, state.indirect_capacity)) {
            state.indirect_capacity /= 2;
        }
        total_vertices = state.indirect_capacity;
        total_primitives = state.indirect_capacity;
    } else {
        vertex_count = args.count;
        instance_count = state.instance_count;
        primitive_count = Shader::VtgPrimitiveCount(state.topology, vertex_count);
        total_vertices = uint64_t{vertex_count} * instance_count;
        total_primitives = uint64_t{primitive_count} * instance_count;
        if (!is_indexed) {
            state.largest_draw = std::max(state.largest_draw, total_vertices);
            state.has_largest_draw = true;
        }
    }
    const bool fits{scratch_fits(total_vertices, total_primitives)};
    const bool runs{(indirect || total_primitives != 0) && fits};
    if (!fits) {
        LOG_WARNING(Render_Vulkan, "Draw of {} vertices and {} instances is too large to run as "
                                   "compute", vertex_count, instance_count);
    }
    // Invocations past the end of the draw write into the padding of the buffers
    const uint32_t vertex_invocations{
        runs ? Common::AlignUp(static_cast<uint32_t>(total_vertices), VTG_LOCAL_SIZE) : VTG_LOCAL_SIZE};
    const uint32_t geometry_invocations{
        runs ? Common::AlignUp(static_cast<uint32_t>(total_primitives), VTG_LOCAL_SIZE)
             : VTG_LOCAL_SIZE};
    const uint32_t output_vertices{geometry_invocations * vertices_per_primitive};
    const uint32_t output_indices{geometry_invocations * indices_per_primitive};
    const bool emits_points{state.geometry_bindings.output_topology ==
                            Shader::OutputTopology::PointList};

    const VkDeviceSize vertex_size{uint64_t{vertex_invocations} * state.vertex_stride * sizeof(uint32_t)};
    // One more vertex is reserved, used by the indices of points that are not emitted
    const VkDeviceSize geometry_size{uint64_t{output_vertices + 1} * state.geometry_stride *
                                     sizeof(uint32_t)};
    const VkDeviceSize index_size{uint64_t{output_indices} * sizeof(uint32_t)};
    const auto [vertex_buffer, vertex_offset]{state.scratch->Allocate(vertex_size)};
    const auto [geometry_buffer, geometry_offset]{state.scratch->Allocate(geometry_size)};
    const auto [index_buffer, index_offset]{state.scratch->Allocate(index_size)};

    // Describe the draw to the stages running as compute
    const StagingBufferRef info_ref{state.staging_pool->Request(
        DrawInfo::NUM_WORDS * sizeof(uint32_t), MemoryUsage::Upload)};
    const VtgState::Buffer info_buffer{info_ref.buffer, info_ref.offset,
                                       DrawInfo::NUM_WORDS * sizeof(uint32_t)};
    std::array<uint32_t, DrawInfo::NUM_WORDS> words{};
    const VkDeviceSize alignment{
        std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), sizeof(uint32_t))};
    // Guest buffers are bound from an aligned offset, the remainder is added by the shader
    const auto guest_buffer{[&](const std::tuple<Buffer*, uint32_t, uint32_t>& binding, uint32_t& misalignment) {
        const auto [buffer, offset, size]{binding};
        misalignment = 0;
        if (!buffer || buffer->Handle() == VK_NULL_HANDLE) {
            return info_buffer;
        }
        const VkDeviceSize aligned{Common::AlignDown(VkDeviceSize{offset}, alignment)};
        misalignment = static_cast<uint32_t>(offset - aligned);
        const VkDeviceSize wanted{Common::AlignUp(VkDeviceSize{size} + misalignment, 8)};
        const VkDeviceSize available{
            Common::AlignDown(VkDeviceSize{buffer->SizeBytes()} - aligned, sizeof(uint32_t))};
        return VtgState::Buffer{buffer->Handle(), aligned, std::min(wanted, available)};
    }};
    static_vector<VtgState::Buffer, 3 + DrawInfo::NUM_ATTRIBUTES> vertex_buffers;
    std::array<uint32_t, Maxwell::NumVertexArrays> misalignments{};
    uint32_t index_misalignment{};
    const uint32_t index_bytes{is_indexed ? VideoCommon::IR::IndexBytes(args.index_format) : 0};
    vertex_buffers.push_back(info_buffer);
    vertex_buffers.push_back({vertex_buffer, vertex_offset, vertex_size});
    vertex_buffers.push_back(is_indexed
                                 ? guest_buffer(buffer_cache.IndexBufferBinding(),
                                                index_misalignment)
                                 : info_buffer);
    for (const auto& [stream, binding] : state.vertex_bindings.vertex_buffers) {
        vertex_buffers.push_back(
            guest_buffer(buffer_cache.VertexBufferBinding(stream), misalignments[stream]));
    }
    words[DrawInfo::VERTEX_COUNT] = vertex_count;
    words[DrawInfo::INSTANCE_COUNT] = std::max(instance_count, 1U);
    words[DrawInfo::BASE_VERTEX] =
        is_indexed ? static_cast<uint32_t>(args.base_vertex) : args.first;
    words[DrawInfo::BASE_INSTANCE] = args.base_instance;
    words[DrawInfo::INDEX_SIZE] = index_bytes;
    words[DrawInfo::INDEX_OFFSET] =
        index_misalignment + (is_indexed ? args.first * index_bytes : 0);
    words[DrawInfo::PRIMITIVE_COUNT] = primitive_count;
    words[DrawInfo::INDEX_MASK] =
        index_bytes == 1 ? 0xffU : (index_bytes == 2 ? 0xffffU : 0xffffffffU);
    DescribeAttributes(*ir_draw, misalignments, words);
    std::memcpy(info_ref.mapped_span.data(), words.data(), sizeof(words));

    const std::array<VtgState::Buffer, 4> geometry_buffers{{
        info_buffer,
        {vertex_buffer, vertex_offset, vertex_size},
        {geometry_buffer, geometry_offset, geometry_size},
        {index_buffer, index_offset, index_size},
    }};

    if (runs && !build_complete.load(std::memory_order_acquire)) {
        scheduler.Record([this](vk::CommandBuffer) {
            BuildIfQueued();
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock,
                               [this] { return build_complete.load(std::memory_order_acquire); });
        });
    }
    // Commands on the upload buffer run before the ones of the execution context. The stages are
    // recorded there, leaving the render pass open, unless they read what these commands write.
    bool reorder{!videoSettings.disable_buffer_reorder};
    const VideoCommon::SamplerId* samplers_it{samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{views.data()};
    const auto run_stage{[&](size_t index, size_t guest_stage,
                             std::span<const VtgState::Buffer> buffers, uint32_t invocations) {
        VtgState::Stage& stage{state.stages[index]};
        guest_descriptor_queue.Acquire(stage.num_descriptor_entries);
        buffer_cache.BindHostStageUniformAndStorageBuffers(guest_stage);
        for (const VtgState::Buffer& buffer : buffers) {
            guest_descriptor_queue.AddBuffer(buffer.buffer, buffer.offset, buffer.size);
        }
        const bool is_rescaling{!stage.guest_info.texture_descriptors.empty() ||
                                !stage.guest_info.image_descriptors.empty()};
        const bool reads_images{is_rescaling ||
                                !stage.guest_info.texture_buffer_descriptors.empty() ||
                                !stage.guest_info.image_buffer_descriptors.empty()};
        // Only buffers have been added to the queue when the stage has no images
        reorder = reorder && !reads_images &&
                  std::ranges::none_of(guest_descriptor_queue.Entries(),
                                       [this](const DescriptorUpdateEntry& entry) {
                                           return scheduler.IsBufferWritten(entry.buffer.buffer);
                                       });
        buffer_cache.BindHostStageTextureBuffers(guest_stage);
        RescalingPushConstant stage_rescaling;
        PushImageDescriptors(texture_cache, guest_descriptor_queue, stage.guest_info,
                             stage_rescaling, samplers_it, views_it);
        if (!runs) {
            return;
        }
        const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
        if (!reorder) {
            scheduler.RequestOutsideRenderPassOperationContext();
        }
        // Stages of a draw taking its arguments from GPU memory read their group count from
        // the commands the preparation wrote
        std::optional<std::pair<VkBuffer, VkDeviceSize>> dispatch;
        if (state.indirect_commands) {
            dispatch.emplace(state.indirect_commands->buffer,
                             state.indirect_commands->offset +
                                 (index == VtgPipelineInfo::VERTEX ? 0 : 3 * sizeof(uint32_t)));
        }
        scheduler.RecordWithUploadBuffer([this, &stage, descriptor_data, is_rescaling, reorder,
                                          rescaling_data = stage_rescaling.Data(),
                                          groups = invocations / VTG_LOCAL_SIZE, dispatch](
                                             vk::CommandBuffer main_cmdbuf,
                                             vk::CommandBuffer upload_cmdbuf) {
            if (!IsBuilt()) {
                return;
            }
            const vk::CommandBuffer cmdbuf{reorder ? upload_cmdbuf : main_cmdbuf};
            if (reorder) {
                // Moving the stage ahead also moves it ahead of guest barriers recorded in this
                // context. Shader writes from previous submissions have no barrier of their own,
                // order them explicitly. Writes of this context are excluded by IsBufferWritten.
                static constexpr VkMemoryBarrier barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
            }
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *stage.pipeline);
            if (is_rescaling) {
                cmdbuf.PushConstants(*stage.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                     RESCALING_LAYOUT_WORDS_OFFSET, sizeof(rescaling_data),
                                     rescaling_data.data());
            }
            const VkDescriptorSet descriptor_set{stage.descriptor_allocator.Commit()};
            device.GetLogical().UpdateDescriptorSet(descriptor_set,
                                                    *stage.descriptor_update_template,
                                                    descriptor_data);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *stage.pipeline_layout, 0,
                                      descriptor_set, nullptr);
            if (dispatch) {
                cmdbuf.DispatchIndirect(dispatch->first, dispatch->second);
            } else {
                cmdbuf.Dispatch(groups, 1, 1);
            }
            Scheduler::ComputeMemoryBarrier(cmdbuf);
        });
    }};
    if (runs && indirect) {
        // Commands on the upload buffer can only read arguments written before this context
        const auto [args_buffer, args_offset]{buffer_cache.GetDrawIndirectBuffer()};
        reorder = reorder && !scheduler.IsBufferWritten(args_buffer->Handle());
        const auto [commands_buffer, commands_offset]{
            state.scratch->Allocate(11 * sizeof(uint32_t))};
        state.indirect_commands = VtgState::Buffer{commands_buffer, commands_offset,
                                                   11 * sizeof(uint32_t)};
        const VkDeviceSize args_base{Common::AlignDown(VkDeviceSize{args_offset}, alignment)};
        const std::array<VkDescriptorBufferInfo, 4> buffers{{
            {args_buffer->Handle(), args_base, args_offset - args_base + 4 * sizeof(uint32_t)},
            {info_buffer.buffer, info_buffer.offset, info_buffer.size},
            {commands_buffer, commands_offset, 11 * sizeof(uint32_t)},
            {state.feedback.buffer, state.feedback.offset, 2 * sizeof(uint32_t)},
        }};
        const std::array<uint32_t, 5> parameters{static_cast<uint32_t>((args_offset - args_base) / 4),
                                            static_cast<uint32_t>(state.topology),
                                            state.indirect_capacity, indices_per_primitive,
                                            state.indirect_instance_mask};
        if (!reorder) {
            scheduler.RequestOutsideRenderPassOperationContext();
        }
        scheduler.RecordWithUploadBuffer([pass = state.indirect_pass, buffers, parameters,
                                          reorder](vk::CommandBuffer main_cmdbuf,
                                                   vk::CommandBuffer upload_cmdbuf) {
            const vk::CommandBuffer cmdbuf{reorder ? upload_cmdbuf : main_cmdbuf};
            static constexpr VkMemoryBarrier before{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, before);
            pass->Record(cmdbuf, buffers, parameters);
            static constexpr VkMemoryBarrier after{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                       VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                                   0, after);
        });
    }
    run_stage(VtgPipelineInfo::VERTEX, 0, vertex_buffers, vertex_invocations);
    if (runs) {
        // Index slots that are not written end the strip, or draw a discarded vertex as a point
        const uint32_t unused_index{emits_points ? output_vertices : Shader::VTG_RESTART_INDEX};
        const VkDeviceSize sentinel_offset{geometry_offset +
                                           uint64_t{output_vertices} * state.geometry_stride *
                                               sizeof(uint32_t)};
        const VkDeviceSize sentinel_size{uint64_t{state.geometry_stride} * sizeof(uint32_t)};
        // This has to precede the geometry stage, which may still leave the upload buffer
        if (!reorder) {
            scheduler.RequestOutsideRenderPassOperationContext();
        }
        scheduler.RecordWithUploadBuffer([index_buffer = index_buffer, index_offset = index_offset,
                                          index_size, unused_index,
                                          geometry_buffer = geometry_buffer, sentinel_offset,
                                          sentinel_size, emits_points,
                                          reorder](vk::CommandBuffer main_cmdbuf,
                                                   vk::CommandBuffer upload_cmdbuf) {
            static constexpr uint32_t QUIET_NAN = 0x7fc00000;
            const vk::CommandBuffer cmdbuf{reorder ? upload_cmdbuf : main_cmdbuf};
            cmdbuf.FillBuffer(index_buffer, index_offset, index_size, unused_index);
            if (emits_points) {
                cmdbuf.FillBuffer(geometry_buffer, sentinel_offset, sentinel_size, QUIET_NAN);
            }
            static constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
        });
    }
    run_stage(VtgPipelineInfo::GEOMETRY, 3, geometry_buffers, geometry_invocations);

    // The generated vertex shader reads the vertices written by the geometry stage
    guest_descriptor_queue.Acquire(num_descriptor_entries);
    guest_descriptor_queue.AddBuffer(geometry_buffer, geometry_offset, geometry_size);
    texture_table_scratch.clear();

    RescalingPushConstant rescaling;
    RenderAreaPushConstant render_area;
    buffer_cache.BindHostStageBuffers(FRAGMENT_STAGE);
    const CompactStageInfo& fragment_info = StageInfo(FRAGMENT_STAGE);
    PushImageDescriptors(texture_cache, guest_descriptor_queue, fragment_info,
                         rescaling, samplers_it, views_it, &texture_table_scratch);
    if (fragment_info.uses_render_area) {
        render_area.uses_render_area = true;
        const VkExtent2D extent{GuestRenderArea()};
        render_area.words = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
    }
    texture_cache.UpdateRenderTargets(false);
    if (ScaleTrace::Active())
    {
        std::ofstream & log = ScaleTrace::output;
        const Framebuffer * fb = texture_cache.GetFramebuffer();
        const VkExtent2D extent = fb->RenderArea();
        log << "DRAW " << std::dec << ++ScaleTrace::draw << " frame=" << (2 - ScaleTrace::remaining)
            << " frag=" << std::hex << key.unique_hashes[5] << " pipeline=" << key.Hash()
            << std::dec << " extent=" << extent.width << 'x' << extent.height
            << " scaled=" << fb->IsRescaled() << " depth=" << (ir_draw->depth_stencil->depth_test != 0)
            << '\n';
        const std::array<VkImage, 9> images = fb->Images();
        for (uint32_t i = 0; i < fb->NumImages(); ++i)
            log << " RT " << i << ' ' << images[i] << '\n';
        for (size_t i = 0; i < views.size(); ++i)
        {
            ImageView & view = texture_cache.GetImageView(views[i].id);
            log << " TEX " << i << ' ' << view.ImageHandle() << " guest=" << std::hex << view.GpuAddr()
                << std::dec << " size=" << view.size.width << 'x' << view.size.height
                << " scaled=" << view.IsRescaled() << '\n';
        }
    }
    texture_cache.CheckFeedbackLoop(views);
    ConfigureDraw(rescaling, render_area);

    if (runs) {
        state.index_buffer = index_buffer;
        state.index_offset = index_offset;
        state.index_count = static_cast<uint32_t>(total_primitives) * indices_per_primitive;
    }
    return this;
}

void GraphicsPipeline::ConfigureTransformFeedback(bool is_indexed) {
    using Shader::VTG_LOCAL_SIZE;
    namespace DrawInfo = Shader::VtgDrawInfo;
    static constexpr uint64_t MAX_INVOCATIONS = 1U << 22;

    XfbState& state{*xfb};
    if (ir_draw->transform_feedback->enable == 0 || state.instance_count == 0) {
        return;
    }
    const VideoCommon::IR::DrawArgs& args{ir_draw->command.args};
    const uint32_t vertex_count{args.count};
    const uint32_t per_instance{Shader::VtgPrimitiveCount(state.layout.topology, vertex_count) *
                           Shader::VtgCapturedVertices(state.layout.topology)};
    // Like the hardware, the capture stops at the first vertex that does not fit in a buffer
    uint64_t total{uint64_t{per_instance} * state.instance_count};
    std::array<BufferCacheRuntime::EmulatedTransformFeedbackBuffer, 4>& targets{buffer_cache.runtime.EmulatedTransformFeedbackBuffers()};
    for (size_t index = 0; index < targets.size(); ++index) {
        const uint32_t stride{state.layout.strides[index]};
        if (stride == 0) {
            continue;
        }
        const BufferCacheRuntime::EmulatedTransformFeedbackBuffer& target{targets[index]};
        const uint64_t size{std::min<uint64_t>(target.size, target.capacity)};
        const uint64_t room{target.buffer != VK_NULL_HANDLE && size > target.written
                           ? size - target.written
                           : 0};
        total = std::min(total, room / stride);
    }
    if (total > MAX_INVOCATIONS) {
        LOG_WARNING(Render_Vulkan, "Transform feedback of {} vertices is too large to emulate",
                    total);
        return;
    }
    if (total == 0) {
        return;
    }

    // Describe the draw to the stage running as compute
    const StagingBufferRef info_ref{
        state.staging_pool->Request(DrawInfo::NUM_WORDS * sizeof(uint32_t), MemoryUsage::Upload)};
    const VtgState::Buffer info_buffer{info_ref.buffer, info_ref.offset,
                                       DrawInfo::NUM_WORDS * sizeof(uint32_t)};
    std::array<uint32_t, DrawInfo::NUM_WORDS> words{};
    const VkDeviceSize alignment{
        std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), sizeof(uint32_t))};
    // Guest buffers are bound from an aligned offset, the remainder is added by the shader
    const auto aligned_buffer{[&](VkBuffer handle, uint64_t offset, uint64_t size, uint64_t capacity,
                                  uint32_t& misalignment) {
        const VkDeviceSize aligned{Common::AlignDown(VkDeviceSize{offset}, alignment)};
        misalignment = static_cast<uint32_t>(offset - aligned);
        const VkDeviceSize available{
            Common::AlignDown(VkDeviceSize{capacity} + misalignment, sizeof(uint32_t))};
        const VkDeviceSize wanted{Common::AlignUp(VkDeviceSize{size} + misalignment, 8)};
        return VtgState::Buffer{handle, aligned, std::min(wanted, available)};
    }};
    const auto guest_buffer{[&](const std::tuple<Buffer*, uint32_t, uint32_t>& binding, uint32_t& misalignment) {
        const auto [buffer, offset, size]{binding};
        misalignment = 0;
        if (!buffer || buffer->Handle() == VK_NULL_HANDLE) {
            return info_buffer;
        }
        return aligned_buffer(buffer->Handle(), offset, size, buffer->SizeBytes() - offset,
                              misalignment);
    }};
    static_vector<VtgState::Buffer, 3 + DrawInfo::NUM_ATTRIBUTES + DrawInfo::NUM_XFB_BUFFERS>
        buffers;
    std::array<uint32_t, Maxwell::NumVertexArrays> misalignments{};
    uint32_t index_misalignment{};
    const uint32_t index_bytes{is_indexed ? VideoCommon::IR::IndexBytes(args.index_format) : 0};
    buffers.push_back(info_buffer);
    // The stage writes no varyings of its own
    buffers.push_back(info_buffer);
    buffers.push_back(is_indexed
                          ? guest_buffer(buffer_cache.IndexBufferBinding(), index_misalignment)
                          : info_buffer);
    for (const auto& [stream, binding] : state.bindings.vertex_buffers) {
        buffers.push_back(
            guest_buffer(buffer_cache.VertexBufferBinding(stream), misalignments[stream]));
    }
    for (size_t index = 0; index < targets.size(); ++index) {
        BufferCacheRuntime::EmulatedTransformFeedbackBuffer& target{targets[index]};
        const uint32_t stride{state.layout.strides[index]};
        if (stride == 0) {
            buffers.push_back(info_buffer);
            continue;
        }
        uint32_t misalignment{};
        buffers.push_back(aligned_buffer(target.buffer, target.offset, target.size,
                                         target.capacity, misalignment));
        words[DrawInfo::XFB_OFFSETS + index] = misalignment + target.written;
        target.written += static_cast<uint32_t>(total * stride);
    }
    words[DrawInfo::VERTEX_COUNT] = vertex_count;
    words[DrawInfo::INSTANCE_COUNT] = state.instance_count;
    words[DrawInfo::BASE_VERTEX] =
        is_indexed ? static_cast<uint32_t>(args.base_vertex) : args.first;
    words[DrawInfo::BASE_INSTANCE] = args.base_instance;
    words[DrawInfo::INDEX_SIZE] = index_bytes;
    words[DrawInfo::INDEX_OFFSET] =
        index_misalignment + (is_indexed ? args.first * index_bytes : 0);
    words[DrawInfo::INDEX_MASK] =
        index_bytes == 1 ? 0xffU : (index_bytes == 2 ? 0xffffU : 0xffffffffU);
    words[DrawInfo::XFB_VERTICES] = per_instance;
    words[DrawInfo::XFB_TOTAL] = static_cast<uint32_t>(total);
    DescribeAttributes(*ir_draw, misalignments, words);
    std::memcpy(info_ref.mapped_span.data(), words.data(), sizeof(words));

    if (!build_complete.load(std::memory_order_acquire)) {
        scheduler.Record([this](vk::CommandBuffer) {
            BuildIfQueued();
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock,
                               [this] { return build_complete.load(std::memory_order_acquire); });
        });
    }
    // The stage reads the resources of the vertex stage, which come first
    const VideoCommon::SamplerId* samplers_it{draw_cache->descriptor_samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{draw_cache->descriptor_views.data()};
    VtgState::Stage& stage{state.stage};
    guest_descriptor_queue.Acquire(stage.num_descriptor_entries);
    buffer_cache.BindHostStageUniformAndStorageBuffers(0);
    for (const VtgState::Buffer& buffer : buffers) {
        guest_descriptor_queue.AddBuffer(buffer.buffer, buffer.offset, buffer.size);
    }
    buffer_cache.BindHostStageTextureBuffers(0);
    RescalingPushConstant stage_rescaling;
    PushImageDescriptors(texture_cache, guest_descriptor_queue, stage.guest_info, stage_rescaling,
                         samplers_it, views_it);
    const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
    const bool is_rescaling{!stage.guest_info.texture_descriptors.empty() ||
                            !stage.guest_info.image_descriptors.empty()};
    const uint32_t groups{static_cast<uint32_t>(Common::DivCeil(total, uint64_t{VTG_LOCAL_SIZE}))};
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, &stage, descriptor_data, is_rescaling,
                      rescaling_data = stage_rescaling.Data(), groups](vk::CommandBuffer cmdbuf) {
        if (!IsBuilt()) {
            return;
        }
        // Earlier draws may still read or write the captured buffers
        static constexpr VkMemoryBarrier before{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, before);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *stage.pipeline);
        if (is_rescaling) {
            cmdbuf.PushConstants(*stage.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                 RESCALING_LAYOUT_WORDS_OFFSET, sizeof(rescaling_data),
                                 rescaling_data.data());
        }
        const VkDescriptorSet descriptor_set{stage.descriptor_allocator.Commit()};
        device.GetLogical().UpdateDescriptorSet(descriptor_set, *stage.descriptor_update_template,
                                                descriptor_data);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *stage.pipeline_layout, 0,
                                  descriptor_set, nullptr);
        cmdbuf.Dispatch(groups, 1, 1);
        static constexpr VkMemoryBarrier after{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, after);
    });
}

VkDescriptorSet GraphicsPipeline::WorkerDescriptorSet(const void* data, uint64_t tick) {
    const VkDescriptorSet set{descriptor_allocator.Commit()};
    const vk::Device& dev = device.GetLogical();
    if (large_image_entries.empty()) {
        dev.UpdateDescriptorSet(set, *descriptor_update_template, data);
        return set;
    }
    DescriptorCopyCache<VkDescriptorSet>& cache = guest_descriptor_queue.CopyCache();
    cache.Begin(tick);
    boost::container::small_vector<VkWriteDescriptorSet, 8> writes;
    boost::container::small_vector<VkCopyDescriptorSet, 8> copies;
    boost::container::small_vector<const VkDescriptorUpdateTemplateEntry*, 8> uncached;
    const auto bytes_for = [data](const VkDescriptorUpdateTemplateEntry& entry) {
        return std::span{static_cast<const std::byte*>(data) + entry.offset,
                         entry.descriptorCount * sizeof(DescriptorUpdateEntry)};
    };
    static_assert(sizeof(DescriptorUpdateEntry) == sizeof(VkDescriptorImageInfo));
    for (const VkDescriptorUpdateTemplateEntry& entry : large_image_entries) {
        const std::optional<DescriptorCopyCache<VkDescriptorSet>::Source> source = cache.Find(entry.descriptorType, bytes_for(entry));
        if (source) {
            // Both sets belong to this tick and are immutable once populated.
            // Commit() still protects the destination against in-flight reuse.
            copies.push_back({
                .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
                .pNext = nullptr,
                .srcSet = source->set,
                .srcBinding = source->binding,
                .srcArrayElement = 0,
                .dstSet = set,
                .dstBinding = entry.dstBinding,
                .dstArrayElement = 0,
                .descriptorCount = entry.descriptorCount,
            });
        } else {
            uncached.push_back(&entry);
            writes.push_back({
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = set,
                .dstBinding = entry.dstBinding,
                .dstArrayElement = 0,
                .descriptorCount = entry.descriptorCount,
                .descriptorType = entry.descriptorType,
                .pImageInfo = reinterpret_cast<const VkDescriptorImageInfo*>(
                    static_cast<const std::byte*>(data) + entry.offset),
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            });
        }
    }
    if (copies.empty()) {
        dev.UpdateDescriptorSet(set, *descriptor_update_template, data);
    } else {
        if (small_descriptor_update_template) {
            dev.UpdateDescriptorSet(set, *small_descriptor_update_template, data);
        }
        dev.UpdateDescriptorSets(writes, copies);
    }
    // Publish only after every write/copy has completed on the host. These
    // snapshots own their bytes; the descriptor upload block can be retired.
    for (const VkDescriptorUpdateTemplateEntry* entry : uncached) {
        if (!cache.Find(entry->descriptorType, bytes_for(*entry))) {
            cache.Store(entry->descriptorType, bytes_for(*entry), {set, entry->dstBinding});
        }
    }
    return set;
}

bool GraphicsPipeline::HasLinkedSamplers() const {
    return ir_draw->resource_tables->linked_samplers != 0;
}

bool GraphicsPipeline::HasLowerLeftOrigin() const {
    return ir_draw->raster->lower_left_origin != 0;
}

VkExtent2D GraphicsPipeline::GuestRenderArea() const {
    return {ir_draw->targets->render_width, ir_draw->targets->render_height};
}

Maxwell::PrimitiveTopology GraphicsPipeline::DrawTopology() const {
    return static_cast<Maxwell::PrimitiveTopology>(ir_draw->command.args.topology);
}

std::optional<VkViewport> GraphicsPipeline::PlainViewport() const {
    using VideoCommon::IR::ViewportSwizzle;
    const VideoCommon::IR::ViewportsBlock& block{*ir_draw->viewports};
    const std::array<ViewportSwizzle, 4>& swizzle{block.viewports[0].swizzle};
    const bool plain_y{swizzle[1] == ViewportSwizzle::PositiveY ||
                       (swizzle[1] == ViewportSwizzle::NegativeY &&
                        !device.IsNvViewportSwizzleSupported())};
    if (block.whole_render_area != 0 || swizzle[0] != ViewportSwizzle::PositiveX || !plain_y) {
        return std::nullopt;
    }
    return GetViewportState(device, block, 0, 1.0f, 0.0f);
}

uint32_t GraphicsPipeline::ColorWriteMask() const {
    return ir_draw->blend->written_outputs & fragment_color_write_mask;
}

void GraphicsPipeline::RequestRenderPass() {
    const Framebuffer* const framebuffer = texture_cache.GetFramebuffer();
    uint32_t color_scratch_mask{};
    if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
        const uint32_t duplicate_mask = framebuffer->DuplicateColorAttachmentMask();
        if (duplicate_mask != 0) {
            // Avoid independent Metal tile copies of
            // the same image. Keep the render-pass shape, using scratch for masked slots.
            color_scratch_mask = framebuffer->ColorScratchMask(ColorWriteMask());
        }
    }
    scheduler.RequestRenderpass(framebuffer, color_scratch_mask);
}

void GraphicsPipeline::UpdateRuntimeTextureTable(const VideoCommon::RuntimeTextureTable& table) {
    if (runtime_texture_set) {
        if (runtime_table_version == table.version && !runtime_table_scales.empty()) {
            return;
        }
        runtime_texture_set->Update(texture_cache, table);
        const std::span<const uint8_t> scales = runtime_texture_set->Scales();
        runtime_table_scales.assign(scales.begin(), scales.end());
        runtime_table_version = table.version;
        return;
    }
    if (texture_table_data && runtime_table_version == table.version) {
        return;
    }

    std::shared_ptr<std::vector<VkDescriptorImageInfo>> entries = std::make_shared<std::vector<VkDescriptorImageInfo>>();
    entries->reserve(num_runtime_image_elements + static_cast<size_t>(runtime_sampler_count));
    runtime_table_scales.clear();
    ImageView& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    for (const CompactStageInfo& info : stage_infos) {
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            if (!desc.is_direct) {
                continue;
            }
            const size_t start = entries->size();
            entries->resize(start + desc.count, VkDescriptorImageInfo{
                .imageView = null_view.Handle(desc.type),
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            });
            bool is_rescaled = false;
            for (const auto& [index, id, serial] : table.images) {
                if (index >= desc.count) {
                    break;
                }
                const ImageView& view = texture_cache.GetImageView(id);
                const VkImageView handle = view.Handle(desc.type);
                if (handle != VK_NULL_HANDLE &&
                    !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                    (*entries)[start + index].imageView = handle;
                    is_rescaled |= texture_cache.IsRescaling(view);
                }
            }
            runtime_table_scales.push_back(is_rescaled);
        }
        for (uint32_t index = 0; index < info.runtime_sampler_count; ++index) {
            const VideoCommon::SamplerId id = index < table.samplers.size() ? table.samplers[index]
                                                          : VideoCommon::NULL_SAMPLER_ID;
            const Sampler& sampler = texture_cache.GetSampler(id);
            entries->push_back({
                .sampler = sampler.HasAddedAnisotropy() ? sampler.HandleWithDefaultAnisotropy()
                                                        : sampler.Handle(),
                .imageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            });
        }
    }
    texture_table_data = std::move(entries);
    runtime_table_version = table.version;
    ++texture_table_version;
}

void GraphicsPipeline::ConfigureDraw(const RescalingPushConstant& rescaling,
                                     const RenderAreaPushConstant& render_area) {
    RequestRenderPass();
    if (!attachment_read_kinds.empty()) {
        // The shader reads all declared inputs before selecting its texel, including
        // when no sampled descriptor matched an attachment for this draw.
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                   VK_DEPENDENCY_BY_REGION_BIT, barrier);
        });
    }

    if (!build_complete.load(std::memory_order_acquire)) {
        // Completion includes failure, so a failed build cannot strand this worker.
        scheduler.Record([this](vk::CommandBuffer) {
            BuildIfQueued();
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return build_complete.load(std::memory_order_acquire); });
        });
    }
    const bool is_rescaling{texture_cache.IsRescaling()};
    std::array<float, 4> render_area_data = render_area.words;
    if (render_area.uses_render_area && HasLowerLeftOrigin()) {
        const uint32_t height = GuestRenderArea().height;
        render_area_data[2] = static_cast<float>(
            is_rescaling ? videoSettings.resolution_info.ScaleUp(height) : height);
        render_area_data[3] = 1.0f;
    }
    const bool update_rescaling{scheduler.UpdateRescaling(is_rescaling)};
    const bool bind_pipeline{scheduler.UpdateGraphicsPipeline(this)};
    if (ScaleTrace::Active()) {
        std::ofstream& log = ScaleTrace::output;
        log << " SCALE_CONSTANTS down_factor=" << std::dec
            << (is_rescaling ? videoSettings.resolution_info.down_factor : 1.0f)
            << " words=" << std::hex;
        for (const uint32_t word : rescaling.Data()) {
            log << ' ' << word;
        }
        log << std::dec << '\n';
    }
    if (bindless_heap && !bindless_heap->HasNullDescriptors()) [[unlikely]] {
        InitBindlessNullDescriptors();
    }
    // The slots this draw reads get their descriptors before it. Other draws send the writes left
    // by a draw that never reached here, while their views are alive.
    if (BindlessHeap* const heap = texture_cache.GetRuntime().Bindless();
        heap && heap->HasWrites()) {
        scheduler.Record([heap, writes = heap->TakeWrites()](vk::CommandBuffer) {
            heap->Apply(writes);
        });
    }
    if (bindless_heap) {
        // The global set is bound ahead of the per-draw set
        if (scheduler.UpdateBindlessSet()) {
            scheduler.Record(
                [heap = bindless_heap](vk::CommandBuffer cmdbuf) { heap->Bind(cmdbuf); });
        }
    }
    const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
    const uint64_t descriptor_tick{scheduler.CurrentTick()};
    if (uses_texture_table && runtime_image_count == 0) {
        const auto same_entry{[](const VkDescriptorImageInfo& lhs, const VkDescriptorImageInfo& rhs) {
            return lhs.sampler == rhs.sampler && lhs.imageView == rhs.imageView;
        }};
        if (!texture_table_data || texture_table_tick != descriptor_tick ||
            !std::ranges::equal(texture_table_scratch, *texture_table_data, same_entry)) {
            texture_table_data =
                std::make_shared<const std::vector<VkDescriptorImageInfo>>(texture_table_scratch);
            texture_table_tick = descriptor_tick;
            ++texture_table_version;
        }
    }
    if (uses_pointer_windows) {
        scheduler.Record([this, words = pointer_windows.words](vk::CommandBuffer cmdbuf) {
            if (IsBuilt()) {
                cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                     Shader::Backend::SPIRV::POINTER_WINDOWS_LAYOUT_OFFSET,
                                     sizeof(words), words.data());
            }
        });
    }
    if (!uses_texture_table) {
        const bool is_built = build_complete.load(std::memory_order_acquire);
        const bool update_factor{update_rescaling || bind_pipeline};
        const Shader::Backend::SPIRV::GraphicsPushConstants data =
            Shader::Backend::SPIRV::MakeGraphicsPushConstants(
                rescaling.Data(), is_rescaling ? videoSettings.resolution_info.down_factor : 1.0f,
                attachment_reads, render_area_data);
        const uint32_t size =
            render_area.uses_render_area
                ? static_cast<uint32_t>(sizeof(data))
                : (!attachment_read_kinds.empty()
                       ? static_cast<uint32_t>(RESCALING_LAYOUT_ATTACHMENT_READS_OFFSET +
                                          sizeof(attachment_reads))
                       : static_cast<uint32_t>(sizeof(rescaling.Data()) +
                                          (update_factor ? sizeof(float) : 0)));
        const auto record_draw = [&](const auto& constants, uint32_t bytes) {
            bool push_constants = true;
            if (is_built) {
                push_constants =
                    scheduler.UpdateGraphicsPushConstants(*pipeline_layout, &constants, bytes);
            } else {
                scheduler.InvalidateGraphicsPushConstants();
            }
            if (!push_constants) {
                scheduler.Record([this, descriptor_data, descriptor_tick,
                                  bind_pipeline](vk::CommandBuffer cmdbuf) {
                    if (!IsBuilt()) {
                        return;
                    }
                    if (bind_pipeline) {
                        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
                    }
                    if (!descriptor_update_template) {
                        return;
                    }
                    if (uses_push_descriptor) {
                        cmdbuf.PushDescriptorSetWithTemplateKHR(*descriptor_update_template,
                                                                *pipeline_layout, descriptor_set_index,
                                                                descriptor_data);
                    } else {
                        const VkDescriptorSet descriptor_set{
                            WorkerDescriptorSet(descriptor_data, descriptor_tick)};
                        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline_layout,
                                                  descriptor_set_index, descriptor_set, nullptr);
                    }
                });
            } else {
                scheduler.Record([this, descriptor_data, descriptor_tick, bind_pipeline, data = constants,
                                  size = bytes](vk::CommandBuffer cmdbuf) {
                    if (!IsBuilt()) {
                        return;
                    }
                    if (bind_pipeline) {
                        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
                    }
                    cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                         RESCALING_LAYOUT_WORDS_OFFSET, size, &data);
                    // An empty draw set has a layout but nothing to update
                    if (!descriptor_update_template) {
                        return;
                    }
                    if (uses_push_descriptor) {
                        cmdbuf.PushDescriptorSetWithTemplateKHR(*descriptor_update_template,
                                                                *pipeline_layout, descriptor_set_index,
                                                                descriptor_data);
                    } else {
                        const VkDescriptorSet descriptor_set{
                            WorkerDescriptorSet(descriptor_data, descriptor_tick)};
                        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline_layout,
                                                  descriptor_set_index, descriptor_set, nullptr);
                    }
                });
            }
        };
        if (bindless_heap) {
            // Pointer windows and sampled slots are mutually exclusive in the shader layout.
            const Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows block{
                data, pointer_windows.words};
            record_draw(block, bindless_size);
        } else {
            record_draw(data, size);
        }
    } else {
        scheduler.InvalidateGraphicsPushConstants();
        scheduler.Record([this, descriptor_data, descriptor_tick, bind_pipeline,
                          rescaling_data = rescaling.Data(),
                          is_rescaling, update_rescaling,
                          table_data = uses_texture_table ? texture_table_data : nullptr,
                          table_version = texture_table_version, reads = attachment_reads,
                          uses_render_area = render_area.uses_render_area,
                          render_area_data](vk::CommandBuffer cmdbuf) {
            if (!IsBuilt()) {
                return;
            }
            if (bind_pipeline) {
                cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
            }
            cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                 RESCALING_LAYOUT_WORDS_OFFSET, sizeof(rescaling_data),
                                 rescaling_data.data());
            if (!attachment_read_kinds.empty()) {
                cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                     RESCALING_LAYOUT_ATTACHMENT_READS_OFFSET, sizeof(reads),
                                     &reads);
            }
            if (update_rescaling || bind_pipeline) {
                const float config_down_factor{videoSettings.resolution_info.down_factor};
                const float scale_down_factor{is_rescaling ? config_down_factor : 1.0f};
                cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                     RESCALING_LAYOUT_DOWN_FACTOR_OFFSET, sizeof(scale_down_factor),
                                     &scale_down_factor);
            }
            if (uses_render_area) {
                cmdbuf.PushConstants(*pipeline_layout, device.GraphicsShaderStages(),
                                     RENDERAREA_LAYOUT_OFFSET, sizeof(render_area_data),
                                     &render_area_data);
            }
            if (runtime_texture_set) {
                // Holds the entries of the last update recorded before this draw
                texture_table_set = runtime_texture_set->Commit(descriptor_tick);
            } else if (table_data) {
                if (texture_table_set_version != table_version) {
                    texture_table_set = texture_table_allocator.Commit(texture_table_set_index);
                    boost::container::small_vector<VkWriteDescriptorSet, 4> writes;
                    const VkDescriptorImageInfo* entries{table_data->data()};
                    for (const VkDescriptorSetLayoutBinding& binding : texture_table_bindings) {
                        writes.push_back({
                            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            .pNext = nullptr,
                            .dstSet = texture_table_set,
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
                    device.GetLogical().UpdateDescriptorSets(writes, {});
                    texture_table_set_version = table_version;
                }
                if (runtime_image_count != 0) {
                    texture_table_allocator.MarkUsed(texture_table_set_index, descriptor_tick);
                }
            }
            if (runtime_texture_set || table_data) {
                // Binding the draw set leaves the table set bound. Rebinding it would make
                // MoltenVK walk every resource of the tables again.
                if (bind_pipeline || texture_table_bound_set != texture_table_set) {
                    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline_layout,
                                              descriptor_set_index + 1, texture_table_set, nullptr);
                    texture_table_bound_set = texture_table_set;
                }
            }
            // An empty draw set has a layout but nothing to update
            if (!descriptor_update_template) {
                return;
            }
            if (uses_push_descriptor) {
                cmdbuf.PushDescriptorSetWithTemplateKHR(*descriptor_update_template, *pipeline_layout,
                                                        descriptor_set_index, descriptor_data);
            } else {
                const VkDescriptorSet descriptor_set{
                    WorkerDescriptorSet(descriptor_data, descriptor_tick)};
                cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline_layout, descriptor_set_index,
                                          descriptor_set, nullptr);
            }
        });
    }
    if (dynamic_topology) {
        // Binding a pipeline with a static topology leaves the dynamic one undefined
        const VkPrimitiveTopology topology{MaxwellToVK::PrimitiveTopology(device, DrawTopology())};
        if (bind_pipeline || topology != bound_topology) {
            bound_topology = topology;
            scheduler.Record([topology](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetPrimitiveTopologyEXT(topology);
            });
        }
    }
    if (bind_pipeline && device.GetDriverID() == VK_DRIVER_ID_MOLTENVK &&
        key.state.extended_dynamic_state_3_blend != 0) {
        std::array<VkBool32, Maxwell::NumRenderTargets> setup_enables{};
        for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            const bool enabled = ir_draw->blend->targets[index].enable != 0;
            const bool integer_format = VideoCore::Surface::IsPixelFormatInteger(
                DecodeFormat(key.state.color_formats[index]));
            setup_enables[index] =
                enabled && !integer_format ? VK_TRUE : VK_FALSE;
        }
        scheduler.Record([setup_enables](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetColorBlendEnableEXT(0, setup_enables);
        });
    }
}

void GraphicsPipeline::MakePipeline(VkRenderPass render_pass) {
    FixedPipelineState::DynamicState dynamic{};
    if (!key.state.extended_dynamic_state) {
        dynamic = key.state.dynamic_state;
    } else {
        dynamic.raw1 = key.state.dynamic_state.raw1;
    }
    static_vector<VkVertexInputBindingDescription, 32> vertex_bindings;
    static_vector<VkVertexInputBindingDivisorDescriptionEXT, 32> vertex_binding_divisors;
    static_vector<VkVertexInputAttributeDescription, 32> vertex_attributes;
    if (!key.state.dynamic_vertex_input) {
        const size_t num_vertex_arrays = Maxwell::NumVertexArrays;
        for (size_t index = 0; index < num_vertex_arrays; ++index) {
            const uint32_t host_binding = vertex_input_mapping.bindings[index];
            if (host_binding >= device.GetMaxVertexInputBindings()) {
                continue;
            }
            const bool instanced = key.state.binding_divisors[index] != 0;
            const VkVertexInputRate rate =
                instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
            vertex_bindings.push_back({
                .binding = host_binding,
                .stride = key.state.vertex_strides[index],
                .inputRate = rate,
            });
            if (instanced) {
                vertex_binding_divisors.push_back({
                    .binding = host_binding,
                    .divisor = key.state.binding_divisors[index],
                });
            }
        }
        for (size_t index = 0; index < key.state.attributes.size(); ++index) {
            const FixedPipelineState::VertexAttribute& attribute = key.state.attributes[index];
            if (!attribute.enabled || !(*build_stage_infos)[0].loads.Generic(index)) {
                continue;
            }
            const VkFormat format =
                key.state.vertex_stride_workaround != 0 && attribute.buffer < num_vertex_arrays
                    ? MaxwellToVK::VertexFormat(device, attribute.Type(), attribute.Size(),
                                                attribute.offset,
                                                key.state.vertex_strides[attribute.buffer],
                                                vertex_attribute_components[index])
                    : MaxwellToVK::VertexFormat(device, attribute.Type(), attribute.Size());
            vertex_attributes.push_back({
                .location = vertex_input_mapping.locations[index],
                .binding = vertex_input_mapping.bindings[attribute.buffer],
                .format = format,
                .offset = attribute.offset,
            });
        }
    }
    ASSERT(vertex_attributes.size() <= device.GetMaxVertexInputAttributes());

    VkPipelineVertexInputStateCreateInfo vertex_input_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .vertexBindingDescriptionCount = static_cast<uint32_t>(vertex_bindings.size()),
        .pVertexBindingDescriptions = vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<uint32_t>(vertex_attributes.size()),
        .pVertexAttributeDescriptions = vertex_attributes.data(),
    };
    const VkPipelineVertexInputDivisorStateCreateInfoEXT input_divisor_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .vertexBindingDivisorCount = static_cast<uint32_t>(vertex_binding_divisors.size()),
        .pVertexBindingDivisors = vertex_binding_divisors.data(),
    };
    if (!vertex_binding_divisors.empty()) {
        vertex_input_ci.pNext = &input_divisor_ci;
    }
    const bool has_tess_stages = !is_mesh && (spv_modules[1] || spv_modules[2]);
    VkPrimitiveTopology input_assembly_topology = MaxwellToVK::PrimitiveTopology(device, key.state.topology);
    if (input_assembly_topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) {
        if (!has_tess_stages) {
            LOG_WARNING(Render_Vulkan, "Patch topology used without tessellation, using points");
            input_assembly_topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        }
    } else {
        if (has_tess_stages) {
            // The Vulkan spec requires patch list IA topology be used with tessellation
            // shader stages. Forcing it fixes a crash on some drivers
            LOG_WARNING(Render_Vulkan,
                        "Patch topology not used with tessellation, using patch list");
            input_assembly_topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        }
    }
    if (vtg) {
        // The geometry stage running as compute writes strips cut by the restart index
        switch (vtg->geometry_bindings.output_topology) {
        case Shader::OutputTopology::PointList:
            input_assembly_topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            break;
        case Shader::OutputTopology::LineStrip:
            input_assembly_topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
            break;
        case Shader::OutputTopology::TriangleStrip:
            input_assembly_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            break;
        }
    }
    const bool vtg_restart{vtg && input_assembly_topology != VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
    const VkPipelineInputAssemblyStateCreateInfo input_assembly_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .topology = input_assembly_topology,
        .primitiveRestartEnable =
            vtg_restart ||
            dynamic.primitive_restart_enable != 0 &&
                    ((input_assembly_topology != VK_PRIMITIVE_TOPOLOGY_PATCH_LIST &&
                      device.IsTopologyListPrimitiveRestartSupported()) ||
                     SupportsPrimitiveRestart(input_assembly_topology) ||
                     (input_assembly_topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST &&
                      device.IsPatchListPrimitiveRestartSupported()))
                ? VK_TRUE
                : VK_FALSE,
    };
    const VkPipelineTessellationStateCreateInfo tessellation_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .patchControlPoints = key.state.patch_control_points_minus_one.Value() + 1,
    };
    std::array<VkViewportSwizzleNV, Maxwell::NumViewports> swizzles;
    std::ranges::transform(key.state.viewport_swizzles, swizzles.begin(), UnpackViewportSwizzle);
    VkPipelineViewportSwizzleStateCreateInfoNV swizzle_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SWIZZLE_STATE_CREATE_INFO_NV,
        .pNext = nullptr,
        .flags = 0,
        .viewportCount = Maxwell::NumViewports,
        .pViewportSwizzles = swizzles.data(),
    };
    VkPipelineViewportDepthClipControlCreateInfoEXT ndc_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT,
        .pNext = nullptr,
        .negativeOneToOne = key.state.ndc_minus_one_to_one.Value() != 0 ? VK_TRUE : VK_FALSE,
    };
    const uint32_t num_viewports = std::min<uint32_t>(device.GetMaxViewports(), Maxwell::NumViewports);
    VkPipelineViewportStateCreateInfo viewport_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .viewportCount = num_viewports,
        .pViewports = nullptr,
        .scissorCount = num_viewports,
        .pScissors = nullptr,
    };
    if (device.IsNvViewportSwizzleSupported()) {
        swizzle_ci.pNext = std::exchange(viewport_ci.pNext, &swizzle_ci);
    }
    if (device.IsExtDepthClipControlSupported()) {
        ndc_info.pNext = std::exchange(viewport_ci.pNext, &ndc_info);
    }
    VkPipelineRasterizationStateCreateInfo rasterization_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthClampEnable =
            static_cast<VkBool32>(dynamic.depth_clamp_disabled == 0 ? VK_TRUE : VK_FALSE),
        .rasterizerDiscardEnable =
            static_cast<VkBool32>(dynamic.rasterize_enable == 0 ? VK_TRUE : VK_FALSE),
        .polygonMode =
            MaxwellToVK::PolygonMode(FixedPipelineState::UnpackPolygonMode(key.state.polygon_mode)),
        .cullMode = static_cast<VkCullModeFlags>(
            dynamic.cull_enable ? MaxwellToVK::CullFace(dynamic.CullFace()) : VK_CULL_MODE_NONE),
        .frontFace = MaxwellToVK::FrontFace(dynamic.FrontFace()),
        .depthBiasEnable = (dynamic.depth_bias_enable != 0 ? VK_TRUE : VK_FALSE),
        .depthBiasConstantFactor = 0.0f,
        .depthBiasClamp = 0.0f,
        .depthBiasSlopeFactor = 0.0f,
        .lineWidth = 1.0f,
    };
    const bool smooth_lines_supported =
        device.IsExtLineRasterizationSupported() && device.SupportsSmoothLines();
    const bool rectangular_lines_supported =
        device.IsExtLineRasterizationSupported() && device.SupportsRectangularLines();
    // As in OpenGL, line smoothing is ignored when rendering to a multisampled target.
    const bool is_multisampled =
        device.SupportedSampleCount(MaxwellToVK::MsaaMode(key.state.msaa_mode)) !=
        VK_SAMPLE_COUNT_1_BIT;
    const VkLineRasterizationModeEXT line_rasterization_mode =
        key.state.smooth_lines != 0 && smooth_lines_supported && !is_multisampled
            ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT
            : rectangular_lines_supported ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT
                                          : VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT;
    const bool use_line_state =
        rasterizes_lines && device.IsExtLineRasterizationSupported();
    const bool smooth_line_rasterization =
        use_line_state &&
        line_rasterization_mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
    VkPipelineRasterizationLineStateCreateInfoEXT line_state{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .lineRasterizationMode = line_rasterization_mode,
        .stippledLineEnable = VK_FALSE, // TODO
        .lineStippleFactor = 0,
        .lineStipplePattern = 0,
    };
    VkPipelineRasterizationConservativeStateCreateInfoEXT conservative_raster{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .flags = 0,
        .conservativeRasterizationMode = key.state.conservative_raster_enable != 0
                                             ? VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
                                             : VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT,
        .extraPrimitiveOverestimationSize = 0.0f,
    };
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_vertex{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .provokingVertexMode = key.state.provoking_vertex_last != 0
                                   ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
                                   : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT,
    };
    if (use_line_state) {
        line_state.pNext = std::exchange(rasterization_ci.pNext, &line_state);
    }
    if (device.IsExtConservativeRasterizationSupported()) {
        conservative_raster.pNext = std::exchange(rasterization_ci.pNext, &conservative_raster);
    }
    if (device.IsExtProvokingVertexSupported()) {
        provoking_vertex.pNext = std::exchange(rasterization_ci.pNext, &provoking_vertex);
    }

    const bool supports_alpha_output = (*build_stage_infos)[NUM_STAGES - 1].stores_frag_color[0];
    const bool emulates_alpha_dither = key.state.EmulatesAlphaToCoverageDither() &&
                                       (*build_stage_infos)[NUM_STAGES - 1].stores_frag_alpha[0];
    const VkPipelineMultisampleStateCreateInfo multisample_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .rasterizationSamples = device.SupportedSampleCount(MaxwellToVK::MsaaMode(key.state.msaa_mode)),
        .sampleShadingEnable = VK_FALSE,
        .minSampleShading = 0.0f,
        .pSampleMask = nullptr,
        .alphaToCoverageEnable = !smooth_line_rasterization && supports_alpha_output &&
                                         key.state.alpha_to_coverage_enabled != 0 &&
                                         !emulates_alpha_dither
                                     ? VK_TRUE
                                     : VK_FALSE,
        .alphaToOneEnable = !smooth_line_rasterization && supports_alpha_output &&
                                   device.SupportsAlphaToOne() &&
                                   key.state.alpha_to_one_enabled != 0
                               ? VK_TRUE
                               : VK_FALSE,
    };
    const VkPipelineDepthStencilStateCreateInfo depth_stencil_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthTestEnable = dynamic.depth_test_enable,
        .depthWriteEnable = dynamic.depth_write_enable,
        .depthCompareOp = dynamic.depth_test_enable
                              ? MaxwellToVK::ComparisonOp(dynamic.DepthTestFunc())
                              : VK_COMPARE_OP_ALWAYS,
        .depthBoundsTestEnable = dynamic.depth_bounds_enable && device.IsDepthBoundsSupported(),
        .stencilTestEnable = dynamic.stencil_enable,
        .front = GetStencilFaceState(dynamic.front),
        .back = GetStencilFaceState(dynamic.back),
        .minDepthBounds = 0.0f,
        .maxDepthBounds = 0.0f,
    };
    if (dynamic.depth_bounds_enable && !device.IsDepthBoundsSupported()) {
        LOG_WARNING(Render_Vulkan, "Depth bounds is enabled but not supported");
    }
    static_vector<VkPipelineColorBlendAttachmentState, Maxwell::NumRenderTargets> cb_attachments;
    const size_t num_attachments{NumAttachments(key.state)};
    for (size_t index = 0; index < num_attachments; ++index) {
        static constexpr std::array mask_table{
            VK_COLOR_COMPONENT_R_BIT,
            VK_COLOR_COMPONENT_G_BIT,
            VK_COLOR_COMPONENT_B_BIT,
            VK_COLOR_COMPONENT_A_BIT,
        };
        const FixedPipelineState::BlendingAttachment& blend{key.state.attachments[index]};
        const std::array mask{blend.Mask()};
        VkColorComponentFlags write_mask{};
        for (size_t i = 0; i < mask_table.size(); ++i) {
            write_mask |= mask[i] ? mask_table[i] : 0;
        }
        // Blending is not defined for integer formats.
        const bool disable_integer_blend =
            VideoCore::Surface::IsPixelFormatInteger(DecodeFormat(key.state.color_formats[index]));
        cb_attachments.push_back({
            .blendEnable = blend.enable != 0 && !disable_integer_blend,
            .srcColorBlendFactor = MaxwellToVK::BlendFactor(blend.SourceRGBFactor()),
            .dstColorBlendFactor = MaxwellToVK::BlendFactor(blend.DestRGBFactor()),
            .colorBlendOp = MaxwellToVK::BlendEquation(blend.EquationRGB()),
            .srcAlphaBlendFactor = MaxwellToVK::BlendFactor(blend.SourceAlphaFactor()),
            .dstAlphaBlendFactor = MaxwellToVK::BlendFactor(blend.DestAlphaFactor()),
            .alphaBlendOp = MaxwellToVK::BlendEquation(blend.EquationAlpha()),
            .colorWriteMask = write_mask,
        });
    }
    const VkPipelineColorBlendStateCreateInfo color_blend_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .logicOpEnable = dynamic.logic_op_enable != 0,
        .logicOp = static_cast<VkLogicOp>(dynamic.logic_op.Value()),
        .attachmentCount = static_cast<uint32_t>(cb_attachments.size()),
        .pAttachments = cb_attachments.data(),
        .blendConstants = {},
    };
    boost::container::static_vector<VkDynamicState, 29> dynamic_states = BuildGraphicsDynamicStates(
        key.state, device.CanUseDepthBoundsDynamicState(), dynamic_topology);
    if (is_mesh) {
        dynamic_states.erase(
            std::remove_if(dynamic_states.begin(), dynamic_states.end(), IsVertexInputState),
            dynamic_states.end());
    }
    const VkPipelineDynamicStateCreateInfo dynamic_state_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .dynamicStateCount = static_cast<uint32_t>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .requiredSubgroupSize = GuestWarpSize,
    };
    static_vector<VkPipelineShaderStageCreateInfo, 5> shader_stages;
    for (size_t stage = 0; stage < Maxwell::MaxShaderStage; ++stage) {
        if (!spv_modules[stage]) {
            continue;
        }
        VkPipelineShaderStageCreateInfo& stage_ci =
            shader_stages.emplace_back(VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = StageFlag((*build_stage_infos)[stage], stage),
                .module = *spv_modules[stage],
                .pName = "main",
                .pSpecializationInfo = nullptr,
            });
        // Task and mesh programs index their outputs with the thread's position in its warp
        if (is_mesh && device.IsExtSubgroupSizeControlSupported() &&
            device.IsGuestWarpSizeSupported(stage_ci.stage)) {
            stage_ci.pNext = &subgroup_size_ci;
        }
    }
    VkPipelineCreateFlags flags{};
    if (device.IsKhrPipelineExecutablePropertiesEnabled()) {
        flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    }
    pipeline = Timing::Measure(Timing::current, Timing::Phase::NativeGraphics, [&] { return device.GetLogical().CreateGraphicsPipeline(
        {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = flags,
            .stageCount = static_cast<uint32_t>(shader_stages.size()),
            .pStages = shader_stages.data(),
            .pVertexInputState = is_mesh ? nullptr : &vertex_input_ci,
            .pInputAssemblyState = is_mesh ? nullptr : &input_assembly_ci,
            .pTessellationState = is_mesh ? nullptr : &tessellation_ci,
            .pViewportState = &viewport_ci,
            .pRasterizationState = &rasterization_ci,
            .pMultisampleState = &multisample_ci,
            .pDepthStencilState = &depth_stencil_ci,
            .pColorBlendState = &color_blend_ci,
            .pDynamicState = &dynamic_state_ci,
            .layout = *pipeline_layout,
            .renderPass = render_pass,
            .subpass = 0,
            .basePipelineHandle = nullptr,
            .basePipelineIndex = 0,
        },
        *pipeline_cache); });
    LOG_INFO(Render_Vulkan, "TEMP pipe {:016x} frag={:016x} vert={:016x} key={:016x} depth={} cmp={} blend={}", // TEMP
             reinterpret_cast<uint64_t>(*pipeline), key.unique_hashes[5], key.unique_hashes[1], key.Hash(),
             depth_stencil_ci.depthTestEnable, static_cast<int>(depth_stencil_ci.depthCompareOp),
             color_blend_ci.attachmentCount ? color_blend_ci.pAttachments[0].blendEnable : 0); // TEMP
    if (device.IsKhrPipelineExecutablePropertiesEnabled()) { // TEMP: compiler statistics per stage
        const vk::Device& dev{device.GetLogical()};
        const auto props{dev.GetPipelineExecutablePropertiesKHR(*pipeline)};
        for (uint32_t e = 0; e < props.size(); ++e) {
            std::string line;
            for (const VkPipelineExecutableStatisticKHR& st : dev.GetPipelineExecutableStatisticsKHR(*pipeline, e)) {
                uint64_t v = 0;
                switch (st.format) {
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: v = st.value.b32; break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: v = static_cast<uint64_t>(st.value.i64); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: v = st.value.u64; break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: v = static_cast<uint64_t>(st.value.f64); break;
                default: break;
                }
                line += fmt::format(" {}={}", st.name, v);
            }
            LOG_INFO(Render_Vulkan, "TEMP stats {:016x} {}:{}", reinterpret_cast<uint64_t>(*pipeline), props[e].name, line);
        }
    }
}

void GraphicsPipeline::Validate() {
    size_t num_images{};
    for (const CompactStageInfo& info : stage_infos) {
        num_images += Shader::NumDescriptors(info.texture_buffer_descriptors);
        num_images += Shader::NumDescriptors(info.image_buffer_descriptors);
        num_images += Shader::NumDescriptors(info.texture_descriptors);
        num_images += Shader::NumDescriptors(info.image_descriptors);
    }
    if (vtg) {
        for (const VtgState::Stage& stage : vtg->stages) {
            num_images += Shader::NumDescriptors(stage.guest_info.texture_buffer_descriptors);
            num_images += Shader::NumDescriptors(stage.guest_info.image_buffer_descriptors);
            num_images += Shader::NumDescriptors(stage.guest_info.texture_descriptors);
            num_images += Shader::NumDescriptors(stage.guest_info.image_descriptors);
        }
    }
    ASSERT(num_images == num_image_elements);
}
} // namespace Vulkan
