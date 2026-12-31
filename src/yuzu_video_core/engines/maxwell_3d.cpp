// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include <tuple>
#include "nxemu-video/video_settings.h"
#include "common/bit_util.h"
#include "yuzu_video_core/address_types.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include "common/scope_exit.h"
#include "common/asserts.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/ampere_context.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/gpu_thread.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/switch2.h"
#include "yuzu_video_core/textures/texture.h"
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

namespace Tegra::Engines
{

/// First register id that is actually a Macro call.
constexpr uint32_t MacroRegistersStart = 0xE00;

/// Stream size at which the decode thread hands a block to the GPU thread
constexpr size_t PublishWords = 4096;

struct LongQueryReport
{
    uint64_t value;
    uint64_t timestamp;
};

namespace
{
std::FILE * SplitVerifyFile()
{
    static std::FILE * const file = []() -> std::FILE * {
        const char * const path = std::getenv("NXEMU_GPU_SPLIT_VERIFY");
        if (path == nullptr || path[0] == '\0')
        {
            return nullptr;
        }
        return std::fopen(path, "w");
    }();
    return file;
}
} // namespace

Maxwell3D::Maxwell3D(MemoryManager & memory_manager_) :
    draw_manager(std::make_unique<DrawManager>(this)),
    memory_manager(memory_manager_),
    macro_engine(GetMacroEngine(*this)),
    upload_state(memory_manager, regs.upload)
{
    // Before anything writes the decode registers
    ir_uses = VideoCommon::IR::DecodeRegisterUses();
    ir_dirty = VideoCommon::IR::AllUses;
    ir_decode = std::make_unique<VideoCommon::IR::DecodeFrontend>(draw_manager->IrFrontend().Programs());
    dirty.flags.flip();
    execution_mask.reset();
    for (size_t i = 0; i < execution_mask.size(); i++)
    {
        execution_mask[i] = IsMethodExecutable(static_cast<uint32_t>(i));
    }
    InitializeUndeclaredMethods();
    InitializeRegisterDefaults();
    method_sink.reserve(256);
    macro_params.reserve(64);
    macro_addresses.reserve(64);
    macro_segments.reserve(8);
    stream.Grow(1U << 16);
}

namespace
{
std::atomic<Maxwell3D *> prefetch_owner{};
} // namespace

Maxwell3D::~Maxwell3D()
{
    Maxwell3D * self = this;
    prefetch_owner.compare_exchange_strong(self, nullptr);
}

void Maxwell3D::SetAmpereChannel(AmpereChannel * channel)
{
    ampere = channel;
}

uint64_t Maxwell3D::Regs::VertexStreamSize(size_t index, bool is_ampere) const
{
    if (!is_ampere)
    {
        return vertex_stream_limits[index].Address() + 1 - vertex_streams[index].Address();
    }
    const size_t method = AMPERE_VERTEX_STREAM_SIZES + index * 2;
    const uint64_t size = (uint64_t{reg_array[method] & 0xFF} << 32) | reg_array[method + 1];
    return std::min<uint64_t>(size, std::numeric_limits<uint32_t>::max());
}

uint64_t Maxwell3D::VertexStreamSize(size_t index) const
{
    return regs.VertexStreamSize(index, ampere != nullptr);
}

void Maxwell3D::BindRasterizer(VideoCore::RasterizerInterface * rasterizer_)
{
    rasterizer = rasterizer_;
    upload_state.BindRasterizer(rasterizer_);
}

void Maxwell3D::InitializeUndeclaredMethods()
{
    // Plain registers are covered by the GPU IR blocks; executable methods release draw locks,
    // and only methods that may mutate memory or bindings outside declared signals raise
    // UndeclaredEffects.
    DirtyState::Table& kinds = dirty.undeclared_methods;
    kinds.fill(0);
    for (size_t i = 0; i < kinds.size(); ++i) {
        if (execution_mask[i]) {
            kinds[i] = DirtyState::MethodUndeclared | DirtyState::MethodReleaseLocks;
        }
    }
    const auto clear = [&kinds](size_t offset, size_t size) {
        std::fill_n(kinds.begin() + offset / sizeof(uint32_t), size / sizeof(uint32_t), uint8_t{0});
    };
    // Binds and uploads raise the signals of the slots they change
    clear(offsetof(Regs, const_buffer), sizeof(Regs::const_buffer));
    for (size_t i = 0; i < Regs::MaxShaderStage; ++i) {
        const size_t group = offsetof(Regs, bind_groups) + i * sizeof(Regs::BindGroup);
        clear(group + offsetof(Regs::BindGroup, raw_config), sizeof(uint32_t));
    }

    // Each draw binds its index buffer again, and the draw state holds its topology
    clear(offsetof(Regs, index_buffer), sizeof(Regs::index_buffer));
    clear(offsetof(Regs, vertex_buffer), sizeof(Regs::vertex_buffer));
    clear(offsetof(Regs, draw), sizeof(Regs::draw));
    for (const size_t method : {
             MAXWELL3D_REG_INDEX(index_buffer32_first), MAXWELL3D_REG_INDEX(index_buffer16_first),
             MAXWELL3D_REG_INDEX(index_buffer8_first),
             MAXWELL3D_REG_INDEX(index_buffer32_subsequent),
             MAXWELL3D_REG_INDEX(index_buffer16_subsequent),
             MAXWELL3D_REG_INDEX(index_buffer8_subsequent),
             MAXWELL3D_REG_INDEX(vertex_array_instance_first),
             MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent),
             MAXWELL3D_REG_INDEX(topology_override)}) {
        kinds[method] = 0;
    }

    // Declared methods that release draw locks (barriers, clears, queries, conditional rendering,
    // syncpoints, macro loads, inline index pushes) without invalidating published draw bindings.
    // Query writes report their exact written device range in ProcessQueryGet().
    for (const size_t method : {
             MAXWELL3D_REG_INDEX(clear_surface),
             MAXWELL3D_REG_INDEX(wait_for_idle),
             MAXWELL3D_REG_INDEX(fragment_barrier),
             MAXWELL3D_REG_INDEX(tiled_cache_barrier),
             MAXWELL3D_REG_INDEX(invalidate_texture_data_cache),
             MAXWELL3D_REG_INDEX(report_semaphore.query),
             MAXWELL3D_REG_INDEX(clear_report_value),
             MAXWELL3D_REG_INDEX(render_enable.address_high),
             MAXWELL3D_REG_INDEX(render_enable.address_low),
             MAXWELL3D_REG_INDEX(render_enable.mode),
             MAXWELL3D_REG_INDEX(render_enable_override),
             MAXWELL3D_REG_INDEX(sync_info),
             MAXWELL3D_REG_INDEX(shadow_ram_control),
             MAXWELL3D_REG_INDEX(load_mme.instruction_ptr),
             MAXWELL3D_REG_INDEX(load_mme.instruction),
             MAXWELL3D_REG_INDEX(load_mme.start_address),
             MAXWELL3D_REG_INDEX(draw_texture.src_y0),
             MAXWELL3D_REG_INDEX(draw_inline_index),
             MAXWELL3D_REG_INDEX(inline_index_2x16.even),
             MAXWELL3D_REG_INDEX(inline_index_4x8.index0)}) {
        kinds[method] &= static_cast<uint8_t>(~DirtyState::MethodUndeclared);
    }

    dirty.ir_uses_table = VideoCommon::IR::RegisterUses();
    dirty.allow_drop_ir_regs = VideoCommon::IR::GetMode() != VideoCommon::IR::Mode::Verify &&
                               !VideoCommon::IR::Stress() && SplitVerifyFile() == nullptr;
    dirty.UpdateRegisterEffects();
}

void Maxwell3D::SyncIrOnlyRegs() noexcept
{
    const VideoCommon::IR::RegisterUse * const uses = VideoCommon::IR::RegisterUses();
    for (size_t i = 0; i < Regs::NUM_REGS; ++i)
    {
        if ((uses[i] & VideoCommon::IR::IrOnlyBit) != 0)
        {
            regs.reg_array[i] = front_regs.reg_array[i];
        }
    }
}

void Maxwell3D::InitializeRegisterDefaults()
{
    // Initializes registers to their default values - what games expect them to be at boot. This is
    // for certain registers that may not be explicitly set by games.

    // Reset all registers to zero
    std::memset(&regs, 0, sizeof(regs));

    // Depth range near/far is not always set, but is expected to be the default 0.0f, 1.0f. This is
    // needed for ARMS.
    for (Regs::Viewport & viewport : regs.viewports)
    {
        viewport.depth_range_near = 0.0f;
        viewport.depth_range_far = 1.0f;
    }
    for (Regs::ViewportTransform & viewport : regs.viewport_transform)
    {
        viewport.swizzle.x.Assign(Regs::ViewportSwizzle::PositiveX);
        viewport.swizzle.y.Assign(Regs::ViewportSwizzle::PositiveY);
        viewport.swizzle.z.Assign(Regs::ViewportSwizzle::PositiveZ);
        viewport.swizzle.w.Assign(Regs::ViewportSwizzle::PositiveW);
    }

    // Doom and Bomberman seems to use the uninitialized registers and just enable blend
    // so initialize blend registers with sane values
    regs.blend.color_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.color_source = Regs::Blend::Factor::One_D3D;
    regs.blend.color_dest = Regs::Blend::Factor::Zero_D3D;
    regs.blend.alpha_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.alpha_source = Regs::Blend::Factor::One_D3D;
    regs.blend.alpha_dest = Regs::Blend::Factor::Zero_D3D;
    for (Regs::BlendPerTarget & blend : regs.blend_per_target)
    {
        blend.color_op = Regs::Blend::Equation::Add_D3D;
        blend.color_source = Regs::Blend::Factor::One_D3D;
        blend.color_dest = Regs::Blend::Factor::Zero_D3D;
        blend.alpha_op = Regs::Blend::Equation::Add_D3D;
        blend.alpha_source = Regs::Blend::Factor::One_D3D;
        blend.alpha_dest = Regs::Blend::Factor::Zero_D3D;
    }
    regs.stencil_front_op.fail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.zfail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.zpass = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.func = Regs::ComparisonOp::Always_GL;
    regs.stencil_front_func_mask = 0xFFFFFFFF;
    regs.stencil_front_mask = 0xFFFFFFFF;
    regs.stencil_two_side_enable = 1;
    regs.stencil_back_op.fail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.zfail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.zpass = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.func = Regs::ComparisonOp::Always_GL;
    regs.stencil_back_func_mask = 0xFFFFFFFF;
    regs.stencil_back_mask = 0xFFFFFFFF;

    regs.depth_test_func = Regs::ComparisonOp::Always_GL;
    regs.gl_front_face = Regs::FrontFace::CounterClockWise;
    regs.gl_cull_face = Regs::CullFace::Back;

    // TODO(Rodrigo): Most games do not set a point size. I think this is a case of a
    // register carrying a default value. Assume it's OpenGL's default (1).
    regs.point_size = 1.0f;

    // TODO(bunnei): Some games do not initialize the color masks (e.g. Sonic Mania). Assuming a
    // default of enabled fixes rendering here.
    for (Regs::ColorMask & color_mask : regs.color_mask)
    {
        color_mask.R.Assign(1);
        color_mask.G.Assign(1);
        color_mask.B.Assign(1);
        color_mask.A.Assign(1);
    }

    for (Regs::VertexAttribute & format : regs.vertex_attrib_format)
    {
        format.constant.Assign(1);
    }

    // NVN games expect these values to be enabled at boot
    regs.rasterize_enable = 1;
    regs.color_target_mrt_enable = 1;
    regs.framebuffer_srgb = 1;
    regs.line_width_aliased = 1.0f;
    regs.line_width_smooth = 1.0f;
    regs.gl_front_face = Maxwell3D::Regs::FrontFace::ClockWise;
    regs.polygon_mode_back = Maxwell3D::Regs::PolygonMode::Fill;
    regs.polygon_mode_front = Maxwell3D::Regs::PolygonMode::Fill;
    regs.render_enable.mode = Maxwell3D::Regs::RenderEnable::Mode::True;

    shadow_state = regs;
    front_regs = regs;
    stale_count = 0;
}

