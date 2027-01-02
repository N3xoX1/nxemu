// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_lowering.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>

#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/textures/decoders.h"

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D; // for MAXWELL3D_REG_INDEX
using Tegra::Texture::MsaaMode;

ViewportSwizzle ToSwizzle(MaxwellRegs::ViewportSwizzle swizzle) {
    static_assert(static_cast<int>(ViewportSwizzle::NegativeW) ==
                  static_cast<int>(MaxwellRegs::ViewportSwizzle::NegativeW));
    return static_cast<ViewportSwizzle>(static_cast<std::uint32_t>(swizzle) & 7);
}

void LowerLayout(const MaxwellRegs::TileMode& mode, TargetsBlock::Surface& surface) {
    using DimensionControl = MaxwellRegs::TileMode::DimensionControl;
    if (mode.is_pitch_linear != 0) {
        surface.tiling = SurfaceTiling::Linear;
        return;
    }
    // Maxwell counts blocks in GOBs
    surface.tiling = SurfaceTiling::Block;
    surface.block_bytes_log2 =
        static_cast<std::uint8_t>(mode.block_width + Tegra::Texture::GOB_SIZE_X_SHIFT);
    surface.block_rows_log2 =
        static_cast<std::uint8_t>(mode.block_height + Tegra::Texture::GOB_SIZE_Y_SHIFT);
    surface.block_slices_log2 =
        static_cast<std::uint8_t>(mode.block_depth + Tegra::Texture::GOB_SIZE_Z_SHIFT);
    surface.kind = mode.dim_control == DimensionControl::DefineDepthSize ? SurfaceKind::Volume
                                                                        : SurfaceKind::Layered;
}

bool HasColorTarget(const MaxwellRegs::RenderTargetConfig& rt) {
    return rt.format != Tegra::RenderTargetFormat::NONE && rt.Address() != 0;
}

MsaaMode DepthSamplesMode(const MaxwellRegs& regs) {
    // Target independent rasterization: single-sample color, depth at the raster rate
    if (regs.anti_alias_raster == MaxwellRegs::AntiAliasRaster::Mode1x1 ||
        regs.anti_alias_samples_mode != MsaaMode::Msaa1x1) {
        return regs.anti_alias_samples_mode;
    }
    const MsaaMode raster_mode = static_cast<MsaaMode>(regs.anti_alias_raster);
    if (regs.tir_mode == MaxwellRegs::TIRMode::RasterNTargetM) {
        return raster_mode;
    }
    // Clears can come before the mode is set: a depth target sized for the raster samples stays
    // multisampled
    const MaxwellRegs::RenderTargetConfig& rt = regs.rt[0];
    const bool sized_for_raster = HasColorTarget(rt) &&
                                  regs.zeta_size.width == rt.width * NumSamplesX(raster_mode) &&
                                  regs.zeta_size.height == rt.height * NumSamplesY(raster_mode);
    return sized_for_raster ? raster_mode : regs.anti_alias_samples_mode;
}

bool HasPaddingComponent(Tegra::RenderTargetFormat format) {
    switch (format) {
    case Tegra::RenderTargetFormat::R32G32B32X32_FLOAT:
    case Tegra::RenderTargetFormat::R32G32B32X32_SINT:
    case Tegra::RenderTargetFormat::R32G32B32X32_UINT:
    case Tegra::RenderTargetFormat::R16G16B16X16_FLOAT:
    case Tegra::RenderTargetFormat::X8R8G8B8_UNORM:
    case Tegra::RenderTargetFormat::X8R8G8B8_SRGB:
    case Tegra::RenderTargetFormat::X8B8G8R8_UNORM:
    case Tegra::RenderTargetFormat::X8B8G8R8_SRGB:
    case Tegra::RenderTargetFormat::X1R5G5B5_UNORM:
        return true;
    default:
        return false;
    }
}

std::uint8_t ToFlag(std::uint32_t value) {
    return value != 0 ? 1 : 0;
}

// Maxwell takes both the Direct3D and the OpenGL numbers of most enums

CompareOp ToCompareOp(MaxwellRegs::ComparisonOp op) {
    const std::uint32_t value = static_cast<std::uint32_t>(op);
    const std::uint32_t first =
        static_cast<std::uint32_t>(value >= 0x200 ? MaxwellRegs::ComparisonOp::Never_GL
                                                  : MaxwellRegs::ComparisonOp::Never_D3D);
    return static_cast<CompareOp>((value - first) & 7);
}

StencilOp ToStencilOp(MaxwellRegs::StencilOp::Op op) {
    using Op = MaxwellRegs::StencilOp::Op;
    switch (op) {
    case Op::Keep_D3D:
    case Op::Keep_GL:
        return StencilOp::Keep;
    case Op::Zero_D3D:
    case Op::Zero_GL:
        return StencilOp::Zero;
    case Op::Replace_D3D:
    case Op::Replace_GL:
        return StencilOp::Replace;
    case Op::IncrSaturate_D3D:
    case Op::IncrSaturate_GL:
        return StencilOp::IncrementClamp;
    case Op::DecrSaturate_D3D:
    case Op::DecrSaturate_GL:
        return StencilOp::DecrementClamp;
    case Op::Invert_D3D:
    case Op::Invert_GL:
        return StencilOp::Invert;
    case Op::Incr_D3D:
    case Op::Incr_GL:
        return StencilOp::IncrementWrap;
    case Op::Decr_D3D:
    case Op::Decr_GL:
        return StencilOp::DecrementWrap;
    }
    return StencilOp::Keep;
}

BlendOp ToBlendOp(MaxwellRegs::Blend::Equation equation) {
    using Equation = MaxwellRegs::Blend::Equation;
    switch (equation) {
    case Equation::Add_D3D:
    case Equation::Add_GL:
        return BlendOp::Add;
    case Equation::Subtract_D3D:
    case Equation::Subtract_GL:
        return BlendOp::Subtract;
    case Equation::ReverseSubtract_D3D:
    case Equation::ReverseSubtract_GL:
        return BlendOp::ReverseSubtract;
    case Equation::Min_D3D:
    case Equation::Min_GL:
        return BlendOp::Min;
    case Equation::Max_D3D:
    case Equation::Max_GL:
        return BlendOp::Max;
    }
    return BlendOp::Add;
}

