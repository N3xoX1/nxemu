// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Metal state of a draw without a game: random registers lowered to GPU IR blocks and built
// the way the draws do it, against the state the registers give directly.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>

#include "nxemu-video/video_settings.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/ir/depth_compare.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_verify.h"

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using namespace VideoCommon;
using Regs = IR::MaxwellRegs;

unsigned failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

std::mt19937 random_bits{901};

uint32_t Below(uint32_t count) {
    return std::uniform_int_distribution<uint32_t>{0, count - 1}(random_bits);
}

float Float(float limit) {
    return std::uniform_real_distribution<float>{-limit, limit}(random_bits);
}

template <typename T, size_t N>
T Pick(const std::array<T, N>& values) {
    return values[Below(static_cast<uint32_t>(N))];
}

Regs::ComparisonOp RandomCompare() {
    // Both the D3D and the GL values
    return static_cast<Regs::ComparisonOp>((Below(2) != 0 ? 0x200 : 1) + Below(8));
}

Regs::StencilOp::Op RandomStencilOp() {
    using Op = Regs::StencilOp::Op;
    return Pick(std::array{Op::Keep_D3D, Op::Zero_D3D, Op::Replace_D3D, Op::IncrSaturate_D3D,
                           Op::DecrSaturate_D3D, Op::Invert_D3D, Op::Incr_D3D, Op::Decr_D3D,
                           Op::Keep_GL, Op::Zero_GL, Op::Replace_GL, Op::IncrSaturate_GL,
                           Op::DecrSaturate_GL, Op::Invert_GL, Op::Incr_GL, Op::Decr_GL});
}

Regs::Blend::Factor RandomFactor() {
    using Factor = Regs::Blend::Factor;
    return Pick(std::array{Factor::Zero_D3D,
                           Factor::One_D3D,
                           Factor::SourceColor_D3D,
                           Factor::OneMinusSourceColor_D3D,
                           Factor::SourceAlpha_D3D,
                           Factor::OneMinusSourceAlpha_D3D,
                           Factor::DestAlpha_D3D,
                           Factor::OneMinusDestAlpha_D3D,
                           Factor::DestColor_D3D,
                           Factor::OneMinusDestColor_D3D,
                           Factor::SourceAlphaSaturate_D3D,
                           Factor::Source1Color_D3D,
                           Factor::OneMinusSource1Color_D3D,
                           Factor::Source1Alpha_D3D,
                           Factor::OneMinusSource1Alpha_D3D,
                           Factor::BlendFactor_D3D,
                           Factor::OneMinusBlendFactor_D3D,
                           Factor::Zero_GL,
                           Factor::One_GL,
                           Factor::SourceColor_GL,
                           Factor::DestColor_GL,
                           Factor::ConstantColor_GL,
                           Factor::OneMinusConstantColor_GL,
                           Factor::ConstantAlpha_GL,
                           Factor::OneMinusConstantAlpha_GL});
}

Regs::Blend::Equation RandomEquation() {
    using Equation = Regs::Blend::Equation;
    return Pick(std::array{Equation::Add_D3D, Equation::Subtract_D3D, Equation::ReverseSubtract_D3D,
                           Equation::Min_D3D, Equation::Max_D3D, Equation::Add_GL,
                           Equation::Subtract_GL, Equation::ReverseSubtract_GL, Equation::Min_GL,
                           Equation::Max_GL});
}

template <typename Blend>
void RandomBlend(Blend& blend) {
    blend.color_op = RandomEquation();
    blend.color_source = RandomFactor();
    blend.color_dest = RandomFactor();
    blend.alpha_op = RandomEquation();
    blend.alpha_source = RandomFactor();
    blend.alpha_dest = RandomFactor();
}

void RandomStencil(Regs::StencilOp& op) {
    op.fail = RandomStencilOp();
    op.zfail = RandomStencilOp();
    op.zpass = RandomStencilOp();
    op.func = RandomCompare();
}