bool Maxwell3D::IsMethodExecutable(uint32_t method)
{
    if (method >= MacroRegistersStart)
    {
        return true;
    }
    switch (method)
    {
    case MAXWELL3D_REG_INDEX(draw.end):
    case MAXWELL3D_REG_INDEX(draw.begin):
    case MAXWELL3D_REG_INDEX(vertex_buffer.first):
    case MAXWELL3D_REG_INDEX(vertex_buffer.count):
    case MAXWELL3D_REG_INDEX(index_buffer.first):
    case MAXWELL3D_REG_INDEX(index_buffer.count):
    case MAXWELL3D_REG_INDEX(draw_inline_index):
    case MAXWELL3D_REG_INDEX(index_buffer32_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer16_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer8_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer32_first):
    case MAXWELL3D_REG_INDEX(index_buffer16_first):
    case MAXWELL3D_REG_INDEX(index_buffer8_first):
    case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
    case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
    case MAXWELL3D_REG_INDEX(draw_texture.src_y0):
    case MAXWELL3D_REG_INDEX(wait_for_idle):
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
    case MAXWELL3D_REG_INDEX(falcon[4]):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
    case MAXWELL3D_REG_INDEX(topology_override):
    case MAXWELL3D_REG_INDEX(clear_surface):
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
    case MAXWELL3D_REG_INDEX(render_enable_override):
    case MAXWELL3D_REG_INDEX(render_enable.address_high):
    case MAXWELL3D_REG_INDEX(render_enable.address_low):
    case MAXWELL3D_REG_INDEX(render_enable.mode):
    case MAXWELL3D_REG_INDEX(clear_report_value):
    case MAXWELL3D_REG_INDEX(sync_info):
    case MAXWELL3D_REG_INDEX(launch_dma):
    case MAXWELL3D_REG_INDEX(inline_data):
    case MAXWELL3D_REG_INDEX(fragment_barrier):
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return true;
    default:
        return false;
    }
}

void Maxwell3D::ProcessMacro(uint32_t method, const uint32_t * base_start, uint32_t amount, bool is_last_call)
{
    if (executing_macro == 0)
    {
        // A macro call must begin by writing the macro method's register, not its argument.
        if ((method % 2) != 0) [[unlikely]]
        {
            ASSERT_MSG(false, "Can't start macro execution by writing to the ARGS register");
        }
        executing_macro = method;
    }

    macro_params.insert(macro_params.end(), base_start, base_start + amount);
    const size_t addr_begin = macro_addresses.size();
    macro_addresses.resize(addr_begin + amount);
    for (size_t i = 0; i < amount; i++)
    {
        macro_addresses[addr_begin + i] = current_dma_segment + i * sizeof(uint32_t);
    }
    // A macro fallback can read GPU-written parameters at every accuracy level.
    macro_segments.emplace_back(current_dma_segment, amount);
    current_macro_dirty |= current_dirty;
    current_macro_payload |= current_payload;
    current_dirty = false;
    current_payload = false;

    // Call the macro when there are no more parameters in the command buffer
    if (is_last_call)
    {
        ConsumeSink();
        CallMacroMethod(executing_macro, macro_params);
        macro_params.clear();
        macro_addresses.clear();
        macro_segments.clear();
        current_macro_dirty = false;
        current_macro_payload = false;
    }
}

void Maxwell3D::RefreshParametersImpl(const std::vector<std::pair<GPUVAddr, size_t>> & segments,
                                      std::vector<uint32_t> & params, bool flush)
{
    size_t current_index = 0;
    for (const std::pair<GPUVAddr, size_t> & segment : segments)
    {
        if (segment.first == 0)
        {
            current_index += segment.second;
            continue;
        }
        if (flush)
        {
            memory_manager.ReadBlock(segment.first, &params[current_index],
                                     sizeof(uint32_t) * segment.second);
        }
        else
        {
            memory_manager.ReadBlockUnsafe(segment.first, &params[current_index],
                                           sizeof(uint32_t) * segment.second);
        }
        current_index += segment.second;
    }
}

uint32_t Maxwell3D::GetMaxCurrentVertices()
{
    draw_manager->IrFrontend().Update();
    const VideoCommon::IR::DrawBlocks & blocks = draw_manager->IrFrontend().Blocks();
    const VideoCommon::IR::VertexBuffersBlock & buffers = *blocks.vertex_buffers;
    const VideoCommon::IR::VertexInputBlock & input = *blocks.vertex_input;
    uint32_t num_vertices = 0;
    for (size_t index = 0; index < VideoCommon::IR::VertexBuffersBlock::Count; ++index)
    {
        const VideoCommon::IR::VertexBuffersBlock::Buffer & array = buffers.buffers[index];
        if (array.address == 0)
        {
            continue;
        }
        const VideoCommon::IR::VertexInputBlock::Attribute & attribute = input.attributes[index];
        if (attribute.enable == 0)
        {
            num_vertices = std::max(num_vertices, 1U);
            continue;
        }
        const uint32_t address_size = static_cast<uint32_t>(array.size);
        const uint32_t element_size =
            std::max(VideoCommon::IR::VertexLayoutSizeBytes(attribute.layout), array.stride);
        if (element_size == 0)
        {
            continue;
        }
        num_vertices = std::max(num_vertices, address_size / element_size);
        break;
    }
    return num_vertices;
}

size_t Maxwell3D::IndexBufferLayoutSize()
{
    const GPUVAddr start_address = regs.index_buffer.StartAddress();
    const GPUVAddr end_address = regs.index_buffer.EndAddress();
    const size_t byte_size = regs.index_buffer.FormatSizeInBytes();
    const size_t address_size = static_cast<size_t>(end_address - start_address);
    // The pages of a sparse allocation are mapped one part at a time, the indices can be anywhere
    // in the allocation
    if (const std::optional<std::pair<GPUVAddr, std::size_t>> sparse = memory_manager.GetSparseRegion(start_address)) {
        const size_t sparse_size = sparse->first + sparse->second - start_address;
        return std::min(sparse_size, address_size) / byte_size;
    }
    return std::min(memory_manager.GetMemoryLayoutSize(start_address), address_size) / byte_size;
}

size_t Maxwell3D::EstimateIndexBufferSize()
{
    GPUVAddr start_address = regs.index_buffer.StartAddress();
    GPUVAddr end_address = regs.index_buffer.EndAddress();
    static constexpr std::array<size_t, 3> max_sizes = {std::numeric_limits<uint8_t>::max(),
                                                        std::numeric_limits<uint16_t>::max(),
                                                        std::numeric_limits<uint32_t>::max()};
    const size_t byte_size = regs.index_buffer.FormatSizeInBytes();
    const size_t log2_byte_size = Common::Log2Ceil64(byte_size);
    const size_t max_vertices = GetMaxCurrentVertices();
    const size_t range = static_cast<size_t>(end_address - start_address);
    // Without enabled vertex streams (vertex pulling) there is no vertex count to cap the estimate
    const size_t lower_cap =
        max_vertices != 0 ? std::min<size_t>(range, max_vertices * 4 * byte_size) : range;
    if (memory_manager.GetSparseRegion(start_address)) {
        return IndexBufferLayoutSize();
    }
    return std::min<size_t>(
        memory_manager.GetMemoryLayoutSize(start_address, byte_size * max_sizes[log2_byte_size]) /
            byte_size,
        lower_cap);
}

uint32_t Maxwell3D::ProcessShadowRam(uint32_t method, uint32_t argument)
{
    // Keep track of the register value in shadow_state when requested.
    const Regs::ShadowRamControl control = shadow_state.shadow_ram_control;
    if (control == Regs::ShadowRamControl::Track ||
        control == Regs::ShadowRamControl::TrackWithFilter)
    {
        shadow_state.reg_array[method] = argument;
        return argument;
    }
    if (control == Regs::ShadowRamControl::Replay)
    {
        return shadow_state.reg_array[method];
    }
    return argument;
}

void Maxwell3D::PushMethod(uint32_t method, uint32_t argument)
{
    FrontWrite(method, ProcessShadowRam(method, argument));
}

