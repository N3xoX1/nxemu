// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Geometry stages and transform feedback of RasterizerMetal, which run as compute

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <span>
#include <tuple>

#include <boost/container/small_vector.hpp>

#include "video_settings.h"
#include "common/alignment.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/renderer_metal/metal_options.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_rasterizer.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/transform_feedback.h"

namespace Metal {

bool RasterizerMetal::PrepareVtgDispatch(const VtgEmulation& vtg, VtgStageBindings& bindings,
                                         VtgArguments& arguments) {
    using Shader::VTG_LOCAL_SIZE;
    namespace DrawInfo = Shader::VtgDrawInfo;
    static constexpr uint32_t MAX_INVOCATIONS = 1U << 20;
    static constexpr uint64_t MAX_SCRATCH_SIZE = 256ULL << 20;

    const uint32_t verts_per_prim = vtg.geometry_bindings.vertices_per_primitive;
    const uint32_t indices_per_prim = vtg.geometry_bindings.indices_per_primitive;
    const auto scratch_fits = [&](uint64_t vertices, uint64_t primitives) {
        return vertices <= MAX_INVOCATIONS && primitives <= MAX_INVOCATIONS &&
               (vertices * vtg.vertex_stride +
                primitives * (uint64_t{verts_per_prim} * vtg.geometry_stride + indices_per_prim)) *
                       sizeof(uint32_t) <=
                   MAX_SCRATCH_SIZE;
    };

    uint32_t vertex_count = 0;
    uint32_t instance_count = 0;
    uint32_t primitive_count = 0;
    uint64_t total_vertices = 0;
    uint64_t total_primitives = 0;
    if (bindings.is_indirect) {
        const auto [args_buf, args_off] = m_buffer_cache.GetDrawIndirectBuffer();
        if (args_buf == nullptr || args_buf->Handle() == nullptr) {
            return false;
        }
        bindings.indirect_args_buffer = args_buf->Handle();
        bindings.indirect_args_offset = args_off;

        uint32_t requested = 0;
        if (vtg.feedback_buffer && vtg.feedback_buffer->contents() != nullptr) {
            uint32_t* const words = static_cast<uint32_t*>(vtg.feedback_buffer->contents());
            requested = std::atomic_ref<uint32_t>(words[0]).load(std::memory_order_relaxed);
        }
        const uint64_t largest = (std::max<uint64_t>)(vtg.largest_draw, requested);
        vtg.indirect_capacity = static_cast<uint32_t>(
            (std::min<uint64_t>)((std::max<uint64_t>)(vtg.indirect_capacity, 2 * std::bit_ceil(largest)),
                            MAX_INVOCATIONS));
        while (vtg.indirect_capacity > VTG_LOCAL_SIZE &&
               !scratch_fits(vtg.indirect_capacity, vtg.indirect_capacity)) {
            vtg.indirect_capacity /= 2;
        }
        bindings.indirect_capacity = vtg.indirect_capacity;
        total_vertices = vtg.indirect_capacity;
        total_primitives = vtg.indirect_capacity;
    } else {
        vertex_count = bindings.vertex_count;
        instance_count = bindings.instance_count;
        primitive_count = Shader::VtgPrimitiveCount(vtg.topology, vertex_count);
        total_vertices = uint64_t{vertex_count} * instance_count;
        total_primitives = uint64_t{primitive_count} * instance_count;
        if (!bindings.is_indexed) {
            vtg.largest_draw = (std::max)(vtg.largest_draw, total_vertices);
            vtg.has_largest_draw = true;
            if (vtg.feedback_buffer && vtg.feedback_buffer->contents() != nullptr) {
                uint32_t* const words = static_cast<uint32_t*>(vtg.feedback_buffer->contents());
                const uint32_t requested =
                    std::atomic_ref<uint32_t>(words[0]).load(std::memory_order_relaxed);
                if (requested > vtg.largest_draw) {
                    vtg.largest_draw = requested;
                }
                // Clear the truncation flag now that largest_draw has absorbed the
                // fallback/feedback size so subsequent indirect draws stay on the GPU.
                std::atomic_ref<uint32_t>(words[1]).store(0u, std::memory_order_relaxed);
            }
        }
    }

    const bool fits = scratch_fits(total_vertices, total_primitives);
    if (!fits) {
        LOG_WARNING(Render_Metal,
                    "VTG draw of {} vertices and {} instances is too large to run as compute",
                    vertex_count, instance_count);
    }
    if ((!bindings.is_indirect && total_primitives == 0) || !fits) {
        return false;
    }

    const uint32_t vertex_invocations =
        Common::AlignUp(static_cast<uint32_t>(total_vertices), VTG_LOCAL_SIZE);
    const uint32_t geometry_invocations =
        Common::AlignUp(static_cast<uint32_t>(total_primitives), VTG_LOCAL_SIZE);
    const uint32_t output_vertices = geometry_invocations * verts_per_prim;
    const uint32_t output_indices = geometry_invocations * indices_per_prim;
    const bool emits_points =
        vtg.geometry_bindings.output_topology == Shader::OutputTopology::PointList;

    const uint64_t vertex_size = uint64_t{vertex_invocations} * vtg.vertex_stride * sizeof(uint32_t);
    const uint64_t geometry_size = uint64_t{output_vertices + 1} * vtg.geometry_stride * sizeof(uint32_t);
    const uint64_t index_size = uint64_t{output_indices} * sizeof(uint32_t);

    const StagingBufferRef info_ref =
        m_staging_pool.Request(DrawInfo::NUM_WORDS * sizeof(uint32_t), MemoryUsage::Upload);
    const StagingBufferRef vertex_out =
        m_staging_pool.Request(vertex_size, MemoryUsage::DeviceLocal);
    const StagingBufferRef geometry_out = m_staging_pool.Request(
        geometry_size, emits_points ? MemoryUsage::Upload : MemoryUsage::DeviceLocal);
    const StagingBufferRef index_out = m_staging_pool.Request(
        index_size, emits_points ? MemoryUsage::Upload : MemoryUsage::DeviceLocal);
    if (info_ref.buffer == nullptr || vertex_out.buffer == nullptr ||
        geometry_out.buffer == nullptr || index_out.buffer == nullptr) {
        LOG_WARNING(Render_Metal, "VTG scratch allocation failed ({} / {} / {} bytes)", vertex_size,
                    geometry_size, index_size);
        return false;
    }

    constexpr uint64_t SSBO_ALIGN = 16;
    const uint64_t null_addr = m_buffer_cache_runtime.GetNullBufferAddress();
    const auto guest_addr = [&](const std::tuple<Buffer*, uint32_t, uint32_t>& binding,
                                uint32_t& misalignment) -> uint64_t {
        const auto [buf, off, sz] = binding;
        misalignment = 0;
        if (buf == nullptr || buf->Handle() == nullptr) {
            return null_addr != 0 ? null_addr : info_ref.gpu_address;
        }
        const uint64_t aligned = Common::AlignDown(uint64_t{off}, SSBO_ALIGN);
        misalignment = static_cast<uint32_t>(off - aligned);
        return buf->GpuAddress() + aligned;
    };

    std::array<uint32_t, IR::VertexBuffersBlock::Count> misalignments{};
    uint32_t index_misalignment = 0;
    arguments.vertex.push_back(info_ref.gpu_address);
    arguments.vertex.push_back(vertex_out.gpu_address);
    arguments.vertex.push_back(
        bindings.is_indexed ? guest_addr(m_buffer_cache.IndexBufferBinding(), index_misalignment)
                            : info_ref.gpu_address);
    for (const auto& [stream, binding_idx] : vtg.vertex_bindings.vertex_buffers) {
        if (vtg.uses_constant_attributes && stream == vtg.constant_binding) {
            misalignments[stream] = 0;
            arguments.vertex.push_back(null_addr != 0 ? null_addr : info_ref.gpu_address);
        } else {
            arguments.vertex.push_back(
                guest_addr(m_buffer_cache.VertexBufferBinding(stream), misalignments[stream]));
        }
    }

    std::array<uint32_t, DrawInfo::NUM_WORDS> words{};
    const uint32_t index_bytes = bindings.index_bytes;
    words[DrawInfo::VERTEX_COUNT] = vertex_count;
    words[DrawInfo::INSTANCE_COUNT] = std::max(instance_count, 1U);
    words[DrawInfo::BASE_VERTEX] = bindings.base_vertex;
    words[DrawInfo::BASE_INSTANCE] = bindings.base_instance;
    words[DrawInfo::INDEX_SIZE] = index_bytes;
    words[DrawInfo::INDEX_OFFSET] =
        index_misalignment + (bindings.is_indexed ? bindings.first_index * index_bytes : 0);
    words[DrawInfo::PRIMITIVE_COUNT] = primitive_count;
    words[DrawInfo::INDEX_MASK] =
        index_bytes == 1 ? 0xffU : (index_bytes == 2 ? 0xffffU : 0xffffffffU);
    for (size_t index = 0; index < DrawInfo::NUM_ATTRIBUTES; ++index) {
        const IR::VertexInputBlock::Attribute& attribute = ir_draw->vertex_input->attributes[index];
        uint32_t* const attribute_words =
            &words[DrawInfo::ATTRIBUTES + index * DrawInfo::ATTRIBUTE_WORDS];
        if (attribute.enable == 0) {
            attribute_words[DrawInfo::ATTRIBUTE_OFFSET] = 0;
            attribute_words[DrawInfo::ATTRIBUTE_STRIDE] = 0;
            attribute_words[DrawInfo::ATTRIBUTE_INSTANCED] = 0;
            attribute_words[DrawInfo::ATTRIBUTE_DIVISOR] = 0;
        } else {
            const uint32_t stream = attribute.buffer;
            const uint32_t divisor = ir_draw->vertex_input->divisors[stream];
            attribute_words[DrawInfo::ATTRIBUTE_OFFSET] = misalignments[stream] + attribute.offset;
            attribute_words[DrawInfo::ATTRIBUTE_STRIDE] =
                ir_draw->vertex_buffers->buffers[stream].stride;
            attribute_words[DrawInfo::ATTRIBUTE_INSTANCED] = divisor != 0 ? 1 : 0;
            attribute_words[DrawInfo::ATTRIBUTE_DIVISOR] = divisor;
        }
    }
    std::memcpy(info_ref.mapped_span.data(), words.data(), sizeof(words));
    MemoryAllocator::FlushRange(info_ref.buffer, info_ref.offset, sizeof(words));

    if (emits_points) {
        // Unwritten point indices reference the NaN sentinel vertex so they clip away.
        uint32_t* const idx_dst = reinterpret_cast<uint32_t*>(index_out.mapped_span.data());
        std::fill_n(idx_dst, output_indices, output_vertices);
        MemoryAllocator::FlushRange(index_out.buffer, index_out.offset, index_size);

        constexpr uint32_t QUIET_NAN = 0x7fc00000U;
        const uint64_t sentinel_offset = uint64_t{output_vertices} * vtg.geometry_stride * sizeof(uint32_t);
        const uint64_t sentinel_size = uint64_t{vtg.geometry_stride} * sizeof(uint32_t);
        uint32_t* const sent_dst =
            reinterpret_cast<uint32_t*>(geometry_out.mapped_span.data() + sentinel_offset);
        std::fill_n(sent_dst, vtg.geometry_stride, QUIET_NAN);
        MemoryAllocator::FlushRange(geometry_out.buffer, geometry_out.offset + sentinel_offset,
                                    sentinel_size);
    }

    arguments.geometry = {
        info_ref.gpu_address,
        vertex_out.gpu_address,
        geometry_out.gpu_address,
        index_out.gpu_address,
    };

    bindings.vertex_invocations = vertex_invocations;
    bindings.geometry_invocations = geometry_invocations;
    bindings.output_vertices = output_vertices;
    bindings.output_indices = output_indices;
    bindings.total_primitives = static_cast<uint32_t>(total_primitives);
    bindings.info_buffer = info_ref;
    bindings.vertex_out = vertex_out;
    bindings.geometry_out = geometry_out;
    bindings.index_out = index_out;
    bindings.index_size = index_size;
    bindings.emits_points = emits_points;
    return true;
}

bool RasterizerMetal::RecordVtgDispatch(
    GraphicsPipeline& pipeline, const VtgEmulation& vtg, const VtgStageBindings& bindings,
    const std::array<StageResources, NUM_PIPELINE_STAGES>& stages, VtgDispatch& out) {
    if (!bindings.runs) {
        return false;
    }

    const StageResources& vertex_stage = stages[static_cast<size_t>(PipelineStage::Vertex)];
    const StageResources& geometry_stage = stages[static_cast<size_t>(PipelineStage::Geometry)];
    if (vertex_stage.resources_failed || geometry_stage.resources_failed ||
        bindings.passthrough_arg_buffer.buffer == nullptr || bindings.index_out.buffer == nullptr) {
        return false;
    }

    m_scheduler.RequestOutsideRenderPassOperationContext();

    PatchedIndirect indirect_commands{};
    if (bindings.is_indirect) {
        if (!vtg.feedback_buffer) {
            vtg.feedback_buffer =
                m_memory_allocator.CreateBuffer(2 * sizeof(uint32_t), MemoryUsage::Download);
            if (vtg.feedback_buffer && vtg.feedback_buffer->contents() != nullptr) {
                std::memset(vtg.feedback_buffer->contents(), 0, 2 * sizeof(uint32_t));
            }
        }
        if (!vtg.feedback_buffer || bindings.indirect_args_buffer == nullptr) {
            return false;
        }
        indirect_commands = m_buffer_cache_runtime.GetIndexPass().PrepareVtgIndirect(
            bindings.indirect_args_buffer, bindings.indirect_args_offset,
            bindings.info_buffer.buffer, static_cast<uint32_t>(bindings.info_buffer.offset),
            vtg.feedback_buffer.get(), 0, static_cast<uint32_t>(vtg.topology),
            bindings.indirect_capacity, vtg.geometry_bindings.indices_per_primitive,
            bindings.indirect_instance_mask);
        if (!indirect_commands.valid) {
            return false;
        }
    }

    GraphicsPipeline* const pipeline_ptr = &pipeline;
    const uint32_t vertex_groups = bindings.vertex_invocations / Shader::VTG_LOCAL_SIZE;
    const uint32_t geometry_groups = bindings.geometry_invocations / Shader::VTG_LOCAL_SIZE;

    const float vtg_down_factor =
        m_texture_cache.IsRescaling() ? videoSettings.resolution_info.down_factor : 1.0f;
    // The kernels read the rescaling masks at the start of the block and the pointer windows
    // after the graphics push constants, as the stages they come from do
    const auto vtg_push_size = [&](PipelineStage stage, bool rescaling) -> uint32_t {
        const CompactStageInfo* const info = pipeline.StageInfo(stage);
        if (info != nullptr && info->uses_pointer_windows) {
            return static_cast<uint32_t>(
                sizeof(Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows));
        }
        return rescaling ? static_cast<uint32_t>(sizeof(Shader::Backend::SPIRV::RescalingLayout)) : 0;
    };
    const auto vtg_push = [&](const StageResources& stage) {
        return Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows{
            .base = Shader::Backend::SPIRV::MakeGraphicsPushConstants(
                stage.rescaling_masks, vtg_down_factor, Shader::Backend::SPIRV::NO_ATTACHMENT_READS,
                {}),
            .pointer_windows = m_pointer_windows.words,
        };
    };
    const uint32_t vtg_vs_push_size = vtg_push_size(PipelineStage::Vertex, vertex_stage.uses_rescaling);
    const uint32_t vtg_gs_push_size =
        vtg_push_size(PipelineStage::Geometry, geometry_stage.uses_rescaling);
    const Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows vtg_vs_push =
        vtg_push(vertex_stage);
    const Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows vtg_gs_push =
        vtg_push(geometry_stage);

    m_scheduler.Record([pipeline_ptr, vertex_arg = vertex_stage.argument_buffer,
                        vertex_table = vertex_stage.table_argument_buffer, vertex_groups,
                        indirect_commands, vtg_vs_push_size, vtg_vs_push](CommandContext& context) {
        pipeline_ptr->WaitBuilt();
        MTL::ComputePipelineState* const state = pipeline_ptr->VtgVertexHandle();
        if (state == nullptr) {
            return;
        }
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setComputePipelineState(state);
        if (vertex_arg.buffer != nullptr) {
            encoder->setBuffer(vertex_arg.buffer, vertex_arg.offset,
                               BindingMap::ARGUMENT_BUFFER_INDEX);
        }
        if (vertex_table.buffer != nullptr) {
            encoder->setBuffer(vertex_table.buffer, vertex_table.offset,
                               BindingMap::COMPUTE_TABLE_ARGUMENT_BUFFER_INDEX);
        }
        if (vtg_vs_push_size != 0) {
            encoder->setBytes(&vtg_vs_push, vtg_vs_push_size,
                              BindingMap::COMPUTE_PUSH_CONSTANT_INDEX);
        }
        if (indirect_commands.valid) {
            encoder->dispatchThreadgroups(indirect_commands.buffer, indirect_commands.offset,
                                          MTL::Size::Make(Shader::VTG_LOCAL_SIZE, 1, 1));
        } else {
            encoder->dispatchThreadgroups(MTL::Size::Make(vertex_groups, 1, 1),
                                          MTL::Size::Make(Shader::VTG_LOCAL_SIZE, 1, 1));
        }
    });

    if (!bindings.emits_points && bindings.index_size > 0) {
        m_scheduler.Record([index_buf = bindings.index_out.buffer,
                            index_offset = bindings.index_out.offset,
                            index_size = bindings.index_size](CommandContext& context) {
            BlitEncoder blit = context.RequestBlit();
            if (blit == nullptr) {
                return;
            }
            blit->fillBuffer(index_buf, NS::Range::Make(index_offset, index_size), 0xFF);
        });
    }

    m_scheduler.Record([pipeline_ptr, geometry_arg = geometry_stage.argument_buffer,
                        geometry_table = geometry_stage.table_argument_buffer, geometry_groups,
                        indirect_commands, vtg_gs_push_size, vtg_gs_push](CommandContext& context) {
        pipeline_ptr->WaitBuilt();
        MTL::ComputePipelineState* const state = pipeline_ptr->VtgGeometryHandle();
        if (state == nullptr) {
            return;
        }
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setComputePipelineState(state);
        if (geometry_arg.buffer != nullptr) {
            encoder->setBuffer(geometry_arg.buffer, geometry_arg.offset,
                               BindingMap::ARGUMENT_BUFFER_INDEX);
        }
        if (geometry_table.buffer != nullptr) {
            encoder->setBuffer(geometry_table.buffer, geometry_table.offset,
                               BindingMap::COMPUTE_TABLE_ARGUMENT_BUFFER_INDEX);
        }
        if (vtg_gs_push_size != 0) {
            encoder->setBytes(&vtg_gs_push, vtg_gs_push_size,
                              BindingMap::COMPUTE_PUSH_CONSTANT_INDEX);
        }
        if (indirect_commands.valid) {
            encoder->dispatchThreadgroups(indirect_commands.buffer,
                                          indirect_commands.offset + 3 * sizeof(uint32_t),
                                          MTL::Size::Make(Shader::VTG_LOCAL_SIZE, 1, 1));
        } else {
            encoder->dispatchThreadgroups(MTL::Size::Make(geometry_groups, 1, 1),
                                          MTL::Size::Make(Shader::VTG_LOCAL_SIZE, 1, 1));
        }
    });

    out.vertex_arg_buffer = bindings.passthrough_arg_buffer;
    out.index_buffer = bindings.index_out.buffer;
    out.index_gpu_address = bindings.index_out.gpu_address - bindings.index_out.offset;
    out.index_offset = bindings.index_out.offset;
    out.index_count = bindings.total_primitives * vtg.geometry_bindings.indices_per_primitive;
    if (indirect_commands.valid) {
        out.indirect_draw_buffer = indirect_commands.buffer;
        out.indirect_draw_offset = indirect_commands.offset + 6 * sizeof(uint32_t);
    }
    return true;
}

bool RasterizerMetal::RecordXfbCapture(
    GraphicsPipeline& pipeline, const GeometryEmulation& xfb,
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology, bool is_indexed, uint32_t count,
    uint32_t first_index, uint32_t base_vertex, uint32_t num_instances,
    const std::array<StageResources, NUM_PIPELINE_STAGES>& stages,
    std::span<const BufferBinding> vertex_bindings, uint32_t enabled_vertex_slots) {
    m_scheduler.RequestOutsideRenderPassOperationContext();

    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

    const auto refuse = [&](const char* why) {
        static std::atomic<uint64_t> refused{0};
        const uint64_t n = refused.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || n % 10000 == 0) {
            LOG_WARNING(Render_Metal, "XFB capture refused ({}), {} so far", why, n);
        }
        return false;
    };