void RandomTargets(Regs& regs) {
    regs.rt_control.count.Assign(Below(9));
    for (uint32_t index = 0; index < Regs::NumRenderTargets; ++index) {
        regs.rt[index].format = Pick(
            std::array{Tegra::RenderTargetFormat::NONE, Tegra::RenderTargetFormat::A8B8G8R8_UNORM,
                       Tegra::RenderTargetFormat::R16G16B16A16_FLOAT,
                       Tegra::RenderTargetFormat::R32_UINT, Tegra::RenderTargetFormat::R32_SINT});
        regs.color_mask[index].raw = 0;
        regs.color_mask[index].R.Assign(Below(2));
        regs.color_mask[index].G.Assign(Below(2));
        regs.color_mask[index].B.Assign(Below(2));
        regs.color_mask[index].A.Assign(Below(2));
    }
    regs.color_mask_common = Below(2);
    regs.zeta_enable = Below(4) != 0;
    regs.zeta.format =
        Pick(std::array{Tegra::DepthFormat::Z24_UNORM_S8_UINT, Tegra::DepthFormat::X8Z24_UNORM,
                        Tegra::DepthFormat::S8Z24_UNORM, Tegra::DepthFormat::Z32_FLOAT,
                        Tegra::DepthFormat::Z16_UNORM, Tegra::DepthFormat::Z32_FLOAT_X24S8_UINT});
}

void RandomBlocksOfOutput(Regs& regs) {
    for (uint32_t index = 0; index < Regs::NumRenderTargets; ++index) {
        regs.blend.enable[index] = Below(2);
        RandomBlend(regs.blend_per_target[index]);
    }
    RandomBlend(regs.blend);
    regs.blend_per_target_enabled = Below(2);
    regs.blend_color = {Float(1), Float(1), Float(1), Float(1)};
    regs.alpha_test_enabled = Below(2);
    regs.alpha_test_func = RandomCompare();
    regs.alpha_test_ref = Float(1);
    regs.anti_alias_alpha_control.alpha_to_coverage.Assign(Below(2));
    regs.anti_alias_alpha_control.alpha_to_one.Assign(Below(2));
    regs.alpha_to_coverage_dither = static_cast<Regs::AlphaToCoverageDither>(Below(3));

    regs.depth_test_enable = Below(4) != 0;
    regs.depth_write_enabled = Below(2);
    regs.depth_test_func = RandomCompare();
    regs.stencil_enable = Below(2);
    regs.stencil_two_side_enable = Below(2);
    RandomStencil(regs.stencil_front_op);
    RandomStencil(regs.stencil_back_op);
    regs.stencil_front_ref = Below(256);
    regs.stencil_front_func_mask = Below(256);
    regs.stencil_front_mask = Below(256);
    regs.stencil_back_ref = Below(256);
    regs.stencil_back_func_mask = Below(256);
    regs.stencil_back_mask = Below(256);
}

void RandomRaster(Regs& regs) {
    regs.rasterize_enable = Below(8) != 0;
    regs.gl_cull_test_enabled = Below(2);
    regs.gl_cull_face =
        Pick(std::array{Regs::CullFace::Front, Regs::CullFace::Back, Regs::CullFace::FrontAndBack});
    regs.gl_front_face =
        Below(2) != 0 ? Regs::FrontFace::ClockWise : Regs::FrontFace::CounterClockWise;
    regs.polygon_mode_front = Pick(
        std::array{Regs::PolygonMode::Point, Regs::PolygonMode::Line, Regs::PolygonMode::Fill});
    regs.polygon_offset_point_enable = Below(2);
    regs.polygon_offset_line_enable = Below(2);
    regs.polygon_offset_fill_enable = Below(2);
    regs.depth_bias = Float(8);
    regs.slope_scale_depth_bias = Float(8);
    regs.depth_bias_clamp = Float(1);
    regs.point_size = Float(16);
    regs.patch_vertices = 1 + Below(32);
    regs.tessellation.params.domain_type.Assign(
        static_cast<Regs::Tessellation::DomainType>(Below(3)));
    regs.tessellation.params.spacing.Assign(static_cast<Regs::Tessellation::Spacing>(Below(3)));
    regs.tessellation.params.output_primitives.Assign(
        static_cast<Regs::Tessellation::OutputPrimitives>(Below(4)));
    regs.transform_feedback_enabled = Below(2);
}