template <typename Values>
void Maxwell3D::FrontWriteRun(uint32_t method, size_t count, Values && values)
{
    if (stale_count != 0 && method <= stale_max &&
        method + static_cast<uint32_t>(count) > stale_min) [[unlikely]]
    {
        for (size_t i = 0; i < count; ++i)
        {
            FrontWrite(method + static_cast<uint32_t>(i), values(i));
        }
        return;
    }
    // Same as FrontWrite for each register, with the stream position kept out of memory
    uint32_t * const registers = &front_regs.reg_array[method];
    const bool drop_ir = dirty.drop_ir_regs.load(std::memory_order_relaxed);
    const bool no_plain_effects = !dirty.has_plain_effects.load(std::memory_order_relaxed);
    // Reserve lazily: runs of unchanged or IR-only registers write nothing to the stream
    uint32_t * out = nullptr;
    uint32_t * run = nullptr;
    uint32_t next = stream_run_next;
    const uint8_t * const use_indices = ir_uses.indices + method;
    const VideoCommon::IR::RegisterUse * const use_values = ir_uses.uses;
    VideoCommon::IR::RegisterUse written = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t value = values(i);
        if (registers[i] == value)
        {
            continue;
        }
        registers[i] = value;
        const VideoCommon::IR::RegisterUse use = use_values[use_indices[i]];
        written |= use;
        if (drop_ir && (use & VideoCommon::IR::IrOnlyBit) != 0)
        {
            continue;
        }
        if (out == nullptr)
        {
            // A register alone takes the two words of its own entry
            out = stream.Reserve((count - i) * 2);
            run = stream_run_open ? &stream[stream_run_pos] : nullptr;
        }
        const uint32_t reg = method + static_cast<uint32_t>(i);
        if (run != nullptr && reg == next)
        {
            *run += OneRegister;
        }
        else if (run != nullptr && reg < next && no_plain_effects && reg >= MethodOf(*run))
        {
            run[1 + reg - MethodOf(*run)] = value;
            continue;
        }
        else
        {
            run = out;
            *out++ = MethodHeader(StreamRegs, reg) + OneRegister;
        }
        *out++ = value;
        next = reg + 1;
    }
    if (out != nullptr)
    {
        stream.Commit(out);
        if (run != nullptr)
        {
            stream_run_open = true;
            stream_run_pos = static_cast<size_t>(run - stream.Data());
            stream_run_next = next;
        }
    }
    ir_dirty |= written;
}

void Maxwell3D::PushMethodRun(uint32_t method, std::span<const CommandHeader> arguments)
{
    // Shadow mode changes are executable methods: the pusher ends the run before them.
    const Regs::ShadowRamControl control = shadow_state.shadow_ram_control;
    if (control == Regs::ShadowRamControl::Replay)
    {
        const uint32_t * const replayed = &shadow_state.reg_array[method];
        FrontWriteRun(method, arguments.size(), [replayed](size_t i) { return replayed[i]; });
        return;
    }
    if (control == Regs::ShadowRamControl::Track ||
        control == Regs::ShadowRamControl::TrackWithFilter)
    {
        std::memcpy(&shadow_state.reg_array[method], arguments.data(), arguments.size_bytes());
    }
    FrontWriteRun(method, arguments.size(), [arguments](size_t i) { return arguments[i].argument; });
}

void Maxwell3D::ConsumeSinkImpl()
{
    SCOPE_EXIT
    {
        method_sink.clear();
    };
    const Regs::ShadowRamControl control = shadow_state.shadow_ram_control;
    if (control == Regs::ShadowRamControl::Track ||
        control == Regs::ShadowRamControl::TrackWithFilter)
    {

        for (auto [method, value] : method_sink)
        {
            shadow_state.reg_array[method] = value;
            FrontWrite(method, value);
        }
        return;
    }
    if (control == Regs::ShadowRamControl::Replay)
    {
        for (auto [method, value] : method_sink)
        {
            FrontWrite(method, shadow_state.reg_array[method]);
        }
        return;
    }
    for (auto [method, value] : method_sink)
    {
        FrontWrite(method, value);
    }
}

void Maxwell3D::ProcessDirtyRegisters(uint32_t method, uint32_t argument)
{
    const uint32_t old_value = regs.reg_array[method];
    if (old_value == argument)
    {
        return;
    }
    regs.reg_array[method] = argument;
    const uint8_t effects = dirty.register_effects[method];
    if (effects == 0) [[likely]]
    {
        return;
    }
    if ((effects & DirtyState::UndeclaredEffect) != 0)
    {
        undeclared_effects.Raise();
    }
    if ((effects & DirtyState::InShaderProfile) != 0)
    {
        dirty.MarkShaderProfileRegister(method, old_value, argument);
    }
    if ((effects & DirtyState::InDirtyTables) == 0) [[likely]]
    {
        return;
    }

    static_assert(std::tuple_size_v<DirtyState::Tables> == 2);
    const uint8_t first = dirty.tables[0][method];
    const uint8_t second = dirty.tables[1][method];
    if (first < 64 && second < 64) {
        dirty.flags |= DirtyState::Flags{(uint64_t{1} << first) | (uint64_t{1} << second)};
    } else {
        dirty.flags[first] = true;
        if (first != second) {
            dirty.flags[second] = true;
        }
    }
}

void Maxwell3D::ProcessMethodCall(uint32_t method, uint32_t argument)
{
    // A method with side effects can change what the next draw reads without changing a value
    const uint8_t method_flags = dirty.undeclared_methods[method];
    if (method_flags != 0)
    {
        if ((method_flags & DirtyState::MethodUndeclared) != 0)
        {
            undeclared_effects.Raise();
        }
        if ((method_flags & DirtyState::MethodReleaseLocks) != 0)
        {
            rasterizer->ReleaseDrawLocks();
        }
    }
    switch (method)
    {
    case MAXWELL3D_REG_INDEX(wait_for_idle):
        return rasterizer->Synchronize({VideoCommon::IR::SyncOperation::WaitForIdle});
    // The decode side runs these, see FrontMethodCall
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
        return;
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
        // Keep the pointer equal to the decode side one
        regs.load_mme.start_address_ptr++;
        return;
    case MAXWELL3D_REG_INDEX(falcon[4]):
        return ProcessFirmwareCall4();
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
        return ProcessCBData(argument);
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
        return ProcessCBBind(0);
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
        return ProcessCBBind(1);
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
        return ProcessCBBind(2);
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
        return ProcessCBBind(3);
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        return ProcessCBBind(4);
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
        return ProcessQueryGet();
    case MAXWELL3D_REG_INDEX(render_enable.address_high):
    case MAXWELL3D_REG_INDEX(render_enable.address_low):
        if (regs.render_enable_override == Regs::RenderEnable::Override::UseRenderEnable &&
            regs.render_enable.mode != Regs::RenderEnable::Mode::True &&
            regs.render_enable.mode != Regs::RenderEnable::Mode::False)
        {
            ProcessQueryCondition();
        }
        return;
    case MAXWELL3D_REG_INDEX(render_enable_override):
    case MAXWELL3D_REG_INDEX(render_enable.mode):
        return ProcessQueryCondition();
    case MAXWELL3D_REG_INDEX(clear_report_value):
        return ProcessCounterReset();
    case MAXWELL3D_REG_INDEX(sync_info):
        return ProcessSyncPoint();
    case MAXWELL3D_REG_INDEX(launch_dma):
        return upload_state.ProcessExec(regs.launch_dma.memory_layout.Value() ==
                                        Regs::LaunchDMA::Layout::Pitch);
    case MAXWELL3D_REG_INDEX(inline_data):
        upload_state.ProcessData(argument);
        return;
    case MAXWELL3D_REG_INDEX(fragment_barrier):
        return rasterizer->Synchronize({VideoCommon::IR::SyncOperation::FragmentBarrier});
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
        // CPU writes are harvested when the list starts and after each semaphore acquire: the
        // ones it may depend on are already reported. Harvesting here again re-protects every
        // page written since, and the next store to each faults again.
        return rasterizer->Synchronize({VideoCommon::IR::SyncOperation::WaitForIdle});
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return rasterizer->Synchronize({VideoCommon::IR::SyncOperation::TiledCacheBarrier});
    default:
        draw_manager->ProcessMethodCall(method, argument);
        break;
    }
}

void Maxwell3D::CallMacroMethod(uint32_t method, const std::vector<uint32_t> & parameters)
{
    // Reset the current macro.
    executing_macro = 0;

    // Lookup the macro offset
    const uint32_t entry =
        ((method - MacroRegistersStart) >> 1) % static_cast<uint32_t>(macro_positions.size());

    // Execute the current macro.
    if (ampere != nullptr)
    {
        ExecuteTuringMacro(entry, parameters);
    }
    else
    {
        macro_engine->Execute(macro_positions[entry], parameters);
    }

    // The execute side runs the deferred instanced draw
    // An instance queued since the last blocks, in this macro or before it, may draw here
    if (ir_draw_queued && (ir_dirty & VideoCommon::IR::AllKinds) != 0) [[unlikely]]
    {
        EmitIrBlocks();
    }
    // The deferred draw below consumes any queued instance
    ir_draw_queued = false;
    if (std::exchange(stream_instance_queued, false))
    {
        StreamHeader(StreamDeferred, 0);
    }
}

namespace
{
// A macro of NVIDIA's driver that predicates rendering on two 64-bit reports 16 bytes apart. With
// the parameters (invert, address high, address low) it loads the 6 words at the address through
// the FIFO (0x154/0x155 address, 0x158 = 6) and writes render_enable.mode (0x556):
//   invert ^ ((word0 ^ word4) | (word1 ^ word5) != 0)
// That is what render_enable does itself in its IfNotEqual mode, or IfEqual when inverted.
constexpr std::array<uint32_t, 27> REPORT_COMPARE_MACRO{
    0x00940003, 0x18c00455, 0x31c10300, 0x8a600003, 0x18c01856, 0x318c0300, 0x00000007,
    0x18c00400, 0x359c1f00, 0x00000003, 0x1d000000, 0x31c08300, 0x00000003, 0x18c00000,
    0x3bcc0300, 0x00000003, 0xa003c000, 0x3810bf00, 0x00000003, 0x18c00000, 0x0010bb00,
    0x0018155b, 0x18c00000, 0x72213c29, 0x00200003, 0x18c00000, 0x302c0300,
};
} // namespace