BlendFactor ToBlendFactor(MaxwellRegs::Blend::Factor factor) {
    using Factor = MaxwellRegs::Blend::Factor;
    switch (factor) {
    case Factor::Zero_D3D:
    case Factor::Zero_GL:
        return BlendFactor::Zero;
    case Factor::One_D3D:
    case Factor::One_GL:
        return BlendFactor::One;
    case Factor::SourceColor_D3D:
    case Factor::SourceColor_GL:
        return BlendFactor::SrcColor;
    case Factor::OneMinusSourceColor_D3D:
    case Factor::OneMinusSourceColor_GL:
        return BlendFactor::OneMinusSrcColor;
    case Factor::SourceAlpha_D3D:
    case Factor::SourceAlpha_GL:
        return BlendFactor::SrcAlpha;
    case Factor::OneMinusSourceAlpha_D3D:
    case Factor::OneMinusSourceAlpha_GL:
        return BlendFactor::OneMinusSrcAlpha;
    case Factor::DestAlpha_D3D:
    case Factor::DestAlpha_GL:
        return BlendFactor::DstAlpha;
    case Factor::OneMinusDestAlpha_D3D:
    case Factor::OneMinusDestAlpha_GL:
        return BlendFactor::OneMinusDstAlpha;
    case Factor::DestColor_D3D:
    case Factor::DestColor_GL:
        return BlendFactor::DstColor;
    case Factor::OneMinusDestColor_D3D:
    case Factor::OneMinusDestColor_GL:
        return BlendFactor::OneMinusDstColor;
    case Factor::SourceAlphaSaturate_D3D:
    case Factor::SourceAlphaSaturate_GL:
        return BlendFactor::SrcAlphaSaturate;
    case Factor::Source1Color_D3D:
    case Factor::Source1Color_GL:
        return BlendFactor::Src1Color;
    case Factor::OneMinusSource1Color_D3D:
    case Factor::OneMinusSource1Color_GL:
        return BlendFactor::OneMinusSrc1Color;
    case Factor::Source1Alpha_D3D:
    case Factor::Source1Alpha_GL:
        return BlendFactor::Src1Alpha;
    case Factor::OneMinusSource1Alpha_D3D:
    case Factor::OneMinusSource1Alpha_GL:
        return BlendFactor::OneMinusSrc1Alpha;
    case Factor::BlendFactor_D3D:
    case Factor::ConstantColor_GL:
        return BlendFactor::ConstantColor;
    case Factor::OneMinusBlendFactor_D3D:
    case Factor::OneMinusConstantColor_GL:
        return BlendFactor::OneMinusConstantColor;
    case Factor::BothSourceAlpha_D3D:
    case Factor::ConstantAlpha_GL:
        return BlendFactor::ConstantAlpha;
    case Factor::OneMinusBothSourceAlpha_D3D:
    case Factor::OneMinusConstantAlpha_GL:
        return BlendFactor::OneMinusConstantAlpha;
    }
    return BlendFactor::Zero;
}

CullFace ToCullFace(MaxwellRegs::CullFace face) {
    switch (face) {
    case MaxwellRegs::CullFace::Back:
        return CullFace::Back;
    case MaxwellRegs::CullFace::FrontAndBack:
        return CullFace::FrontAndBack;
    case MaxwellRegs::CullFace::Front:
    default:
        return CullFace::Front;
    }
}

DepthStencilBlock::Face ToStencilFace(const MaxwellRegs::StencilOp& op, std::uint32_t reference,
                                      std::uint32_t write_mask, std::uint32_t compare_mask) {
    return DepthStencilBlock::Face{
        .reference = reference,
        .write_mask = write_mask,
        .compare_mask = compare_mask,
        .fail = ToStencilOp(op.fail),
        .depth_fail = ToStencilOp(op.zfail),
        .pass = ToStencilOp(op.zpass),
        .compare = ToCompareOp(op.func),
    };
}

template <typename Equations>
void LowerBlendTarget(const Equations& src, BlendBlock::Target& target) {
    target.color_op = ToBlendOp(src.color_op);
    target.src_color = ToBlendFactor(src.color_source);
    target.dst_color = ToBlendFactor(src.color_dest);
    target.alpha_op = ToBlendOp(src.alpha_op);
    target.src_alpha = ToBlendFactor(src.alpha_source);
    target.dst_alpha = ToBlendFactor(src.alpha_dest);
}

// Enums that follow the hardware numbers, checked here so a reorder breaks the build
template <auto Ir, auto Guest>
constexpr bool SameNumber = static_cast<std::uint32_t>(Ir) == static_cast<std::uint32_t>(Guest);
using GuestLayout = MaxwellRegs::VertexAttribute::Size;
static_assert(SameNumber<VertexLayout::None, GuestLayout::Invalid> &&
              SameNumber<VertexLayout::R32G32B32A32, GuestLayout::Size_R32_G32_B32_A32> &&
              SameNumber<VertexLayout::R32G32B32, GuestLayout::Size_R32_G32_B32> &&
              SameNumber<VertexLayout::R16G16B16A16, GuestLayout::Size_R16_G16_B16_A16> &&
              SameNumber<VertexLayout::R32G32, GuestLayout::Size_R32_G32> &&
              SameNumber<VertexLayout::R16G16B16, GuestLayout::Size_R16_G16_B16> &&
              SameNumber<VertexLayout::R8G8B8A8, GuestLayout::Size_R8_G8_B8_A8> &&
              SameNumber<VertexLayout::R16G16, GuestLayout::Size_R16_G16> &&
              SameNumber<VertexLayout::R32, GuestLayout::Size_R32> &&
              SameNumber<VertexLayout::R8G8B8, GuestLayout::Size_R8_G8_B8> &&
              SameNumber<VertexLayout::R8G8, GuestLayout::Size_R8_G8> &&
              SameNumber<VertexLayout::R16, GuestLayout::Size_R16> &&
              SameNumber<VertexLayout::R8, GuestLayout::Size_R8> &&
              SameNumber<VertexLayout::A2B10G10R10, GuestLayout::Size_A2_B10_G10_R10> &&
              SameNumber<VertexLayout::B10G11R11, GuestLayout::Size_B10_G11_R11> &&
              SameNumber<VertexLayout::G8R8, GuestLayout::Size_G8_R8> &&
              SameNumber<VertexLayout::X8B8G8R8, GuestLayout::Size_X8_B8_G8_R8> &&
              SameNumber<VertexLayout::A8, GuestLayout::Size_A8>);
using GuestNumeric = MaxwellRegs::VertexAttribute::Type;
static_assert(SameNumber<VertexNumeric::SNorm, GuestNumeric::SNorm> &&
              SameNumber<VertexNumeric::UNorm, GuestNumeric::UNorm> &&
              SameNumber<VertexNumeric::SInt, GuestNumeric::SInt> &&
              SameNumber<VertexNumeric::UInt, GuestNumeric::UInt> &&
              SameNumber<VertexNumeric::UScaled, GuestNumeric::UScaled> &&
              SameNumber<VertexNumeric::SScaled, GuestNumeric::SScaled> &&
              SameNumber<VertexNumeric::Float, GuestNumeric::Float>);