    if (count == 0 || num_instances == 0) {
        return refuse("empty draw");
    }

    const IndexBufferBinding& index_binding = m_buffer_cache_runtime.GetIndexBinding();
    Topology effective_topology = topology;
    IndexFormat index_format = IndexFormat::UnsignedInt;
    MTL::Buffer* index_source = nullptr;
    uint64_t index_source_offset = 0;
    bool source_indexed = false;

    if (index_binding.converted) {
        if (ConvertedPrimitive(topology) != MTL::PrimitiveTypeTriangle) {
            return refuse("rewritten topology is not a triangle list");
        }
        effective_topology = Topology::Triangles;
        source_indexed = true;
        index_source = index_binding.buffer;
        index_source_offset = index_binding.offset;
    } else if (is_indexed) {
        if (!index_binding.valid || index_binding.buffer == nullptr) {
            return refuse("indexed draw with no index binding");
        }
        const uint32_t index_size = index_binding.type == MTL::IndexTypeUInt32 ? 4 : 2;
        index_format = index_binding.type == MTL::IndexTypeUInt32 ? IndexFormat::UnsignedInt
                                                                  : IndexFormat::UnsignedShort;
        source_indexed = true;
        index_source = index_binding.buffer;
        index_source_offset =
            index_binding.offset +
            (index_binding.first_index_baked ? 0ull : uint64_t{first_index} * index_size);
    }

