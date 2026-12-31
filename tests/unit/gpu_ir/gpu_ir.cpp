// SPDX-License-Identifier: GPL-2.0-or-later
//
// GPU IR without a game: Maxwell registers lowered to blocks, against the formulas the register
// path of the rasterizer uses, then how blocks are sent and the program handles.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "video_settings.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/word_stream.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"
#include "yuzu_video_core/command_stream.h"
#include "yuzu_video_core/ir/buffer_transfer_batch.h"
#include "yuzu_video_core/ir/compute_batch_tracker.h"
#include "yuzu_video_core/ir/block_delta.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/maxwell_checks.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/transform_feedback.h"

VideoSettings videoSettings{}; // surface.cpp reads it

namespace VideoCommon::IR {
/// Only verify mode calls it. The real one needs the texture cache.
KindMask CompareWithRegisters(const MaxwellRegs&, const BlockTypes&, const ProgramTable&) {
    return 0;
}
} // namespace VideoCommon::IR

namespace {

using namespace VideoCommon::IR;
using Tegra::Engines::Maxwell3D;
using Regs = MaxwellRegs;

unsigned failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

std::unique_ptr<Regs> EmptyRegs() {
    std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    regs->rt_control.count.Assign(0);
    return regs;
}

template <typename Block>
Block ZeroBlock() {
    Block block;
    std::memset(static_cast<void*>(&block), 0, sizeof(block));
    return block;
}

/// The parts of the block these writes touch
template <typename Block>
std::uint32_t PartsOf(RegisterUse uses) {
    return std::is_same_v<Block, VertexBuffersBlock> ? BuffersOf(uses) : AttributesOf(uses);
}

template <typename Block>
Block Lowered(const Regs& regs, ProgramTable& table) {
    ProgramNames names;
    Block block = ZeroBlock<Block>();
    Lower(LoweringSource{regs, table, names}, block);
    return block;
}

/// For the blocks that name no program
template <typename Block>
Block Lowered(const Regs& regs) {
    ProgramTable table;
    return Lowered<Block>(regs, table);
}

ViewportsBlock Viewports(const Regs& regs) {
    return Lowered<ViewportsBlock>(regs);
}

TargetsBlock Targets(const Regs& regs) {
    return Lowered<TargetsBlock>(regs);
}

VertexBuffersBlock VertexBuffers(const Regs& regs) {
    return Lowered<VertexBuffersBlock>(regs);
}

void TestViewportsMatchRegisters() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    std::mt19937 random{1234};
    std::uniform_int_distribution<int> value{-4096, 4096};
    std::uniform_int_distribution<std::uint32_t> edge{0, 4096};
    regs->viewport_scale_offset_enabled = 1;
    for (int round = 0; round < 2000; ++round) {
        const bool lower_left = round % 2 != 0;
        const bool minus_one = round % 3 == 0;
        regs->window_origin.mode.Assign(lower_left ? Regs::WindowOrigin::Mode::LowerLeft
                                                   : Regs::WindowOrigin::Mode::UpperLeft);
        regs->depth_mode = minus_one ? Regs::DepthMode::MinusOneToOne : Regs::DepthMode::ZeroToOne;
        regs->surface_clip.height.Assign(edge(random));
        const float clip_height = static_cast<float>(regs->surface_clip.height.Value());
        for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
            Regs::ViewportTransform& transform = regs->viewport_transform[i];
            transform.scale_x = static_cast<float>(value(random)) / 3.0f;
            transform.scale_y = static_cast<float>(value(random)) / 3.0f;
            transform.scale_z = static_cast<float>(value(random)) / 4096.0f;
            transform.translate_x = static_cast<float>(value(random)) / 7.0f;
            transform.translate_y = static_cast<float>(value(random)) / 7.0f;
            transform.translate_z = static_cast<float>(value(random)) / 4096.0f;
            Regs::ScissorTest& scissor = regs->scissor_test[i];
            scissor.enable = i % 4 != 3;
            scissor.min_x.Assign(edge(random));
            scissor.max_x.Assign(edge(random));
            scissor.min_y.Assign(edge(random));
            scissor.max_y.Assign(edge(random));
        }
        const ViewportsBlock block = Viewports(*regs);
        bool viewports_ok = block.whole_render_area == 0;
        bool scissors_ok = block.scissor_mask == 0x7777;
        for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
            const Regs::ViewportTransform& src = regs->viewport_transform[i];
            const ViewportsBlock::Viewport& viewport = block.viewports[i];
            float y = src.translate_y - src.scale_y;
            float height = src.scale_y * 2.0f;
            if (lower_left) {
                y = clip_height - y;
                height = -height;
            }
            viewports_ok &= viewport.x == src.translate_x - src.scale_x && viewport.y == y &&
                            viewport.width == src.scale_x * 2.0f && viewport.height == height &&
                            viewport.min_depth ==
                                src.translate_z - src.scale_z * (minus_one ? 1.0f : 0.0f) &&
                            viewport.max_depth == src.translate_z + src.scale_z;

            const Regs::ScissorTest& cut = regs->scissor_test[i];
            const ViewportsBlock::Scissor& scissor = block.scissors[i];
            if (cut.enable == 0) {
                scissors_ok &= scissor.min_x == 0 && scissor.min_y == 0 && scissor.max_x == 0 &&
                               scissor.max_y == 0;
                continue;
            }
            std::int32_t min_y = static_cast<std::int32_t>(cut.min_y.Value());
            std::int32_t max_y = static_cast<std::int32_t>(cut.max_y.Value());
            if (lower_left) {
                const std::int32_t surface = static_cast<std::int32_t>(regs->surface_clip.height);
                const std::int32_t top = surface - max_y;
                max_y = surface - min_y;
                min_y = top;
            }
            scissors_ok &= scissor.min_x == static_cast<std::int32_t>(cut.min_x.Value()) &&
                           scissor.max_x == static_cast<std::int32_t>(cut.max_x.Value()) &&
                           scissor.min_y == std::max(min_y, 0) && scissor.max_y == std::max(max_y, 0);
        }
        if (!viewports_ok || !scissors_ok) {
            Check(viewports_ok, "viewports are the register transforms");
            Check(scissors_ok, "scissors are the register scissors, flipped and clamped");
            return;
        }
    }
}

void TestPaddedColorTarget() {
    TargetsBlock block{};
    block.render_width = 162;
    block.render_height = 90;
    block.color_samples = 1;
    TargetsBlock::Surface& target = block.colors[0];
    target.width = 176;
    target.height = 90;
    target.tiling = SurfaceTiling::Block;
    target.kind = SurfaceKind::Layered;
    target.block_bytes_log2 = 6;
    target.layers = 1;
    Check(block.HasPaddedRow(target, 4), "padding ends at a GOB boundary");
    Check(!block.HasPaddedRow(target, 8), "the row must end in the same GOB");
    target.offset_clip = 1;
    Check(!block.HasPaddedRow(target, 4), "offset clips cannot narrow a target");
    target.offset_clip = 0;
    block.render_width = 160;
    Check(!block.HasPaddedRow(target, 4), "a clipped row may exclude whole GOBs");
    block.render_width = 162;
    target.layers = 2;
    Check(!block.HasPaddedRow(target, 4), "preserve array strides");
    target.layers = 1;
    block.color_samples = 2;
    Check(!block.HasPaddedRow(target, 4), "preserve multisample layout");
    block.color_samples = 1;
    target.tiling = SurfaceTiling::Linear;
    Check(!block.HasPaddedRow(target, 4), "preserve linear pitch");
}

void TestWholeRenderArea() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->surface_clip.x.Assign(8);
    regs->surface_clip.y.Assign(12);
    regs->surface_clip.width.Assign(128);
    regs->surface_clip.height.Assign(192);
    for (const bool lower_left : {false, true}) {
        regs->window_origin.mode.Assign(lower_left ? Regs::WindowOrigin::Mode::LowerLeft
                                                   : Regs::WindowOrigin::Mode::UpperLeft);
        const ViewportsBlock block = Viewports(*regs);
        Check(block.whole_render_area == 1 && block.scissor_mask == 0,
              "no transform: the whole area, and no scissor of the guest");
        const ViewportsBlock::Viewport& viewport = block.viewports[15];
        Check(std::signbit(viewport.height) == lower_left, "the sign of the height is the origin");
        Check(viewport.x == 8.0f && viewport.width == 128.0f &&
                  std::min(viewport.y, viewport.y + viewport.height) == 12.0f &&
                  std::abs(viewport.height) == 192.0f && viewport.min_depth == 0.0f &&
                  viewport.max_depth == 1.0f,
              "the viewport is the surface clip");
    }
    // Clears keep the scissors of the guest there, in rows from the top
    regs->scissor_test[2].enable = 1;
    regs->scissor_test[2].min_x.Assign(16);
    regs->scissor_test[2].max_x.Assign(32);
    regs->scissor_test[2].min_y.Assign(10);
    regs->scissor_test[2].max_y.Assign(50);
    const ViewportsBlock cut = Viewports(*regs);
    const ViewportsBlock::Scissor& scissor = cut.scissors[2];
    Check(cut.whole_render_area == 1 && cut.scissor_mask == 1U << 2 && scissor.min_x == 16 &&
              scissor.max_x == 32 && scissor.min_y == 142 && scissor.max_y == 182,
          "the scissors of the guest stay with the whole area");
    // Draws are cut by the area: the host scissors follow it
    regs->surface_clip.x.Assign(9);
    Check((ChangesBetween(cut, Viewports(*regs)).groups & GroupBit(StateGroup::Scissors)) != 0,
          "a moved area changes what cuts the draws");
    // An empty area must still say which way is up
    regs->surface_clip.height.Assign(0);
    Check(std::signbit(Viewports(*regs).viewports[0].height), "an empty area keeps its origin");
}