// The report compare macro reads memory the GPU writes. Running it on the CPU waits for the GPU
// each time, the console's macro unit reads it in command order. render_enable compares the same
// words where the GPU (host conditional rendering) or a non-blocking check can evaluate them.
bool Maxwell3D::ExecuteReportCompareMacro(std::span<const uint32_t> code, const std::vector<uint32_t> & parameters)
{
    if (parameters.size() != 3 || parameters[0] > 1 || code.size() < REPORT_COMPARE_MACRO.size() ||
        !std::equal(REPORT_COMPARE_MACRO.begin(), REPORT_COMPARE_MACRO.end(), code.begin()))
    {
        return false;
    }
    constexpr uint32_t MME_MEM_ADDRESS_A = 0x154;
    constexpr uint32_t MME_MEM_ADDRESS_B = 0x155;
    // The macro's own register writes, except the FIFO read
    CallMethod(MME_MEM_ADDRESS_A, parameters[1], true);
    CallMethod(MME_MEM_ADDRESS_B, parameters[2], true);
    CallMethod(MAXWELL3D_REG_INDEX(render_enable.address_high), parameters[1], true);
    CallMethod(MAXWELL3D_REG_INDEX(render_enable.address_low), parameters[2], true);
    const Regs::RenderEnable::Mode mode =
        parameters[0] != 0 ? Regs::RenderEnable::Mode::IfEqual : Regs::RenderEnable::Mode::IfNotEqual;
    CallMethod(MAXWELL3D_REG_INDEX(render_enable.mode), static_cast<uint32_t>(mode), true);
    return true;
}

void Maxwell3D::ExecuteTuringMacro(uint32_t entry, const std::vector<uint32_t> & parameters)
{
    constexpr uint32_t MME_DMA_READ = 0x157;
    constexpr uint32_t MME_DMA_READ_FIFOED = 0x158;
    TuringMacroEngine & macros = ampere->context.graphics_macros;
    const uint32_t start = macros.StartOf(entry);
    if (ExecuteReportCompareMacro(macros.CodeFrom(start), parameters))
    {
        return;
    }
    { // TEMP: dump the hottest macros once
        static std::array<bool, 0x800> dumped{};
        constexpr std::array<uint32_t, 12> hot{0x21, 0x187, 0x75, 0x180, 0x8, 0x1e6, 0x4ee, 0x308, 0x311, 0x1da, 0x1f4, 0x88};
        if (start < dumped.size() && !dumped[start] && std::ranges::find(hot, start) != hot.end()) {
            dumped[start] = true;
            const std::span<const uint32_t> code = macros.CodeFrom(start);
            std::string text = fmt::format("TEMPDUMP macro {:#x} entry {} params {}:", start, entry, parameters.size());
            for (size_t i = 0; i < std::min<size_t>(code.size(), 3 * 160); ++i) text += fmt::format(" {:08x}", code[i]);
            LOG_INFO(HW_GPU, "{}", text);
        }
    }
    turing_parameters = parameters;
    const TuringMacroInterpreter::Result result = macros.Execute(
        ampere->data_ram, start, turing_parameters,
        [this](uint32_t method) { return method < Regs::NUM_REGS ? GetFrontRegisterValue(method) : 0; },
        [this](uint32_t method, uint32_t value) {
            if (method >= MacroRegistersStart)
            {
                return false;
            }
            CallMethod(method, value, true);
            if (method == MME_DMA_READ || method == MME_DMA_READ_FIFOED)
            {
                ReadTuringMacroMemory(method, value);
            }
            return true;
        });
    if (!result.success)
    {
        LOG_ERROR(HW_GPU, "Turing macro {:#x} failed at {:#x} after {} of {} parameters: {}", start, result.pc,
                  result.consumed, turing_parameters.size(), result.error);
    }
}

// The macro loads memory into its data RAM, or appends it to its parameters
void Maxwell3D::ReadTuringMacroMemory(uint32_t method, uint32_t count)
{
    constexpr uint32_t MME_MEM_ADDRESS_A = 0x154;
    constexpr uint32_t MME_MEM_ADDRESS_B = 0x155;
    constexpr uint32_t MME_DATA_RAM_ADDRESS = 0x156;
    constexpr uint32_t MME_DMA_READ_FIFOED = 0x158;
    constexpr uint32_t MAX_WORDS = 0x1000;
    const GPUVAddr source = (GPUVAddr{GetFrontRegisterValue(MME_MEM_ADDRESS_A) & 0x1FFFFFF} << 32) |
                            GetFrontRegisterValue(MME_MEM_ADDRESS_B);
    std::vector<uint32_t> words(std::min(count, MAX_WORDS));
    // The queued methods can write what this reads
    SyncBack();
    memory_manager.ReadBlock(source, words.data(), words.size() * sizeof(uint32_t));
    if (method == MME_DMA_READ_FIFOED)
    {
        turing_parameters.insert(turing_parameters.end(), words.begin(), words.end());
        return;
    }
    const uint32_t ram_address = GetFrontRegisterValue(MME_DATA_RAM_ADDRESS);
    for (size_t i = 0; i < words.size() && ram_address + i < ampere->data_ram.size(); ++i)
    {
        ampere->data_ram[ram_address + i] = words[i];
    }
}

void Maxwell3D::CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call)
{
    // It is an error to write to a register other than the current macro's ARG register before
    // it has finished execution.
    // ASSERT calls a non-inlined lambda; keep it off this per-method path when the check passes.
    if (executing_macro != 0 && method != executing_macro + 1) [[unlikely]]
    {
        ASSERT(method == executing_macro + 1);
    }

    // Methods after 0xE00 are special, they're actually triggers for some microcode that was
    // uploaded to the GPU during initialization.
    if (method >= MacroRegistersStart)
    {
        ProcessMacro(method, &method_argument, 1, is_last_call);
        return;
    }

    static_assert(Regs::NUM_REGS == MacroRegistersStart,
                  "Every method below the macro range must be a Maxwell3D register");

    const uint32_t argument = ProcessShadowRam(method, method_argument);
    if (!execution_mask[method])
    {
        // No side effect: a register write
        FrontWrite(method, argument);
        return;
    }
    if (stale_count != 0) [[unlikely]]
    {
        FrontStaleMethod(method);
    }
    front_regs.reg_array[method] = argument;
    if (const VideoCommon::IR::RegisterUse kinds = ir_uses[method]; kinds != 0) [[unlikely]]
    {
        ir_dirty |= kinds & VideoCommon::IR::AllUses;
        if ((kinds & VideoCommon::IR::DrawMethodBit) != 0)
        {
            if ((ir_dirty & VideoCommon::IR::AllKinds) != 0)
            {
                EmitIrBlocks();
            }
            ir_draw_queued = true;
        }
        else if ((kinds & VideoCommon::IR::StateUseBit) != 0)
        {
            if ((ir_dirty & VideoCommon::IR::AllKinds) != 0)
            {
                EmitIrBlocks();
            }
        }
        else if ((kinds & VideoCommon::IR::DeferredFlushBit) != 0 && ir_draw_queued)
        {
            if ((ir_dirty & VideoCommon::IR::AllKinds) != 0)
            {
                EmitIrBlocks();
            }
            if (method == MAXWELL3D_REG_INDEX(render_enable_override) ||
                method == MAXWELL3D_REG_INDEX(render_enable.mode))
            {
                // ProcessQueryCondition unconditionally flushes DrawDeferred()
                ir_draw_queued = false;
            }
        }
    }
    stream_run_open = false;
    stream.Push(MethodHeader(StreamCall, method), argument);
    FrontMethodCall(method, argument, method_argument);
    // Hand work to the GPU thread regularly so it runs while this side decodes
    if (stream.Size() >= PublishWords && IsThreaded())
    {
        Publish();
    }
}

void Maxwell3D::FrontCallMethod(uint32_t method, uint32_t argument)
{
    front_regs.reg_array[method] = argument;
    stream_run_open = false;
    stream.Push(MethodHeader(StreamCall, method), argument);
    FrontMethodCall(method, argument, argument);
}

void Maxwell3D::FrontMethodCall(uint32_t method, uint32_t argument, uint32_t nonshadow_argument)
{
    switch (method)
    {
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
        shadow_state.shadow_ram_control = static_cast<Regs::ShadowRamControl>(nonshadow_argument);
        return;
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
        if (ampere != nullptr)
        {
            ampere->context.graphics_macros.SetCodePointer(argument);
            return;
        }
        // Queued HLE calls point to the cached macros that ClearCode deletes
        SyncBack();
        return macro_engine->ClearCode(front_regs.load_mme.instruction_ptr);
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
        if (ampere != nullptr)
        {
            ampere->context.graphics_macros.AddCode(argument);
            return;
        }
        return macro_engine->AddCode(front_regs.load_mme.instruction_ptr, argument);
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
        return ProcessMacroBind(argument);
    case MAXWELL3D_REG_INDEX(falcon[4]):
        front_regs.shadow_scratch[0] = 1;
        return;
    case MAXWELL3D_REG_INDEX(draw.begin):
    case MAXWELL3D_REG_INDEX(index_buffer32_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer16_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer8_subsequent):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
        stream_instance_queued = true;
        return;
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
        FrontMemoryWrite(front_regs.const_buffer.Address() + front_regs.const_buffer.offset,
                         sizeof(uint32_t));
        front_regs.const_buffer.offset += static_cast<uint32_t>(sizeof(uint32_t));
        stream_writes_memory = true;
        return;
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
    {
        const uint64_t report_size =
            front_regs.report_semaphore.query.short_query != 0 ? sizeof(uint32_t) : sizeof(LongQueryReport);
        FrontMemoryWrite(front_regs.report_semaphore.Address(), report_size);
        stream_writes_memory = true;
        return;
    }
    case MAXWELL3D_REG_INDEX(sync_info):
        if (decode_syncpoints != nullptr)
        {
            decode_syncpoints->IncrementHostAtDecode(front_regs.sync_info.sync_point.Value());
        }
        return;
    case MAXWELL3D_REG_INDEX(launch_dma):
    case MAXWELL3D_REG_INDEX(inline_data):
        stream_writes_anywhere = true;
        stream_writes_memory = true;
        return;
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
        return FrontBindUniform(0);
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
        return FrontBindUniform(1);
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
        return FrontBindUniform(2);
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
        return FrontBindUniform(3);
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        return FrontBindUniform(4);
    default:
        return;
    }
}

