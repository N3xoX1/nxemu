// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "common/div_ceil.h"
#include "module_common/log.h"
#include "yuzu_video_core/host_shaders/vulkan_vtg_indirect_comp_spv.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/renderer_metal/mtl_index_pass.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

namespace Metal {


namespace {

using Topology = VideoCommon::IR::Topology;
using IndexFormat = VideoCommon::IR::IndexFormat;

constexpr uint32_t THREADGROUP_SIZE = 64;

constexpr uint32_t SOURCE_INDEX = 0;
constexpr uint32_t DESTINATION_INDEX = 1;
constexpr uint32_t PARAMS_INDEX = 2;

/// Mirrors `Params` in the MSL. Kept plain so setBytes can push it inline.
struct Params {
    uint32_t index_size;
    uint32_t base_vertex;
    uint32_t num_source;
    uint32_t num_threads;
    uint32_t mode;
    uint32_t value;
    uint32_t verts_per_prim;
    uint32_t expand_mode;
};

/// Source indices are read byte by byte: the guest picks the index width and the
/// buffer offset, so neither is guaranteed to be aligned for a typed `ushort` or
/// `uint` load, which is undefined in MSL.
constexpr const char* CONVERT_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Params {
    uint index_size;
    uint base_vertex;
    uint num_source;
    uint num_threads;
    uint mode;
    uint value;
    uint verts_per_prim;
    uint expand_mode;
};

static uint ReadIndex(device const uchar* src, uint at, uint size) {
    if (size == 1) {
        return uint(src[at]);
    }
    if (size == 2) {
        const uint base = at * 2;
        return uint(src[base]) | (uint(src[base + 1]) << 8);
    }
    const uint base = at * 4;
    return uint(src[base]) | (uint(src[base + 1]) << 8) |
           (uint(src[base + 2]) << 16) | (uint(src[base + 3]) << 24);
}

// Emulates DrawIndirectCount: every allowed entry is copied into scratch, and
// instanceCount is zeroed on entries at or past the GPU-written count so they
// draw nothing. instanceCount is the second u32 of both
// MTLDrawPrimitivesIndirectArguments and its indexed counterpart, so one kernel
// covers both.
struct IndirectPatch {
    uint max_entries;
    uint src_stride_words;
    uint dst_stride_words;
    uint words_per_entry;
    uint count_word;
};

// Turns a transform-feedback BYTE count into draw arguments, Vulkan's
// DrawIndirectByteCountEXT which Metal lacks. The count is GPU-written, so we
// divide it by the vertex stride here instead of on the CPU.
kernel void byte_count_draw_args(device const uint* count_buffer [[buffer(0)]],
                                 device uint* dst [[buffer(1)]],
                                 constant uint2& info [[buffer(2)]],
                                 uint id [[thread_position_in_grid]]) {
    if (id != 0u) {
        return;
    }
    const uint bytes = count_buffer[info.x];
    dst[0] = info.y != 0u ? (bytes / info.y) : 0u; // vertexCount
    dst[1] = 1u;                                   // instanceCount
    dst[2] = 0u;                                   // vertexStart
    dst[3] = 0u;                                   // baseInstance
}

kernel void patch_indirect(device const uint* src [[buffer(0)]],
                           device const uint* count_buffer [[buffer(1)]],
                           device uint* dst [[buffer(2)]],
                           constant IndirectPatch& info [[buffer(3)]],
                           uint entry [[thread_position_in_grid]]) {
    if (entry >= info.max_entries) {
        return;
    }
    const uint count = count_buffer[info.count_word];
    const uint src_base = entry * info.src_stride_words;
    const uint dst_base = entry * info.dst_stride_words;
    for (uint word = 0; word < info.words_per_entry; ++word) {
        dst[dst_base + word] = src[src_base + word];
    }
    if (entry >= count) {
        dst[dst_base + 1] = 0u; // instanceCount
    }
}

kernel void convert_indices(device const uchar* src [[buffer(0)]],
                            device uint* dst [[buffer(1)]],
                            constant Params& p [[buffer(2)]],
                            uint id [[thread_position_in_grid]]) {
    if (id >= p.num_threads) {
        return;
    }

    // Fill: write a 32-bit pattern, which a blit encoder's byte fill cannot do.
    if (p.mode == 5u) {
        dst[id] = p.value;
        return;
    }

    // Primitive expansion: one thread per primitive, verts_per_prim indices out.
    // index_size == 0 means the draw was not indexed, so a vertex's "index" is
    // its own number.
    if (p.mode == 6u) {
        const uint verts = p.verts_per_prim;
        for (uint k = 0u; k < verts; ++k) {
            uint at;
            if (p.expand_mode == 0u) {
                at = id * verts + k;
            } else if (p.expand_mode == 2u) {
                at = (k == 0u) ? 0u : (id + k);
            } else if (p.expand_mode == 3u) {
                // Odd triangles of a strip swap their first two vertices.
                const uint swapped = ((id & 1u) != 0u && k < 2u) ? (1u - k) : k;
                at = id + swapped;
            } else {
                at = id + k;
            }
            if (at >= p.num_source) {
                at = p.num_source - 1u;
            }
            const uint index = (p.index_size == 0u) ? at : ReadIndex(src, at, p.index_size);
            dst[id * verts + k] = index + p.base_vertex;
        }
        return;
    }

    // Widen: one source index in, one 32-bit index out. `value` is the guest's
    // restart index (0xFFFFFFFF when there is none). Metal only restarts at the
    // index type's maximum, so the guest's marker is remapped onto it, without
    // base_vertex since it is a marker and not a vertex.
    //
    // verts_per_prim is non-zero only for a LIST topology, where Metal has no
    // restart at all and a marker left in the buffer is fetched as a real vertex.
    // 0xFFFF against a stride of 36 reads 2.3 MB past the stream and faults the
    // GPU. The guest's hardware discards the primitive containing the marker, so
    // collapse all of its indices onto vertex 0. Zero area so nothing rasterises,
    // and vertex 0 exists in every bound stream.
    if (p.mode == 4u) {
        const uint index = ReadIndex(src, id, p.index_size);
        if (p.verts_per_prim > 1u) {
            const uint first = (id / p.verts_per_prim) * p.verts_per_prim;
            for (uint k = 0u; k < p.verts_per_prim; ++k) {
                const uint at = first + k;
                if (at < p.num_source && ReadIndex(src, at, p.index_size) == p.value) {
                    dst[id] = 0u;
                    return;
                }
            }
            dst[id] = index + p.base_vertex;
            return;
        }
        dst[id] = index == p.value ? 0xFFFFFFFFu : index + p.base_vertex;
        return;
    }

    // Line loop: the strip, then the closing segment back to the first vertex.
    if (p.mode == 3u) {
        const uint at = (id < p.num_source) ? id : 0u;
        dst[id] = ReadIndex(src, at, p.index_size) + p.base_vertex;
        return;
    }

    // Fan and polygon: every triangle shares the first vertex.
    if (p.mode == 2u) {
        dst[id * 3u + 0u] = ReadIndex(src, 0u, p.index_size) + p.base_vertex;
        dst[id * 3u + 1u] = ReadIndex(src, id + 1u, p.index_size) + p.base_vertex;
        dst[id * 3u + 2u] = ReadIndex(src, id + 2u, p.index_size) + p.base_vertex;
        return;
    }

    // Quads and quad strips, with the corners of QuadCorners(): reverse them and the facing flips
    // and the quad is culled.
    uint corners[6];
    uint stride;
    if (p.mode == 0u) {
        stride = 4u;
        corners[0] = 0u; corners[1] = 1u; corners[2] = 2u;
        corners[3] = 0u; corners[4] = 2u; corners[5] = 3u;
    } else {
        stride = 2u;
        corners[0] = 0u; corners[1] = 1u; corners[2] = 3u;
        corners[3] = 0u; corners[4] = 3u; corners[5] = 2u;
    }

    const uint base = id * stride;
    for (uint k = 0u; k < 6u; ++k) {
        dst[id * 6u + k] = ReadIndex(src, base + corners[k], p.index_size) + p.base_vertex;
    }
}

struct ConditionalDrawParams {
    ulong a_cpu_value;
    ulong b_cpu_value;
    uint mode;
    uint flags;
    uint a_first_slot;
    uint a_slot_count;
    uint b_first_slot;
    uint b_slot_count;
    uint vis_mask;
    uint draw_count;
    uint num_instances;
    uint base_vertex;
    uint base_instance;
    uint reserved;
};

static ulong SumVisibilitySlots(device const ulong* vis, uint first_slot, uint count, uint mask) {
    ulong total = 0ul;
    for (uint i = 0u; i < count; ++i) {
        total += vis[(first_slot + i) & mask];
    }
    return total;
}

struct VisibilityRange {
    uint first_slot;
    uint slot_count;
    ulong base;
};

kernel void sum_visibility(device const ulong* vis [[buffer(0)]],
                           device const VisibilityRange* ranges [[buffer(1)]],
                           device ulong* dst [[buffer(2)]],
                           constant uint& mask [[buffer(3)]],
                           uint index [[thread_position_in_grid]]) {
    device const VisibilityRange& range = ranges[index];
    dst[index] = range.base + SumVisibilitySlots(vis, range.first_slot, range.slot_count, mask);
}

kernel void conditional_draw_args(device const ulong* vis [[buffer(0)]],
                                  device uint* dst [[buffer(1)]],
                                  constant ConditionalDrawParams& p [[buffer(2)]]) {
    bool execute = true;
    if ((p.flags & 32u) != 0u) {
        // BufferCache predicate mode: buffer(0) is bound directly at Maxwell3D's
        // ReportSemaphore::Compare struct (initial_sequence, initial_mode, pad0, pad1,
        // current_sequence, current_mode).
        device const uint* cmp = reinterpret_cast<device const uint*>(vis);
        if (p.mode == 2u) {
            execute = cmp[0] != 0u && cmp[1] != 0u;
        } else if (p.mode == 3u) {
            execute = cmp[0] == cmp[4] && cmp[1] == cmp[5];
        } else if (p.mode == 4u) {
            execute = cmp[0] != cmp[4] || cmp[1] != cmp[5];
        }
    } else {
        ulong val_a = p.a_cpu_value;
        if ((p.flags & 1u) != 0u) {
            const ulong sum_a = p.a_cpu_value +
                SumVisibilitySlots(vis, p.a_first_slot, p.a_slot_count, p.vis_mask);
            val_a = (p.flags & 2u) != 0u
                        ? sum_a
                        : ((p.a_cpu_value & 0xFFFFFFFF00000000ul) | (sum_a & 0xFFFFFFFFul));
        }
        if (p.mode == 2u) {
            // RenderEnable::Mode::Conditional (matches Maxwell3D::ProcessRenderCondition)
            execute = (val_a & 0xFFFFFFFFul) != 0ul && (val_a >> 32u) != 0ul;
        } else {
            ulong val_b = p.b_cpu_value;
            if ((p.flags & 4u) != 0u) {
                const ulong sum_b = p.b_cpu_value +
                    SumVisibilitySlots(vis, p.b_first_slot, p.b_slot_count, p.vis_mask);
                val_b = (p.flags & 8u) != 0u
                            ? sum_b
                            : ((p.b_cpu_value & 0xFFFFFFFF00000000ul) | (sum_b & 0xFFFFFFFFul));
            }
            if (p.mode == 3u) {
                execute = (val_a == val_b);
            } else if (p.mode == 4u) {
                execute = (val_a != val_b);
            }
        }
    }
    const uint instances = execute ? p.num_instances : 0u;
    if ((p.flags & 16u) != 0u) {
        // MTLDrawIndexedPrimitivesIndirectArguments
        dst[0] = p.draw_count;
        dst[1] = instances;
        dst[2] = 0u; // indexStart (already folded into index buffer offset)
        dst[3] = p.base_vertex;
        dst[4] = p.base_instance;
    } else {
        // MTLDrawPrimitivesIndirectArguments
        dst[0] = p.draw_count;
        dst[1] = instances;
        dst[2] = p.base_vertex;
        dst[3] = p.base_instance;
    }
}
)MSL";

uint32_t IndexSize(IndexFormat format) {
    switch (format) {
    case IndexFormat::U8:
        return 1;
    case IndexFormat::U16:
        return 2;
    case IndexFormat::U32:
        return 4;
    }
    return 0;
}

/// Buffer index of the push constants of vulkan_vtg_indirect.comp, after its four buffers.
constexpr uint32_t VTG_INDIRECT_PARAMS_INDEX = 4;
static_assert(VTG_INDIRECT_PARAMS_INDEX < Scheduler::UPLOAD_COMPUTE_BUFFERS);

} // Anonymous namespace