void TestPhysicalDependencies() {
    using namespace VideoCommon::Coherence;
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true);

    const auto run_one = [&](CommandClass kind, uint64_t tick, uint64_t gen, uint64_t addr, uint64_t bytes,
                             AccessIntent intent, AccessStage stage) {
        tracker.BeginCommand({.kind = kind, .tick = tick, .mapping_gen = gen});
        tracker.AddPhysicalAccess({.range = PhysicalInterval::FromAddressSize(addr, bytes),
                                   .intent = intent,
                                   .stage = stage});
        return tracker.EndCommand();
    };

    run_one(CommandClass::BufferCopy, 1, 1, 100, 4, AccessIntent::Write, AccessStage::Transfer);
    run_one(CommandClass::Compute, 1, 1, 104, 8, AccessIntent::Read, AccessStage::Compute);
    DependencyStats stats = tracker.GetStats();
    Check(stats.raw_hazards == 0 && stats.page_only_false_deps == 1,
          "adjacent bytes are independent");
    const CommandHazardSummary ind = run_one(CommandClass::DrawIndirect, 2, 1, 103, 2,
                                             AccessIntent::Read, AccessStage::Indirect);
    Check(ind.has_raw && ind.has_cross_tick, "indirect read follows transfer");
    const CommandHazardSummary q =
        run_one(CommandClass::Query, 2, 1, 104, 4, AccessIntent::Write, AccessStage::Query);
    Check(q.has_war, "query write after both readers");
    const CommandHazardSummary w2 = run_one(CommandClass::BufferCopy, 2, 1, 107, 1,
                                            AccessIntent::Write, AccessStage::Transfer);
    Check(w2.has_waw, "overlapping physical writes");
    const CommandHazardSummary ovf = run_one(CommandClass::BufferCopy, 3, 2, ~uint64_t{0}, 4,
                                             AccessIntent::Write, AccessStage::Transfer);
    Check(ovf.has_waw, "overflow cannot prove independence");
    stats = tracker.GetStats();
    Check(stats.unknown_writes == 1 && stats.oracle_missed_raw == 0 &&
              stats.oracle_missed_war == 0 && stats.oracle_missed_waw == 0 &&
              stats.oracle_false_pos_raw == 0 && stats.oracle_false_pos_war == 0 &&
              stats.oracle_false_pos_waw == 0 && stats.oracle_producer_mismatch == 0,
          "physical dependency tracker matches ordered reference");
}

void TestClearCommand() {
    const std::unique_ptr<Regs> regs = EmptyRegs();
    regs->clear_surface.raw = 3 | (5 << 2) | (6 << 6) | (17 << 10);
    regs->clear_control.use_scissor.Assign(1);
    const uint32_t bits = 0x7f800123;
    std::memcpy(regs->clear_color.data(), &bits, sizeof(bits));
    const ClearCommand clear = LowerClear(*regs, 9);
    regs->clear_surface.raw = 0;
    Check(clear.color_mask == 5 && clear.depth && clear.stencil && clear.use_scissor &&
              clear.target == 6 && clear.layer == 17 && clear.layer_count == 9 &&
              std::memcmp(clear.color.data(), &bits, sizeof(bits)) == 0,
          "clear preserves raw integer color and subresource selection");

    // The write mask of the draws counts only when the clear asks for it
    regs->clear_surface.raw = 0;
    regs->clear_surface.S.Assign(1);
    regs->stencil_front_mask = 0x0F;
    regs->clear_control.respect_stencil_mask.Assign(0);
    const ClearCommand whole = LowerClear(*regs, 1);
    Check(whole.stencil && whole.stencil_mask == 0xFF, "a clear ignores the draws' stencil mask");
    regs->clear_control.respect_stencil_mask.Assign(1);
    const ClearCommand masked = LowerClear(*regs, 1);
    Check(masked.stencil && masked.stencil_mask == 0x0F, "a clear can keep some stencil bits");
    regs->stencil_front_mask = 0xFFFFFF00;
    Check(!LowerClear(*regs, 1).stencil, "a clear that writes no stencil bit does nothing");
    regs->clear_surface.S.Assign(0);
    regs->clear_control.respect_stencil_mask.Assign(0);
    const ClearCommand none = LowerClear(*regs, 1);
    Check(!none.stencil && none.stencil_mask == 0, "a clear without stencil has no mask");
}

void TestDrawTextureState() {
    using VideoCore::Surface::PixelFormat;
    TargetsBlock targets = ZeroBlock<TargetsBlock>();
    targets.output_formats[0] = PixelFormat::A8B8G8R8_UNORM;
    BlendBlock blend = ZeroBlock<BlendBlock>();
    blend.targets[0].write_mask = 0x7;
    blend.targets[0].src_color = BlendFactor::SrcAlpha;
    blend.targets[0].dst_color = BlendFactor::OneMinusConstantColor;
    blend.constants = {0.25f, 0.5f, 0.75f, 1.0f};
    blend.alpha_compare = CompareOp::Greater;
    blend.alpha_reference = 0.5f;
    DrawBlocks draw{};
    draw.targets = &targets;
    draw.blend = &blend;

    DrawTextureState state = StateOfDrawTexture(draw);
    Check(state.blend.enable == 0 && state.blend.write_mask == 0x7 &&
              state.blend.src_color == BlendFactor::Zero,
          "a textured rectangle keeps its write mask without blending");
    Check(state.alpha_compare == CompareOp::Greater && state.alpha_reference == 0.5f,
          "a textured rectangle has an alpha test");
    blend.targets[0].enable = 1;
    state = StateOfDrawTexture(draw);
    Check(std::memcmp(&state.blend, &blend.targets[0], sizeof(state.blend)) == 0 &&
              state.blend_constants == blend.constants,
          "a textured rectangle blends as the other draws");
    targets.output_formats[0] = PixelFormat::A8B8G8R8_UINT;
    Check(StateOfDrawTexture(draw).blend.enable == 0, "integer targets do not blend");
    targets.output_formats[0] = PixelFormat::A8B8G8R8_UNORM;
    blend.targets[0].src_alpha = BlendFactor::Src1Alpha;
    Check(StateOfDrawTexture(draw).blend.enable == 0, "a copy has no second color output");
}

void TestComputeLaunch() {
    Tegra::Engines::KeplerCompute::LaunchParams launch{};
    launch.grid_dim_x.Assign(70001);
    launch.grid_dim_y.Assign(27);
    launch.grid_dim_z.Assign(3);
    launch.block_dim_x.Assign(16);
    launch.block_dim_y.Assign(4);
    launch.block_dim_z.Assign(2);
    launch.shared_alloc.Assign(32768);
    launch.linked_tsc.Assign(1);
    launch.program_start = 0x1234;
    launch.local_pos_alloc.Assign(320);
    launch.local_crs_alloc.Assign(16);
    launch.const_buffer_config[7].address_high.Assign(0x12);
    launch.const_buffer_config[7].address_low = 0xabcdef00;
    launch.const_buffer_enable_mask.Assign(0x81);
    launch.const_buffer_config[0].size.Assign(16);
    launch.const_buffer_config[1].size.Assign(42);
    launch.const_buffer_config[7].size.Assign(65537);

    const ComputeCommand direct = launch.LowerDispatch(std::nullopt, 128);
    Check(direct.linked_samplers && direct.program_start == 0x1234 &&
              direct.local_memory_size == 336 && !direct.Enabled(8) && !direct.Enabled(32) &&
              !direct.Enabled(1) && direct.Enabled(7) &&
              direct.constant_buffer_addresses[7] == 0x12abcdef00ULL, "compute resource snapshot");
    Check(!direct.indirect_address && direct.grid == ComputeCommand::Dimensions{70001, 27, 3},
          "direct compute grid");
    Check(direct.workgroup == ComputeCommand::Dimensions{16, 4, 2} &&
              direct.shared_memory_size == 32768 && direct.texture_table_size == 128,
          "compute pipeline geometry");
    Check(direct.PipelineSizes(0x83) == std::array<uint32_t, 8>{16, 0, 0, 0, 0, 0, 0, 65537} &&
              direct.PipelineSizes(1) == std::array<uint32_t, 8>{16},
          "ignore disabled and unobserved constant buffers");

    const ComputeCommand indirect = launch.LowerDispatch(0x100000040ULL, 1);
    launch.grid_dim_x.Assign(0);
    Check(indirect.indirect_address == 0x100000040ULL && indirect.grid == direct.grid &&
              ComputeCommand::ArgumentBytes == 12, "indirect dispatch and captured fallback");
    Check(launch.LowerDispatch(0, 1).indirect_address.has_value(), "zero is a valid address");
    Check(!launch.LowerDispatch(std::nullopt, 1).indirect_address, "no stale indirect address");
}