void RandomViewports(Regs& regs) {
    regs.depth_mode = Below(2) != 0 ? Regs::DepthMode::MinusOneToOne : Regs::DepthMode::ZeroToOne;
    regs.window_origin.mode.Assign(Below(2) != 0 ? Regs::WindowOrigin::Mode::LowerLeft
                                                 : Regs::WindowOrigin::Mode::UpperLeft);
    regs.window_origin.flip_y.Assign(Below(2));
    regs.viewport_clip_control.geometry_clip.Assign(
        static_cast<Regs::ViewportClipControl::GeometryClip>(Below(6)));
    regs.viewport_scale_offset_enabled = Below(8) != 0;
    regs.surface_clip.x.Assign(Below(64));
    regs.surface_clip.y.Assign(Below(64));
    regs.surface_clip.width.Assign(Below(2048));
    regs.surface_clip.height.Assign(Below(16) != 0 ? Below(2048) : 0);
    const bool all_alike = Below(2) != 0; // what most games do
    for (size_t index = 0; index < Regs::NumViewports; ++index) {
        if (all_alike && index != 0) {
            regs.viewport_transform[index] = regs.viewport_transform[0];
            regs.scissor_test[index] = regs.scissor_test[0];
            continue;
        }
        Regs::ViewportTransform& transform = regs.viewport_transform[index];
        transform.scale_x = Float(2048);
        transform.scale_y = Float(2048);
        transform.scale_z = Float(1);
        transform.translate_x = Float(2048);
        transform.translate_y = Float(2048);
        transform.translate_z = Float(1);
        transform.swizzle.raw = 0;
        transform.swizzle.y.Assign(Below(2) != 0 ? Regs::ViewportSwizzle::NegativeY
                                                 : Regs::ViewportSwizzle::PositiveY);
        Regs::ScissorTest& scissor = regs.scissor_test[index];
        scissor.enable = Below(4) != 0;
        scissor.min_x.Assign(Below(2048));
        scissor.max_x.Assign(Below(2048));
        scissor.min_y.Assign(Below(2048));
        scissor.max_y.Assign(Below(2048));
    }
}

void RandomVertexInput(Regs& regs) {
    using Attribute = Regs::VertexAttribute;
    for (Attribute& attribute : regs.vertex_attrib_format) {
        attribute.hex = 0;
        attribute.buffer.Assign(Below(32));
        attribute.constant.Assign(Below(4) == 0);
        attribute.offset.Assign(Below(256));
        attribute.size.Assign(Pick(
            std::array{Attribute::Size::Size_R32_G32_B32_A32, Attribute::Size::Size_R32_G32_B32,
                       Attribute::Size::Size_R16_G16_B16_A16, Attribute::Size::Size_R32_G32,
                       Attribute::Size::Size_X8_B8_G8_R8, Attribute::Size::Size_R16_G16,
                       Attribute::Size::Size_R32, Attribute::Size::Size_A2_B10_G10_R10}));
        attribute.type.Assign(static_cast<Attribute::Type>(1 + Below(7)));
    }
    for (uint32_t index = 0; index < Regs::NumVertexArrays; ++index) {
        regs.vertex_streams[index].stride.Assign(Below(256));
        regs.vertex_streams[index].enable.Assign(1);
        regs.vertex_streams[index].frequency = Below(4);
        regs.vertex_stream_instances.is_instanced[index] = Below(2);
    }
}

void Randomize(Regs& regs) {
    RandomTargets(regs);
    RandomBlocksOfOutput(regs);
    RandomRaster(regs);
    RandomViewports(regs);
    RandomVertexInput(regs);
}

template <typename Block>
Block Lowered(const Regs& regs) {
    Block block;
    std::memset(static_cast<void*>(&block), 0, sizeof(block));
    IR::Lower(regs, block);
    return block;
}

/// What surrounds the registers in a draw
struct Draw {
    Regs::PrimitiveTopology topology;
    bool has_geometry_stage;
    Metal::PipelineAttachments attachments;
    Metal::HostDrawInputs inputs;
};

Draw RandomDraw(bool supports_d24s8) {
    Draw draw{};
    draw.topology = static_cast<Regs::PrimitiveTopology>(Below(15));
    draw.has_geometry_stage = Below(4) == 0;
    draw.attachments.num_color = Below(9);
    std::fill_n(draw.attachments.formats.begin(), draw.attachments.num_color,
                MTL::PixelFormatRGBA8Unorm);
    draw.attachments.sample_count = Below(2) != 0 ? 4 : 1;
    draw.attachments.assume_readable_depth_2d = Below(2) != 0;
    draw.inputs = {
        .topology = static_cast<VideoCommon::IR::Topology>(draw.topology),
        .viewport_target = {.width = 1 + Below(2048),
                            .height = 1 + Below(2048),
                            .scale = Pick(std::array{0.5f, 1.0f, 1.5f, 2.0f})},
        .has_depth = Below(4) != 0,
        .has_stencil = Below(2) != 0,
        .needs_d24_offset = !supports_d24s8,
        .only_vertex_writes = false,
    };
    return draw;
}