    const uint32_t verts_per_prim = IndexPass::VerticesPerPrimitive(effective_topology);
    if (verts_per_prim == 0) {
        return refuse("topology has no primitive expansion");
    }
    const uint32_t primitives = IndexPass::PrimitiveCount(effective_topology, count);
    if (primitives == 0) {
        return refuse("no complete primitives");
    }
    const uint32_t per_instance_vertices = primitives * verts_per_prim;
    const uint64_t total_primitives = uint64_t{primitives} * num_instances;
    const uint64_t captured_vertices_u64 = uint64_t{per_instance_vertices} * num_instances;

    constexpr uint64_t FLOAT4 = 16;
    constexpr uint64_t MAX_XFB_CAPTURE_BYTES = 64ull * 1024 * 1024;
    const uint64_t captured_bytes = captured_vertices_u64 * xfb.input_stride * FLOAT4;
    if (captured_vertices_u64 == 0 || captured_vertices_u64 > std::numeric_limits<uint32_t>::max() ||
        captured_bytes == 0 || captured_bytes > MAX_XFB_CAPTURE_BYTES) {
        return refuse("capture size out of range");
    }
    const uint32_t captured_vertices = static_cast<uint32_t>(captured_vertices_u64);

    ConvertedIndices order = m_buffer_cache_runtime.GetIndexPass().ExpandPrimitives(
        effective_topology, index_format, source_indexed, count, base_vertex, index_source,
        static_cast<uint32_t>(index_source_offset));
    if (!order.valid || order.buffer == nullptr || order.num_indices != per_instance_vertices) {
        // buffer checked explicitly: a non-indexed expansion can report valid
        // with nothing behind it, and setBuffer(nullptr) crashes in the driver.
        return refuse("could not flatten the primitives");
    }