IndexPass::IndexPass(const Device& device_, Scheduler& scheduler_,
                     StagingBufferPool& staging_pool_)
    : device{device_}, scheduler{scheduler_}, staging_pool{staging_pool_} {
    ScopedAutoreleasePool pool;

    NS::Error* error = nullptr;
    MTL::CompileOptions* options = MTL::CompileOptions::alloc()->init();
    library = Adopt(device.GetDevice()->newLibrary(ToNSString(CONVERT_MSL), options, &error));
    options->release();

    if (!library) {
        LOG_ERROR(Render_Metal, "Failed to compile the index conversion kernel: {}",
                  DescribeError(error));
        return;
    }
    library->setLabel(MTLSTR("nxemu index conversion"));

    pipeline_state = BuildComputePipeline(device, library.get(), "convert_indices",
                                          "nxemu index conversion");

    // Optional helpers: callers fall back to CPU paths when null.
    byte_count_state =
        BuildComputePipeline(device, library.get(), "byte_count_draw_args", "nxemu byte count");
    indirect_patch_state =
        BuildComputePipeline(device, library.get(), "patch_indirect", "nxemu indirect patch");
    const Owned<MTL::Library> vtg_indirect = BuildHostLibrary(
        device, VULKAN_VTG_INDIRECT_COMP_SPV, "vtg indirect", VTG_INDIRECT_PARAMS_INDEX);
    vtg_indirect_state =
        BuildComputePipeline(device, vtg_indirect.get(), "main0", "nxemu vtg indirect");
    conditional_draw_state = BuildComputePipeline(device, library.get(), "conditional_draw_args",
                                                  "nxemu conditional draw");
    sum_visibility_state =
        BuildComputePipeline(device, library.get(), "sum_visibility", "nxemu occlusion sums");
}