void TestTargets() {
    using Tegra::Texture::MsaaMode;
    using DimensionControl = Regs::TileMode::DimensionControl;
    using VideoCore::Surface::PixelFormat;
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->rt_control.count.Assign(3);
    regs->rt_control.target0.Assign(2);
    Regs::RenderTargetConfig& tiled = regs->rt[0];
    tiled.address_low = 0x10000;
    tiled.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    tiled.width = 1280;
    tiled.height = 720;
    tiled.depth.Assign(6);
    tiled.array_pitch = 0x1000;
    tiled.tile_mode.block_height.Assign(4);
    Regs::RenderTargetConfig& linear = regs->rt[1];
    linear = tiled;
    tiled.base_layer = 3;
    linear.address_high = 1;
    linear.width = 5120;
    linear.tile_mode.is_pitch_linear.Assign(1);
    Regs::RenderTargetConfig& volume = regs->rt[2];
    volume = tiled;
    volume.tile_mode.block_depth.Assign(2);
    volume.tile_mode.dim_control.Assign(DimensionControl::DefineDepthSize);
    regs->rt[3] = tiled; // Past the count: not a target
    regs->surface_clip.width.Assign(1280);
    regs->surface_clip.height.Assign(720);

    TargetsBlock block = Targets(*regs);
    const TargetsBlock::Surface& color = block.colors[0];
    Check(color.address == 0x10000 && color.format == PixelFormat::A8B8G8R8_UNORM &&
              color.width == 1280 && color.height == 720 && color.layers == 6 &&
              color.layer_stride == 0x4000 && color.pitch == 0,
          "tiled color target");
    Check(color.base_layer == 3 && block.colors[1].base_layer == 0,
          "first layer of a color target");
    Check(color.tiling == SurfaceTiling::Block && color.kind == SurfaceKind::Layered &&
              color.block_bytes_log2 == 6 && color.block_rows_log2 == 7 &&
              color.block_slices_log2 == 0,
          "a 16 GOB block is 64 bytes by 128 rows by 1 slice");
    Check(block.colors[1].address == 0x1'0001'0000 && block.colors[1].pitch == 5120 &&
              block.colors[1].width == 1280 && block.colors[1].tiling == SurfaceTiling::Linear &&
              block.colors[1].block_rows_log2 == 0,
          "a linear target has a pitch and no block");
    Check(block.colors[2].kind == SurfaceKind::Volume && block.colors[2].block_slices_log2 == 2,
          "volume target");
    Check(block.colors[3].address == 0, "no target past the count");
    regs->surface_clip.x.Assign(1);
    Check(Targets(*regs).colors[0].offset_clip, "horizontal clip offset is preserved");
    regs->surface_clip.x.Assign(0);
    regs->surface_clip.y.Assign(1);
    Check(Targets(*regs).colors[0].offset_clip, "vertical clip offset is preserved");
    regs->surface_clip.y.Assign(0);
    TargetsBlock moved = block;
    moved.colors[1].address += 0x1000;
    Check(!(ChangesBetween(block, moved).groups & GroupBit(StateGroup::OutputFormats)),
          "moving a target preserves the pipeline key");
    moved.colors[1].address = 0;
    Check(ChangesBetween(block, moved).groups & GroupBit(StateGroup::OutputFormats),
          "unbinding a target invalidates the pipeline even with an unchanged format");
    Check(block.output_slots[0] == 2 && block.render_width == 1280 && block.render_height == 720 &&
              block.color_samples == 1 && block.depth_samples == 1 && block.depth.address == 0,
          "output slots, render area and samples");

    regs->rt[0].format = Tegra::RenderTargetFormat::NONE;
    Check(Targets(*regs).colors[0].address == 0, "a target without format is no target");
    regs->rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;

    // Depth, with every way its sample count is found
    regs->zeta_enable = 1;
    regs->zeta.address_low = 0x900000;
    regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
    regs->zeta_size.width = 1280;
    regs->zeta_size.height = 720;
    regs->zeta_size.depth.Assign(5);
    regs->zeta_size.dim_control.Assign(Regs::ZetaSize::DimensionControl::ArraySizeIsOne);
    block = Targets(*regs);
    Check(block.depth.address == 0x900000 && block.depth.format == PixelFormat::D32_FLOAT &&
              block.depth.layers == 1,
          "depth target, one layer");
    regs->zeta_size.dim_control.Assign(Regs::ZetaSize::DimensionControl::DefineArraySize);
    Check(Targets(*regs).depth.layers == 5, "depth target, array");
    regs->anti_alias_raster = Regs::AntiAliasRaster::Mode4x2_D3D;
    Check(Targets(*regs).depth_samples == 1, "raster samples alone do not change the depth");
    regs->tir_mode = Regs::TIRMode::RasterNTargetM;
    block = Targets(*regs);
    Check(block.depth_samples == 8 && block.color_samples == 1, "target independent rasterization");
    regs->tir_mode = Regs::TIRMode::Disabled;
    regs->zeta_size.width = 1280 * 4;
    regs->zeta_size.height = 720 * 2;
    Check(Targets(*regs).depth_samples == 8, "a depth target sized for the raster samples");
    regs->anti_alias_samples_mode = MsaaMode::Msaa2x2;
    block = Targets(*regs);
    Check(block.color_samples == 4 && block.depth_samples == 4, "multisampled color and depth");
}

void TestVertexBuffers() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    Regs::VertexStream& stream = regs->vertex_streams[3];
    stream.stride.Assign(24);
    stream.address_high = 2;
    stream.address_low = 0x1000;
    regs->vertex_stream_limits[3].address_high = 2;
    regs->vertex_stream_limits[3].address_low = 0x1FFF;
    VertexBuffersBlock block = VertexBuffers(*regs);
    Check(block.buffers[3].address == 0 && block.buffers[3].size == 0 &&
              block.buffers[3].stride == 24,
          "a disabled stream only keeps its stride");
    stream.enable.Assign(1);
    block = VertexBuffers(*regs);
    Check(block.buffers[3].address == 0x2'0000'1000 && block.buffers[3].size == 0x1000,
          "the limit is the last byte");
}

void TestPrograms() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->program_region.address_low = 0x100000;
    regs->pipelines[1].offset = 0x30;
    regs->pipelines[5].enable.Assign(1);
    regs->pipelines[5].offset = 0x500;
    ProgramTable table;
    ProgramNames decode_names;
    ProgramNames gpu_names;
    ProgramsBlock block = ZeroBlock<ProgramsBlock>();
    Lower(LoweringSource{*regs, table, decode_names}, block);
    Check(block.programs[0] == 0 && block.programs[1] != 0 && block.programs[5] == 0,
          "VertexB is always on, the fragment stage is off without rasterization");
    Check(table.Source(block.programs[1]) == ProgramSource{0x100000, 0x100030}, "program source");
    regs->rasterize_enable = 1;
    ProgramsBlock other = ZeroBlock<ProgramsBlock>();
    Lower(LoweringSource{*regs, table, gpu_names}, other);
    Check(other.programs[1] == block.programs[1], "both sides give a program the same handle");
    Check(table.Source(other.programs[5]) == ProgramSource{0x100000, 0x100500}, "fragment program");
    // Another region with the same first byte is another program: branches have another base
    regs->program_region.address_low = 0x100010;
    regs->pipelines[1].offset = 0x20;
    other = ZeroBlock<ProgramsBlock>();
    Lower(LoweringSource{*regs, table, gpu_names}, other);
    Check(other.programs[1] != block.programs[1], "the code region is part of the name");
}

void TestRaster() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->line_width_aliased = 2.0f;
    regs->line_width_smooth = 3.0f;
    regs->depth_bias = 8.0f;
    regs->gl_cull_test_enabled = 1;
    regs->gl_cull_face = Regs::CullFace::FrontAndBack;
    regs->gl_front_face = Regs::FrontFace::ClockWise;
    regs->polygon_mode_front = Regs::PolygonMode::Line;
    regs->rasterize_enable = 1;
    regs->polygon_offset_line_enable = 1;
    RasterBlock block = Lowered<RasterBlock>(*regs);
    Check(block.line_width == 2.0f && block.smooth_lines == 0, "aliased line width");
    Check(block.depth_bias_constant == 4.0f, "the depth bias register counts in half units");
    Check(block.cull_enable == 1 && block.cull_face == CullFace::FrontAndBack, "culling");
    Check(block.front_face == FrontFace::Clockwise && block.polygon_mode == PolygonMode::Line,
          "front face and polygon mode");
    Check(block.discard == 0 && block.resolve_color == 0, "rasterizes");
    Check(DepthBiasApplies(block, Topology::LineStrip) &&
              !DepthBiasApplies(block, Topology::Triangles) &&
              !DepthBiasApplies(block, Topology::Points),
          "the depth bias follows the topology");
    regs->line_anti_alias_enable = 1;
    regs->window_origin.flip_y.Assign(1);
    regs->rasterize_enable = 0;
    block = Lowered<RasterBlock>(*regs);
    Check(block.line_width == 3.0f, "smooth line width");
    Check(block.front_face == FrontFace::CounterClockwise, "a flipped window flips the faces");
    Check(block.discard == 1, "no rasterization");
}

// Every value of the depth bits of SET_VIEWPORT_CLIP_CONTROL (class clb197)
void TestDepthClip() {
    using Clip = Regs::ViewportClipControl::GeometryClip;
    std::unique_ptr<Regs> regs = EmptyRegs();
    const RasterBlock zero = Lowered<RasterBlock>(*regs);
    for (std::uint32_t bits = 0; bits < 7 * 8; ++bits) {
        const Clip geometry = static_cast<Clip>(bits >> 3);
        const bool zero_to_one = (bits & 1) != 0;
        const bool clamp_near = (bits & 2) != 0;
        const bool clamp_far = (bits & 4) != 0;
        regs->viewport_clip_control.geometry_clip.Assign(geometry);
        regs->viewport_clip_control.depth_0_to_1.Assign(zero_to_one ? 1 : 0);
        regs->viewport_clip_control.pixel_min_z.Assign(clamp_near ? 1 : 0);
        regs->viewport_clip_control.pixel_max_z.Assign(clamp_far ? 1 : 0);
        const RasterBlock block = Lowered<RasterBlock>(*regs);
        const bool geometry_clips =
            geometry == Clip::Passthrough || geometry == Clip::FrustumXYZ || geometry == Clip::FrustumZ;
        Check((block.depth_clamp != 0) == !geometry_clips, "hosts with one setting clamp or clip");
        if (geometry_clips) {
            Check(block.clip_depth == 1, "the geometry clip holds with any pixel clamp");
        }
        if (!clamp_near && !clamp_far) {
            Check(block.clip_depth == 1 && block.clamp_pixel_depth == 0,
                  "pixels that are not clamped are clipped");
        }
        if (clamp_near && clamp_far) {
            Check((block.clip_depth != 0) == geometry_clips, "clamped pixels are not clipped");
            Check(block.clamp_pixel_depth == 1, "the pixel clamp holds with depth_0_to_1 too");
        }
        const bool moved = block.depth_clamp != zero.depth_clamp ||
                           block.clip_depth != zero.clip_depth ||
                           block.clamp_pixel_depth != zero.clamp_pixel_depth;
        Check(((ChangesBetween(zero, block).groups & GroupBit(StateGroup::DepthClamp)) != 0) == moved,
              "either setting records the state again");
    }
}

// SET_TIR_MODULATION (class clb197) only holds for single-sample colors with multisampled depth
void TestCoverageModulation() {
    using VideoCommon::IR::CoverageModulation;
    using Component = Regs::TIRModulation::Component;
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->zeta_enable = 1;
    regs->anti_alias_raster = Regs::AntiAliasRaster::Mode2x2;
    for (const auto& [component, expected] :
         {std::pair{Component::None, CoverageModulation::None},
          std::pair{Component::RGB, CoverageModulation::Color},
          std::pair{Component::AlphaOnly, CoverageModulation::Alpha},
          std::pair{Component::RGBA, CoverageModulation::ColorAndAlpha}}) {
        regs->tir_mode = Regs::TIRMode::RasterNTargetM;
        regs->tir_modulation.component = Component::None;
        const RasterBlock none = Lowered<RasterBlock>(*regs);
        regs->tir_modulation.component = component;
        const RasterBlock block = Lowered<RasterBlock>(*regs);
        Check(block.resolve_color == 1 && block.coverage_modulation == expected,
              "the covered share weighs the components of the register");
        Check(((ChangesBetween(none, block).groups & GroupBit(StateGroup::CoverageModulation)) != 0) ==
                  (component != Component::None),
              "another modulation records the state again");
        regs->tir_mode = Regs::TIRMode::Disabled;
        Check(Lowered<RasterBlock>(*regs).coverage_modulation == CoverageModulation::None,
              "no modulation when colors have the samples of the raster");
    }
}