void Maxwell3D::FrontBindUniform(size_t stage)
{
    const Regs::BindGroup & group = front_regs.bind_groups[stage];
    const uint32_t index = group.shader_slot;
    if (index >= Regs::MaxConstBuffers)
    {
        return;
    }
    FrontUniform & uniform = front_uniforms[stage][index];
    if (group.valid == 0)
    {
        uniform = {};
        return;
    }
    uniform = {front_regs.const_buffer.Address(), front_regs.const_buffer.size};
    FrontPrefetchUniform(stage, index);
}

void Maxwell3D::FrontPrefetchUniform(size_t stage, uint32_t index)
{
    const FrontUniform & uniform = front_uniforms[stage][index];
    if (!prefetch_owned || prefetch_stopped || uniform.size == 0)
    {
        return;
    }
    // Copy no more than the bind will use: it clamps the buffer to the mapped range, and the
    // size learned from earlier draws may run past the end of the mapping of this one.
    uint32_t mapped_size = uniform.size;
    const std::optional<DAddr> device_addr =
        memory_manager.GpuToCpuAddressClamped(uniform.address, mapped_size);
    VideoCommon::UniformPrefetch prefetch{};
    if (mapped_size == 0 || !device_addr ||
        !rasterizer->PrefetchUniform(stage, index, *device_addr, mapped_size, prefetch))
    {
        return;
    }
    StreamHeader(StreamPrefetch, static_cast<uint32_t>(stage) | (index << 3));
    stream.Push(static_cast<uint32_t>(prefetch.device_addr),
                static_cast<uint32_t>(prefetch.device_addr >> 32), prefetch.size, prefetch.offset);
}

void Maxwell3D::FrontPrefetchReset()
{
    const uint64_t position = rasterizer->UniformPrefetchPosition();
    StreamHeader(StreamPrefetchReset, 0);
    stream.Push(static_cast<uint32_t>(position), static_cast<uint32_t>(position >> 32));
}

void Maxwell3D::StartUniformPrefetch()
{
    if (!prefetch_owned)
    {
        Maxwell3D * owner = nullptr;
        if (rasterizer == nullptr || !IsThreaded() ||
            (!prefetch_owner.compare_exchange_strong(owner, this) && owner != this))
        {
            return;
        }
        prefetch_owned = true;
    }
    // The guest wrote what a command list reads before submitting it
    FrontPrefetchReset();
    prefetch_stopped = false;
    for (size_t stage = 0; stage < Regs::MaxShaderStage; ++stage)
    {
        for (uint32_t index = 0; index < Regs::MaxConstBuffers; ++index)
        {
            FrontPrefetchUniform(stage, index);
        }
    }
}

void Maxwell3D::RefreshUniformPrefetch()
{
    if (prefetch_owned && !prefetch_stopped)
    {
        StartUniformPrefetch();
    }
}

bool Maxwell3D::StopUniformPrefetch()
{
    if (!prefetch_owned || prefetch_stopped)
    {
        return false;
    }
    FrontPrefetchReset();
    prefetch_stopped = true;
    return true;
}

void Maxwell3D::FrontHLEMacro(CachedMacro * program, const std::vector<uint32_t> & parameters,
                              uint32_t method)
{
    // Parameters the GPU may still write are read again later, so those keep the macro call
    if (!current_macro_dirty && !current_macro_payload && program->LowerToWrites(parameters))
    {
        return;
    }
    if (hle_count == hle_calls.size())
    {
        hle_calls.emplace_back();
    }
    HLECall & call = hle_calls[hle_count];
    call.program = program;
    call.method = method;
    call.params.assign(parameters.begin(), parameters.end());
    call.segments.assign(macro_segments.begin(), macro_segments.end());
    call.addresses.assign(macro_addresses.begin(), macro_addresses.end());
    call.dirty = current_macro_dirty;
    call.recheck = current_macro_payload && IsThreaded();
    if ((ir_dirty & VideoCommon::IR::AllKinds) != 0 && (program->Draws() || ir_draw_queued)) [[unlikely]]
    {
        // HLE macros draw and clear with the registers queued before them
        EmitIrBlocks();
    }
    StreamHeader(StreamHLE, static_cast<uint32_t>(hle_count));
    stream_instance_queued = true;
    ++hle_count;
    if (!program->FrontMemoryWrites(parameters, !current_macro_dirty && !current_macro_payload))
    {
        stream_writes_anywhere = true;
    }
    stream_writes_memory = true;

    const std::span<const uint32_t> effect_registers = program->FrontEffectRegisters();
    if (!effect_registers.empty())
    {
        if (!current_macro_dirty && !current_macro_payload &&
            program->FrontKeepsEffectRegisters(parameters))
        {
            // Execute leaves them as they are for these parameters on this backend
            return;
        }
        // Only execution knows whether an indirect draw falls back, it keeps the register
        // effects it actually had
        if (!IsThreaded())
        {
            Publish(false);
            for (const uint32_t reg : effect_registers)
            {
                front_regs.reg_array[reg] = regs.reg_array[reg];
            }
            MarkIrKnown(effect_registers);
            return;
        }
        // Decode reads them back only when it needs them
        MarkStale(effect_registers);
        return;
    }

    const bool threaded = IsThreaded();
    if ((threaded ? current_macro_payload : current_macro_dirty) &&
        program->FrontEffectsUseParameters())
    {
        // The register effects need the parameters the GPU wrote. The call is published here.
        ASSERT(program->FrontEffectRegisters().empty());
        Publish(false);
        std::vector<uint32_t> refreshed(parameters.begin(), parameters.end());
        bool dirty = current_macro_dirty;
        back_queue->RunExclusive([&]() {
            if (threaded)
            {
                dirty = AnySegmentDirty(macro_segments) || dirty;
            }
            RefreshParametersImpl(macro_segments, refreshed);
        });
        FrontEffectsKnown(program, refreshed, dirty);
        return;
    }
    FrontEffectsKnown(program, parameters, current_macro_dirty);
}

void Maxwell3D::EmitIrBlocks()
{
    static_assert(StreamBlocks == VideoCommon::IR::StreamKindBlocks);
    // A kind with a stale register is unknown here: the GPU thread builds it from its own
    VideoCommon::IR::RegisterUse unknown = 0;
    for (uint32_t i = 0; i < stale_count; ++i)
    {
        unknown |= ir_uses[stale_regs[i]];
    }
    unknown &= VideoCommon::IR::AllKinds;
    const VideoCommon::IR::RegisterUse dirty = ir_dirty;
    ir_dirty = 0;
    // ir_draw_queued stays: an instanced draw queued before these blocks is still pending until
    // the end of the next macro runs it, and registers written after this point must reach it
    stream_run_open = false;
    ir_decode->Emit(front_regs,
                    static_cast<VideoCommon::IR::KindMask>(dirty & ~unknown & VideoCommon::IR::AllKinds),
                    static_cast<VideoCommon::IR::KindMask>(dirty & unknown), dirty, stream);
}

void Maxwell3D::MarkIrKnown(std::span<const uint32_t> registers)
{
    for (const uint32_t reg : registers)
    {
        ir_dirty |= ir_uses[reg] & VideoCommon::IR::AllUses;
    }
}

void Maxwell3D::FrontEffectsKnown(CachedMacro * program, const std::vector<uint32_t> & parameters,
                                  bool dirty)
{
    // Its effects write the decode registers directly, without FrontWrite
    ir_dirty |= VideoCommon::IR::UsesOf(static_cast<VideoCommon::IR::KindMask>(program->WrittenIrKinds() & VideoCommon::IR::AllKinds));
    if (stale_count == 0) [[likely]]
    {
        program->FrontEffects(parameters, dirty);
        return;
    }
    // A stale register these effects set is known from then on. One set to the value decode
    // already holds stays stale: the execute side may hold another one.
    std::array<uint32_t, 8> before{};
    for (uint32_t i = 0; i < stale_count; ++i)
    {
        before[i] = front_regs.reg_array[stale_regs[i]];
    }
    program->FrontEffects(parameters, dirty);
    for (uint32_t i = stale_count; i-- > 0;)
    {
        if (front_regs.reg_array[stale_regs[i]] != before[i])
        {
            ir_dirty |= ir_uses[stale_regs[i]] & VideoCommon::IR::AllUses;
            --stale_count;
            stale_regs[i] = stale_regs[stale_count];
            before[i] = before[stale_count];
        }
    }
    if (stale_count == 0)
    {
        stale_min = ~uint32_t{0};
        stale_max = 0;
    }
    else
    {
        stale_min = stale_regs[0];
        stale_max = stale_regs[0];
        for (uint32_t i = 1; i < stale_count; ++i)
        {
            stale_min = std::min(stale_min, stale_regs[i]);
            stale_max = std::max(stale_max, stale_regs[i]);
        }
    }
}

bool Maxwell3D::IsStale(uint32_t method) const
{
    for (uint32_t i = 0; i < stale_count; ++i)
    {
        if (stale_regs[i] == method)
        {
            return true;
        }
    }
    return false;
}

bool Maxwell3D::ClearStale(uint32_t method)
{
    for (uint32_t i = 0; i < stale_count; ++i)
    {
        if (stale_regs[i] == method)
        {
            stale_regs[i] = stale_regs[--stale_count];
            if (stale_count == 0)
            {
                stale_min = ~uint32_t{0};
                stale_max = 0;
            }
            else if (method == stale_min || method == stale_max)
            {
                stale_min = stale_regs[0];
                stale_max = stale_regs[0];
                for (uint32_t j = 1; j < stale_count; ++j)
                {
                    stale_min = std::min(stale_min, stale_regs[j]);
                    stale_max = std::max(stale_max, stale_regs[j]);
                }
            }
            return true;
        }
    }
    return false;
}