static_assert(SameNumber<SamplePattern::X1, MsaaMode::Msaa1x1> &&
              SameNumber<SamplePattern::X2, MsaaMode::Msaa2x1> &&
              SameNumber<SamplePattern::X4, MsaaMode::Msaa2x2> &&
              SameNumber<SamplePattern::X8, MsaaMode::Msaa4x2> &&
              SameNumber<SamplePattern::X8Direct3D, MsaaMode::Msaa4x2_D3D> &&
              SameNumber<SamplePattern::X2Direct3D, MsaaMode::Msaa2x1_D3D> &&
              SameNumber<SamplePattern::X16, MsaaMode::Msaa4x4> &&
              SameNumber<SamplePattern::X4Coverage8, MsaaMode::Msaa2x2_VC4> &&
              SameNumber<SamplePattern::X4Coverage16, MsaaMode::Msaa2x2_VC12> &&
              SameNumber<SamplePattern::X8Coverage16, MsaaMode::Msaa4x2_VC8> &&
              SameNumber<SamplePattern::X8Coverage32, MsaaMode::Msaa4x2_VC24>);
using GuestDomain = MaxwellRegs::Tessellation::DomainType;
using GuestSpacing = MaxwellRegs::Tessellation::Spacing;
static_assert(SameNumber<TessPrimitive::Isolines, GuestDomain::Isolines> &&
              SameNumber<TessPrimitive::Triangles, GuestDomain::Triangles> &&
              SameNumber<TessPrimitive::Quads, GuestDomain::Quads> &&
              SameNumber<TessSpacing::Equal, GuestSpacing::Integer> &&
              SameNumber<TessSpacing::FractionalOdd, GuestSpacing::FractionalOdd> &&
              SameNumber<TessSpacing::FractionalEven, GuestSpacing::FractionalEven>);

constexpr std::uint32_t FirstLogicOp = static_cast<std::uint32_t>(MaxwellRegs::LogicOp::Op::Clear);
static_assert(static_cast<std::uint32_t>(LogicOp::Set) + FirstLogicOp ==
              static_cast<std::uint32_t>(MaxwellRegs::LogicOp::Op::Set));
constexpr std::uint32_t FirstPolygonMode =
    static_cast<std::uint32_t>(MaxwellRegs::PolygonMode::Point);
static_assert(static_cast<std::uint32_t>(PolygonMode::Fill) + FirstPolygonMode ==
              static_cast<std::uint32_t>(MaxwellRegs::PolygonMode::Fill));

} // namespace

ClearCommand LowerClear(const MaxwellRegs& regs, std::uint32_t layers) {
    const MaxwellRegs::ClearSurface& surface = regs.clear_surface;
    ClearCommand result{};
    // Integer attachments can contain any 32-bit pattern, including signaling NaNs.
    std::memcpy(result.color.data(), regs.clear_color.data(), sizeof(result.color));
    result.depth_value = regs.clear_depth;
    result.stencil_value = regs.clear_stencil;
    result.layer = surface.layer;
    result.layer_count = layers;
    result.target = surface.RT;
    result.target_count = regs.rt_control.count;
    result.color_mask = surface.R | surface.G << 1 | surface.B << 2 | surface.A << 3;
    result.depth = surface.Z != 0;
    // The clear has its own switch for the write mask of the draws
    if (surface.S != 0) {
        result.stencil_mask = regs.clear_control.respect_stencil_mask != 0
                                  ? static_cast<std::uint8_t>(regs.stencil_front_mask)
                                  : std::uint8_t{0xFF};
    }
    result.stencil = result.stencil_mask != 0;
    result.use_scissor = regs.clear_control.use_scissor != 0;
    result.viewport_clip = regs.clear_control.use_viewport_clip0 != 0;
    result.upper_left = regs.window_origin.mode == MaxwellRegs::WindowOrigin::Mode::UpperLeft;
    return result;
}

DrawTextureCommand LowerDrawTexture(const MaxwellRegs& regs) {
    DrawTextureCommand result{};
    result.dst_x0 = static_cast<float>(regs.draw_texture.dst_x0) / 4096.f;
    result.dst_y0 = static_cast<float>(regs.draw_texture.dst_y0) / 4096.f;
    const float dst_width = static_cast<float>(regs.draw_texture.dst_width) / 4096.f;
    const float dst_height = static_cast<float>(regs.draw_texture.dst_height) / 4096.f;
    const bool lower_left = regs.window_origin.mode != MaxwellRegs::WindowOrigin::Mode::UpperLeft;
    if (lower_left) {
        result.dst_y0 = static_cast<float>(regs.surface_clip.height) - result.dst_y0;
    }
    result.dst_x1 = result.dst_x0 + dst_width;
    result.dst_y1 = result.dst_y0 + dst_height;
    result.src_x0 = static_cast<float>(regs.draw_texture.src_x0) / 4096.f;
    result.src_y0 = static_cast<float>(regs.draw_texture.src_y0) / 4096.f;
    result.src_x1 = (static_cast<float>(regs.draw_texture.dx_du) / 4294967296.f) * dst_width +
                    result.src_x0;
    result.src_y1 = (static_cast<float>(regs.draw_texture.dy_dv) / 4294967296.f) * dst_height +
                    result.src_y0;
    result.src_sampler = regs.draw_texture.src_sampler;
    result.src_texture = regs.draw_texture.src_texture;
    return result;
}

Predicate LowerPredicate(const MaxwellRegs& regs) {
    using RenderEnable = MaxwellRegs::RenderEnable;
    using Mode = Predicate::Mode;
    Mode mode = Mode::Disabled;
    if (regs.render_enable_override == RenderEnable::Override::NeverRender) {
        mode = Mode::Never;
    } else if (regs.render_enable_override != RenderEnable::Override::AlwaysRender) {
        switch (regs.render_enable.mode) {
        case RenderEnable::Mode::True:
            break;
        case RenderEnable::Mode::False:
            mode = Mode::Never;
            break;
        case RenderEnable::Mode::Conditional:
            mode = Mode::Conditional;
            break;
        case RenderEnable::Mode::IfEqual:
            mode = Mode::IfEqual;
            break;
        case RenderEnable::Mode::IfNotEqual:
            mode = Mode::IfNotEqual;
            break;
        default:
            UNIMPLEMENTED_MSG("Unimplemented render condition");
            break;
        }
    }
    return {.address = regs.render_enable.Address(), .mode = mode, .pad = 0};
}

FeedbackState LowerFeedback(const MaxwellRegs& regs) {
    FeedbackState state{};
    state.enabled = regs.transform_feedback_enabled != 0 ? 1 : 0;
    static_assert(MaxwellRegs::NumTransformFeedbackBuffers == state.buffers.size());
    for (std::size_t i = 0; i < state.buffers.size(); ++i) {
        const MaxwellRegs::TransformFeedback::Control& control =
            regs.transform_feedback.controls[i];
        state.buffers[i] = {control.stream, control.stride,
                            ToFlag(regs.transform_feedback.buffers[i].enable)};
    }
    return state;
}