IndexPass::~IndexPass() = default;

PatchedIndirect IndexPass::MakeConditionalDrawArgs(MTL::Buffer* visibility_buffer,
                                                   const ConditionalDrawParams& params,
                                                   uint32_t src_offset) {
    if (!conditional_draw_state || visibility_buffer == nullptr) {
        return {};
    }
    const uint64_t current_tick = scheduler.CurrentTick();
    if (conditional_arena.buffer == nullptr || conditional_arena.tick != current_tick ||
        conditional_arena.used + CONDITIONAL_ENTRY_STRIDE > conditional_arena.capacity) {
        const StagingBufferRef chunk =
            staging_pool.Request(CONDITIONAL_ARENA_SIZE, MemoryUsage::DeviceLocal);
        if (chunk.buffer == nullptr) {
            return {};
        }
        conditional_arena = ScratchArena{
            .buffer = chunk.buffer,
            .base = static_cast<uint32_t>(chunk.offset),
            .used = 0,
            .capacity = CONDITIONAL_ARENA_SIZE,
            .tick = current_tick,
        };
    }
    const uint32_t dst_offset = conditional_arena.base + conditional_arena.used;
    conditional_arena.used += CONDITIONAL_ENTRY_STRIDE;

    MTL::Buffer* const dst_buffer = conditional_arena.buffer;
    MTL::ComputePipelineState* const state = conditional_draw_state.get();
    scheduler.RecordUploadCompute([state, visibility_buffer, src_offset, dst_buffer, dst_offset,
                                   params](ComputeEncoder& encoder) {
        encoder->setComputePipelineState(state);
        encoder->setBuffer(visibility_buffer, src_offset, 0);
        encoder->setBuffer(dst_buffer, dst_offset, 1);
        encoder->setBytes(&params, sizeof(params), 2);
        encoder->dispatchThreads(MTL::Size::Make(1, 1, 1), MTL::Size::Make(1, 1, 1));
    });
    return PatchedIndirect{dst_buffer, dst_offset, CONDITIONAL_ENTRY_STRIDE, true};
}