    // Never a shared growing buffer: growth reallocates and invalidates both
    // earlier segments and in-flight lambdas' pointers.
    MTL::Buffer* const capture =
        m_transform_feedback.AcquireCaptureSegment(static_cast<uint32_t>(captured_bytes));
    if (capture == nullptr) {
        return refuse("no capture buffer");
    }

    GraphicsPipeline* const pipeline_ptr = &pipeline;
    MTL::Buffer* const null_buffer = m_buffer_cache_runtime.GetNullBuffer();
    const StageResources& vertex_stage = stages[static_cast<size_t>(PipelineStage::Vertex)];
    boost::container::small_vector<BufferBinding, 8> streams;
    for (const BufferBinding& binding : vertex_bindings) {
        streams.push_back(binding);
    }
    // The lambda holds a raw pointer past the pool's own lifetime.
    capture->retain();
    const std::array<uint32_t, 2> draw_base = m_capture_draw_base;
    m_scheduler.Record([pipeline_ptr, capture, order, per_instance_vertices, num_instances,
                        enabled_vertex_slots, null_buffer, vertex_stage, draw_base,
                        streams = std::move(streams)](CommandContext& context) {
        const auto release_capture = [capture]() { capture->release(); };
        const struct Releaser {
            const decltype(release_capture)& fn;
            ~Releaser() {
                fn();
            }
        } releaser{release_capture};
        pipeline_ptr->WaitBuilt();
        MTL::ComputePipelineState* const state = pipeline_ptr->CaptureHandle();
        if (state == nullptr) {
            DROP_DRAW("xfb capture: no capture pipeline");
            return;
        }
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            DROP_DRAW("xfb capture: no compute encoder");
            return;
        }
        encoder->setComputePipelineState(state);

        if (vertex_stage.argument_buffer.buffer != nullptr) {
            encoder->setBuffer(vertex_stage.argument_buffer.buffer,
                               vertex_stage.argument_buffer.offset,
                               BindingMap::ARGUMENT_BUFFER_INDEX);
        }

        constexpr size_t MAX_VERTEX_SLOTS =
            BindingMap::MAX_BUFFER_SLOTS - BindingMap::VERTEX_BUFFER_BASE;
        const size_t slot_count = std::min<size_t>(streams.size(), MAX_VERTEX_SLOTS);
        for (size_t index = 0; index < slot_count; ++index) {
            if ((enabled_vertex_slots & (1u << index)) == 0) {
                continue;
            }
            const uint32_t slot = BindingMap::VERTEX_BUFFER_BASE + static_cast<uint32_t>(index);
            if (IsCaptureReservedBufferSlot(slot)) {
                continue;
            }
            MTL::Buffer* const buffer =
                streams[index].buffer != nullptr ? streams[index].buffer : null_buffer;
            if (buffer == nullptr) {
                continue;
            }
            const uint64_t offset = streams[index].buffer != nullptr ? streams[index].offset : 0;
            encoder->setBuffer(buffer, offset, slot);
        }

        encoder->setBuffer(order.buffer, order.offset, CAPTURE_INDEX_BUFFER_INDEX);
        encoder->setBuffer(capture, 0, CAPTURE_OUTPUT_BUFFER_INDEX);

        // Without the stream sizes a guest-supplied index addresses raw memory
        // unchecked and eventually faults the GPU, killing the queue.
        std::array<uint32_t, CAPTURE_DRAW_BASE_SLOT + 2> limits{};
        for (size_t index = 0; index < slot_count; ++index) {
            const uint32_t slot = BindingMap::VERTEX_BUFFER_BASE + static_cast<uint32_t>(index);
            if (slot >= limits.size()) {
                break;
            }
            if (IsCaptureReservedBufferSlot(slot)) {
                limits[index] = 0;
                const bool stream_is_live = (enabled_vertex_slots & (1u << index)) != 0 &&
                                            streams[index].buffer != nullptr &&
                                            streams[index].size != 0;
                if (stream_is_live) {
                    static std::atomic<uint32_t> collisions{0};
                    const uint32_t n = collisions.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 4 || n % 1000 == 0) {
                        LOG_WARNING(Render_Metal,
                                    "Vertex stream {} is bound ({} bytes) but wants buffer slot "
                                    "{}, which the capture and geometry kernels reserve ({} so "
                                    "far): its attributes come out as zeroes",
                                    index, streams[index].size, slot, n);
                    }
                }
                continue;
            }
            limits[index] = streams[index].buffer != nullptr ? streams[index].size : 0u;
        }
        limits[CAPTURE_DRAW_BASE_SLOT] = draw_base[0];
        limits[CAPTURE_DRAW_BASE_SLOT + 1] = draw_base[1];
        encoder->setBytes(limits.data(), limits.size() * sizeof(uint32_t), CAPTURE_LIMITS_BUFFER_INDEX);