std::optional<QueryCommand> LowerQuery(const MaxwellRegs& regs) {
    using Operation = MaxwellRegs::ReportSemaphore::Operation;
    const MaxwellRegs::ReportSemaphore& report = regs.report_semaphore;
    QueryPropertiesFlags flags{};
    if (report.query.short_query == 0) {
        flags |= QueryPropertiesFlags::HasTimeout;
    }
    switch (report.query.operation) {
    case Operation::Release:
        if (report.query.short_query != 0) {
            flags |= QueryPropertiesFlags::IsAFence;
        }
        break;
    case Operation::ReportOnly:
        break;
    case Operation::Acquire:
        // TODO(Blinkhawk): Under this operation, the GPU waits for the CPU to write a value that
        // matches the current payload.
        UNIMPLEMENTED_MSG("Unimplemented query operation ACQUIRE");
        return std::nullopt;
    case Operation::Trap:
        UNIMPLEMENTED_MSG("Unimplemented query operation TRAP");
        return std::nullopt;
    default:
        UNIMPLEMENTED_MSG("Unknown query operation");
        return std::nullopt;
    }
    return QueryCommand{
        .gpu_addr = report.Address(),
        .type = static_cast<QueryType>(report.query.report.Value()),
        .flags = flags,
        .payload = report.payload,
        .subreport = report.query.sub_report,
    };
}

QueryType LowerCounterReset(const MaxwellRegs& regs) {
    using ClearReport = MaxwellRegs::ClearReport;
    switch (regs.clear_report_value) {
    case ClearReport::ZPassPixelCount:
        return QueryType::ZPassPixelCount64;
    case ClearReport::StreamingPrimitivesSucceeded:
        return QueryType::StreamingPrimitivesSucceeded;
    case ClearReport::PrimitivesGenerated:
        return QueryType::PrimitivesGenerated;
    case ClearReport::VtgPrimitivesOut:
        return QueryType::VtgPrimitivesOut;
    default:
        LOG_DEBUG(HW_GPU, "Unimplemented counter reset={}", regs.clear_report_value);
        return QueryType::Payload;
    }
}

namespace {
Topology ToTopology(MaxwellRegs::PrimitiveTopology topology) {
    // The IR enum follows the hardware order, checked here so a reorder breaks the build
    static_assert(static_cast<int>(Topology::Patches) ==
                  static_cast<int>(MaxwellRegs::PrimitiveTopology::Patches));
    return static_cast<Topology>(static_cast<std::uint32_t>(topology));
}

IndexFormat ToIndexFormat(MaxwellRegs::IndexFormat format) {
    switch (format) {
    case MaxwellRegs::IndexFormat::UnsignedByte:
        return IndexFormat::U8;
    case MaxwellRegs::IndexFormat::UnsignedShort:
        return IndexFormat::U16;
    case MaxwellRegs::IndexFormat::UnsignedInt:
    default:
        return IndexFormat::U32;
    }
}
} // namespace

DrawArgs LowerArrayDraw(MaxwellRegs::PrimitiveTopology topology, std::uint32_t first,
                        std::uint32_t count, std::uint32_t base_instance,
                        std::uint32_t instance_count) {
    DrawArgs args{};
    args.first = first;
    args.count = count;
    args.base_instance = base_instance;
    args.instance_count = instance_count;
    args.topology = ToTopology(topology);
    args.index_format = IndexFormat::U8;
    return args;
}

DrawArgs LowerIndexedDraw(MaxwellRegs::PrimitiveTopology topology,
                          const MaxwellRegs::IndexBuffer& buffer, std::uint32_t first,
                          std::uint32_t count, std::uint32_t base_vertex,
                          std::uint32_t base_instance, std::uint32_t instance_count) {
    DrawArgs args{};
    args.index_address = buffer.StartAddress();
    args.index_limit = buffer.EndAddress();
    args.first = first;
    args.count = count;
    args.base_vertex = static_cast<std::int32_t>(base_vertex);
    args.base_instance = base_instance;
    args.instance_count = instance_count;
    args.topology = ToTopology(topology);
    args.index_format = ToIndexFormat(buffer.format);
    args.indexed = 1;
    return args;
}

std::optional<MaxwellRegs::PrimitiveTopology> TopologyOverride(const MaxwellRegs& regs) {
    using Topology = MaxwellRegs::PrimitiveTopology;
    using Override = MaxwellRegs::PrimitiveTopologyOverride;
    if (regs.primitive_topology_control !=
        MaxwellRegs::PrimitiveTopologyControl::UseSeparateState) {
        return std::nullopt;
    }
    // The legacy values name the same shapes with other numbers, once per kind of draw
    switch (regs.topology_override) {
    case Override::Points:
    case Override::LegacyPoints:
        return Topology::Points;
    case Override::Lines:
    case Override::LegacyLines:
    case Override::LegacyLinesImm:
    case Override::LegacyIndexedLines:
    case Override::LegacyIndexedLines2:
        return Topology::Lines;
    case Override::LineStrip:
    case Override::LegacyLineStrip:
    case Override::LegacyIndexedLineStrip:
        return Topology::LineStrip;
    case Override::Triangles:
    case Override::LegacyTriangles:
    case Override::LegacyIndexedTriangles:
    case Override::LegacyIndexedTriangles2:
        return Topology::Triangles;
    case Override::TriangleStrip:
    case Override::LegacyTriangleStrip:
    case Override::LegacyIndexedTriangleStrip:
        return Topology::TriangleStrip;
    case Override::LegacyTriangleFan:
    case Override::LegacyIndexedTriangleFan:
    case Override::LegacyTriangleFanImm:
        return Topology::TriangleFan;
    case Override::LinesAdjacency:
        return Topology::LinesAdjacency;
    case Override::LineStripAdjacency:
        return Topology::LineStripAdjacency;
    case Override::TrianglesAdjacency:
        return Topology::TrianglesAdjacency;
    case Override::TriangleStripAdjacency:
        return Topology::TriangleStripAdjacency;
    case Override::Patches:
        return Topology::Patches;
    case Override::None:
    default:
        // Not a shape: the draw keeps its own
        return std::nullopt;
    }
}