StagingBufferRef IndexPass::SumVisibility(MTL::Buffer* visibility_buffer,
                                          std::span<const VisibilityRange> ranges,
                                          uint32_t slot_mask) {
    if (!sum_visibility_state || visibility_buffer == nullptr || ranges.empty()) {
        return {};
    }
    const StagingBufferRef params = staging_pool.Request(ranges.size_bytes(), MemoryUsage::Upload);
    const StagingBufferRef sums =
        staging_pool.Request(ranges.size() * sizeof(uint64_t), MemoryUsage::DeviceLocal);
    if (params.buffer == nullptr || sums.buffer == nullptr) {
        return {};
    }
    std::memcpy(params.mapped_span.data(), ranges.data(), ranges.size_bytes());
    MemoryAllocator::FlushRange(params.buffer, params.offset, ranges.size_bytes());
    MTL::ComputePipelineState* const state = sum_visibility_state.get();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([state, visibility_buffer, params, sums, slot_mask,
                      count = ranges.size()](CommandContext& context) {
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setComputePipelineState(state);
        encoder->setBuffer(visibility_buffer, 0, 0);
        encoder->setBuffer(params.buffer, params.offset, 1);
        encoder->setBuffer(sums.buffer, sums.offset, 2);
        encoder->setBytes(&slot_mask, sizeof(slot_mask), 3);
        encoder->dispatchThreads(MTL::Size::Make(count, 1, 1), MTL::Size::Make(1, 1, 1));
    });
    return sums;
}