void TestDepthStencil() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->stencil_enable = 1;
    regs->stencil_front_ref = 7;
    regs->stencil_front_mask = 0xF0;
    regs->stencil_front_func_mask = 0x0F;
    regs->stencil_back_ref = 9;
    // Both ways to write an operation: Direct3D and OpenGL
    regs->stencil_front_op.fail = Regs::StencilOp::Op::Zero_D3D;
    regs->stencil_front_op.zpass = Regs::StencilOp::Op::Replace_GL;
    regs->stencil_front_op.zfail = Regs::StencilOp::Op::Keep_GL;
    regs->stencil_front_op.func = Regs::ComparisonOp::GreaterEqual_GL;
    regs->depth_test_func = Regs::ComparisonOp::Less_D3D;
    regs->depth_test_enable = 1;
    DepthStencilBlock block = Lowered<DepthStencilBlock>(*regs);
    Check(block.front.reference == 7 && block.front.write_mask == 0xF0 &&
              block.front.compare_mask == 0x0F,
          "stencil values");
    Check(block.front.fail == StencilOp::Zero && block.front.pass == StencilOp::Replace &&
              block.front.depth_fail == StencilOp::Keep,
          "stencil operations");
    Check(block.front.compare == CompareOp::GreaterEqual &&
              block.depth_compare == CompareOp::Less && block.depth_test == 1,
          "comparisons");
    Check(std::memcmp(&block.front, &block.back, sizeof(block.front)) == 0,
          "one sided stencil uses the front face on both sides");
    regs->stencil_two_side_enable = 1;
    block = Lowered<DepthStencilBlock>(*regs);
    Check(block.back.reference == 9, "two sided stencil");
}

void TestBlend() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->color_mask_common = 1;
    regs->color_mask[0].R.Assign(1);
    regs->color_mask[0].A.Assign(1);
    regs->color_mask[1].G.Assign(1);
    regs->blend.enable[2] = 1;
    regs->blend.color_op = Regs::Blend::Equation::Max_GL;
    regs->blend.color_source = Regs::Blend::Factor::SourceAlpha_GL;
    regs->blend.color_dest = Regs::Blend::Factor::OneMinusSourceAlpha_D3D;
    BlendBlock block = Lowered<BlendBlock>(*regs);
    Check(block.targets[0].write_mask == 0b1001 && block.targets[7].write_mask == 0b1001,
          "one color mask for every target");
    Check(block.written_outputs == 0xFF, "every output is written");
    Check(block.targets[2].enable == 1 && block.targets[3].enable == 0, "blend enables");
    Check(block.targets[0].color_op == BlendOp::Max &&
              block.targets[0].src_color == BlendFactor::SrcAlpha &&
              block.targets[0].dst_color == BlendFactor::OneMinusSrcAlpha,
          "blend function");
    Check(block.alpha_compare == CompareOp::Always, "no alpha test");
    regs->color_mask_common = 0;
    regs->alpha_test_enabled = 1;
    regs->alpha_test_func = Regs::ComparisonOp::Greater_GL;
    block = Lowered<BlendBlock>(*regs);
    Check(block.written_outputs == 0b11, "a color mask per target");
    Check(block.alpha_compare == CompareOp::Greater, "alpha test");
}

void TestVertexInput() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    for (std::size_t i = 0; i < VertexInputBlock::Count; ++i) {
        regs->vertex_attrib_format[i].constant.Assign(1);
        regs->vertex_attrib_format[i].offset.Assign(0x44);
    }
    regs->vertex_attrib_format[3].constant.Assign(0);
    regs->vertex_attrib_format[3].buffer.Assign(5);
    regs->vertex_attrib_format[3].bgra.Assign(1);
    regs->vertex_streams[5].frequency = 2;
    regs->vertex_streams[6].frequency = 3;
    regs->vertex_stream_instances.is_instanced[5] = 1;
    const VertexInputBlock block = Lowered<VertexInputBlock>(*regs);
    Check(block.attributes[3].enable == 1 && block.attributes[3].buffer == 5 &&
              block.attributes[3].offset == 0x44 && block.attributes[3].bgra == 1,
          "vertex attribute");
    Check(block.attributes[2].enable == 0 && block.attributes[2].offset == 0,
          "a constant attribute reads nothing");
    Check(block.instanced_mask == 1U << 5 && block.divisors[5] == 2 && block.divisors[6] == 0,
          "only instanced buffers have a divisor");
}

void TestResourceTables() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->tex_header.address_low = 0x1000;
    regs->tex_header.limit = 99;
    regs->tex_sampler.address_low = 0x2000;
    regs->tex_sampler.limit = 9;
    regs->sampler_binding = Regs::SamplerBinding::Independently;
    regs->bindless_texture_const_buffer_slot = 3;
    regs->post_vtg_shader_attrib_skip_mask[7] = 0x80000000;
    ResourceTablesBlock block = Lowered<ResourceTablesBlock>(*regs);
    Check(block.texture_buffer_index == 3 && block.passthrough_mask[7] == 0x80000000,
          "shader inputs in the resource block");
    Check(block.images == 0x1000 && block.samplers == 0x2000 && block.last_image == 99 &&
              block.last_sampler == 9 && block.linked_samplers == 0,
          "image and sampler tables");
    regs->sampler_binding = Regs::SamplerBinding::ViaHeaderBinding;
    block = Lowered<ResourceTablesBlock>(*regs);
    Check(block.last_sampler == 99 && block.linked_samplers == 1,
          "linked samplers are indexed by the image");
}

void TestTransformFeedback() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    Regs::TransformFeedback::Buffer& buffer = regs->transform_feedback.buffers[1];
    buffer.enable = 1;
    buffer.address_high = 3;
    buffer.address_low = 0x1000;
    buffer.size = -1;
    buffer.start_offset = -0x100;
    // Only the low bits of these registers count
    regs->transform_feedback.controls[1].raw_stream = 0xABCD'0002;
    regs->transform_feedback.controls[1].raw_varying_count = 0xABCD'0005;
    regs->transform_feedback.controls[1].stride = 20;
    regs->stream_out_layout[1][0].attribute0.Assign(0x1C);
    regs->stream_out_layout[1][0].attribute3.Assign(0x1F);
    regs->stream_out_layout[1][1].attribute0.Assign(0x20);
    const TransformFeedbackBlock off = Lowered<TransformFeedbackBlock>(*regs);
    const TransformFeedbackBlock zero = ZeroBlock<TransformFeedbackBlock>();
    Check(std::memcmp(&off, &zero, sizeof(zero)) == 0, "captures that are off have no state");
    regs->transform_feedback_enabled = 1;
    const TransformFeedbackBlock block = Lowered<TransformFeedbackBlock>(*regs);
    const TransformFeedbackBlock::Buffer& capture = block.buffers[1];
    Check(block.enable == 1 && capture.enable == 1 && block.buffers[0].enable == 0 &&
              capture.address == 0x3'0000'0F00 && capture.size == -1,
          "the capture starts at its offset, which can be negative");
    Check(capture.stream == 2 && capture.output_count == 5 && capture.stride == 20,
          "layout of a capture");
    Check(block.outputs[1][0] == 0x1C && block.outputs[1][3] == 0x1F &&
              block.outputs[1][4] == 0x20 && block.outputs[0][0] == 0,
          "captured outputs, in order");

    // Games move the buffers between draws: the pipeline stays
    buffer.address_low = 0x2000;
    Check(ChangesBetween(block, Lowered<TransformFeedbackBlock>(*regs)).groups ==
              GroupBit(StateGroup::CaptureBuffers),
          "a moved capture buffer");

    regs->transform_feedback.controls[1].varying_count.Assign(200);
    Check(Lowered<TransformFeedbackBlock>(*regs).buffers[1].output_count ==
              TransformFeedbackBlock::MaxOutputs,
          "a capture has at most the outputs its layout can name");
}

void TestTransformFeedbackVaryings() {
    VideoCommon::TransformFeedbackState state{};
    // The position, then its first two words again
    state.layouts[0] = {.stream = 0, .varying_count = 6, .stride = 24};
    state.varyings[0] = {28, 29, 30, 31, 28, 29};
    // More outputs than a layout can name
    state.layouts[1] = {.stream = 0, .varying_count = 255, .stride = 128 * 4};
    for (std::size_t i = 0; i < state.varyings[1].size(); ++i) {
        state.varyings[1][i] = static_cast<std::uint8_t>(32 + i);
    }
    const auto [varyings, count] = VideoCommon::MakeTransformFeedbackVaryings(state);
    Check(std::ranges::all_of(varyings, [](const Shader::TransformFeedbackVarying& varying) {
              return varying.components <= 4;
          }), "a captured vector has at most four components");
    Check(varyings[32].components == 4 && varyings[32].buffer == 1 && varyings[32].offset == 0 &&
              varyings[156].offset == 124 * 4 && count == 157,
          "a capture stops at the end of its layout");
}