void Lower(const MaxwellRegs& regs, TargetsBlock& block) {
    const std::uint32_t count = regs.rt_control.count;
    for (std::uint32_t slot = 0; slot < count && slot < TargetsBlock::MaxColors; ++slot) {
        const MaxwellRegs::RenderTargetConfig& rt = regs.rt[slot];
        if (!HasColorTarget(rt)) {
            continue;
        }
        TargetsBlock::Surface& surface = block.colors[slot];
        surface.address = rt.Address();
        surface.offset_clip = regs.surface_clip.x != 0 || regs.surface_clip.y != 0;
        surface.format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(rt.format);
        LowerLayout(rt.tile_mode, surface);
        if (surface.tiling == SurfaceTiling::Linear) {
            // The width register holds the row pitch in bytes
            surface.pitch = rt.width;
            surface.width = rt.width / VideoCore::Surface::BytesPerBlock(surface.format);
        } else {
            surface.width = rt.width;
        }
        surface.height = rt.height;
        surface.layers = rt.depth;
        surface.layer_stride = rt.array_pitch << 2;
        surface.base_layer = surface.tiling == SurfaceTiling::Linear ? 0 : rt.base_layer;
    }
    for (std::uint32_t i = 0; i < TargetsBlock::MaxColors; ++i) {
        block.output_slots[i] = static_cast<std::uint8_t>(regs.rt_control.Map(i));
    }
    block.color_samples = static_cast<std::uint32_t>(NumSamples(regs.anti_alias_samples_mode));
    block.depth_samples = block.color_samples;
    if (regs.zeta_enable != 0 && regs.zeta.Address() != 0) {
        TargetsBlock::Surface& depth = block.depth;
        depth.address = regs.zeta.Address();
        depth.format = VideoCore::Surface::PixelFormatFromDepthFormat(regs.zeta.format);
        depth.width = regs.zeta_size.width;
        depth.height = regs.zeta_size.height;
        LowerLayout(regs.zeta.tile_mode, depth);
        if (depth.tiling == SurfaceTiling::Linear) {
            depth.pitch = depth.width * VideoCore::Surface::BytesPerBlock(depth.format);
        }
        const bool has_depth = depth.kind == SurfaceKind::Volume ||
                               regs.zeta_size.dim_control !=
                                   MaxwellRegs::ZetaSize::DimensionControl::ArraySizeIsOne;
        depth.layers = has_depth ? regs.zeta_size.depth.Value() : 1;
        depth.layer_stride = regs.zeta.array_pitch << 2;
        block.depth_samples = static_cast<std::uint32_t>(NumSamples(DepthSamplesMode(regs)));
    }
    block.render_width = regs.surface_clip.width;
    block.render_height = regs.surface_clip.height;
    for (std::uint32_t slot = 0; slot < TargetsBlock::MaxColors; ++slot) {
        const Tegra::RenderTargetFormat format = regs.rt[slot].format;
        block.output_formats[slot] =
            format == Tegra::RenderTargetFormat::NONE
                ? VideoCore::Surface::PixelFormat::Invalid
                : VideoCore::Surface::PixelFormatFromRenderTargetFormat(format);
        block.opaque_outputs |= (HasPaddingComponent(format) ? 1U : 0U) << slot;
    }
    block.depth_format = regs.zeta_enable != 0
                             ? VideoCore::Surface::PixelFormatFromDepthFormat(regs.zeta.format)
                             : VideoCore::Surface::PixelFormat::Invalid;
}

void Lower(const MaxwellRegs& regs, ViewportsBlock& block) {
    const bool lower_left = regs.window_origin.mode != MaxwellRegs::WindowOrigin::Mode::UpperLeft;
    const MaxwellRegs::SurfaceClip& clip = regs.surface_clip;
    const std::int32_t clip_height = static_cast<std::int32_t>(clip.height.Value());
    const bool whole_area = regs.viewport_scale_offset_enabled == 0;
    block.whole_render_area = whole_area ? 1 : 0;
    for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
        const MaxwellRegs::ViewportTransform& transform = regs.viewport_transform[i];
        ViewportsBlock::Viewport& viewport = block.viewports[i];
        ViewportsBlock::Scissor& scissor = block.scissors[i];
        viewport.swizzle = {ToSwizzle(transform.swizzle.x), ToSwizzle(transform.swizzle.y),
                            ToSwizzle(transform.swizzle.z), ToSwizzle(transform.swizzle.w)};
        if (whole_area) {
            // Without the transform the surface clip is the viewport and cuts the draws
            const float height = static_cast<float>(clip.height.Value());
            viewport.x = static_cast<float>(clip.x.Value());
            viewport.y = static_cast<float>(clip.y.Value()) + (lower_left ? height : 0.0f);
            viewport.width = static_cast<float>(clip.width.Value());
            viewport.height = lower_left ? -height : height;
            viewport.max_depth = 1.0f;
        } else {
            viewport.x = transform.translate_x - transform.scale_x;
            viewport.width = transform.scale_x * 2.0f;
            viewport.y = transform.translate_y - transform.scale_y;
            viewport.height = transform.scale_y * 2.0f;
            if (lower_left) {
                // Rows count up from the bottom of the surface clip
                viewport.y = static_cast<float>(clip_height) - viewport.y;
                viewport.height = -viewport.height;
            }
            const float near_scale =
                regs.depth_mode == MaxwellRegs::DepthMode::MinusOneToOne ? 1.0f : 0.0f;
            viewport.min_depth = transform.translate_z - transform.scale_z * near_scale;
            viewport.max_depth = transform.translate_z + transform.scale_z;
        }

        const MaxwellRegs::ScissorTest& src = regs.scissor_test[i];
        if (src.enable == 0) {
            continue;
        }
        std::int32_t min_y = static_cast<std::int32_t>(src.min_y.Value());
        std::int32_t max_y = static_cast<std::int32_t>(src.max_y.Value());
        if (lower_left) {
            const std::int32_t flipped_min = clip_height - max_y;
            max_y = clip_height - min_y;
            min_y = flipped_min;
        }
        scissor.min_x = static_cast<std::int32_t>(src.min_x.Value());
        scissor.max_x = static_cast<std::int32_t>(src.max_x.Value());
        scissor.min_y = std::max(min_y, 0);
        scissor.max_y = std::max(max_y, 0);
        block.scissor_mask |= 1U << i;
    }
}

void Lower(const MaxwellRegs& regs, VertexBuffersBlock& block) {
    StateChanges changes{};
    LowerParts(regs, ~0U, block, changes);
}

std::uint32_t LowerParts(const MaxwellRegs& regs, std::uint32_t parts,
                         VertexBuffersBlock& block, StateChanges& changes) {
    StateChanges found{};
    for (; parts != 0; parts &= parts - 1) {
        const std::size_t i = static_cast<std::size_t>(std::countr_zero(parts));
        const MaxwellRegs::VertexStream& stream = regs.vertex_streams[i];
        VertexBuffersBlock::Buffer buffer{0, 0, stream.stride, 0};
        if (stream.IsEnabled()) {
            buffer.address = stream.Address();
            // The limit register is the last valid byte
            buffer.size = regs.vertex_stream_limits[i].Address() + 1 - buffer.address;
        }
        found.AddBuffer(i, block.buffers[i], buffer);
        block.buffers[i] = buffer;
    }
    changes.Add(found);
    return found.vertex_buffers;
}

void Lower(const LoweringSource& source, ProgramsBlock& block) {
    const MaxwellRegs& regs = source.regs;
    const GpuAddress code_base = regs.program_region.Address();
    for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
        if (!regs.IsShaderConfigEnabled(i)) {
            continue;
        }
        if (i == static_cast<std::size_t>(MaxwellRegs::ShaderType::Pixel) &&
            regs.rasterize_enable == 0) {
            continue;
        }
        const ProgramSource program{code_base, code_base + regs.pipelines[i].offset};
        // Most of the time another stage changed, not this one
        ProgramNames::Entry& last = source.program_names.last[i];
        if (last.handle == 0 || last.source != program) {
            last = {program, source.program_names.Find(program, source.program_table)};
        }
        block.programs[i] = last.handle;
    }
}