PatchedIndirect IndexPass::MakeByteCountDrawArgs(MTL::Buffer* count_buffer, uint32_t count_offset,
                                                uint32_t stride) {
    if (!byte_count_state || count_buffer == nullptr || stride == 0) {
        return {};
    }
    constexpr uint32_t ARGS_BYTES = 4 * sizeof(uint32_t);
    StagingBufferRef scratch = staging_pool.Request(ARGS_BYTES, MemoryUsage::DeviceLocal);
    if (scratch.buffer == nullptr) {
        return {};
    }
    MTL::ComputePipelineState* state = byte_count_state.get();
    const std::array<uint32_t, 2> info{count_offset / static_cast<uint32_t>(sizeof(uint32_t)), stride};
    // Opening a compute encoder closes any render pass on the worker, so the
    // recording-side mirror must be told or the next draw is silently dropped.
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([state, count_buffer, scratch, info](CommandContext& context) {
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setComputePipelineState(state);
        encoder->setBuffer(count_buffer, 0, 0);
        encoder->setBuffer(scratch.buffer, scratch.offset, 1);
        encoder->setBytes(info.data(), sizeof(info), 2);
        encoder->dispatchThreads(MTL::Size::Make(1, 1, 1), MTL::Size::Make(1, 1, 1));
        encoder->barrierBeforeQueueStages(
            static_cast<MTL::Stages>(MTL::StageDispatch | MTL::StageBlit), MTL::StageAll);
    });
    return PatchedIndirect{scratch.buffer, static_cast<uint32_t>(scratch.offset), ARGS_BYTES, true};
}

PatchedIndirect IndexPass::PrepareVtgIndirect(MTL::Buffer* args_buffer, uint32_t args_offset,
                                              MTL::Buffer* info_buffer, uint32_t info_offset,
                                              MTL::Buffer* feedback_buffer, uint32_t feedback_offset,
                                              uint32_t topology, uint32_t capacity,
                                              uint32_t indices_per_primitive, uint32_t instance_mask,
                                              bool use_upload_compute) {
    if (!vtg_indirect_state || args_buffer == nullptr || info_buffer == nullptr ||
        feedback_buffer == nullptr) {
        return {};
    }
    constexpr uint32_t COMMAND_BYTES = 11 * sizeof(uint32_t);
    StagingBufferRef commands = staging_pool.Request(COMMAND_BYTES, MemoryUsage::DeviceLocal);
    if (commands.buffer == nullptr) {
        return {};
    }
    const uint32_t aligned_args = Common::AlignDown(args_offset, 16u);
    const std::array<uint32_t, 5> params{
        (args_offset - aligned_args) / static_cast<uint32_t>(sizeof(uint32_t)),
        topology,
        capacity,
        indices_per_primitive,
        instance_mask,
    };
    MTL::ComputePipelineState* const state = vtg_indirect_state.get();
    const auto encode = [state, args_buffer, aligned_args, info_buffer, info_offset, commands,
                         feedback_buffer, feedback_offset, params](ComputeEncoder& encoder) {
        encoder->setComputePipelineState(state);
        encoder->setBuffer(args_buffer, aligned_args, 0);
        encoder->setBuffer(info_buffer, info_offset, 1);
        encoder->setBuffer(commands.buffer, commands.offset, 2);
        encoder->setBuffer(feedback_buffer, feedback_offset, 3);
        encoder->setBytes(params.data(), sizeof(params), VTG_INDIRECT_PARAMS_INDEX);
        encoder->dispatchThreads(MTL::Size::Make(1, 1, 1), MTL::Size::Make(1, 1, 1));
    };
    if (use_upload_compute) {
        scheduler.RecordUploadCompute([encode](ComputeEncoder& encoder) {
            encoder->barrierBetweenDispatches();
            encode(encoder);
        });
    } else {
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([encode](CommandContext& context) {
            ComputeEncoder encoder = context.RequestCompute();
            if (encoder == nullptr) {
                return;
            }
            encode(encoder);
            encoder->barrierBeforeQueueStages(
                static_cast<MTL::Stages>(MTL::StageDispatch | MTL::StageBlit), MTL::StageAll);
        });
    }
    return PatchedIndirect{commands.buffer, static_cast<uint32_t>(commands.offset), COMMAND_BYTES, true};
}