        const uint32_t width =
            std::min<uint32_t>(static_cast<uint32_t>(state->maxTotalThreadsPerThreadgroup()), 32);
        encoder->dispatchThreads(MTL::Size::Make(per_instance_vertices, num_instances, 1),
                                 MTL::Size::Make(std::max(width, 1u), 1, 1));
    });

    // Into the cache buffers VideoCommon bound this draw: frame end is too late
    // for a draw consuming the capture later in the same frame.
    const std::span<const BufferBinding> runtime_bindings =
        m_buffer_cache_runtime.GetTransformFeedbackBindings();
    boost::container::small_vector<TransformFeedbackBinding, 4> gather_bindings;
    for (size_t i = 0; i < runtime_bindings.size(); ++i) {
        if (i < 4 && m_xfb_vtg_pending[i]) {
            ResolvePendingVtgXfbCounters(static_cast<uint32_t>(i));
        }
        const BufferBinding& binding = runtime_bindings[i];
        const uint64_t append = i < 4 ? m_xfb_bytes[i] : 0ull;
        const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(append, binding.size));
        gather_bindings.push_back(TransformFeedbackBinding{
            .buffer = binding.buffer,
            .offset = binding.offset + clamped,
            .size = binding.size - clamped,
        });
    }

    const IR::TransformFeedbackBlock& xfb_block = *ir_draw->transform_feedback;
    // Counted for Query: updated after computing the current draw's append offset.
    for (uint32_t stream = 0; stream < 4; ++stream) {
        const IR::TransformFeedbackBlock::Buffer& buffer = xfb_block.buffers[stream];
        if (buffer.output_count == 0 && buffer.stride == 0) {
            continue;
        }
        m_xfb_primitives[stream] += total_primitives;
        m_xfb_bytes[stream] += uint64_t{captured_vertices} * buffer.stride;
        m_xfb_gpu_counter_synced[stream] = false;
    }
    if (gather_bindings.empty() || gather_bindings[0].buffer == nullptr) {
        static std::atomic<uint32_t> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
            const IR::TransformFeedbackBlock::Buffer& buffer = xfb_block.buffers[0];
            LOG_WARNING(Render_Metal,
                        "XFB gather missing binding 0: enable={} size={} addr={:#x} "
                        "output_count={} stride={} runtime_bindings={} b0={} off={} sz={}",
                        buffer.enable, buffer.size, buffer.address, buffer.output_count,
                        buffer.stride, runtime_bindings.size(),
                        runtime_bindings.empty()
                            ? nullptr
                            : static_cast<const void*>(runtime_bindings[0].buffer),
                        runtime_bindings.empty() ? 0u : runtime_bindings[0].offset,
                        runtime_bindings.empty() ? 0u : runtime_bindings[0].size);
        }
    }
    m_transform_feedback.Gather(capture, xfb.input_stride * static_cast<uint32_t>(FLOAT4),
                                captured_vertices,
                                std::span(xfb.xfb_varyings.data(), xfb.xfb_varying_count),
                                gather_bindings, xfb.xfb_slot_of_generic, xfb.xfb_position_slot);

    // The CPU-side copy of the same gather, deferred to TickFrame: the guest's
    // own CPU reads see guest RAM and nothing else puts the result there.
    if (!XFB_WRITEBACK_ENABLED) {
        m_transform_feedback.ReleaseCaptureSegment(capture);
    } else {
        const auto slot_offset_of_word = [&](uint32_t word) -> int32_t {
            constexpr uint32_t POSITION_WORD = 28;
            constexpr uint32_t GENERIC_BASE_WORD = 32;
            if (word >= POSITION_WORD && word < POSITION_WORD + 4) {
                return xfb.xfb_position_slot < 0 ? -1
                                                 : static_cast<int32_t>(xfb.xfb_position_slot * 16 +
                                                                    (word - POSITION_WORD) * 4);
            }
            if (word < GENERIC_BASE_WORD) {
                return -1;
            }
            const uint32_t generic = (word - GENERIC_BASE_WORD) / 4;
            const uint32_t component = (word - GENERIC_BASE_WORD) % 4;
            if (generic >= xfb.xfb_slot_of_generic.size() || xfb.xfb_slot_of_generic[generic] < 0) {
                return -1;
            }
            return static_cast<int32_t>(xfb.xfb_slot_of_generic[generic] * 16 + component * 4);
        };

        PendingXfbGather pending{};
        pending.capture_stride = xfb.input_stride * static_cast<uint32_t>(FLOAT4);
        pending.vertices = captured_vertices;

        for (uint32_t buffer_index = 0; buffer_index < 4; ++buffer_index) {
            PendingXfbGather::Destination destination{};
            for (uint32_t word = 0; word < xfb.xfb_varyings.size(); ++word) {
                const Shader::TransformFeedbackVarying& varying = xfb.xfb_varyings[word];
                if (varying.components == 0 || varying.buffer != buffer_index) {
                    continue;
                }
                const int32_t src = slot_offset_of_word(word);
                if (src < 0) {
                    continue;
                }
                destination.out_stride = varying.stride;
                destination.copies.push_back(XfbCopy{
                    .src_offset = static_cast<uint32_t>(src),
                    .dst_offset = varying.offset,
                    .components = varying.components,
                });
            }
            if (destination.copies.empty() || destination.out_stride == 0) {
                continue;
            }
            const IR::TransformFeedbackBlock::Buffer& buffer = xfb_block.buffers[buffer_index];
            destination.guest_address = buffer.address;
            if (destination.guest_address == 0) {
                continue;
            }
            destination.guest_size = static_cast<uint64_t>(std::max(buffer.size, 0));
            if (destination.guest_size == 0) {
                continue;
            }
            pending.destinations.push_back(std::move(destination));
        }
        if (pending.destinations.empty()) {
            m_transform_feedback.ReleaseCaptureSegment(capture);
        } else {
            pending.capture = capture;
            pending.tick = m_scheduler.GetMasterSemaphore().CurrentTick();
            m_pending_xfb.push_back(std::move(pending));
        }
    }

    m_recorded_gpu_work += 4;

    {
        static std::atomic<uint64_t> captures{0};
        const uint64_t n = captures.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || n % 1000 == 0) {
            LOG_INFO(Render_Metal, "XFB capture {}: {} vertices, {} KiB", n, captured_vertices,
                     captured_bytes / 1024);
        }
    }
    return true;
}