/// The kinds of blocks that do not give the state of the registers in `reference`
IR::KindMask Differences(bool supports_d24s8, const Regs& lowered, const Regs& reference,
                         Draw draw) {
    const IR::TargetsBlock targets = Lowered<IR::TargetsBlock>(lowered);
    const IR::ViewportsBlock viewports = Lowered<IR::ViewportsBlock>(lowered);
    const IR::RasterBlock raster = Lowered<IR::RasterBlock>(lowered);
    const IR::DepthStencilBlock depth_stencil = Lowered<IR::DepthStencilBlock>(lowered);
    const IR::BlendBlock blend = Lowered<IR::BlendBlock>(lowered);
    const IR::VertexInputBlock vertex_input = Lowered<IR::VertexInputBlock>(lowered);
    const IR::VertexBuffersBlock vertex_buffers = Lowered<IR::VertexBuffersBlock>(lowered);
    const IR::TransformFeedbackBlock feedback = Lowered<IR::TransformFeedbackBlock>(lowered);

    const Metal::FixedPipelineState pipeline =
        Metal::BuildFixedPipelineState(supports_d24s8,
                                       Metal::PipelineBlocks{
                                           .targets = targets,
                                           .raster = raster,
                                           .depth_stencil = depth_stencil,
                                           .blend = blend,
                                           .vertex_input = vertex_input,
                                           .vertex_buffers = vertex_buffers,
                                           .topology = draw.inputs.topology,
                                           .captures_outputs = feedback.enable != 0,
                                           .has_geometry_stage = draw.has_geometry_stage,
                                       },
                                       draw.attachments);
    draw.inputs.viewport_target.depth_offset =
        draw.inputs.needs_d24_offset ? IR::D24CompareOffset(targets, depth_stencil) : 0.0f;
    return Metal::ComparePipelineStates(pipeline, Metal::FromRegisters::PipelineState(
                                                      supports_d24s8, reference, draw.topology,
                                                      draw.has_geometry_stage, draw.attachments)) |
           Metal::CompareDrawState(
               reference,
               Metal::HostDrawState{
                   .raster = Metal::MakeRasterState(raster),
                   .dynamic =
                       Metal::MakeDynamicState(raster, depth_stencil, blend, draw.inputs.topology),
                   .depth_stencil = Metal::MakeDepthStencilState(
                       depth_stencil, draw.inputs.has_depth, draw.inputs.has_stencil),
                   .viewports = Metal::MakeViewports(viewports, draw.inputs.viewport_target),
               },
               draw.inputs);
}

void TestRandomDraws(bool supports_d24s8) {
    const std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    std::array<uint32_t, 32> wrong{};
    for (int round = 0; round < 20000; ++round) {
        Randomize(*regs);
        const IR::KindMask kinds =
            Differences(supports_d24s8, *regs, *regs, RandomDraw(supports_d24s8));
        for (uint32_t kind = 0; kind < wrong.size(); ++kind) {
            wrong[kind] += kinds >> kind & 1;
        }
    }
    for (uint32_t kind = 0; kind < wrong.size(); ++kind) {
        if (wrong[kind] != 0) {
            std::fprintf(stderr, "block kind %u: %u draws differ\n", kind, wrong[kind]);
        }
        Check(wrong[kind] == 0, "the blocks give the state of the registers");
    }
}

/// A comparison that always passes would hide everything: registers that change without their
/// block have to show
void TestStaleBlocksAreSeen(bool supports_d24s8) {
    const std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    Randomize(*regs);
    regs->rasterize_enable = 1;
    regs->viewport_scale_offset_enabled = 1;
    regs->depth_test_enable = 1;
    regs->depth_write_enabled = 1;
    regs->alpha_test_enabled = 0;
    regs->viewport_transform[0].scale_x = 64.0f;
    regs->vertex_attrib_format[0].constant.Assign(0);
    regs->vertex_attrib_format[0].buffer.Assign(0);
    regs->vertex_attrib_format[0].size.Assign(Regs::VertexAttribute::Size::Size_R32_G32_B32_A32);
    regs->vertex_attrib_format[0].type.Assign(Regs::VertexAttribute::Type::Float);
    Draw draw = RandomDraw(supports_d24s8);
    draw.topology = Regs::PrimitiveTopology::Triangles;
    draw.has_geometry_stage = false;
    draw.inputs.topology = IR::Topology::Triangles;
    draw.inputs.has_depth = true;
    draw.attachments.num_color = 1;

    const auto check = [&](IR::BlockKind kind, const char* label, auto&& change) {
        const std::unique_ptr<Regs> changed = std::make_unique<Regs>(*regs);
        change(*changed);
        Check((Differences(supports_d24s8, *regs, *changed, draw) & IR::KindBit(kind)) != 0, label);
    };
    check(IR::BlockKind::Viewports, "stale viewport",
          [](Regs& r) { r.viewport_transform[0].scale_x = 32.0f; });
    check(IR::BlockKind::Raster, "stale front face", [](Regs& r) {
        r.gl_front_face = r.gl_front_face == Regs::FrontFace::ClockWise
                              ? Regs::FrontFace::CounterClockWise
                              : Regs::FrontFace::ClockWise;
    });
    check(IR::BlockKind::DepthStencil, "stale depth write",
          [](Regs& r) { r.depth_write_enabled = 0; });
    check(IR::BlockKind::DepthStencil, "stale stencil reference",
          [](Regs& r) { r.stencil_front_ref ^= 1; });
    check(IR::BlockKind::Blend, "stale blend color", [](Regs& r) { r.blend_color.g += 1.0f; });
    check(IR::BlockKind::Blend, "stale alpha test", [](Regs& r) {
        r.alpha_test_enabled = 1;
        r.alpha_test_func = Regs::ComparisonOp::Less_GL;
    });
    check(IR::BlockKind::VertexInput, "stale attribute", [](Regs& r) {
        r.vertex_attrib_format[0].offset.Assign(r.vertex_attrib_format[0].offset + 4);
    });
    check(IR::BlockKind::TransformFeedback, "stale transform feedback",
          [](Regs& r) { r.transform_feedback_enabled ^= 1; });
}