/// Other values for a register. Formats and sample modes are ones that exist: converting others
/// asserts.
std::array<std::uint32_t, 5> OtherValues(std::size_t reg, std::uint32_t old) {
    for (std::size_t i = 0; i < Regs::NumRenderTargets; ++i) {
        if (reg == (offsetof(Regs, rt) + i * sizeof(Regs::RenderTargetConfig) +
                    offsetof(Regs::RenderTargetConfig, format)) / 4) {
            using enum Tegra::RenderTargetFormat;
            return {static_cast<std::uint32_t>(NONE),
                    static_cast<std::uint32_t>(A8B8G8R8_SRGB),
                    static_cast<std::uint32_t>(R16G16B16A16_FLOAT),
                    static_cast<std::uint32_t>(R16G16B16X16_FLOAT),
                    static_cast<std::uint32_t>(R8_UINT)};
        }
    }
    if (reg == (offsetof(Regs, zeta) + offsetof(Regs::Zeta, format)) / 4) {
        using enum Tegra::DepthFormat;
        return {static_cast<std::uint32_t>(Z16_UNORM), static_cast<std::uint32_t>(Z24_UNORM_S8_UINT),
                static_cast<std::uint32_t>(X8Z24_UNORM), static_cast<std::uint32_t>(S8Z24_UNORM),
                static_cast<std::uint32_t>(Z32_FLOAT_X24S8_UINT)};
    }
    if (reg == offsetof(Regs, anti_alias_raster) / 4 ||
        reg == offsetof(Regs, anti_alias_samples_mode) / 4) {
        return {1, 2, 3, 5, 6};
    }
    return {old ^ 0x1U, old ^ 0x2U, old ^ 0x10U, old ^ 0x10000U, old ^ 0x80000000U};
}

/// A write to a register outside the table must not change its block: the decode side would send
/// nothing and the draw would use an old block
void TestRegisterKinds() {
    const std::array<RegisterUse, Regs::NUM_REGS> uses = LoweredRegisterUses();
    ProgramTable table;
    for (const bool transform : {false, true}) {
        // A state where every field matters: two targets, depth, streams and stages enabled
        std::unique_ptr<Regs> regs = EmptyRegs();
        regs->viewport_scale_offset_enabled = transform ? 1 : 0;
        regs->rt_control.count.Assign(8);
        for (std::size_t i = 0; i < 8; ++i) {
            regs->rt[i].address_low = 0x10000;
            regs->rt[i].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
            regs->scissor_test[i].enable = 1;
            regs->viewport_transform[i].scale_z = 1.0f;
        }
        regs->zeta_size.width = 64; // Not the size of the raster samples
        regs->zeta_enable = 1;
        regs->zeta.address_low = 0x900000;
        regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
        regs->anti_alias_raster = Regs::AntiAliasRaster::Mode4x2_D3D;
        regs->rasterize_enable = 1;
        for (std::size_t i = 0; i < Regs::NumVertexArrays; ++i) {
            regs->vertex_streams[i].enable.Assign(1);
            regs->vertex_streams[i].address_low = 0x5000;
        }
        for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
            regs->pipelines[i].enable.Assign(1);
        }
        regs->transform_feedback_enabled = transform ? 1 : 0;
        regs->line_anti_alias_enable = transform ? 1 : 0;
        regs->stencil_two_side_enable = 1;
        regs->alpha_test_enabled = 1;
        regs->logic_op.enable = 1;
        regs->blend_per_target_enabled = transform ? 1 : 0;
        regs->blend.separate_alpha = 1;
        for (std::size_t i = 0; i < 8; ++i) {
            regs->blend_per_target[i].separate_alpha = 1;
        }
        regs->anti_alias_alpha_control.alpha_to_coverage.Assign(1);
        for (std::size_t i = 0; i < Regs::NumVertexArrays; ++i) {
            regs->vertex_stream_instances.is_instanced[i] = 1;
        }
        // Lowers again after each write every block the register is not marked for
        const BlockTypes blocks = [&regs, &table]<typename... Blocks>(const std::tuple<Blocks...>*) {
            return BlockTypes{Lowered<Blocks>(*regs, table)...};
        }(static_cast<const BlockTypes*>(nullptr));
        for (std::size_t reg = 0; reg < Regs::NUM_REGS; ++reg) {
            const std::uint32_t old = regs->reg_array[reg];
            bool ok = true;
            const auto unchanged = [&]<std::size_t... index>(std::index_sequence<index...>) {
                const auto check = [&]<typename Block>(const Block& before, std::size_t kind) {
                    const Block after = Lowered<Block>(*regs, table);
                    const bool same = std::memcmp(&before, &after, sizeof(Block)) == 0;
                    const StateChanges changes = ChangesBetween(before, after);
                    Check((changes.groups == 0) == same,
                          "a changed register is a change of the block");
                    if constexpr (HasParts<Block>) {
                        // Only lowering the parts of the register gives the same block
                        Block partial = before;
                        StateChanges updated{};
                        const std::uint32_t changed =
                            LowerParts(*regs, PartsOf<Block>(uses[reg]), partial, updated);
                        Check(std::memcmp(&partial, &after, sizeof(Block)) == 0 &&
                                  std::memcmp(&updated, &changes, sizeof(changes)) == 0 &&
                                  (changed == 0) == same,
                              "the parts of a register are all it changes");
                    }
                    return same || (uses[reg] >> kind & 1) != 0;
                };
                return (check(std::get<index>(blocks), index) && ...);
            };
            for (const std::uint32_t value : OtherValues(reg, old)) {
                regs->reg_array[reg] = value;
                ok &= unchanged(std::make_index_sequence<NumBlockKinds>{});
            }
            regs->reg_array[reg] = old;
            if (!ok) {
                std::fprintf(stderr, "register 0x%zx changes a block it is not marked for\n", reg);
                Check(false, "every register a block reads marks it");
            }
        }
    }
}

/// Flips each byte of a block: the groups of its kind must tell, unless it is padding the compare skips
template <typename Block>
void TestBytes(BlockKind kind, std::size_t padding) {
    const Block zero = ZeroBlock<Block>();
    Check(ChangesBetween(zero, zero).groups == 0, "equal blocks have no change");
    const StateChanges all = AllChanges(kind);
    StateChanges seen{};
    std::size_t silent = 0;
    for (std::size_t i = 0; i < sizeof(Block); ++i) {
        Block block = zero;
        reinterpret_cast<unsigned char*>(&block)[i] = 1;
        const StateChanges changes = ChangesBetween(zero, block);
        const StateChanges back = ChangesBetween(block, zero);
        Check(changes.groups == back.groups && changes.vertex_buffers == back.vertex_buffers,
              "a change is the same both ways");
        Check(all.Covers(changes), "a block changes the groups of its kind only");
        silent += changes.groups == 0 ? 1 : 0;
        seen.Add(changes);
    }
    Check(silent == padding, "every field of a block is in a group");
    Check(seen.Covers(all), "every group of a kind has a field");
}

void TestStateChanges() {
    TestBytes<TargetsBlock>(BlockKind::Targets, 0);
    TestBytes<ViewportsBlock>(BlockKind::Viewports, 0);
    TestBytes<VertexBuffersBlock>(BlockKind::VertexBuffers, VertexBuffersBlock::Count * 4);
    TestBytes<ProgramsBlock>(BlockKind::Programs, 0);
    TestBytes<RasterBlock>(BlockKind::Raster, 0);
    TestBytes<DepthStencilBlock>(BlockKind::DepthStencil, 2);
    TestBytes<BlendBlock>(BlockKind::Blend, 1);
    TestBytes<VertexInputBlock>(BlockKind::VertexInput, 0);
    TestBytes<ResourceTablesBlock>(BlockKind::ResourceTables, 0);
    TestBytes<TransformFeedbackBlock>(BlockKind::TransformFeedback,
                                      (TransformFeedbackBlock::Count + 1) * 4);

    // The groups of the kinds do not overlap, and only the index buffer has no block
    GroupMask groups = GroupBit(StateGroup::IndexBuffer);
    for (std::size_t kind = 0; kind < NumBlockKinds; ++kind) {
        const GroupMask added = GroupsOf(static_cast<BlockKind>(kind));
        Check(added != 0 && (groups & added) == 0, "a group belongs to one kind");
        groups |= added;
    }
    Check(groups == (GroupMask{1} << NumStateGroups) - 1, "every group belongs to a kind");

    // One buffer moves: only that one is bound again, and its stride is not touched
    VertexBuffersBlock from = ZeroBlock<VertexBuffersBlock>();
    from.buffers[5] = {0x1000, 64, 16, 0};
    VertexBuffersBlock to = from;
    to.buffers[5].address = 0x2000;
    StateChanges changes = ChangesBetween(from, to);
    Check(changes.vertex_buffers == 1U << 5 &&
              changes.groups == GroupBit(StateGroup::VertexBuffers),
          "a moved vertex buffer");
    to.buffers[5].address = 0;
    changes = ChangesBetween(from, to);
    Check((changes.groups & GroupBit(StateGroup::VertexStrides)) != 0, "a removed vertex buffer");

    // Only what the shader reads an attribute as can need another pipeline
    VertexInputBlock input = ZeroBlock<VertexInputBlock>();
    input.attributes[3].numeric = VertexNumeric::UNorm;
    VertexInputBlock other = input;
    other.attributes[3].numeric = VertexNumeric::Float;
    other.attributes[3].offset = 8;
    Check(ChangesBetween(input, other).groups == GroupBit(StateGroup::VertexInput),
          "another format with the same numbers for the shader");
    other.attributes[3].numeric = VertexNumeric::UInt;
    Check(ChangesBetween(input, other).groups == GroupsOf(BlockKind::VertexInput),
          "an attribute read as integers");
}

/// Sends a block as decode does and returns whether the copy of the receiver is the same
template <typename Block>
bool SendBlock(const Block& block, std::uint32_t parts, Block& copy) {
    constexpr std::uint32_t Guard = 0xDEADBEEF;
    std::vector<std::uint32_t> words(MaxBlockWords<Block>() + 1, Guard);
    const std::uint32_t* end;
    if constexpr (HasParts<Block>) {
        end = WriteParts(block, parts, words.data());
    } else {
        end = WriteBlock(block, words.data());
    }
    return words.back() == Guard && ReadBlock(copy, words.data()) == end &&
           std::memcmp(&copy, &block, sizeof(Block)) == 0;
}