void Lower(const MaxwellRegs& regs, RasterBlock& block) {
    block.smooth_lines = ToFlag(regs.line_anti_alias_enable);
    block.line_width = block.smooth_lines != 0 ? regs.line_width_smooth : regs.line_width_aliased;
    block.point_size = regs.point_size;
    // The register counts in half units
    block.depth_bias_constant = regs.depth_bias / 2.0f;
    block.depth_bias_clamp = regs.depth_bias_clamp;
    block.depth_bias_slope = regs.slope_scale_depth_bias;
    block.polygon_mode = static_cast<PolygonMode>(
        (static_cast<std::uint32_t>(regs.polygon_mode_front) - FirstPolygonMode) & 3);
    block.cull_face = ToCullFace(regs.gl_cull_face);
    block.cull_enable = ToFlag(regs.gl_cull_test_enabled);
    const bool counter_clockwise =
        regs.gl_front_face == MaxwellRegs::FrontFace::CounterClockWise;
    block.front_face = counter_clockwise != (regs.window_origin.flip_y != 0)
                           ? FrontFace::CounterClockwise
                           : FrontFace::Clockwise;
    block.depth_bias_points = ToFlag(regs.polygon_offset_point_enable);
    block.depth_bias_lines = ToFlag(regs.polygon_offset_line_enable);
    block.depth_bias_polygons = ToFlag(regs.polygon_offset_fill_enable);
    using GeometryClip = MaxwellRegs::ViewportClipControl::GeometryClip;
    const GeometryClip clip = regs.viewport_clip_control.geometry_clip;
    block.depth_clamp = clip != GeometryClip::Passthrough && clip != GeometryClip::FrustumXYZ &&
                                clip != GeometryClip::FrustumZ
                            ? 1
                            : 0;
    // The rasterizer clips the pixels it does not clamp, whatever the geometry clip is
    const bool clamps_pixels = regs.viewport_clip_control.pixel_min_z != 0 ||
                               regs.viewport_clip_control.pixel_max_z != 0;
    block.clip_depth = block.depth_clamp == 0 || !clamps_pixels ? 1 : 0;
    // Also with depth_0_to_1: Vulkan leaves a depth outside the viewport's range undefined when it
    // is not clamped, and some AMD drivers keep it
    block.clamp_pixel_depth = clamps_pixels ? 1 : 0;
    block.discard = regs.rasterize_enable == 0 ? 1 : 0;
    block.primitive_restart = ToFlag(regs.primitive_restart.enabled);
    block.restart_index = block.primitive_restart != 0 ? regs.primitive_restart.index : 0;
    block.provoking_vertex_last =
        regs.provoking_vertex == MaxwellRegs::ProvokingVertex::Last ? 1 : 0;
    block.conservative = ToFlag(regs.conservative_raster_enable);
    block.negative_one_to_one = regs.depth_mode == MaxwellRegs::DepthMode::MinusOneToOne ? 1 : 0;
    block.lower_left_origin =
        regs.window_origin.mode != MaxwellRegs::WindowOrigin::Mode::UpperLeft ? 1 : 0;
    block.count_samples = ToFlag(regs.zpass_pixel_count_enable);
    // Target independent rasterization over one sample colors: only depth takes the raster
    // samples, and without depth the draw keeps the color samples
    const bool resolves = regs.tir_mode == MaxwellRegs::TIRMode::RasterNTargetM &&
                          regs.anti_alias_raster != MaxwellRegs::AntiAliasRaster::Mode1x1 &&
                          regs.zeta_enable != 0 &&
                          regs.anti_alias_samples_mode == MsaaMode::Msaa1x1;
    block.resolve_color = resolves ? 1 : 0;
    // The table that can replace the covered share is not read
    block.coverage_modulation =
        resolves ? static_cast<CoverageModulation>(
                       static_cast<std::uint32_t>(regs.tir_modulation.component) & 3)
                 : CoverageModulation::None;
    block.samples = static_cast<SamplePattern>(
        resolves ? static_cast<std::uint32_t>(regs.anti_alias_raster)
                 : static_cast<std::uint32_t>(regs.anti_alias_samples_mode));
    block.alpha_to_coverage = ToFlag(regs.anti_alias_alpha_control.alpha_to_coverage);
    block.alpha_to_coverage_dither =
        block.alpha_to_coverage != 0 && regs.alpha_to_coverage_dither ==
                                            MaxwellRegs::AlphaToCoverageDither::Footprint_2x2
            ? 1
            : 0;
    block.alpha_to_one = ToFlag(regs.anti_alias_alpha_control.alpha_to_one);
    const MaxwellRegs::Tessellation::Parameters& tess = regs.tessellation.params;
    block.tess_primitive =
        static_cast<TessPrimitive>(static_cast<std::uint32_t>(tess.domain_type.Value()));
    block.tess_spacing =
        static_cast<TessSpacing>(static_cast<std::uint32_t>(tess.spacing.Value()));
    block.tess_clockwise = tess.output_primitives.Value() ==
                                   MaxwellRegs::Tessellation::OutputPrimitives::Triangles_CW
                               ? 1
                               : 0;
    block.patch_vertices = static_cast<std::uint8_t>(regs.patch_vertices);
}

void Lower(const MaxwellRegs& regs, DepthStencilBlock& block) {
    block.front = ToStencilFace(regs.stencil_front_op, regs.stencil_front_ref,
                                regs.stencil_front_mask, regs.stencil_front_func_mask);
    block.back = regs.stencil_two_side_enable != 0
                     ? ToStencilFace(regs.stencil_back_op, regs.stencil_back_ref,
                                     regs.stencil_back_mask, regs.stencil_back_func_mask)
                     : block.front;
    block.min_bounds = regs.depth_bounds[0];
    block.max_bounds = regs.depth_bounds[1];
    block.depth_compare = ToCompareOp(regs.depth_test_func);
    block.depth_test = ToFlag(regs.depth_test_enable);
    block.depth_write = ToFlag(regs.depth_write_enabled);
    block.bounds_test = ToFlag(regs.depth_bounds_enable);
    block.stencil_test = ToFlag(regs.stencil_enable);
    block.early_tests = ToFlag(regs.mandated_early_z);
}