void RasterizerMetal::GatherVtgXfb(const VtgEmulation& vtg, const VtgStageBindings& bindings) {
    const IR::TransformFeedbackBlock& xfb_block = *ir_draw->transform_feedback;
    EnsureXfbCounterBuffer();
    uint32_t active_counter_mask = 0;
    for (uint32_t stream = 0; stream < 4; ++stream) {
        const IR::TransformFeedbackBlock::Buffer& buffer = xfb_block.buffers[stream];
        if (buffer.output_count != 0 || buffer.stride != 0) {
            active_counter_mask |= 1u << stream;
        }
    }
    if (m_xfb_counter_buffer) {
        SyncCpuXfbCountersToGpu(active_counter_mask);
    }
    const std::span<const BufferBinding> runtime_bindings =
        m_buffer_cache_runtime.GetTransformFeedbackBindings();
    boost::container::small_vector<TransformFeedbackBinding, 4> gather_bindings;
    for (size_t i = 0; i < runtime_bindings.size(); ++i) {
        const BufferBinding& binding = runtime_bindings[i];
        if (m_xfb_counter_buffer) {
            // GPU scatter reads its append offset from m_xfb_counter_buffer[i].bytes
            // and advances it on the GPU, avoiding any CPU<->GPU stall between draws.
            gather_bindings.push_back(TransformFeedbackBinding{
                .buffer = binding.buffer,
                .offset = binding.offset,
                .size = binding.size,
            });
        } else {
            const uint64_t append = i < 4 ? m_xfb_bytes[i] : 0ull;
            const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(append, binding.size));
            gather_bindings.push_back(TransformFeedbackBinding{
                .buffer = binding.buffer,
                .offset = binding.offset + clamped,
                .size = binding.size - clamped,
            });
        }
    }
    VideoCommon::TransformFeedbackState xfb_state{};
    VideoCommon::RefreshTransformFeedbackState(xfb_state, xfb_block);
    const uint32_t sentinel =
        bindings.emits_points ? bindings.output_vertices : Shader::VTG_RESTART_INDEX;
    const bool gathered = m_transform_feedback.GatherVtg(
        m_staging_pool, bindings.geometry_out, vtg.geometry_stride * static_cast<uint32_t>(sizeof(uint32_t)),
        bindings.output_vertices, bindings.index_out, bindings.total_primitives,
        vtg.geometry_bindings.indices_per_primitive, sentinel,
        vtg.geometry_bindings.output_topology, vtg.geometry_layout, xfb_state, gather_bindings,
        m_xfb_counter_buffer.get(), active_counter_mask);
    if (gathered) {
        const uint32_t est_verts_per_prim =
            vtg.geometry_bindings.output_topology == Shader::OutputTopology::PointList
                ? 1u
                : (vtg.geometry_bindings.output_topology == Shader::OutputTopology::LineStrip ? 2u
                                                                                              : 3u);
        const uint64_t tick = m_scheduler.CurrentTick();
        for (uint32_t stream = 0; stream < 4; ++stream) {
            if (((active_counter_mask >> stream) & 1u) == 0u) {
                continue;
            }
            if (m_xfb_counter_buffer) {
                m_xfb_vtg_pending[stream] = true;
                m_xfb_vtg_tick[stream] = tick;
            } else {
                m_xfb_primitives[stream] += bindings.total_primitives;
                m_xfb_bytes[stream] += uint64_t{bindings.total_primitives} * est_verts_per_prim *
                                       xfb_block.buffers[stream].stride;
            }
        }
        m_recorded_gpu_work += 4;
    }
}

} // namespace Metal