void Maxwell3D::MarkStale(std::span<const uint32_t> registers)
{
    for (const uint32_t reg : registers)
    {
        if (dirty.ir_uses_table != nullptr)
        {
            // Stale registers can force GPU-thread IR rebuilds from regs; never mark an elided
            // IR-only register stale.
            ASSERT((dirty.ir_uses_table[reg] & VideoCommon::IR::IrOnlyBit) == 0);
        }
        if (IsStale(reg))
        {
            continue;
        }
        if (stale_count == stale_regs.size()) [[unlikely]]
        {
            SyncStaleRegisters();
        }
        stale_regs[stale_count++] = reg;
        stale_min = std::min(stale_min, reg);
        stale_max = std::max(stale_max, reg);
    }
}

void Maxwell3D::SyncStaleRegisters()
{
    // The macros that left them stale run first
    Publish(false);
    back_queue->RunExclusive([this]() {
        for (uint32_t i = 0; i < stale_count; ++i)
        {
            front_regs.reg_array[stale_regs[i]] = regs.reg_array[stale_regs[i]];
        }
    });
    MarkIrKnown(std::span<const uint32_t>{stale_regs.data(), stale_count});
    stale_count = 0;
    stale_min = ~uint32_t{0};
    stale_max = 0;
}

void Maxwell3D::FrontStaleMethod(uint32_t method)
{
    constexpr uint32_t cb_offset = MAXWELL3D_REG_INDEX(const_buffer.offset);
    constexpr uint32_t cb_first = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    if (method >= cb_first && method < cb_first + 16 && IsStale(cb_offset))
    {
        // The upload goes where the execute side left the offset. Read it back before this
        // method is queued, its execution moves the offset again.
        SyncStaleRegisters();
        return;
    }
    ClearStale(method);
}

void Maxwell3D::FrontReadStale(uint32_t method)
{
    if (IsStale(method))
    {
        SyncStaleRegisters();
    }
}

size_t Maxwell3D::StaleCountOffset()
{
    return offsetof(Maxwell3D, stale_count);
}

bool Maxwell3D::IsMacroRangeContiguous(size_t index, size_t count) const
{
    const std::vector<GPUVAddr>& addresses = back_hle->addresses;
    if (index + count > addresses.size() || addresses[index] == 0) {
        return false;
    }
    for (size_t i = 1; i < count; ++i) {
        if (addresses[index + i] != addresses[index] + i * sizeof(uint32_t)) {
            return false;
        }
    }
    // The indirect draw binds the range from its first word: words past a page boundary
    // must follow it in device memory too
    const GPUVAddr first{addresses[index]};
    const size_t size{count * sizeof(uint32_t)};
    if ((first & 0xFFF) + size <= 0x1000) {
        return true;
    }
    return memory_manager.MaxContinuousRange(first, size) >= size;
}

bool Maxwell3D::AnySegmentDirty(const std::vector<std::pair<GPUVAddr, size_t>> & segments) const
{
    for (const auto & [address, count] : segments)
    {
        if (address != 0 && memory_manager.IsMemoryDirty(address, count * sizeof(uint32_t)))
        {
            return true;
        }
    }
    return false;
}

void Maxwell3D::FrontRefreshParameters()
{
    if (!IsThreaded())
    {
        if (!current_macro_dirty)
        {
            return;
        }
        DrainStream();
        RefreshParametersImpl(macro_segments, macro_params);
        return;
    }
    if (!current_macro_payload)
    {
        return;
    }
    // The parameters come from their own GP entry: the queued work can write them or make
    // them GPU written. The macro runs here, so wait for the GPU thread.
    Publish();
    back_queue->RunExclusive([this]() {
        current_macro_dirty = current_macro_dirty || AnySegmentDirty(macro_segments);
        RefreshParametersImpl(macro_segments, macro_params);
    });
}

bool Maxwell3D::IsThreaded() const
{
    return back_queue != nullptr && back_queue->IsThreaded();
}

void Maxwell3D::SyncBack()
{
    if (!IsThreaded())
    {
        DrainStream();
        return;
    }
    Publish();
    back_queue->WaitIdle();
    // The GPU thread is idle: the stale registers can be read back without waiting
    for (uint32_t i = 0; i < stale_count; ++i)
    {
        front_regs.reg_array[stale_regs[i]] = regs.reg_array[stale_regs[i]];
    }
    MarkIrKnown(std::span<const uint32_t>{stale_regs.data(), stale_count});
    stale_count = 0;
}

void Maxwell3D::Publish(bool verify)
{
    if (!IsThreaded())
    {
        DrainStream(verify);
        return;
    }
    if (stream.Empty())
    {
        return;
    }
    StreamBlock * block = nullptr;
    {
        std::scoped_lock lock{block_mutex};
        if (!free_blocks.empty())
        {
            block = free_blocks.back();
            free_blocks.pop_back();
        }
    }
    if (block == nullptr)
    {
        block_storage.push_back(std::make_unique<StreamBlock>());
        block = block_storage.back().get();
        block->words.Grow(stream.Capacity());
    }
    std::swap(block->words, stream);
    std::swap(block->hle, hle_calls);
    block->hle_count = hle_count;
    stream.Clear();
    hle_count = 0;
    stream_run_open = false;
    stream_writes_memory = false;
    if (back_queue->IsThreaded())
    {
        // Remaps wait for the queue to drain, so these device ranges hold until the writes run
        ConvertWriteRanges();
        back_queue->AddWrites(device_write_ranges);
    }
    ClearWriteRanges();
    const VideoCommon::GPUThread::BackQueue::Writes writes = std::exchange(stream_writes_anywhere, false)
                            ? VideoCommon::GPUThread::BackQueue::Writes::Anywhere
                            : VideoCommon::GPUThread::BackQueue::Writes::AddedRanges;
    if (verify && SplitVerifyFile() != nullptr) [[unlikely]]
    {
        if (!block->front)
        {
            block->front = std::make_unique<Regs>();
        }
        *block->front = front_regs;
        block->front_stale = stale_regs;
        block->front_stale_count = stale_count;
    }
    else if (block->front)
    {
        block->front.reset();
    }
    back_queue->Push([this, block]() { RunBlock(block); }, writes);
}

bool Maxwell3D::UnpublishedMayWrite(std::span<const std::pair<DAddr, std::size_t>> ranges)
{
    if (!stream_writes_memory)
    {
        return false;
    }
    if (stream_writes_anywhere)
    {
        return true;
    }
    ConvertWriteRanges();
    for (const auto & [address, size] : ranges)
    {
        const DAddr end = address + size;
        if (end <= device_writes_begin || device_writes_end <= address)
        {
            continue;
        }
        for (const auto & [write_begin, write_end] : device_write_ranges)
        {
            if (address < write_end && write_begin < end)
            {
                return true;
            }
        }
    }
    return false;
}

void Maxwell3D::ConvertWriteRanges()
{
    for (; converted_write_ranges < stream_write_ranges.size(); ++converted_write_ranges)
    {
        const auto & [begin, end] = stream_write_ranges[converted_write_ranges];
        for (const auto & [address, size] : memory_manager.GetSubmappedDeviceRange(begin, end - begin))
        {
            device_write_ranges.emplace_back(address, address + size);
            device_writes_begin = std::min(device_writes_begin, address);
            device_writes_end = std::max<DAddr>(device_writes_end, address + size);
        }
    }
}

void Maxwell3D::ClearWriteRanges()
{
    stream_write_ranges.clear();
    device_write_ranges.clear();
    converted_write_ranges = 0;
    device_writes_begin = ~DAddr{};
    device_writes_end = 0;
}

void Maxwell3D::FrontMemoryWrite(GPUVAddr address, uint64_t size)
{
    // A range already converted to device ranges stays as it is
    if (stream_write_ranges.size() > converted_write_ranges &&
        address == stream_write_ranges.back().second)
    {
        stream_write_ranges.back().second += size;
        return;
    }
    stream_write_ranges.emplace_back(address, address + size);
}

void Maxwell3D::RunBlock(StreamBlock * block)
{
    RunWords(block->words.Data(), block->words.Size(), block->hle);
    ++stream_drains;
    if (block->front) [[unlikely]]
    {
        VerifyAgainst(*block->front,
                      std::span{block->front_stale.data(), block->front_stale_count});
    }
    std::scoped_lock lock{block_mutex};
    free_blocks.push_back(block);
}

void Maxwell3D::BackCallMethod(uint32_t method, uint32_t argument, bool is_last_call)
{
    if (const VideoCommon::IR::KindMask kinds = static_cast<VideoCommon::IR::KindMask>(ir_uses[method] & VideoCommon::IR::AllKinds); kinds != 0) [[unlikely]]
    {
        draw_manager->IrFrontend().MarkWritten(kinds);
    }
    ProcessDirtyRegisters(method, argument);
    ProcessMethodCall(method, argument);
}

void Maxwell3D::BackCallMultiMethod(uint32_t method, const uint32_t * base_start, uint32_t amount)
{
    if (method == MAXWELL3D_REG_INDEX(inline_data))
    {
        upload_state.ProcessData(base_start, amount);
        return;
    }
    for (uint32_t i = 0; i < amount; i++)
    {
        BackCallMethod(method, base_start[i], i + 1 == amount);
    }
}

void Maxwell3D::DrainStream(bool verify)
{
    if (stream.Empty() || stream_draining)
    {
        return;
    }
    stream_draining = true;
    stream_run_open = false;
    RunWords(stream.Data(), stream.Size(), hle_calls);
    rasterizer->ReleaseDrawLocks();
    stream.Clear();
    hle_count = 0;
    stream_writes_memory = false;
    ClearWriteRanges();
    stream_writes_anywhere = false;
    stream_draining = false;
    ++stream_drains;
    if (verify && SplitVerifyFile() != nullptr) [[unlikely]]
    {
        VerifyRegisters();
    }
}