/// The copy of the GPU thread follows the block of the decode thread through partial updates
void TestBlockWords() {
    const std::array<RegisterUse, Regs::NUM_REGS> uses = LoweredRegisterUses();
    std::vector<std::size_t> vertex_registers;
    for (std::size_t reg = 0; reg < Regs::NUM_REGS; ++reg) {
        if ((uses[reg] >> UseBuffersShift) != 0) {
            vertex_registers.push_back(reg);
        }
    }
    std::mt19937 random{1234};
    std::unique_ptr<Regs> regs = EmptyRegs();
    ProgramTable table;
    ProgramNames names;
    const LoweringSource source{*regs, table, names};
    VertexBuffersBlock buffers{};
    VertexBuffersBlock buffers_copy{};
    VertexInputBlock input{};
    VertexInputBlock input_copy{};
    StateChanges changes{};
    // The first one has every part, in copies that can hold anything
    std::memset(static_cast<void*>(&input_copy), 0x5A, sizeof(input_copy));
    LowerParts(source, ~0U, buffers, changes);
    LowerParts(source, ~0U, input, changes);
    Check(SendBlock(buffers, ~0U, buffers_copy) && SendBlock(input, ~0U, input_copy),
          "a block sent whole");
    bool same = true;
    for (int draw = 0; draw < 20000; ++draw) {
        RegisterUse written = 0;
        for (std::uint32_t i = random() % 6; i != 0; --i) {
            const std::size_t reg = vertex_registers[random() % vertex_registers.size()];
            // Small values too: they enable streams and instances, and repeat
            regs->reg_array[reg] = random() % 2 != 0 ? random() % 3 : random();
            written |= uses[reg];
        }
        same &= SendBlock(buffers, LowerParts(source, BuffersOf(written), buffers, changes),
                          buffers_copy);
        same &= SendBlock(input, LowerParts(source, AttributesOf(written), input, changes),
                          input_copy);
    }
    Check(same, "the parts that changed are enough to follow a block");

    RasterBlock raster{};
    raster.line_width = 2.0f;
    RasterBlock raster_copy{};
    Check(SendBlock(raster, 0, raster_copy), "a block without parts is sent whole");
}

void TestProgramTable() {
    ProgramTable table;
    constexpr std::uint32_t Programs = 5000;
    const auto source_of = [](std::uint32_t i) {
        return ProgramSource{0x1000ULL * (i % 3), 0x100ULL * i};
    };
    // Two sides name the same programs at the same time, in another order
    std::array<std::vector<ProgramHandle>, 2> handles;
    const auto name_all = [&](std::size_t side) {
        handles[side].resize(Programs);
        for (std::uint32_t n = 0; n < Programs; ++n) {
            const std::uint32_t i = side == 0 ? n : Programs - 1 - n;
            handles[side][i] = table.Handle(source_of(i));
            if (table.Source(handles[side][i]) != source_of(i)) {
                handles[side][i] = 0;
            }
        }
    };
    std::thread other([&] { name_all(1); });
    name_all(0);
    other.join();
    Check(handles[0] == handles[1], "a program has one handle");
    std::vector<ProgramHandle> sorted = handles[0];
    std::sort(sorted.begin(), sorted.end());
    Check(sorted.front() == 1 && sorted.back() == Programs &&
              std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end(),
          "handles are the numbers from 1 up");
}

std::uint32_t RandomValueForRegister(std::size_t reg, std::uint32_t current, std::mt19937& random) {
    const std::array<std::uint32_t, 5> safe = OtherValues(reg, current);
    for (std::size_t i = 0; i < Regs::NumRenderTargets; ++i) {
        if (reg == (offsetof(Regs, rt) + i * sizeof(Regs::RenderTargetConfig) +
                    offsetof(Regs::RenderTargetConfig, format)) / 4) {
            return safe[random() % safe.size()];
        }
    }
    if (reg == (offsetof(Regs, zeta) + offsetof(Regs::Zeta, format)) / 4 ||
        reg == offsetof(Regs, anti_alias_raster) / 4 ||
        reg == offsetof(Regs, anti_alias_samples_mode) / 4) {
        return safe[random() % safe.size()];
    }
    switch (random() % 4) {
    case 0:
        return safe[random() % safe.size()];
    case 1:
        return random() % 4;
    case 2:
        return current; // redundant write -> exercises confirmed path
    default:
        return random();
    }
}

/// Runs the real DecodeFrontend, WordStream and MaxwellFrontend across randomized register writes,
/// partial updates, resets, and direct/indirect draws.
void TestFrontendFuzz() {
    const RegisterUseTable decode_uses = DecodeRegisterUses();
    const std::array<RegisterUse, Regs::NUM_REGS> raw_uses = LoweredRegisterUses();
    for (std::size_t reg = 0; reg < Regs::NUM_REGS; ++reg) {
        if (decode_uses[reg] != raw_uses[reg]) {
            Check(false, "DecodeRegisterUses matches LoweredRegisterUses");
            return;
        }
    }

    std::vector<std::size_t> ir_regs;
    for (std::size_t reg = 0; reg < Regs::NUM_REGS; ++reg) {
        if ((raw_uses[reg] & AllKinds) != 0) {
            ir_regs.push_back(reg);
        }
    }

    std::unique_ptr<Regs> front_regs = EmptyRegs();
    std::unique_ptr<Regs> gpu_regs = EmptyRegs();
    // Valid defaults for format registers so full lowering never asserts
    gpu_regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
    front_regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;

    GraphicsState frontend;
    DecodeFrontend decode{frontend.Programs()};
    Tegra::Engines::WordStream stream;
    stream.Grow(4096);

    RegisterUse ir_dirty = AllUses;
    std::mt19937 random{0xC0FFEE42U};

    BlockTypes previous_blocks{};
    bool have_previous = false;
    std::array<BlockId, NumBlockKinds> last_ids{};

    const auto snapshot_current = [&](BlockTypes& out) {
        const DrawBlocks& cur = frontend.Blocks();
        out = BlockTypes{*cur.targets,      *cur.viewports,          *cur.vertex_buffers,
                         *cur.programs,     *cur.raster,             *cur.depth_stencil,
                         *cur.blend,        *cur.vertex_input,       *cur.resource_tables,
                         *cur.transform_feedback};
    };

    for (int step = 0; step < 15000; ++step) {
        // Periodic full reset (capture restore / channel reset)
        if (step % 2500 == 1250) {
            decode.Reset();
            frontend.Reset();
            ir_dirty = AllUses;
            std::memcpy(static_cast<void*>(front_regs.get()),
                        static_cast<const void*>(gpu_regs.get()), sizeof(Regs));
            have_previous = false;
            last_ids = {};
        }

        // Random batch of register writes on the decode side (queued to GPU)
        const std::uint32_t writes = random() % 10;
        for (std::uint32_t w = 0; w < writes; ++w) {
            const std::size_t reg =
                (random() % 8 == 0) ? (random() % Regs::NUM_REGS)
                                    : ir_regs[random() % ir_regs.size()];
            const std::uint32_t value =
                RandomValueForRegister(reg, front_regs->reg_array[reg], random);
            if (front_regs->reg_array[reg] != value) {
                front_regs->reg_array[reg] = value;
                gpu_regs->reg_array[reg] = value;
                ir_dirty |= decode_uses[reg] & AllUses;
            }
        }

        // Emit IR blocks into the stream and apply them on the GPU side
        const RegisterUse written = ir_dirty;
        ir_dirty = 0;

        stream.Clear();
        const bool emitted =
            decode.Emit(*front_regs, static_cast<KindMask>(written & AllKinds), written, stream);
        if (emitted) {
            const std::uint32_t header = stream.Data()[0];
            const std::uint32_t count = header >> 8;
            if ((header & 0xFFU) != StreamKindBlocks || count + 1 != stream.Size()) {
                Check(false, "StreamKindBlocks header matches stream size");
                return;
            }
            frontend.Apply(stream.Data() + 1, count);
        }

        // Execute draw / indirect draw / state-use update
        const bool indexed = (random() % 2) != 0;
        const bool indirect = (random() % 5) == 0;
        const bool update_only = (random() % 7) == 0;
        const bool host_params = (random() % 3) == 0;
        const Regs::PrimitiveTopology topology =
            static_cast<Regs::PrimitiveTopology>(random() % (static_cast<uint32_t>(Topology::Patches) + 1));
        const std::uint32_t base_instance = random() % 16;
        const std::uint32_t instances = 1 + (random() % 4);
        DrawArgs args;
        std::vector<std::uint8_t> inline_indices;
        if (indexed) {
            Regs::IndexBuffer buffer{};
            buffer.start_addr_low = (random() % 4) * 0x1000;
            buffer.limit_addr_low = buffer.start_addr_low + 0x3FF;
            buffer.format = static_cast<Regs::IndexFormat>(random() % 3);
            args = LowerIndexedDraw(topology, buffer, random() % 16, random() % 64, random() % 32,
                                    base_instance, instances);
            if (!indirect && (random() % 6) == 0) {
                inline_indices = {1, 0, 0, 0, 2, 0, 0, 0};
                args.index_address = 0;
                args.index_limit = 0;
                args.count = 2;
                args.index_format = IndexFormat::U32;
            }
        } else {
            args = LowerArrayDraw(topology, random() % 64, random() % 128, base_instance, instances);
        }
        args.host_draw_parameters = host_params ? 1 : 0;

        if (update_only) {
            frontend.Update();
        } else if (indirect) {
            frontend.OnIndirectDraw(args, {.is_indexed = indexed, .buffer_size = 20});
        } else {
            frontend.OnDraw(args, inline_indices);
        }

        // Verify every single block against a fresh full Lower(gpu_regs)
        BlockTypes actual{};
        snapshot_current(actual);
        BlockTypes expected = [&gpu_regs, &frontend]<typename... Blocks>(const std::tuple<Blocks...>*) {
            return BlockTypes{Lowered<Blocks>(*gpu_regs, frontend.Programs())...};
        }(static_cast<const BlockTypes*>(nullptr));

        const StateChanges taken = frontend.TakeChanges();
        bool blocks_ok = true;
        bool changes_ok = true;
        bool ids_ok = true;
        const DrawBlocks& cur = frontend.Blocks();
        [&]<std::size_t... index>(std::index_sequence<index...>) {
            const auto check_kind = [&]<typename Block>(std::size_t kind, const Block& got,
                                                        const Block& want, const Block& prev) {
                if (std::memcmp(&got, &want, sizeof(Block)) != 0) {
                    blocks_ok = false;
                }
                const StateChanges diff =
                    have_previous ? ChangesBetween(prev, got)
                                  : AllChanges(static_cast<BlockKind>(kind));
                if (!taken.Covers(diff)) {
                    changes_ok = false;
                }
                if (cur.command.blocks[kind] == 0) {
                    ids_ok = false;
                }
                if (have_previous && diff.groups != 0 &&
                    cur.command.blocks[kind] == last_ids[kind]) {
                    ids_ok = false;
                }
            };
            (check_kind(index, std::get<index>(actual), std::get<index>(expected),
                        std::get<index>(previous_blocks)),
             ...);
        }(std::make_index_sequence<NumBlockKinds>{});

        if (!blocks_ok || !changes_ok || !ids_ok) {
            std::fprintf(stderr, "fuzz failed at step %d (blocks=%d changes=%d ids=%d)\n", step,
                         blocks_ok ? 1 : 0, changes_ok ? 1 : 0, ids_ok ? 1 : 0);
            Check(blocks_ok, "fuzz: frontend blocks match full lowering from GPU registers");
            Check(changes_ok, "fuzz: TakeChanges covers every changed field");
            Check(ids_ok, "fuzz: BlockIds are non-zero and advance on change");
            return;
        }
        previous_blocks = actual;
        last_ids = cur.command.blocks;
        have_previous = true;
    }
}