PatchedIndirect IndexPass::PatchIndirectCount(MTL::Buffer* src, uint32_t src_offset, uint32_t stride,
                                             uint32_t max_entries, MTL::Buffer* count_buffer,
                                             uint32_t count_offset, bool is_indexed,
                                             bool use_upload_compute) {
    if (!indirect_patch_state || src == nullptr || count_buffer == nullptr || max_entries == 0) {
        return {};
    }
    // Both argument layouts are uint32_t only, the indexed one is five words.
    const uint32_t words_per_entry = is_indexed ? 5u : 4u;
    const uint32_t dst_stride_words = words_per_entry;
    const uint32_t dst_bytes = dst_stride_words * static_cast<uint32_t>(sizeof(uint32_t)) * max_entries;
    const uint32_t alloc_bytes = Common::AlignUp(dst_bytes, 16u);

    MTL::Buffer* dst_buffer = nullptr;
    uint32_t dst_offset = 0;
    if (alloc_bytes <= INDIRECT_ARENA_SIZE) {
        const uint64_t current_tick = scheduler.CurrentTick();
        if (indirect_arena.buffer == nullptr || indirect_arena.tick != current_tick ||
            indirect_arena.used + alloc_bytes > indirect_arena.capacity) {
            const StagingBufferRef chunk =
                staging_pool.Request(INDIRECT_ARENA_SIZE, MemoryUsage::DeviceLocal);
            if (chunk.buffer == nullptr) {
                return {};
            }
            indirect_arena = ScratchArena{
                .buffer = chunk.buffer,
                .base = static_cast<uint32_t>(chunk.offset),
                .used = 0,
                .capacity = INDIRECT_ARENA_SIZE,
                .tick = current_tick,
            };
        }
        dst_buffer = indirect_arena.buffer;
        dst_offset = indirect_arena.base + indirect_arena.used;
        indirect_arena.used += alloc_bytes;
    } else {
        const StagingBufferRef scratch = staging_pool.Request(dst_bytes, MemoryUsage::DeviceLocal);
        if (scratch.buffer == nullptr) {
            return {};
        }
        dst_buffer = scratch.buffer;
        dst_offset = static_cast<uint32_t>(scratch.offset);
    }
    // A stride the guest left at zero means tightly packed.
    const uint32_t src_stride_words =
        (stride != 0 ? stride : words_per_entry * static_cast<uint32_t>(sizeof(uint32_t))) /
        static_cast<uint32_t>(sizeof(uint32_t));

    struct Info {
        uint32_t max_entries;
        uint32_t src_stride_words;
        uint32_t dst_stride_words;
        uint32_t words_per_entry;
        uint32_t count_word;
    } info{max_entries, src_stride_words, dst_stride_words, words_per_entry,
           count_offset / static_cast<uint32_t>(sizeof(uint32_t))};

    MTL::ComputePipelineState* state = indirect_patch_state.get();
    const uint32_t src_byte_offset = src_offset;
    if (use_upload_compute) {
        // Inputs were written in an earlier submission (or uploaded on the upload
        // encoder, which barriers Blit -> Dispatch). Running on the upload compute
        // encoder keeps the active TBDR render pass open across hundreds of draws.
        scheduler.RecordUploadCompute([state, src, src_byte_offset, count_buffer, dst_buffer,
                                       dst_offset, info, max_entries](ComputeEncoder& encoder) {
            encoder->setComputePipelineState(state);
            encoder->setBuffer(src, src_byte_offset, 0);
            encoder->setBuffer(count_buffer, 0, 1);
            encoder->setBuffer(dst_buffer, dst_offset, 2);
            encoder->setBytes(&info, sizeof(info), 3);
            encoder->dispatchThreads(MTL::Size::Make(max_entries, 1, 1), MTL::Size::Make(64, 1, 1));
        });
    } else {
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([state, src, src_byte_offset, count_buffer, dst_buffer, dst_offset, info,
                          max_entries](CommandContext& context) {
            ComputeEncoder encoder = context.RequestCompute();
            if (encoder == nullptr) {
                return;
            }
            encoder->setComputePipelineState(state);
            encoder->setBuffer(src, src_byte_offset, 0);
            encoder->setBuffer(count_buffer, 0, 1);
            encoder->setBuffer(dst_buffer, dst_offset, 2);
            encoder->setBytes(&info, sizeof(info), 3);
            encoder->dispatchThreads(MTL::Size::Make(max_entries, 1, 1), MTL::Size::Make(64, 1, 1));
            // Order patched indirect arguments before Metal 4's indirect draw command fetch.
            encoder->barrierBeforeQueueStages(
                static_cast<MTL::Stages>(MTL::StageDispatch | MTL::StageBlit), MTL::StageAll);
        });
    }

    return PatchedIndirect{dst_buffer, dst_offset, dst_stride_words * static_cast<uint32_t>(sizeof(uint32_t)),
                           true};
}