/// Viewports that are all alike are sent as one
void TestViewportCount() {
    const std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    regs->viewport_scale_offset_enabled = 1;
    const Metal::ViewportTarget target{.width = 1280, .height = 720};
    Metal::ViewportList list = Metal::MakeViewports(Lowered<IR::ViewportsBlock>(*regs), target);
    Check(list.count == 1 && list.any_scissor, "viewports all alike");
    regs->scissor_test[7].enable = 1;
    Metal::ViewportList other = Metal::MakeViewports(Lowered<IR::ViewportsBlock>(*regs), target);
    Check(other.count == Metal::ViewportList::MAX && !other.SameAs(list), "one scissor differs");
    for (Regs::ScissorTest& scissor : regs->scissor_test) {
        scissor.enable = 1;
    }
    list = Metal::MakeViewports(Lowered<IR::ViewportsBlock>(*regs), target);
    Check(list.count == 1 && !list.any_scissor, "nothing passes empty scissors");
}

/// A draw that only writes from its vertex stage, after one skipped for its empty scissors on
/// another target, gets the 1x1 scissor and not the one of the draw before
void TestViewportCacheAfterSkip() {
    const std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    regs->viewport_scale_offset_enabled = 1;
    const IR::ViewportsBlock open = Lowered<IR::ViewportsBlock>(*regs);
    for (Regs::ScissorTest& scissor : regs->scissor_test) {
        scissor.enable = 1;
    }
    const IR::ViewportsBlock closed = Lowered<IR::ViewportsBlock>(*regs);
    const Metal::ViewportTarget large{.width = 1920, .height = 1080};
    const Metal::ViewportTarget small{.width = 256, .height = 256};
    using Result = Metal::ViewportCache::Result;

    Metal::ViewportCache cache;
    Check(cache.Next(open, large, true, false) == Result::Changed &&
              cache.Recorded().scissors[0].width == 1920,
          "first draw sends its viewports");
    Check(cache.Next(open, large, false, false) == Result::Same, "nothing changed");
    Check(cache.Next(closed, small, true, false) == Result::Skip, "empty scissors skip the draw");
    Check(cache.Next(closed, small, false, true) == Result::Changed &&
              cache.Recorded().count == 1 && cache.Recorded().scissors[0].width == 1 &&
              cache.Recorded().scissors[0].height == 1,
          "a vertex-only draw after a skip gets the 1x1 scissor");
    Check(cache.Next(closed, small, false, true) == Result::Same, "the 1x1 scissor is kept");
    Check(cache.Next(closed, small, false, false) == Result::Skip,
          "a draw that rasterizes is still skipped");
    Check(cache.Next(open, small, true, false) == Result::Changed &&
              cache.Recorded().scissors[0].width == 256,
          "open scissors replace the 1x1 one");
    Check(cache.Next(open, large, false, false) == Result::Changed &&
              cache.Recorded().scissors[0].width == 1920,
          "a new target is seen without a dirty flag");
}

} // Anonymous namespace

int main() {
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Error); // random formats are often unsupported
    TestViewportCount();
    TestViewportCacheAfterSkip();
    for (const bool supports_d24s8 : {false, true}) {
        TestRandomDraws(supports_d24s8);
        TestStaleBlocksAreSeen(supports_d24s8);
    }
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::printf("Metal draw state: all passed\n");
    return EXIT_SUCCESS;
}
