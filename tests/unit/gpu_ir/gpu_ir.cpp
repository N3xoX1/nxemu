// SPDX-License-Identifier: GPL-2.0-or-later
//
// GPU IR without a game: Maxwell registers lowered to blocks, against the formulas the register
// path of the rasterizer uses, then the block storage and the program handles.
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
#include "yuzu_video_core/ir/block_arena.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

VideoSettings videoSettings{}; // surface.cpp reads it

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
        Check(block.whole_render_area == 1 && block.scissor_mask == 0xFFFF,
              "no transform: the whole area, and every scissor cuts");
        const ViewportsBlock::Viewport& viewport = block.viewports[15];
        Check(std::signbit(viewport.height) == lower_left, "the sign of the height is the origin");
        Check(viewport.x == 8.0f && viewport.width == 128.0f &&
                  std::min(viewport.y, viewport.y + viewport.height) == 12.0f &&
                  std::abs(viewport.height) == 192.0f && viewport.min_depth == 0.0f &&
                  viewport.max_depth == 1.0f,
              "the viewport is the surface clip");
        const ViewportsBlock::Scissor& scissor = block.scissors[15];
        Check(scissor.min_x == 8 && scissor.min_y == 12 && scissor.max_x == 136 &&
                  scissor.max_y == 204,
              "the scissor is the surface clip");
    }
    // An empty area must still say which way is up
    regs->surface_clip.height.Assign(0);
    Check(std::signbit(Viewports(*regs).viewports[0].height), "an empty area keeps its origin");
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
    Check(WrittenOutputs(block) == 0xFF, "every output is written");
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
    Check(WrittenOutputs(block) == 0b11, "a color mask per target");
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
    regs->vertex_streams[5].frequency = 2;
    regs->vertex_streams[6].frequency = 3;
    regs->vertex_stream_instances.is_instanced[5] = 1;
    const VertexInputBlock block = Lowered<VertexInputBlock>(*regs);
    Check(block.attributes[3].enable == 1 && block.attributes[3].buffer == 5 &&
              block.attributes[3].offset == 0x44,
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
    ResourceTablesBlock block = Lowered<ResourceTablesBlock>(*regs);
    Check(block.images == 0x1000 && block.samplers == 0x2000 && block.last_image == 99 &&
              block.last_sampler == 9 && block.linked_samplers == 0,
          "image and sampler tables");
    regs->sampler_binding = Regs::SamplerBinding::ViaHeaderBinding;
    block = Lowered<ResourceTablesBlock>(*regs);
    Check(block.last_sampler == 99 && block.linked_samplers == 1,
          "linked samplers are indexed by the image");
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
                    if constexpr (std::is_same_v<Block, VertexBuffersBlock> ||
                                  std::is_same_v<Block, VertexInputBlock>) {
                        // Only lowering the parts of the register gives the same block
                        Block partial;
                        ProgramNames names;
                        const StateChanges updated = LowerParts(
                            {*regs, table, names}, before,
                            static_cast<std::uint32_t>(uses[reg] >> UsePartsShift), partial);
                        Check(std::memcmp(&partial, &after, sizeof(Block)) == 0 &&
                                  std::memcmp(&updated, &changes, sizeof(changes)) == 0,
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
    TestBytes<RasterBlock>(BlockKind::Raster, 3);
    TestBytes<DepthStencilBlock>(BlockKind::DepthStencil, 2);
    TestBytes<BlendBlock>(BlockKind::Blend, 1);
    TestBytes<VertexInputBlock>(BlockKind::VertexInput, 0);
    TestBytes<ResourceTablesBlock>(BlockKind::ResourceTables, 0);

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
}

struct TestBlock {
    std::array<std::uint32_t, 250> words;
};

TestBlock Filled(std::uint32_t value) {
    TestBlock block;
    block.words.fill(value);
    return block;
}

void TestArena() {
    BlockArena arena;
    // Drawing at once: two chunks for ever
    for (std::uint32_t i = 0; i < 10000; ++i) {
        if (!arena.Fits<TestBlock>()) {
            arena.NextChunk();
        }
        const TestBlock source = Filled(i);
        const TestBlock* const placed = arena.Place(source);
        Check(placed->words[0] == i && placed->words[249] == i, "a block holds what was placed");
    }
    Check(arena.NumChunks() == 2, "without leases two chunks are enough");

    // A consumer thread reads blocks long after the owner moved on
    struct Work {
        const TestBlock* block;
        std::uint32_t value;
        BlockArena::Lease lease;
    };
    constexpr std::size_t Draws = 20000;
    std::vector<Work> queue(Draws);
    std::atomic<std::size_t> ready{0};
    std::atomic<std::size_t> done{0};
    std::atomic<std::uint32_t> wrong{0};
    std::thread consumer([&] {
        for (std::size_t i = 0; i < Draws; ++i) {
            while (ready.load(std::memory_order_acquire) <= i) {
                std::this_thread::yield();
            }
            for (const std::uint32_t word : queue[i].block->words) {
                wrong += word != queue[i].value ? 1 : 0;
            }
            queue[i].lease.reset();
            done.store(i + 1, std::memory_order_release);
        }
    });
    for (std::size_t i = 0; i < Draws; ++i) {
        while (i - done.load(std::memory_order_acquire) > 1000) {
            std::this_thread::yield();
        }
        if (!arena.Fits<TestBlock>()) {
            arena.NextChunk();
        }
        const std::uint32_t value = static_cast<std::uint32_t>(i * 2654435761U);
        const TestBlock source = Filled(value);
        queue[i] = {arena.Place(source), value, arena.CurrentLease()};
        ready.store(i + 1, std::memory_order_release);
    }
    consumer.join();
    Check(wrong == 0, "a leased block never changes");
    // 1000 waiting blocks of 1000 bytes are 32 chunks
    Check(arena.NumChunks() <= 48, "chunks are reused once their leases are gone");
}

/// The decode side of a frontend: blocks go to another thread as a chunk and an offset
void TestHandOver() {
    BlockArena arena;
    struct Entry {
        BlockArena::Chunk* chunk; ///< null when it is the one of the entry before
        std::uint32_t offset;
        std::uint32_t value;
    };
    constexpr std::size_t Entries = 20000;
    std::vector<Entry> queue(Entries);
    std::atomic<std::size_t> ready{0};
    std::atomic<std::size_t> done{0};
    std::uint32_t wrong = 0;
    std::thread reader([&] {
        BlockArena::Chunk* chunk = nullptr;
        BlockArena::Lease lease;
        for (std::size_t i = 0; i < Entries; ++i) {
            while (ready.load(std::memory_order_acquire) <= i) {
                std::this_thread::yield();
            }
            if (queue[i].chunk != nullptr) {
                chunk = queue[i].chunk;
                lease = BlockArena::TakeOver(chunk);
            }
            for (const std::uint32_t word :
                 BlockArena::At<TestBlock>(chunk, queue[i].offset)->words) {
                wrong += word != queue[i].value ? 1 : 0;
            }
            done.store(i + 1, std::memory_order_release);
        }
    });
    bool new_chunk = true;
    for (std::size_t i = 0; i < Entries; ++i) {
        while (i - done.load(std::memory_order_acquire) > 1000) {
            std::this_thread::yield();
        }
        if (!arena.Fits<TestBlock>()) {
            arena.NextChunk();
            new_chunk = true;
        }
        const std::uint32_t value = static_cast<std::uint32_t>(i * 2654435761U);
        *arena.Next<TestBlock>() = Filled(value);
        const std::uint32_t offset = arena.Commit<TestBlock>();
        queue[i] = {new_chunk ? arena.HandOver() : nullptr, offset, value};
        new_chunk = false;
        ready.store(i + 1, std::memory_order_release);
    }
    reader.join();
    Check(wrong == 0, "a block handed over never changes before its reader is done");
    Check(arena.NumChunks() <= 48, "chunks handed over are used again");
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

} // namespace

int main() {
    TestViewportsMatchRegisters();
    TestStateChanges();
    TestHandOver();
    TestWholeRenderArea();
    TestTargets();
    TestVertexBuffers();
    TestPrograms();
    TestRaster();
    TestDepthStencil();
    TestBlend();
    TestVertexInput();
    TestResourceTables();
    TestRegisterKinds();
    TestArena();
    TestProgramTable();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("GPU IR tests passed");
    return 0;
}
