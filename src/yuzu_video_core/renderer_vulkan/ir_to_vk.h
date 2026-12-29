// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
class Device;
}

namespace Vulkan::IrToVK {

namespace IR = VideoCommon::IR;

template <auto Ir, auto Host>
inline constexpr bool SameNumber = static_cast<int>(Ir) == static_cast<int>(Host);

inline VkCompareOp CompareOp(IR::CompareOp op) {
    static_assert(SameNumber<IR::CompareOp::Never, VK_COMPARE_OP_NEVER> &&
                  SameNumber<IR::CompareOp::Less, VK_COMPARE_OP_LESS> &&
                  SameNumber<IR::CompareOp::Equal, VK_COMPARE_OP_EQUAL> &&
                  SameNumber<IR::CompareOp::LessEqual, VK_COMPARE_OP_LESS_OR_EQUAL> &&
                  SameNumber<IR::CompareOp::Greater, VK_COMPARE_OP_GREATER> &&
                  SameNumber<IR::CompareOp::NotEqual, VK_COMPARE_OP_NOT_EQUAL> &&
                  SameNumber<IR::CompareOp::GreaterEqual, VK_COMPARE_OP_GREATER_OR_EQUAL> &&
                  SameNumber<IR::CompareOp::Always, VK_COMPARE_OP_ALWAYS>);
    return static_cast<VkCompareOp>(op);
}

inline VkStencilOp StencilOp(IR::StencilOp op) {
    static_assert(SameNumber<IR::StencilOp::Keep, VK_STENCIL_OP_KEEP> &&
                  SameNumber<IR::StencilOp::Zero, VK_STENCIL_OP_ZERO> &&
                  SameNumber<IR::StencilOp::Replace, VK_STENCIL_OP_REPLACE> &&
                  SameNumber<IR::StencilOp::IncrementClamp, VK_STENCIL_OP_INCREMENT_AND_CLAMP> &&
                  SameNumber<IR::StencilOp::DecrementClamp, VK_STENCIL_OP_DECREMENT_AND_CLAMP> &&
                  SameNumber<IR::StencilOp::Invert, VK_STENCIL_OP_INVERT> &&
                  SameNumber<IR::StencilOp::IncrementWrap, VK_STENCIL_OP_INCREMENT_AND_WRAP> &&
                  SameNumber<IR::StencilOp::DecrementWrap, VK_STENCIL_OP_DECREMENT_AND_WRAP>);
    return static_cast<VkStencilOp>(op);
}

inline VkBlendOp BlendOp(IR::BlendOp op) {
    static_assert(SameNumber<IR::BlendOp::Add, VK_BLEND_OP_ADD> &&
                  SameNumber<IR::BlendOp::Subtract, VK_BLEND_OP_SUBTRACT> &&
                  SameNumber<IR::BlendOp::ReverseSubtract, VK_BLEND_OP_REVERSE_SUBTRACT> &&
                  SameNumber<IR::BlendOp::Min, VK_BLEND_OP_MIN> &&
                  SameNumber<IR::BlendOp::Max, VK_BLEND_OP_MAX>);
    return static_cast<VkBlendOp>(op);
}

inline VkBlendFactor BlendFactor(IR::BlendFactor factor) {
    static constexpr std::array FACTORS{
        VK_BLEND_FACTOR_ZERO,
        VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_SRC1_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        VK_BLEND_FACTOR_SRC1_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
        VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
    };
    static_assert(FACTORS.size() ==
                  static_cast<std::size_t>(IR::BlendFactor::OneMinusConstantAlpha) + 1);
    return FACTORS[static_cast<std::size_t>(factor)];
}

inline VkLogicOp LogicOp(IR::LogicOp op) {
    static_assert(SameNumber<IR::LogicOp::Clear, VK_LOGIC_OP_CLEAR> &&
                  SameNumber<IR::LogicOp::And, VK_LOGIC_OP_AND> &&
                  SameNumber<IR::LogicOp::AndReverse, VK_LOGIC_OP_AND_REVERSE> &&
                  SameNumber<IR::LogicOp::Copy, VK_LOGIC_OP_COPY> &&
                  SameNumber<IR::LogicOp::AndInverted, VK_LOGIC_OP_AND_INVERTED> &&
                  SameNumber<IR::LogicOp::NoOp, VK_LOGIC_OP_NO_OP> &&
                  SameNumber<IR::LogicOp::Xor, VK_LOGIC_OP_XOR> &&
                  SameNumber<IR::LogicOp::Or, VK_LOGIC_OP_OR> &&
                  SameNumber<IR::LogicOp::Nor, VK_LOGIC_OP_NOR> &&
                  SameNumber<IR::LogicOp::Equivalent, VK_LOGIC_OP_EQUIVALENT> &&
                  SameNumber<IR::LogicOp::Invert, VK_LOGIC_OP_INVERT> &&
                  SameNumber<IR::LogicOp::OrReverse, VK_LOGIC_OP_OR_REVERSE> &&
                  SameNumber<IR::LogicOp::CopyInverted, VK_LOGIC_OP_COPY_INVERTED> &&
                  SameNumber<IR::LogicOp::OrInverted, VK_LOGIC_OP_OR_INVERTED> &&
                  SameNumber<IR::LogicOp::Nand, VK_LOGIC_OP_NAND> &&
                  SameNumber<IR::LogicOp::Set, VK_LOGIC_OP_SET>);
    return static_cast<VkLogicOp>(op);
}

inline VkCullModeFlags CullFace(IR::CullFace face) {
    switch (face) {
    case IR::CullFace::Back:
        return VK_CULL_MODE_BACK_BIT;
    case IR::CullFace::FrontAndBack:
        return VK_CULL_MODE_FRONT_AND_BACK;
    case IR::CullFace::Front:
    default:
        return VK_CULL_MODE_FRONT_BIT;
    }
}

inline VkCullModeFlags CullMode(const IR::RasterBlock& raster) {
    if (raster.cull_enable == 0) {
        return VK_CULL_MODE_NONE;
    }
    return CullFace(raster.cull_face);
}

inline VkFrontFace FrontFace(IR::FrontFace face) {
    return face == IR::FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE
                                            : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

inline VkColorComponentFlags ColorMask(const IR::BlendBlock::Target& target) {
    static_assert(VK_COLOR_COMPONENT_R_BIT == 1 && VK_COLOR_COMPONENT_G_BIT == 2 &&
                  VK_COLOR_COMPONENT_B_BIT == 4 && VK_COLOR_COMPONENT_A_BIT == 8);
    return target.write_mask;
}

/// The primitives the host draws: quads and line loops are expanded to lists
[[nodiscard]] VkPrimitiveTopology PrimitiveTopology(IR::Topology topology);

[[nodiscard]] VkIndexType IndexFormat(IR::IndexFormat format);

[[nodiscard]] VkPolygonMode PolygonMode(IR::PolygonMode mode);

[[nodiscard]] VkViewportCoordinateSwizzleNV ViewportSwizzle(IR::ViewportSwizzle swizzle);

[[nodiscard]] VkFormat VertexFormat(const Device& device, IR::VertexNumeric type,
                                    IR::VertexLayout size, bool bgra);

/// Drops the last components that the shader does not read when the format is past the stride
[[nodiscard]] VkFormat VertexFormat(const Device& device, IR::VertexNumeric type,
                                    IR::VertexLayout size, uint32_t offset, uint32_t stride,
                                    uint32_t used_components, bool bgra);

[[nodiscard]] uint32_t VertexFormatSize(VkFormat format) noexcept;

} // namespace Vulkan::IrToVK

