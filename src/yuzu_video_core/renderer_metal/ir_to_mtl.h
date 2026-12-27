// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include <cstdint>
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"

namespace Metal {

namespace IR = VideoCommon::IR;

namespace IrToMTL {

/// Host values in the order of the numbers of an IR enum, which ends with `Last`
template <auto Last, typename Host, typename Enum>
[[nodiscard]] constexpr Host FromTable(const std::array<Host, static_cast<size_t>(Last) + 1>& table,
                                       Enum value) {
    return table[static_cast<size_t>(value)];
}

[[nodiscard]] inline MTL::CompareFunction CompareOp(IR::CompareOp op) {
    static constexpr std::array FUNCTIONS{
        MTL::CompareFunctionNever,        MTL::CompareFunctionLess,
        MTL::CompareFunctionEqual,        MTL::CompareFunctionLessEqual,
        MTL::CompareFunctionGreater,      MTL::CompareFunctionNotEqual,
        MTL::CompareFunctionGreaterEqual, MTL::CompareFunctionAlways,
    };
    return FromTable<IR::CompareOp::Always>(FUNCTIONS, op);
}

[[nodiscard]] inline MTL::StencilOperation StencilOp(IR::StencilOp op) {
    static constexpr std::array OPERATIONS{
        MTL::StencilOperationKeep,           MTL::StencilOperationZero,
        MTL::StencilOperationReplace,        MTL::StencilOperationIncrementClamp,
        MTL::StencilOperationDecrementClamp, MTL::StencilOperationInvert,
        MTL::StencilOperationIncrementWrap,  MTL::StencilOperationDecrementWrap,
    };
    return FromTable<IR::StencilOp::DecrementWrap>(OPERATIONS, op);
}

[[nodiscard]] inline MTL::BlendOperation BlendOp(IR::BlendOp op) {
    static constexpr std::array OPERATIONS{
        MTL::BlendOperationAdd, MTL::BlendOperationSubtract, MTL::BlendOperationReverseSubtract,
        MTL::BlendOperationMin, MTL::BlendOperationMax,
    };
    return FromTable<IR::BlendOp::Max>(OPERATIONS, op);
}

[[nodiscard]] inline MTL::BlendFactor BlendFactor(IR::BlendFactor factor) {
    static constexpr std::array FACTORS{
        MTL::BlendFactorZero,
        MTL::BlendFactorOne,
        MTL::BlendFactorSourceColor,
        MTL::BlendFactorOneMinusSourceColor,
        MTL::BlendFactorSourceAlpha,
        MTL::BlendFactorOneMinusSourceAlpha,
        MTL::BlendFactorDestinationAlpha,
        MTL::BlendFactorOneMinusDestinationAlpha,
        MTL::BlendFactorDestinationColor,
        MTL::BlendFactorOneMinusDestinationColor,
        MTL::BlendFactorSourceAlphaSaturated,
        MTL::BlendFactorSource1Color,
        MTL::BlendFactorOneMinusSource1Color,
        MTL::BlendFactorSource1Alpha,
        MTL::BlendFactorOneMinusSource1Alpha,
        MTL::BlendFactorBlendColor,
        MTL::BlendFactorOneMinusBlendColor,
        MTL::BlendFactorBlendAlpha,
        MTL::BlendFactorOneMinusBlendAlpha,
    };
    return FromTable<IR::BlendFactor::OneMinusConstantAlpha>(FACTORS, factor);
}

/// Metal cannot cull both faces: the pipeline discards everything then
[[nodiscard]] inline MTL::CullMode CullMode(const IR::RasterBlock& raster) {
    if (raster.cull_enable == 0) {
        return MTL::CullModeNone;
    }
    switch (raster.cull_face) {
    case IR::CullFace::Front:
        return MTL::CullModeFront;
    case IR::CullFace::Back:
        return MTL::CullModeBack;
    case IR::CullFace::FrontAndBack:
        break;
    }
    return MTL::CullModeNone;
}

[[nodiscard]] inline MTL::Winding FrontFace(IR::FrontFace face) {
    return face == IR::FrontFace::Clockwise ? MTL::WindingClockwise
                                            : MTL::WindingCounterClockwise;
}

[[nodiscard]] inline MTL::ColorWriteMask ColorMask(const IR::BlendBlock::Target& target) {
    const auto component = [&target](uint32_t bit, MTL::ColorWriteMask mask) -> MTL::ColorWriteMask {
        return (target.write_mask >> bit & 1) != 0 ? mask : MTL::ColorWriteMaskNone;
    };
    return component(0, MTL::ColorWriteMaskRed) | component(1, MTL::ColorWriteMaskGreen) |
           component(2, MTL::ColorWriteMaskBlue) | component(3, MTL::ColorWriteMaskAlpha);
}

/// Returns MTL::VertexFormatInvalid for combinations Metal cannot express.
[[nodiscard]] MTL::VertexFormat VertexFormat(IR::VertexLayout layout, IR::VertexNumeric numeric,
                                             bool bgra);

/// Size in bytes of a single element of @p format, or 0 if it is not one of the
/// formats VertexFormat() can produce. Metal validates an attribute against its
/// layout's stride, so the declared stride must cover offset + element size.
[[nodiscard]] uint32_t VertexFormatSize(MTL::VertexFormat format);

[[nodiscard]] MTL::PrimitiveType PrimitiveTopology(IR::Topology topology);

/// What the pipeline declares for a topology. The index pass turns the ones Metal does not have
/// into lists of the same class.
[[nodiscard]] MTL::PrimitiveTopologyClass TopologyClass(IR::Topology topology);

} // namespace IrToMTL

} // namespace Metal