void TestInlineIndicesAndMultiChannel() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
    GraphicsState ch_a;
    GraphicsState ch_b;
    for (GraphicsState* const channel : {&ch_a, &ch_b}) {
        DecodeFrontend decode{channel->Programs()};
        Tegra::Engines::WordStream stream;
        decode.Emit(*regs, AllKinds, AllUses, stream);
        channel->Apply(stream.Data() + 1, stream.Data()[0] >> 8);
    }

    Regs::IndexBuffer buffer{};
    buffer.start_addr_low = 0x4000;
    buffer.limit_addr_low = 0x4FFF;
    buffer.format = Regs::IndexFormat::UnsignedShort;
    DrawArgs draw =
        LowerIndexedDraw(Regs::PrimitiveTopology::Triangles, buffer, 3, 12, 5, 2, 4);

    ch_a.OnDraw(draw);
    const StateChanges first_changes = ch_a.TakeChanges();
    Check((first_changes.groups & GroupBit(StateGroup::IndexBuffer)) != 0,
          "first indexed draw marks IndexBuffer");
    const DrawArgs& a1 = ch_a.Blocks().command.args;
    Check(a1.indexed == 1 && a1.index_address == 0x4000 && a1.index_limit == 0x4FFF &&
              a1.index_format == IndexFormat::U16 && a1.first == 3 && a1.count == 12 &&
              a1.base_vertex == 5 && a1.base_instance == 2 && a1.instance_count == 4 &&
              ch_a.Blocks().command.inline_indices.empty(),
          "indexed draw args");

    // Repeating the same indexed range must not re-mark IndexBuffer
    ch_a.OnDraw(draw);
    Check((ch_a.TakeChanges().groups & GroupBit(StateGroup::IndexBuffer)) == 0,
          "same index range does not re-mark IndexBuffer");

    // Inline indices always mark IndexBuffer, even back-to-back with identical count
    const std::array<std::uint8_t, 12> indices{0, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0};
    draw.index_address = 0;
    draw.index_limit = 0;
    draw.count = 3;
    draw.index_format = IndexFormat::U32;
    ch_a.OnDraw(draw, indices);
    const StateChanges inline1 = ch_a.TakeChanges();
    Check((inline1.groups & GroupBit(StateGroup::IndexBuffer)) != 0 &&
              ch_a.Blocks().command.inline_indices.size() == 12,
          "inline indices mark IndexBuffer and expose their data");
    ch_a.OnDrawEnd();
    Check(ch_a.Blocks().command.inline_indices.empty(), "inline indices outlive their draw");
    ch_a.OnDraw(draw, indices);
    Check((ch_a.TakeChanges().groups & GroupBit(StateGroup::IndexBuffer)) != 0,
          "repeated inline indices still mark IndexBuffer");

    // An array draw forgets the index range
    draw = LowerArrayDraw(Regs::PrimitiveTopology::Triangles, 7, 9, 0, 2);
    ch_a.OnDraw(draw);
    Check(ch_a.Blocks().command.inline_indices.empty() && ch_a.Blocks().command.args.indexed == 0 &&
              ch_a.Blocks().command.args.first == 7 && ch_a.Blocks().command.args.count == 9,
          "non-indexed draw clears inline indices and sets vertex range");

    // Two channels must have disjoint BlockId ranges
    ch_b.OnDraw(draw);
    Check(ch_a.Blocks().command.blocks[0] != ch_b.Blocks().command.blocks[0] &&
              (ch_a.Blocks().command.blocks[0] >> 48) != (ch_b.Blocks().command.blocks[0] >> 48),
          "channels have disjoint BlockId ranges");
}

void TestCommandsAndHelpers() {
    // ComputeCommand table limits must not underflow when table size is 0
    ComputeCommand empty_compute{};
    Check(empty_compute.TextureTableLimit() == 0 && empty_compute.SamplerTableLimit() == 0,
          "empty compute table limit does not underflow");
    empty_compute.texture_table_size = 16;
    empty_compute.sampler_table_size = 1;
    Check(empty_compute.TextureTableLimit() == 15 && empty_compute.SamplerTableLimit() == 0,
          "non-empty compute table limit is size - 1");
    Check(!empty_compute.Enabled(0) && !empty_compute.Enabled(8) && !empty_compute.Enabled(31),
          "ComputeCommand::Enabled rejects out-of-range banks");

    // VertexLayoutSizeBytes must agree with Maxwell3D::Regs::VertexAttribute::SizeInBytes
    for (const VertexLayout layout :
         {VertexLayout::R32G32B32A32, VertexLayout::R32G32B32, VertexLayout::R16G16B16A16,
          VertexLayout::R32G32, VertexLayout::R16G16B16, VertexLayout::R8G8B8A8,
          VertexLayout::X8B8G8R8, VertexLayout::R16G16, VertexLayout::R32,
          VertexLayout::A2B10G10R10, VertexLayout::R8G8B8, VertexLayout::R8G8,
          VertexLayout::G8R8, VertexLayout::R16, VertexLayout::R8, VertexLayout::A8}) {
        Regs::VertexAttribute attr{};
        attr.size.Assign(static_cast<Regs::VertexAttribute::Size>(static_cast<std::uint32_t>(layout)));
        Check(VertexLayoutSizeBytes(layout) == attr.SizeInBytes(),
              "VertexLayoutSizeBytes matches VertexAttribute::SizeInBytes");
    }
    Check(VertexLayoutSizeBytes(VertexLayout::B10G11R11) == 4 &&
              VertexLayoutSizeBytes(VertexLayout::None) == 0,
          "VertexLayoutSizeBytes handles B10G11R11 and None");

    // The feedback bits are on what LowerFeedback reads, and on no other register
    const std::array<RegisterUse, Regs::NUM_REGS> uses = LoweredRegisterUses();
    const std::unique_ptr<Regs> regs = EmptyRegs();
    const FeedbackState none = LowerFeedback(*regs);
    for (std::size_t m = 0; m < Regs::NUM_REGS; ++m) {
        const std::uint32_t old = std::exchange(regs->reg_array[m], ~regs->reg_array[m]);
        Check(LowerFeedback(*regs) == none || (uses[m] & FeedbackBit) != 0,
              "a register of FeedbackState has FeedbackBit");
        regs->reg_array[m] = old;
        Check(((uses[m] & FeedbackSessionBit) != 0) ==
                  (m == MAXWELL3D_REG_INDEX(transform_feedback_enabled)),
              "one register starts and stops the capture");
    }

    // A register replaces the topology of the draws
    Check(!TopologyOverride(*regs), "no topology override");
    regs->primitive_topology_control = Regs::PrimitiveTopologyControl::UseSeparateState;
    regs->topology_override = Regs::PrimitiveTopologyOverride::None;
    Check(!TopologyOverride(*regs), "topology override none");
    regs->topology_override = Regs::PrimitiveTopologyOverride::LineStrip;
    Check(TopologyOverride(*regs) == Regs::PrimitiveTopology::LineStrip, "topology override");
    regs->topology_override = Regs::PrimitiveTopologyOverride::LegacyIndexedTriangles;
    Check(TopologyOverride(*regs) == Regs::PrimitiveTopology::Triangles, "legacy topology override");
    regs->topology_override = Regs::PrimitiveTopologyOverride::LegacyTriangleFanImm;
    Check(TopologyOverride(*regs) == Regs::PrimitiveTopology::TriangleFan, "legacy fan override");
    regs->topology_override = static_cast<Regs::PrimitiveTopologyOverride>(0x1FFF);
    Check(!TopologyOverride(*regs), "unknown topology override");
}