void Lower(const MaxwellRegs& regs, BlendBlock& block) {
    for (std::size_t i = 0; i < block.targets.size(); ++i) {
        BlendBlock::Target& target = block.targets[i];
        const MaxwellRegs::ColorMask& mask = regs.color_mask[regs.color_mask_common != 0 ? 0 : i];
        target.write_mask = static_cast<std::uint8_t>(mask.R | mask.G << 1 | mask.B << 2 |
                                                      mask.A << 3);
        block.written_outputs |= static_cast<std::uint8_t>((target.write_mask != 0 ? 1U : 0U) << i);
        target.enable = ToFlag(regs.blend.enable[i]);
        if (regs.blend_per_target_enabled != 0) {
            LowerBlendTarget(regs.blend_per_target[i], target);
        } else {
            LowerBlendTarget(regs.blend, target);
        }
    }
    block.constants = {regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                       regs.blend_color.a};
    block.alpha_reference = regs.alpha_test_ref;
    block.alpha_compare =
        regs.alpha_test_enabled != 0 ? ToCompareOp(regs.alpha_test_func) : CompareOp::Always;
    const std::uint32_t logic_op = static_cast<std::uint32_t>(regs.logic_op.op) - FirstLogicOp;
    block.logic_op_enable = ToFlag(regs.logic_op.enable);
    // An unknown operation leaves the target alone when it is used
    block.logic_op = logic_op > 15 && block.logic_op_enable != 0
                         ? LogicOp::NoOp
                         : static_cast<LogicOp>(logic_op & 15);
}

void Lower(const MaxwellRegs& regs, VertexInputBlock& block) {
    StateChanges changes{};
    LowerParts(regs, ~0U, block, changes);
}

std::uint32_t LowerParts(const MaxwellRegs& regs, std::uint32_t parts,
                         VertexInputBlock& block, StateChanges& changes) {
    std::uint32_t changed = 0;
    for (; parts != 0; parts &= parts - 1) {
        const std::size_t i = static_cast<std::size_t>(std::countr_zero(parts));
        const MaxwellRegs::VertexAttribute& src = regs.vertex_attrib_format[i];
        VertexInputBlock::Attribute attribute{};
        if (src.constant == 0) {
            attribute.offset = static_cast<std::uint16_t>(src.offset);
            attribute.buffer = static_cast<std::uint8_t>(src.buffer);
            attribute.enable = 1;
            attribute.layout =
                static_cast<VertexLayout>(static_cast<std::uint32_t>(src.size.Value()));
            attribute.numeric =
                static_cast<VertexNumeric>(static_cast<std::uint32_t>(src.type.Value()));
            attribute.bgra = static_cast<std::uint8_t>(src.bgra.Value());
        }
        const bool instanced = regs.vertex_stream_instances.IsInstancingEnabled(i);
        const std::uint32_t divisor = instanced ? regs.vertex_streams[i].frequency : 0;
        const std::uint32_t instanced_mask =
            (block.instanced_mask & ~(1U << i)) | (instanced ? 1U : 0U) << i;
        const bool same =
            std::memcmp(&block.attributes[i], &attribute, sizeof(attribute)) == 0 &&
            block.divisors[i] == divisor && block.instanced_mask == instanced_mask;
        changed |= (same ? 0U : 1U) << i;
        changes.AddIf(KindOfNumber(block.attributes[i].numeric) != KindOfNumber(attribute.numeric),
                      StateGroup::VertexNumbers);
        block.attributes[i] = attribute;
        block.divisors[i] = divisor;
        block.instanced_mask = instanced_mask;
    }
    changes.AddIf(changed != 0, StateGroup::VertexInput);
    return changed;
}

void Lower(const MaxwellRegs& regs, ResourceTablesBlock& block) {
    const bool linked =
        regs.sampler_binding == MaxwellRegs::SamplerBinding::ViaHeaderBinding;
    block.images = regs.tex_header.Address();
    block.samplers = regs.tex_sampler.Address();
    block.last_image = regs.tex_header.limit;
    block.last_sampler = linked ? regs.tex_header.limit : regs.tex_sampler.limit;
    block.linked_samplers = linked ? 1 : 0;
    block.texture_buffer_index = regs.bindless_texture_const_buffer_slot;
    block.passthrough_mask = regs.post_vtg_shader_attrib_skip_mask;
}

void Lower(const MaxwellRegs& regs, TransformFeedbackBlock& block) {
    if (regs.transform_feedback_enabled == 0) {
        return;
    }
    block.enable = 1;
    static_assert(MaxwellRegs::NumTransformFeedbackBuffers == TransformFeedbackBlock::Count &&
                  sizeof(regs.stream_out_layout) == sizeof(block.outputs));
    for (std::size_t i = 0; i < TransformFeedbackBlock::Count; ++i) {
        const MaxwellRegs::TransformFeedback::Buffer& src = regs.transform_feedback.buffers[i];
        const MaxwellRegs::TransformFeedback::Control& control =
            regs.transform_feedback.controls[i];
        block.buffers[i] = TransformFeedbackBlock::Buffer{
            .address = src.Address() + static_cast<GpuAddress>(std::int64_t{src.start_offset}),
            .size = src.size,
            .stride = control.stride,
            .stream = control.stream,
            .output_count = (std::min)(control.varying_count.Value(),
                                       static_cast<std::uint32_t>(TransformFeedbackBlock::MaxOutputs)),
            .enable = ToFlag(src.enable),
            .pad = 0,
        };
    }
    // Four outputs in each register, from the lowest byte up
    std::memcpy(&block.outputs, &regs.stream_out_layout, sizeof(block.outputs));
}