ConvertedIndices IndexPass::Convert(Topology topology, IndexFormat format, uint32_t num_indices,
                                    uint32_t base_vertex, MTL::Buffer* src, uint32_t src_offset) {
    const uint32_t index_size = IndexSize(format);
    if (index_size == 0 || num_indices == 0) {
        return {};
    }

    Mode mode{};
    uint32_t primitives = 0;
    uint32_t output = 0;
    switch (topology) {
    case Topology::Quads:
        mode = Mode::Quads;
        primitives = num_indices / 4;
        output = primitives * 6;
        break;
    case Topology::QuadStrip:
        mode = Mode::QuadStrip;
        primitives = num_indices >= 4 ? (num_indices - 2) / 2 : 0;
        output = primitives * 6;
        break;
    case Topology::TriangleFan:
    case Topology::Polygon:
        mode = Mode::Fan;
        primitives = num_indices >= 3 ? num_indices - 2 : 0;
        output = primitives * 3;
        break;
    case Topology::LineLoop:
        mode = Mode::LineLoop;
        // One thread per output index, the last of which closes the loop.
        primitives = num_indices >= 2 ? num_indices + 1 : 0;
        output = primitives;
        break;
    default:
        return {};
    }

    if (primitives == 0) {
        return {};
    }
    return Run(mode, index_size, num_indices, output, primitives, base_vertex, src, src_offset);
}

ConvertedIndices IndexPass::Widen(IndexFormat format, uint32_t num_indices, uint32_t base_vertex,
                                  MTL::Buffer* src, uint32_t src_offset, uint32_t restart_index,
                                  uint32_t list_verts_per_prim) {
    const uint32_t index_size = IndexSize(format);
    if (index_size == 0 || num_indices == 0) {
        return {};
    }
    return Run(Mode::Widen, index_size, num_indices, num_indices, num_indices, base_vertex, src,
               src_offset, restart_index, list_verts_per_prim);
}

uint32_t IndexPass::VerticesPerPrimitive(Topology topology) {
    switch (topology) {
    case Topology::Points:
        return 1;
    case Topology::Lines:
    case Topology::LineStrip:
        return 2;
    case Topology::Triangles:
    case Topology::TriangleStrip:
    case Topology::TriangleFan:
    case Topology::Polygon:
        return 3;
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return 4;
    case Topology::TrianglesAdjacency:
        return 6;
    default:
        // Quads, quad strips and line loops are already rewritten into triangle
        // or line lists by the buffer cache and never reach here.
        // TriangleStripAdjacency's vertex order is not a sliding window, so it
        // is refused rather than expanded wrongly.
        return 0;
    }
}

uint32_t IndexPass::PrimitiveCount(Topology topology, uint32_t count) {
    switch (topology) {
    case Topology::Points:
        return count;
    case Topology::Lines:
        return count / 2;
    case Topology::LineStrip:
        return count >= 2 ? count - 1 : 0;
    case Topology::Triangles:
        return count / 3;
    case Topology::TriangleStrip:
    case Topology::TriangleFan:
    case Topology::Polygon:
        return count >= 3 ? count - 2 : 0;
    case Topology::LinesAdjacency:
        return count / 4;
    case Topology::LineStripAdjacency:
        return count >= 4 ? count - 3 : 0;
    case Topology::TrianglesAdjacency:
        return count / 6;
    default:
        return 0;
    }
}

ConvertedIndices IndexPass::ExpandPrimitives(Topology topology, IndexFormat format,
                                             bool is_indexed, uint32_t count, uint32_t base_vertex,
                                             MTL::Buffer* src, uint32_t src_offset) {
    const uint32_t verts = VerticesPerPrimitive(topology);
    const uint32_t primitives = PrimitiveCount(topology, count);
    if (verts == 0 || primitives == 0) {
        return {};
    }
    // Zero means the source is the vertex numbering itself.
    const uint32_t index_size = is_indexed ? IndexSize(format) : 0;
    if (is_indexed && (index_size == 0 || src == nullptr)) {
        return {};
    }

    ExpandMode expand{};
    switch (topology) {
    case Topology::LineStrip:
    case Topology::LineStripAdjacency:
        expand = ExpandMode::Strip;
        break;
    case Topology::TriangleStrip:
        expand = ExpandMode::TriangleStrip;
        break;
    case Topology::TriangleFan:
    case Topology::Polygon:
        expand = ExpandMode::Fan;
        break;
    default:
        expand = ExpandMode::List;
        break;
    }

    return Run(Mode::Expand, index_size, count, primitives * verts, primitives, base_vertex, src,
               src_offset, 0xFFFFFFFFu, verts, static_cast<uint32_t>(expand));
}