void Maxwell3D::RunWords(const uint32_t * words, size_t size, std::vector<HLECall> & calls)
{
    size_t pos = 0;
    while (pos < size)
    {
        const uint32_t header = words[pos++];
        const uint32_t count = header >> 8;
        switch (static_cast<StreamKind>(header & 0xFF))
        {
        case StreamRegs:
        {
            const uint32_t method = MethodOf(header);
            const uint32_t registers = header / OneRegister;
            if (!dirty.has_plain_effects.load(std::memory_order_relaxed)) [[likely]]
            {
                if (registers == 1)
                {
                    regs.reg_array[method] = words[pos];
                }
                else
                {
                    std::memcpy(&regs.reg_array[method], &words[pos], registers * sizeof(uint32_t));
                }
            }
            else
            {
                for (uint32_t i = 0; i < registers; ++i)
                {
                    ProcessDirtyRegisters(method + i, words[pos + i]);
                }
            }
            pos += registers;
            break;
        }
        case StreamCall:
        {
            const uint32_t method = MethodOf(header);
            const uint32_t argument = words[pos++];
            if (!dirty.has_plain_effects.load(std::memory_order_relaxed)) [[likely]]
            {
                regs.reg_array[method] = argument;
            }
            else
            {
                ProcessDirtyRegisters(method, argument);
            }
            ProcessMethodCall(method, argument);
            break;
        }
        case StreamCBData:
            ProcessCBMultiData(words + pos, count);
            pos += count;
            break;
        case StreamInline:
            rasterizer->ReleaseDrawLocks();
            undeclared_effects.Raise();
            upload_state.ProcessData(words + pos, count);
            pos += count;
            break;
        case StreamHLE:
        {
            // The dirty state was taken when the parameters were fetched. DmaPusher drains the
            // stream before that, so queued draws can't make them GPU written later.
            HLECall & call = calls[count];
            if (call.recheck)
            {
                // The decode thread fetched the parameters before the queued work ran, so read
                // them again. GPU written ones are read without a flush, as DmaPusher does
                // without the thread: a flush would wait for the host GPU even when the draw is
                // indirect. The macro flushes them itself when it needs them (RefreshParameters).
                call.dirty = call.dirty || AnySegmentDirty(call.segments);
                RefreshParametersImpl(call.segments, call.params, !call.dirty);
            }
            // Execute writes registers directly, before and after its draws
            const bool changes_draw_state = call.program->ChangesDrawState();
            if (changes_draw_state)
            {
                undeclared_effects.Raise();
            }
            // Reading parameters the GPU wrote may wait for it
            if (changes_draw_state || call.dirty || call.program->ReleasesDrawLocks())
            {
                rasterizer->ReleaseDrawLocks();
            }
            back_hle = &call;
            call.program->Execute(call.params, call.method);
            back_hle = nullptr;
            // It writes registers directly: the IR builds their blocks again
            draw_manager->IrFrontend().MarkWritten(static_cast<VideoCommon::IR::KindMask>(
                call.program->WrittenIrKinds() & VideoCommon::IR::AllKinds));
            if (changes_draw_state)
            {
                undeclared_effects.Raise();
            }
            break;
        }
        case StreamDeferred:
            draw_manager->DrawDeferred();
            break;
        case StreamBlocks:
            draw_manager->IrFrontend().Apply(words + pos, count);
            pos += count;
            break;
        case StreamPrefetch:
        {
            // The prefetch binds a copy of the uniform buffer: published bindings bind it again
            {
                const size_t stage = count & 7;
                const uint32_t slot = count >> 3;
                uniform_signals.Rebind(stage, slot, (uniform_signals.Bound(stage) >> slot & 1) != 0);
            }
            const VideoCommon::UniformPrefetch prefetch{
                .device_addr =
                    static_cast<DAddr>(words[pos]) | (static_cast<DAddr>(words[pos + 1]) << 32),
                .size = words[pos + 2],
                .offset = words[pos + 3],
            };
            pos += 4;
            rasterizer->ApplyUniformPrefetch(count & 7, count >> 3, prefetch);
            break;
        }
        case StreamPrefetchReset:
            // Every prefetched binding goes back to the guest buffer
            uniform_signals.RebindAll();
            rasterizer->ResetUniformPrefetch(static_cast<uint64_t>(words[pos]) |
                                             (static_cast<uint64_t>(words[pos + 1]) << 32));
            pos += 2;
            break;
        default:
            ASSERT_MSG(false, "Bad Maxwell3D stream entry");
            pos = size;
            break;
        }
    }
}

void Maxwell3D::VerifyRegisters()
{
    VerifyAgainst(front_regs);
}

void Maxwell3D::VerifyAgainst(const Regs & front_file, std::span<const uint32_t> stale)
{
    // Reports each register the first time the two sides differ after a drain
    static std::bitset<Regs::NUM_REGS> reported;
    static uint32_t total = 0;
    std::FILE * const file = SplitVerifyFile();
    for (uint32_t method = 0; method < Regs::NUM_REGS; ++method)
    {
        const uint32_t front = front_file.reg_array[method];
        const uint32_t back = regs.reg_array[method];
        if (front == back || reported[method] || total >= 4096 ||
            std::find(stale.begin(), stale.end(), method) != stale.end())
        {
            continue;
        }
        reported[method] = true;
        ++total;
        std::fprintf(file, "drain=%llu reg=0x%03X front=0x%08X back=0x%08X\n",
                     static_cast<unsigned long long>(stream_drains), method, front, back);
        std::fflush(file);
    }
}

void Maxwell3D::CallMultiMethod(uint32_t method, const uint32_t * base_start, uint32_t amount,
                                uint32_t methods_pending)
{
    // Methods after 0xE00 are special, they're actually triggers for some microcode that was
    // uploaded to the GPU during initialization.
    if (method >= MacroRegistersStart)
    {
        ProcessMacro(method, base_start, amount, amount == methods_pending);
        return;
    }
    switch (method)
    {
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
        if (stale_count != 0) [[unlikely]]
        {
            FrontStaleMethod(method);
        }
        FrontMemoryWrite(front_regs.const_buffer.Address() + front_regs.const_buffer.offset,
                         amount * sizeof(uint32_t));
        front_regs.const_buffer.offset += amount * static_cast<uint32_t>(sizeof(uint32_t));
        StreamHeader(StreamCBData, amount);
        stream.Append({base_start, amount});
        stream_writes_memory = true;
        break;
    case MAXWELL3D_REG_INDEX(inline_data):
        StreamHeader(StreamInline, amount);
        stream.Append({base_start, amount});
        stream_writes_anywhere = true;
        stream_writes_memory = true;
        return;
    default:
        for (uint32_t i = 0; i < amount; i++)
        {
            CallMethod(method, base_start[i], methods_pending - i <= 1);
        }
        break;
    }
}

void Maxwell3D::ProcessMacroUpload(uint32_t data)
{
    macro_engine->AddCode(regs.load_mme.instruction_ptr++, data);
}

void Maxwell3D::ProcessMacroBind(uint32_t data)
{
    if (ampere != nullptr)
    {
        ampere->context.graphics_macros.BindMacro(front_regs.load_mme.start_address_ptr++, data);
        return;
    }
    macro_positions[front_regs.load_mme.start_address_ptr++] = data;
}

void Maxwell3D::ProcessFirmwareCall4()
{
    LOG_DEBUG(HW_GPU, "(STUBBED) called");

    // Firmware call 4 is a blob that changes some registers depending on its parameters.
    // These registers don't affect emulation and so are stubbed by setting 0xd00 to 1.
    regs.shadow_scratch[0] = 1;
}

void Maxwell3D::ProcessQueryGet()
{
    VideoCommon::QueryPropertiesFlags flags{};
    if (regs.report_semaphore.query.short_query == 0)
    {
        flags |= VideoCommon::QueryPropertiesFlags::HasTimeout;
    }
    const GPUVAddr sequence_address{regs.report_semaphore.Address()};
    const VideoCommon::QueryType query_type =
        static_cast<VideoCommon::QueryType>(regs.report_semaphore.query.report.Value());
    const uint32_t payload = regs.report_semaphore.payload;
    const uint32_t subreport = regs.report_semaphore.query.sub_report;
    const auto report_query_write = [&]() {
        const uint64_t write_size = regs.report_semaphore.query.short_query != 0 ? 4ULL : 16ULL;
        if (const std::optional<DAddr> dev = memory_manager.GpuToCpuAddress(sequence_address)) {
            uniform_signals.PushWrite(*dev, write_size);
        } else {
            uniform_signals.PushUntrackedWrite();
        }
    };
    switch (regs.report_semaphore.query.operation)
    {
    case Regs::ReportSemaphore::Operation::Release:
        if (regs.report_semaphore.query.short_query != 0)
        {
            flags |= VideoCommon::QueryPropertiesFlags::IsAFence;
        }
        report_query_write();
        rasterizer->Query({sequence_address, query_type, flags, payload, subreport});
        break;
    case Regs::ReportSemaphore::Operation::Acquire:
        // TODO(Blinkhawk): Under this operation, the GPU waits for the CPU to write a value that
        // matches the current payload.
        UNIMPLEMENTED_MSG("Unimplemented query operation ACQUIRE");
        break;
    case Regs::ReportSemaphore::Operation::ReportOnly:
        report_query_write();
        rasterizer->Query({sequence_address, query_type, flags, payload, subreport});
        break;
    case Regs::ReportSemaphore::Operation::Trap:
        UNIMPLEMENTED_MSG("Unimplemented query operation TRAP");
        break;
    default:
        UNIMPLEMENTED_MSG("Unknown query operation");
        break;
    }
}

void Maxwell3D::ProcessQueryCondition()
{
    // Deferred instances still belong to the previous CPU and host predicate.
    draw_manager->DrawDeferred();
    render_condition_skipped = false;
    if (rasterizer->AccelerateConditionalRendering())
    {
        execute_on = true;
        return;
    }
    switch (regs.render_enable_override)
    {
    case Regs::RenderEnable::Override::AlwaysRender:
        execute_on = true;
        break;
    case Regs::RenderEnable::Override::NeverRender:
        execute_on = false;
        break;
    case Regs::RenderEnable::Override::UseRenderEnable:
        execute_on = RenderConditionPasses(videoSettings.skip_conditional_render_wait);
        break;
    }
}

VideoCommon::IR::FeedbackState Maxwell3D::CurrentFeedback() const
{
    VideoCommon::IR::FeedbackState state{};
    state.enabled = regs.transform_feedback_enabled != 0;
    state.topology = static_cast<VideoCommon::IR::Topology>(draw_manager->GetDrawState().topology);
    static_assert(Regs::NumTransformFeedbackBuffers == state.buffers.size());
    for (size_t i = 0; i < state.buffers.size(); ++i)
    {
        const Regs::TransformFeedback::Control & control = regs.transform_feedback.controls[i];
        state.buffers[i] = {control.stream, control.stride, regs.transform_feedback.buffers[i].enable != 0};
    }
    return state;
}