void TestBufferTransferBatch() {
    using Item = VideoCommon::IR::BufferTransferItem<std::uint64_t>;
    using Copy = VideoCommon::IR::BufferCopy;

    std::vector<Item> items;
    items.push_back(Item::MakeCopy(10, 1, Copy{0, 0, 64}));

    // Disjoint same-(src,dst) copy merges cleanly.
    const Item c2 = Item::MakeCopy(10, 1, Copy{64, 64, 64});
    Check(VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(), c2),
          "disjoint same-pair copy merges");
    items.push_back(c2);

    // Overlapping source read (RAR) with disjoint destination merges safely.
    const Item c_rar = Item::MakeCopy(10, 1, Copy{0, 128, 64});
    Check(VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(), c_rar),
          "overlapping read with disjoint dst merges");
    items.push_back(c_rar);

    // WAW, RAW, and WAR conflicts reject merge.
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeCopy(10, 1, Copy{256, 32, 64})),
          "WAW on destination rejects merge");
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeCopy(20, 10, Copy{32, 0, 64})),
          "RAW on prior destination rejects merge");
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeCopy(1, 20, Copy{0, 16, 32})),
          "WAR on prior source rejects merge");

    // Disjoint fill on same destination buffer merges cleanly.
    const Item f1 = Item::MakeFill(10, 256, 64, 0xAABBCCDDu);
    Check(VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(), f1),
          "disjoint fill on same dst merges");
    items.push_back(f1);

    // RAW/WAW/WAR against prior fill rejects merge.
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeCopy(30, 10, Copy{288, 0, 32})),
          "RAW against prior fill rejects");
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeFill(10, 280, 32, 0u)),
          "WAW against prior fill rejects");
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeFill(1, 0, 32, 0u)),
          "WAR fill against prior copy src rejects");

    // Zero-size and whole-buffer / overflowing size conservatively reject on same buffer,
    // while whole-buffer fill on a distinct buffer merges.
    Check(!VideoCommon::IR::CanAppendBufferTransfer(items.data(), items.size(),
                                                    Item::MakeFill(10, 0, 0, 0u)),
          "zero-size fill rejects");
    Check(!VideoCommon::IR::CanAppendBufferTransfer(
              items.data(), items.size(),
              Item::MakeFill(10, 0, std::numeric_limits<std::uint64_t>::max(), 0u)),
          "VK_WHOLE_SIZE fill on same dst conservatively rejects");
    Check(VideoCommon::IR::CanAppendBufferTransfer(
              items.data(), items.size(),
              Item::MakeFill(99, 0, std::numeric_limits<std::uint64_t>::max(), 0u)),
          "VK_WHOLE_SIZE fill on distinct buffer merges");

    // Integration with CommandPage::RecordVariableBatch: merges independent runs in place,
    // splits on hazards, capacity limits, and intervening commands.
    struct Log {
        std::uint32_t batches{};
        std::uint32_t items{};
        std::uint32_t other{};
    };
    struct alignas(Item) PageBatch {
        std::uint32_t count{1};
        std::uint32_t padding{};
        bool CanAppend(const PageBatch&, const Item* existing, const Item& incoming) const noexcept {
            return VideoCommon::IR::CanAppendBufferTransfer(existing, count, incoming);
        }
        void operator()(Log& log, const Item*, std::size_t num_items) const {
            ++log.batches;
            log.items += static_cast<std::uint32_t>(num_items);
        }
    };
    VideoCommon::CommandPage<void(Log&)> page;
    Check(page.Empty() && page.UsedBytes() == 0 && decltype(page)::CapacityBytes == 0x8000,
          "fresh CommandPage starts at 0 UsedBytes with 32 KiB default capacity");
    const PageBatch header{};
    constexpr std::size_t MaxItems = 3;
    auto other_cmd = [](Log& log) { ++log.other; };
    Check(page.RecordVariableBatch(header, Item::MakeCopy(10, 1, Copy{0, 0, 64}), MaxItems) &&
              page.RecordVariableBatch(header, Item::MakeCopy(10, 1, Copy{64, 64, 64}), MaxItems) &&
              page.RecordVariableBatch(header, Item::MakeCopy(10, 1, Copy{128, 128, 64}), MaxItems) &&
              // 4th independent item exceeds MaxItems -> starts batch 2
              page.RecordVariableBatch(header, Item::MakeCopy(10, 1, Copy{192, 192, 64}), MaxItems) &&
              // RAW hazard against batch 2 -> starts batch 3
              page.RecordVariableBatch(header, Item::MakeCopy(20, 10, Copy{192, 0, 64}), MaxItems) &&
              // Independent fill merges into batch 3
              page.RecordVariableBatch(header, Item::MakeFill(30, 0, 32, 1u), MaxItems) &&
              // Intervening command breaks batch 3 -> batch 4
              page.Record(other_cmd) &&
              page.RecordVariableBatch(header, Item::MakeFill(40, 0, 32, 2u), MaxItems),
          "CommandPage::RecordVariableBatch records mixed transfer batches");
    Check(page.UsedBytes() > 0 && !page.Empty(), "recorded CommandPage tracks UsedBytes");
    Log log{};
    page.Execute({log});
    Check(page.Empty() && page.UsedBytes() == 0 && log.batches == 4 && log.items == 7 &&
              log.other == 1,
          "CommandPage::RecordVariableBatch merges independent runs and resets UsedBytes on drain");
}

void TestComputeBatchTracker() {
    using Tracker = VideoCommon::IR::ComputeBatchTracker<std::uint64_t, std::uint64_t, 4, 3>;
    using BufSpan = Tracker::BufferSpan;
    using ImgSpan = Tracker::ImageSpan;

    Tracker tracker;
    Check(!tracker.IsActive(), "fresh ComputeBatchTracker is inactive");

    // Dispatch 1: reads buffer 1 [0, 64) @ DAddr 0x1000, writes buffer 2 [0, 128) @ DAddr 0x2000
    const std::array<BufSpan, 2> d1_bufs{{
        BufSpan{1, 0, 64, 0x1000, 64, false},
        BufSpan{2, 0, 128, 0x2000, 128, true},
    }};
    const std::array<ImgSpan, 1> d1_imgs{{
        ImgSpan{10, 10, false},
    }};
    Check(!tracker.ConflictsWithDispatch(d1_bufs, d1_imgs, false, false),
          "inactive tracker never conflicts");
    tracker.AppendDispatch(true, 1u, d1_bufs, d1_imgs, false, false, false);
    Check(tracker.IsActive() && tracker.WasExecutionIdle() && !tracker.HasImageWrites() &&
              tracker.ExtraStages() == 1u,
          "first dispatch activates tracker and preserves idle/stage state");

    // Dispatch 2: RAR on buffer 1 + disjoint write on buffer 2 [128, 256) @ DAddr 0x2080 + RAR image 10
    const std::array<BufSpan, 2> d2_bufs{{
        BufSpan{1, 0, 64, 0x1000, 64, false},
        BufSpan{2, 128, 128, 0x2080, 128, true},
    }};
    Check(!tracker.ConflictsWithDispatch(d2_bufs, d1_imgs, false, false),
          "RAR buffer/image and byte-disjoint SSBO writes do not conflict");
    tracker.AppendDispatch(false, 2u, d2_bufs, d1_imgs, false, false, false);
    Check(tracker.WasExecutionIdle() && tracker.ExtraStages() == 3u,
          "appending independent compute preserves initial idle state and ORs extra stages");

    // RAW on buffer 2 via host handle
    Check(tracker.ConflictsWithBuffer(2, 64, 32, 0, 0, false),
          "RAW overlap on written buffer handle conflicts");
    // RAW on buffer 2 via guest device address alone (e.g. UBO not yet materialized as host handle)
    Check(tracker.ConflictsWithBuffer(0, 0, 0, 0x2040, 16, false),
          "RAW overlap on written guest device address conflicts");
    // WAR on read buffer 1
    Check(tracker.ConflictsWithBuffer(1, 32, 16, 0x1020, 16, true),
          "WAR overlap on read buffer conflicts");
    Check(!tracker.ConflictsWithBuffer(0, 0, 0, 0x1000, 64, false),
          "reading a guest range that no dispatch wrote does not conflict");
    Check(!tracker.ConflictsWithBuffer(2, 256, 64, 0x2100, 64, true),
          "adjacent disjoint subrange on same buffer does not conflict");
    // WAR on read image 10 (e.g. render pass target write)
    Check(tracker.ConflictsWithImage(10, ~0u, true),
          "writing an image read by pending compute conflicts (WAR)");
    Check(!tracker.ConflictsWithImage(10, 10, false),
          "sampling an image only read by pending compute does not conflict (RAR)");

    // Capacity saturation falls back conservatively to has_untracked
    const std::array<BufSpan, 3> overflow_bufs{{
        BufSpan{3, 0, 16, 0x3000, 16, true},
        BufSpan{4, 0, 16, 0x4000, 16, true},
        BufSpan{5, 0, 16, 0x5000, 16, true},
    }};
    tracker.AppendDispatch(false, 0, overflow_bufs, {}, false, false, false);
    Check(tracker.HasUntracked() && tracker.ConflictsWithBuffer(99, 0, 16, 0x9000, 16, false),
          "exceeding MaxBuffers saturates conservatively and forces barrier on next consumer");

    tracker.Reset();
    Check(!tracker.IsActive() && !tracker.HasUntracked() && !tracker.WasExecutionIdle() &&
              !tracker.ConflictsWithBuffer(2, 0, 64, 0x2000, 64, true) &&
              tracker.ExtraStages() == 0u,
          "Reset clears all pending compute state");

    // Images read through a runtime table have no list: writing any image must wait for them
    tracker.AppendDispatch(false, 0u, {}, {}, false, false, true);
    Check(!tracker.HasImageWrites(), "runtime table reads are not image writes");
    Check(tracker.ConflictsWithImage(77, ~0u, true) && !tracker.ConflictsWithImage(77, 77, false),
          "any image write conflicts with pending runtime table reads, a read does not");
    const std::array<ImgSpan, 1> table_write{{ImgSpan{78, 78, true}}};
    const std::array<ImgSpan, 1> table_read{{ImgSpan{78, 78, false}}};
    Check(tracker.ConflictsWithDispatch({}, table_write, false, false) &&
              !tracker.ConflictsWithDispatch({}, table_read, false, true),
          "a dispatch that writes an image waits for pending runtime table reads");
    // The property outlives later dispatches of the burst, and Reset forgets it
    tracker.AppendDispatch(false, 0u, {}, table_read, false, false, false);
    Check(tracker.ConflictsWithImage(79, 79, true), "runtime table reads last for the burst");
    tracker.Reset();
    Check(!tracker.ConflictsWithImage(77, ~0u, true),
          "Reset clears runtime table reads");
}

} // namespace

int main() {
    TestViewportsMatchRegisters();
    TestStateChanges();
    TestBlockWords();
    TestPaddedColorTarget();
    TestWholeRenderArea();
    TestPhysicalDependencies();
    TestClearCommand();
    TestDrawTextureState();
    TestComputeLaunch();
    TestTargets();
    TestVertexBuffers();
    TestPrograms();
    TestRaster();
    TestDepthClip();
    TestCoverageModulation();
    TestDepthStencil();
    TestBlend();
    TestVertexInput();
    TestResourceTables();
    TestTransformFeedback();
    TestTransformFeedbackVaryings();
    TestRegisterKinds();
    TestProgramTable();
    TestFrontendFuzz();
    TestInlineIndicesAndMultiChannel();
    TestCommandsAndHelpers();
    TestBufferTransferBatch();
    TestComputeBatchTracker();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("GPU IR tests passed");
    return 0;
}