std::array<RegisterUse, MaxwellRegs::NUM_REGS> LoweredRegisterUses() {
    std::array<RegisterUse, MaxwellRegs::NUM_REGS> table{};
    const auto mark = [&table](std::size_t first, std::size_t bytes, BlockKind kind) {
        for (std::size_t i = first; i < first + (bytes + 3) / 4; ++i) {
            table[i] |= KindBit(kind);
        }
    };
#define IR_FIELD(field)                                                                            \
    MAXWELL3D_REG_INDEX(field), sizeof(static_cast<const MaxwellRegs*>(nullptr)->field)
    mark(IR_FIELD(rt), BlockKind::Targets);
    mark(IR_FIELD(rt_control), BlockKind::Targets);
    mark(IR_FIELD(zeta), BlockKind::Targets);
    mark(IR_FIELD(zeta_size), BlockKind::Targets);
    mark(IR_FIELD(zeta_enable), BlockKind::Targets);
    mark(IR_FIELD(anti_alias_samples_mode), BlockKind::Targets);
    mark(IR_FIELD(anti_alias_raster), BlockKind::Targets);
    mark(IR_FIELD(tir_mode), BlockKind::Targets);
    mark(IR_FIELD(surface_clip), BlockKind::Targets);

    mark(IR_FIELD(viewport_transform), BlockKind::Viewports);
    mark(IR_FIELD(scissor_test), BlockKind::Viewports);
    mark(IR_FIELD(window_origin), BlockKind::Viewports);
    mark(IR_FIELD(depth_mode), BlockKind::Viewports);
    mark(IR_FIELD(viewport_scale_offset_enabled), BlockKind::Viewports);
    mark(IR_FIELD(surface_clip), BlockKind::Viewports);

    mark(IR_FIELD(vertex_streams), BlockKind::VertexBuffers);
    for (std::size_t i = 0; i < MaxwellRegs::NumVertexArrays; ++i) {
        const std::size_t frequency =
            MAXWELL3D_REG_INDEX(vertex_streams) +
            (i * sizeof(MaxwellRegs::VertexStream) +
             offsetof(MaxwellRegs::VertexStream, frequency)) / 4;
        table[frequency] = KindBit(BlockKind::VertexInput);
    }
    mark(IR_FIELD(vertex_stream_limits), BlockKind::VertexBuffers);
    mark(IR_FIELD(vertex_attrib_format), BlockKind::VertexInput);
    mark(IR_FIELD(vertex_stream_instances), BlockKind::VertexInput);
    // These four arrays have one element per part of the blocks
    const auto mark_parts = [&table](std::size_t first, std::size_t bytes) {
        const std::size_t words = bytes / 4 / 32;
        for (std::size_t i = 0; i < words * 32; ++i) {
            RegisterUse& uses = table[first + i];
            uses |= (uses & KindBit(BlockKind::VertexBuffers)) != 0 ? UseOfBuffer(i / words) : 0;
            uses |= (uses & KindBit(BlockKind::VertexInput)) != 0 ? UseOfAttribute(i / words) : 0;
        }
    };
    static_assert(MaxwellRegs::NumVertexArrays == 32 && VertexInputBlock::Count == 32 &&
                  VertexBuffersBlock::Count == 32);
    mark_parts(IR_FIELD(vertex_streams));
    mark_parts(IR_FIELD(vertex_stream_limits));
    mark_parts(IR_FIELD(vertex_attrib_format));
    mark_parts(IR_FIELD(vertex_stream_instances));

    mark(IR_FIELD(program_region), BlockKind::Programs);
    mark(IR_FIELD(pipelines), BlockKind::Programs);
    mark(IR_FIELD(rasterize_enable), BlockKind::Programs);

    mark(IR_FIELD(line_anti_alias_enable), BlockKind::Raster);
    mark(IR_FIELD(line_width_smooth), BlockKind::Raster);
    mark(IR_FIELD(line_width_aliased), BlockKind::Raster);
    mark(IR_FIELD(point_size), BlockKind::Raster);
    mark(IR_FIELD(depth_bias), BlockKind::Raster);
    mark(IR_FIELD(depth_bias_clamp), BlockKind::Raster);
    mark(IR_FIELD(slope_scale_depth_bias), BlockKind::Raster);
    mark(IR_FIELD(polygon_mode_front), BlockKind::Raster);
    mark(IR_FIELD(gl_cull_face), BlockKind::Raster);
    mark(IR_FIELD(gl_cull_test_enabled), BlockKind::Raster);
    mark(IR_FIELD(gl_front_face), BlockKind::Raster);
    mark(IR_FIELD(window_origin), BlockKind::Raster);
    mark(IR_FIELD(polygon_offset_point_enable), BlockKind::Raster);
    mark(IR_FIELD(polygon_offset_line_enable), BlockKind::Raster);
    mark(IR_FIELD(polygon_offset_fill_enable), BlockKind::Raster);
    mark(IR_FIELD(viewport_clip_control), BlockKind::Raster);
    mark(IR_FIELD(rasterize_enable), BlockKind::Raster);
    mark(IR_FIELD(primitive_restart), BlockKind::Raster);
    mark(IR_FIELD(provoking_vertex), BlockKind::Raster);
    mark(IR_FIELD(conservative_raster_enable), BlockKind::Raster);
    mark(IR_FIELD(depth_mode), BlockKind::Raster);
    mark(IR_FIELD(zpass_pixel_count_enable), BlockKind::Raster);
    mark(IR_FIELD(tir_mode), BlockKind::Raster);
    mark(IR_FIELD(anti_alias_raster), BlockKind::Raster);
    mark(IR_FIELD(tir_modulation), BlockKind::Raster);
    mark(IR_FIELD(anti_alias_samples_mode), BlockKind::Raster);
    mark(IR_FIELD(zeta_enable), BlockKind::Raster);
    mark(IR_FIELD(anti_alias_alpha_control), BlockKind::Raster);
    mark(IR_FIELD(alpha_to_coverage_dither), BlockKind::Raster);
    mark(IR_FIELD(tessellation.params), BlockKind::Raster);
    mark(IR_FIELD(patch_vertices), BlockKind::Raster);

    mark(IR_FIELD(stencil_front_op), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_back_op), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_front_ref), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_back_ref), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_front_mask), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_back_mask), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_front_func_mask), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_back_func_mask), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_two_side_enable), BlockKind::DepthStencil);
    mark(IR_FIELD(stencil_enable), BlockKind::DepthStencil);
    mark(IR_FIELD(depth_bounds), BlockKind::DepthStencil);
    mark(IR_FIELD(depth_bounds_enable), BlockKind::DepthStencil);
    mark(IR_FIELD(depth_test_func), BlockKind::DepthStencil);
    mark(IR_FIELD(depth_test_enable), BlockKind::DepthStencil);
    mark(IR_FIELD(depth_write_enabled), BlockKind::DepthStencil);
    mark(IR_FIELD(mandated_early_z), BlockKind::DepthStencil);

    mark(IR_FIELD(blend), BlockKind::Blend);
    mark(IR_FIELD(blend_per_target), BlockKind::Blend);
    mark(IR_FIELD(blend_per_target_enabled), BlockKind::Blend);
    mark(IR_FIELD(color_mask), BlockKind::Blend);
    mark(IR_FIELD(color_mask_common), BlockKind::Blend);
    mark(IR_FIELD(blend_color), BlockKind::Blend);
    mark(IR_FIELD(alpha_test_enabled), BlockKind::Blend);
    mark(IR_FIELD(alpha_test_func), BlockKind::Blend);
    mark(IR_FIELD(alpha_test_ref), BlockKind::Blend);
    mark(IR_FIELD(logic_op), BlockKind::Blend);

    mark(IR_FIELD(tex_header), BlockKind::ResourceTables);
    mark(IR_FIELD(tex_sampler), BlockKind::ResourceTables);
    mark(IR_FIELD(sampler_binding), BlockKind::ResourceTables);
    mark(IR_FIELD(bindless_texture_const_buffer_slot), BlockKind::ResourceTables);
    mark(IR_FIELD(post_vtg_shader_attrib_skip_mask), BlockKind::ResourceTables);

    mark(IR_FIELD(transform_feedback), BlockKind::TransformFeedback);
    mark(IR_FIELD(transform_feedback_enabled), BlockKind::TransformFeedback);
    mark(IR_FIELD(stream_out_layout), BlockKind::TransformFeedback);
    // What LowerFeedback reads
    const auto mark_feedback = [&table](std::size_t first, std::size_t bytes, RegisterUse use) {
        for (std::size_t i = first; i < first + bytes / 4; ++i) {
            table[i] |= use;
        }
    };
    mark_feedback(IR_FIELD(transform_feedback), FeedbackBit);
    mark_feedback(IR_FIELD(transform_feedback_enabled), RegisterUse{FeedbackBit | FeedbackSessionBit});
#undef IR_FIELD
    return table;
}

} // namespace VideoCommon::IR