VideoCommon::IR::Predicate Maxwell3D::CurrentPredicate() const
{
    using Predicate = VideoCommon::IR::Predicate;
    if (regs.render_enable_override != Regs::RenderEnable::Override::UseRenderEnable)
    {
        return {};
    }
    const GPUVAddr address = regs.render_enable.Address();
    switch (regs.render_enable.mode)
    {
    case Regs::RenderEnable::Mode::Conditional:
        return {address, Predicate::Mode::Conditional};
    case Regs::RenderEnable::Mode::IfEqual:
        return {address, Predicate::Mode::IfEqual};
    case Regs::RenderEnable::Mode::IfNotEqual:
        return {address, Predicate::Mode::IfNotEqual};
    default:
        return {};
    }
}

bool Maxwell3D::ShouldExecuteClear()
{
    if (render_condition_skipped)
    {
        // A clear erases what the GPU drew, so unlike a draw it waits for the result
        draw_manager->DrawDeferred();
        render_condition_skipped = false;
        execute_on = RenderConditionPasses(false);
    }
    return execute_on;
}

bool Maxwell3D::RenderConditionPasses(bool skip_pending)
{
    switch (regs.render_enable.mode)
    {
    case Regs::RenderEnable::Mode::True:
        return true;
    case Regs::RenderEnable::Mode::False:
        return false;
    case Regs::RenderEnable::Mode::Conditional:
    {
        const std::optional<Regs::ReportSemaphore::Compare> cmp = ReadRenderCondition(skip_pending, false);
        return !cmp || (cmp->initial_sequence != 0U && cmp->initial_mode != 0U);
    }
    case Regs::RenderEnable::Mode::IfEqual:
    {
        const std::optional<Regs::ReportSemaphore::Compare> cmp = ReadRenderCondition(skip_pending, true);
        return !cmp || (cmp->initial_sequence == cmp->current_sequence && cmp->initial_mode == cmp->current_mode);
    }
    case Regs::RenderEnable::Mode::IfNotEqual:
    {
        const std::optional<Regs::ReportSemaphore::Compare> cmp = ReadRenderCondition(skip_pending, true);
        return !cmp || cmp->initial_sequence != cmp->current_sequence || cmp->initial_mode != cmp->current_mode;
    }
    default:
        UNIMPLEMENTED_MSG("Uninplemented Condition Mode!");
        return true;
    }
}

std::optional<Maxwell3D::Regs::ReportSemaphore::Compare> Maxwell3D::ReadRenderCondition(bool skip_pending, bool compares_current)
{
    using Compare = Regs::ReportSemaphore::Compare;
    constexpr uint64_t OperandSize = sizeof(Compare::initial_sequence) + sizeof(Compare::initial_mode);
    const GPUVAddr initial_address{regs.render_enable.Address()};
    const GPUVAddr current_address{initial_address + offsetof(Compare, current_sequence)};
    const auto awaits_gpu = [&](GPUVAddr operand) {
        // Per word: an operand can straddle two GPU pages
        for (GPUVAddr word = operand; word < operand + OperandSize; word += sizeof(uint32_t))
        {
            const std::optional<DAddr> device_addr = memory_manager.GpuToCpuAddress(word);
            if (device_addr && !rasterizer->TryFlushQueryResults(*device_addr, sizeof(uint32_t)))
            {
                return true;
            }
        }
        return false;
    };
    // Without host conditional rendering, a result the GPU still owes would stall the frame: drawing is cheaper
    if (skip_pending && (awaits_gpu(initial_address) || (compares_current && awaits_gpu(current_address))))
    {
        render_condition_skipped = true;
        return std::nullopt;
    }
    // Only the compared operands: reading the other words would wait for queries the result doesn't use
    Compare condition{};
    memory_manager.ReadBlock(initial_address, &condition.initial_sequence, OperandSize);
    if (compares_current)
    {
        memory_manager.ReadBlock(current_address, &condition.current_sequence, OperandSize);
    }
    return condition;
}

void Maxwell3D::ProcessCounterReset()
{
    const auto query_type = [clear_report = regs.clear_report_value]() {
        switch (clear_report)
        {
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::ZPassPixelCount:
            return VideoCommon::QueryType::ZPassPixelCount64;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::StreamingPrimitivesSucceeded:
            return VideoCommon::QueryType::StreamingPrimitivesSucceeded;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::PrimitivesGenerated:
            return VideoCommon::QueryType::PrimitivesGenerated;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::VtgPrimitivesOut:
            return VideoCommon::QueryType::VtgPrimitivesOut;
        default:
            LOG_DEBUG(HW_GPU, "Unimplemented counter reset={}", clear_report);
            return VideoCommon::QueryType::Payload;
        }
    }();
    rasterizer->ResetCounter(query_type);
}

void Maxwell3D::ProcessSyncPoint()
{
    const uint32_t sync_point = regs.sync_info.sync_point.Value();
    [[maybe_unused]] const uint32_t cache_flush = regs.sync_info.clean_l2.Value();
    if (decode_syncpoints != nullptr)
    {
        rasterizer->Synchronize({VideoCommon::IR::SyncOperation::SignalAtDecode, sync_point});
        return;
    }
    rasterizer->Synchronize({VideoCommon::IR::SyncOperation::Signal, sync_point});
}

void Maxwell3D::ProcessCBBind(size_t stage_index)
{
    // Bind the buffer currently in CB_ADDRESS to the specified index in the desired shader
    // stage.
    const Regs::BindGroup & bind_data = regs.bind_groups[stage_index];
    ConstBufferInfo & buffer = state.shader_stages[stage_index].const_buffers[bind_data.shader_slot];
    const bool resized = buffer.enabled != (bind_data.valid.Value() != 0) ||
                         buffer.size != regs.const_buffer.size;
    // Some shaders depend on the sizes. When the pipeline stays the same, this is only one more
    // buffer to bind.
    dirty.pipeline_key_changed |= resized;
    if (resized || buffer.address != regs.const_buffer.Address())
    {
        uniform_signals.Rebind(stage_index, bind_data.shader_slot, bind_data.valid.Value() != 0);
    }
    buffer.enabled = bind_data.valid.Value() != 0;
    buffer.address = regs.const_buffer.Address();
    buffer.size = regs.const_buffer.size;

    const bool is_enabled = bind_data.valid.Value() != 0;
    if (!is_enabled)
    {
        rasterizer->DisableGraphicsUniformBuffer(stage_index, bind_data.shader_slot);
        return;
    }
    const GPUVAddr gpu_addr = regs.const_buffer.Address();
    const uint32_t size = regs.const_buffer.size;
    rasterizer->BindGraphicsUniformBuffer(stage_index, bind_data.shader_slot, gpu_addr, size);
}

void Maxwell3D::ProcessCBMultiData(const uint32_t * start_base, uint32_t amount)
{
    // Write the input value to the current const buffer at the current position.
    const GPUVAddr buffer_address = regs.const_buffer.Address();
    ASSERT(buffer_address != 0);

    // Don't allow writing past the end of the buffer.
    ASSERT(regs.const_buffer.offset <= regs.const_buffer.size);

    const GPUVAddr address{buffer_address + regs.const_buffer.offset};
    const size_t copy_size = amount * sizeof(uint32_t);
    const std::optional<DAddr> device_addr =
        memory_manager.WriteConstBufferCached(address, start_base, copy_size);
    if (device_addr)
    {
        uniform_signals.PushWrite(*device_addr, copy_size);
    }
    else
    {
        uniform_signals.PushUntrackedWrite();
    }

    // Increment the current buffer position.
    regs.const_buffer.offset += static_cast<uint32_t>(copy_size);
}

void Maxwell3D::ProcessCBData(uint32_t value)
{
    ProcessCBMultiData(&value, 1);
}

void Maxwell3D::InvalidateBindingSignals()
{
    undeclared_effects.Raise();
    std::array<uint32_t, VideoCommon::Bindings::NUM_STAGES> bound{};
    for (size_t stage = 0; stage < bound.size(); ++stage)
    {
        const std::array<ConstBufferInfo, Regs::MaxConstBuffers> & buffers =
            state.shader_stages[stage].const_buffers;
        for (uint32_t slot = 0; slot < VideoCommon::Bindings::NUM_UNIFORM_SLOTS; ++slot)
        {
            bound[stage] |= buffers[slot].enabled ? 1U << slot : 0U;
        }
    }
    uniform_signals.RebindAll(bound);
    uniform_signals.PushUntrackedWrite();
}

Texture::TICEntry Maxwell3D::GetTICEntry(uint32_t tic_index) const
{
    const GPUVAddr tic_address_gpu{regs.tex_header.Address() +
                                   tic_index * sizeof(Texture::TICEntry)};
    Texture::TICEntry tic_entry;
    memory_manager.ReadBlockUnsafe(tic_address_gpu, &tic_entry, sizeof(Texture::TICEntry));
    return tic_entry;
}

Texture::TSCEntry Maxwell3D::GetTSCEntry(uint32_t tsc_index) const
{
    const GPUVAddr tsc_address_gpu{regs.tex_sampler.Address() +
                                   tsc_index * sizeof(Texture::TSCEntry)};
    Texture::TSCEntry tsc_entry;
    memory_manager.ReadBlockUnsafe(tsc_address_gpu, &tsc_entry, sizeof(Texture::TSCEntry));
    return tsc_entry;
}

uint32_t Maxwell3D::GetRegisterValue(uint32_t method) const
{
    ASSERT_MSG(method < Regs::NUM_REGS, "Invalid Maxwell3D register");
    return regs.reg_array[method];
}

void Maxwell3D::SetHLEReplacementAttributeType(uint32_t bank, uint32_t offset,
                                               HLEReplacementAttributeType name)
{
    const uint64_t key = (static_cast<uint64_t>(bank) << 32) | offset;
    replace_table.emplace(key, name);
}

} // namespace Tegra::Engines