void IndexPass::Fill(MTL::Buffer* dst, uint32_t offset, uint32_t num_words, uint32_t value) {
    if (!pipeline_state || dst == nullptr || num_words == 0) {
        return;
    }
    const Params params{
        .index_size = 4,
        .base_vertex = 0,
        .num_source = num_words,
        .num_threads = num_words,
        .mode = static_cast<uint32_t>(Mode::Fill),
        .value = value,
        .verts_per_prim = 0,
        .expand_mode = 0,
    };
    MTL::ComputePipelineState* const state = pipeline_state.get();
    const uint32_t groups = Common::DivCeil(num_words, THREADGROUP_SIZE);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([state, dst, offset, params, groups](CommandContext& context) {
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setComputePipelineState(state);
        // Slot 0 is unused by the fill mode but must still be bound.
        encoder->setBuffer(dst, offset, SOURCE_INDEX);
        encoder->setBuffer(dst, offset, DESTINATION_INDEX);
        encoder->setBytes(&params, sizeof(params), PARAMS_INDEX);
        encoder->dispatchThreadgroups(MTL::Size::Make(groups, 1, 1),
                                      MTL::Size::Make(THREADGROUP_SIZE, 1, 1));
    });
}

ConvertedIndices IndexPass::Run(Mode mode, uint32_t index_size, uint32_t num_source, uint32_t num_output,
                                uint32_t num_threads, uint32_t base_vertex, MTL::Buffer* src,
                                uint32_t src_offset, uint32_t value, uint32_t verts_per_prim, uint32_t expand_mode) {
    if (!pipeline_state || num_output == 0) {
        return {};
    }

    const size_t bytes = static_cast<size_t>(num_output) * sizeof(uint32_t);
    const StagingBufferRef ref = staging_pool.Request(bytes, MemoryUsage::DeviceLocal);
    if (ref.buffer == nullptr) {
        LOG_WARNING(Render_Metal, "No staging space for {} converted indices", num_output);
        return {};
    }

    const Params params{
        .index_size = index_size,
        .base_vertex = base_vertex,
        .num_source = num_source,
        .num_threads = num_threads,
        .mode = static_cast<uint32_t>(mode),
        .value = value,
        .verts_per_prim = verts_per_prim,
        .expand_mode = expand_mode,
    };

    MTL::ComputePipelineState* const state = pipeline_state.get();
    MTL::Buffer* const dst = ref.buffer;
    const uint32_t dst_offset = static_cast<uint32_t>(ref.offset);
    const uint32_t groups = Common::DivCeil(num_threads, THREADGROUP_SIZE);
    // Mode::Expand (VTG/XFB) can read a buffer just written by Convert/Widen on the
    // same draw; keep it on the main encoder (which already runs outside a render pass
    // after WorkerFinishUpload) to avoid a Dispatch->Dispatch hazard on the upload encoder.
    const bool use_upload =
        mode != Mode::Expand && (src == nullptr || !scheduler.IsBufferWritten(src));
    // Slot 0 still has to hold a buffer, so the destination stands in for it.
    if (src == nullptr) {
        src = dst;
        src_offset = dst_offset;
    }

    if (use_upload) {
        // The source index buffer has not been written by the main command buffer in this
        // submission (it is either from an earlier submission or uploaded via RecordUpload,
        // which RecordUploadCompute orders via a Blit->Dispatch barrier). Running on the
        // upload compute encoder keeps the active TBDR render pass open across draws.
        scheduler.RecordUploadCompute([state, src, src_offset, dst, dst_offset, params, groups](
                                          ComputeEncoder& encoder) {
            encoder->setComputePipelineState(state);
            encoder->setBuffer(src, src_offset, SOURCE_INDEX);
            encoder->setBuffer(dst, dst_offset, DESTINATION_INDEX);
            encoder->setBytes(&params, sizeof(params), PARAMS_INDEX);
            encoder->dispatchThreadgroups(MTL::Size::Make(groups, 1, 1),
                                          MTL::Size::Make(THREADGROUP_SIZE, 1, 1));
        });
    } else {
        // Has to be recorded before the draw that consumes it, so before the render
        // pass opens.
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([state, src, src_offset, dst, dst_offset, params, groups](
                             CommandContext& context) {
            ComputeEncoder encoder = context.RequestCompute();
            if (encoder == nullptr) {
                return;
            }
            encoder->setComputePipelineState(state);
            encoder->setBuffer(src, src_offset, SOURCE_INDEX);
            encoder->setBuffer(dst, dst_offset, DESTINATION_INDEX);
            encoder->setBytes(&params, sizeof(params), PARAMS_INDEX);
            encoder->dispatchThreadgroups(MTL::Size::Make(groups, 1, 1),
                                          MTL::Size::Make(THREADGROUP_SIZE, 1, 1));
        });
    }

    return ConvertedIndices{
        .buffer = dst,
        .offset = dst_offset,
        .num_indices = num_output,
        .valid = true,
    };
}

} // namespace Metal
