// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "common/bit_field.h"
#include <cstdint>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/transform_feedback.h"

namespace Vulkan {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

struct DynamicFeatures {
    bool has_extended_dynamic_state;
    bool has_extended_dynamic_state_2;
    bool has_extended_dynamic_state_2_extra;
    bool has_extended_dynamic_state_3_blend;
    bool has_extended_dynamic_state_3_enables;
    bool has_dynamic_vertex_input;
    bool has_vertex_stride_workaround;
};

struct FixedPipelineState {
    static uint32_t PackComparisonOp(Maxwell::ComparisonOp op) noexcept;

    /// Single-sample targets cannot represent the 2x2 alpha-to-coverage dither: the fragment
    /// shader emulates it and host alpha-to-coverage is disabled.
    bool EmulatesAlphaToCoverageDither() const noexcept {
        return alpha_to_coverage_enabled != 0 && alpha_to_coverage_dither != 0 &&
               msaa_mode == Tegra::Texture::MsaaMode::Msaa1x1;
    }
    static Maxwell::ComparisonOp UnpackComparisonOp(uint32_t packed) noexcept;

    static uint32_t PackStencilOp(Maxwell::StencilOp::Op op) noexcept;
    static Maxwell::StencilOp::Op UnpackStencilOp(uint32_t packed) noexcept;

    static uint32_t PackCullFace(Maxwell::CullFace cull) noexcept;
    static Maxwell::CullFace UnpackCullFace(uint32_t packed) noexcept;

    static uint32_t PackFrontFace(Maxwell::FrontFace face) noexcept;
    static Maxwell::FrontFace UnpackFrontFace(uint32_t packed) noexcept;

    static uint32_t PackPolygonMode(Maxwell::PolygonMode mode) noexcept;
    static Maxwell::PolygonMode UnpackPolygonMode(uint32_t packed) noexcept;

    static uint32_t PackLogicOp(Maxwell::LogicOp::Op op) noexcept;
    static Maxwell::LogicOp::Op UnpackLogicOp(uint32_t packed) noexcept;

    static uint32_t PackBlendEquation(Maxwell::Blend::Equation equation) noexcept;
    static Maxwell::Blend::Equation UnpackBlendEquation(uint32_t packed) noexcept;

    static bool UsesDualSourceBlend(const Maxwell& regs) noexcept;

    static uint32_t PackBlendFactor(Maxwell::Blend::Factor factor) noexcept;
    static Maxwell::Blend::Factor UnpackBlendFactor(uint32_t packed) noexcept;

    struct BlendingAttachment {
        union {
            uint32_t raw;
            BitField<0, 1, uint32_t> mask_r;
            BitField<1, 1, uint32_t> mask_g;
            BitField<2, 1, uint32_t> mask_b;
            BitField<3, 1, uint32_t> mask_a;
            BitField<4, 3, uint32_t> equation_rgb;
            BitField<7, 3, uint32_t> equation_a;
            BitField<10, 5, uint32_t> factor_source_rgb;
            BitField<15, 5, uint32_t> factor_dest_rgb;
            BitField<20, 5, uint32_t> factor_source_a;
            BitField<25, 5, uint32_t> factor_dest_a;
            BitField<30, 1, uint32_t> enable;
        };

        void Refresh(const Maxwell& regs, size_t index);

        std::array<bool, 4> Mask() const noexcept {
            return {mask_r != 0, mask_g != 0, mask_b != 0, mask_a != 0};
        }

        Maxwell::Blend::Equation EquationRGB() const noexcept {
            return UnpackBlendEquation(equation_rgb.Value());
        }

        Maxwell::Blend::Equation EquationAlpha() const noexcept {
            return UnpackBlendEquation(equation_a.Value());
        }

        Maxwell::Blend::Factor SourceRGBFactor() const noexcept {
            return UnpackBlendFactor(factor_source_rgb.Value());
        }

        Maxwell::Blend::Factor DestRGBFactor() const noexcept {
            return UnpackBlendFactor(factor_dest_rgb.Value());
        }

        Maxwell::Blend::Factor SourceAlphaFactor() const noexcept {
            return UnpackBlendFactor(factor_source_a.Value());
        }

        Maxwell::Blend::Factor DestAlphaFactor() const noexcept {
            return UnpackBlendFactor(factor_dest_a.Value());
        }
    };

    union VertexAttribute {
        uint32_t raw;
        BitField<0, 1, uint32_t> enabled;
        BitField<1, 5, uint32_t> buffer;
        BitField<6, 14, uint32_t> offset;
        BitField<20, 3, uint32_t> type;
        BitField<23, 6, uint32_t> size;
        BitField<29, 1, uint32_t> bgra;

        Maxwell::VertexAttribute::Type Type() const noexcept {
            return static_cast<Maxwell::VertexAttribute::Type>(type.Value());
        }

        Maxwell::VertexAttribute::Size Size() const noexcept {
            return static_cast<Maxwell::VertexAttribute::Size>(size.Value());
        }
    };

    template <size_t Position>
    union StencilFace {
        BitField<Position + 0, 3, uint32_t> action_stencil_fail;
        BitField<Position + 3, 3, uint32_t> action_depth_fail;
        BitField<Position + 6, 3, uint32_t> action_depth_pass;
        BitField<Position + 9, 3, uint32_t> test_func;

        Maxwell::StencilOp::Op ActionStencilFail() const noexcept {
            return UnpackStencilOp(action_stencil_fail);
        }

        Maxwell::StencilOp::Op ActionDepthFail() const noexcept {
            return UnpackStencilOp(action_depth_fail);
        }

        Maxwell::StencilOp::Op ActionDepthPass() const noexcept {
            return UnpackStencilOp(action_depth_pass);
        }

        Maxwell::ComparisonOp TestFunc() const noexcept {
            return UnpackComparisonOp(test_func);
        }
    };

    struct DynamicState {
        union {
            uint32_t raw1;
            BitField<0, 2, uint32_t> cull_face;
            BitField<2, 1, uint32_t> cull_enable;
            BitField<3, 1, uint32_t> primitive_restart_enable;
            BitField<4, 1, uint32_t> depth_bias_enable;
            BitField<5, 1, uint32_t> rasterize_enable;
            BitField<6, 4, uint32_t> logic_op;
            BitField<10, 1, uint32_t> logic_op_enable;
            BitField<11, 1, uint32_t> depth_clamp_disabled;
        };
        union {
            uint32_t raw2;
            StencilFace<0> front;
            StencilFace<12> back;
            BitField<24, 1, uint32_t> stencil_enable;
            BitField<25, 1, uint32_t> depth_write_enable;
            BitField<26, 1, uint32_t> depth_bounds_enable;
            BitField<27, 1, uint32_t> depth_test_enable;
            BitField<28, 1, uint32_t> front_face;
            BitField<29, 3, uint32_t> depth_test_func;
        };

        void Refresh(const Maxwell& regs);
        void Refresh2(const Maxwell& regs, Maxwell::PrimitiveTopology topology,
                      bool base_features_supported);
        void Refresh3(const Maxwell& regs);

        Maxwell::ComparisonOp DepthTestFunc() const noexcept {
            return UnpackComparisonOp(depth_test_func);
        }

        Maxwell::CullFace CullFace() const noexcept {
            return UnpackCullFace(cull_face.Value());
        }

        Maxwell::FrontFace FrontFace() const noexcept {
            return UnpackFrontFace(front_face.Value());
        }
    };

    union {
        uint32_t raw1;
        BitField<0, 1, uint32_t> extended_dynamic_state;
        BitField<1, 1, uint32_t> extended_dynamic_state_2;
        BitField<2, 1, uint32_t> extended_dynamic_state_2_extra;
        BitField<3, 1, uint32_t> extended_dynamic_state_3_blend;
        BitField<4, 1, uint32_t> extended_dynamic_state_3_enables;
        BitField<5, 1, uint32_t> dynamic_vertex_input;
        BitField<6, 1, uint32_t> xfb_enabled;
        BitField<7, 1, uint32_t> ndc_minus_one_to_one;
        BitField<8, 2, uint32_t> polygon_mode;
        BitField<10, 2, uint32_t> tessellation_primitive;
        BitField<12, 2, uint32_t> tessellation_spacing;
        BitField<14, 1, uint32_t> tessellation_clockwise;
        BitField<15, 5, uint32_t> patch_control_points_minus_one;

        BitField<24, 4, Maxwell::PrimitiveTopology> topology;
        BitField<28, 4, Tegra::Texture::MsaaMode> msaa_mode;
    };
    union {
        uint32_t raw2;
        BitField<0, 1, uint32_t> dual_source_blend;
        BitField<1, 3, uint32_t> alpha_test_func;
        BitField<4, 1, uint32_t> early_z;
        BitField<5, 1, uint32_t> depth_enabled;
        BitField<6, 5, uint32_t> depth_format;
        BitField<11, 1, uint32_t> y_negate;
        BitField<12, 1, uint32_t> provoking_vertex_last;
        BitField<13, 1, uint32_t> conservative_raster_enable;
        BitField<14, 1, uint32_t> smooth_lines;
        BitField<15, 1, uint32_t> alpha_to_coverage_enabled;
        BitField<16, 1, uint32_t> alpha_to_one_enabled;
        BitField<17, 3, Tegra::Engines::Maxwell3D::EngineHint> app_stage;
        BitField<20, 1, uint32_t> vertex_stride_workaround;
        BitField<21, 1, uint32_t> alpha_to_coverage_dither;
        BitField<22, 1, uint32_t> tir_resolve_color;
    };
    std::array<uint8_t, Maxwell::NumRenderTargets> color_formats;

    uint32_t alpha_test_ref;
    uint32_t point_size;
    std::array<uint16_t, Maxwell::NumViewports> viewport_swizzles;
    union {
        uint64_t attribute_types; // Used with VK_EXT_vertex_input_dynamic_state
        uint64_t enabled_divisors;
    };

    DynamicState dynamic_state;
    std::array<BlendingAttachment, Maxwell::NumRenderTargets> attachments;
    std::array<VertexAttribute, Maxwell::NumVertexAttributes> attributes;
    std::array<uint32_t, Maxwell::NumVertexArrays> binding_divisors;
    // Vertex stride is a 12 bits value, we have 4 bits to spare per element
    std::array<uint16_t, Maxwell::NumVertexArrays> vertex_strides;

    VideoCommon::TransformFeedbackState xfb_state;

    // Values and dirty-bit transitions can be evaluated without mutating a GPU engine.
    struct RefreshFlags {
        bool vertex_input;
        bool viewport_swizzles;
        bool blending;
        bool blend_enable;
    };

    void RefreshFromRegisters(const Maxwell& regs, Maxwell::PrimitiveTopology topology,
                              Tegra::Engines::Maxwell3D::EngineHint hint, const DynamicFeatures& features,
                              RefreshFlags& dirty);

    /// Same key as RefreshFromRegisters, from the blocks of a draw. The numbers it holds are
    /// the ones pipeline caches on disk have.
    void RefreshFromBlocks(const VideoCommon::IR::DrawBlocks& blocks,
                           const DynamicFeatures& features, RefreshFlags& dirty);

    void Refresh(Tegra::Engines::Maxwell3D& maxwell3d, const VideoCommon::IR::DrawBlocks& blocks,
                 const DynamicFeatures& features);

    // No depth attachment is created while depth is disabled. Its stale format must
    // not distinguish otherwise identical local pipelines, including legacy records.
    void NormalizeInactiveFields() noexcept {
        if (depth_enabled == 0) {
            depth_format.Assign(0);
        }
        const uint32_t func = alpha_test_func.Value();
        if (func == PackComparisonOp(Maxwell::ComparisonOp::Never_GL) ||
            func == PackComparisonOp(Maxwell::ComparisonOp::Always_GL)) {
            // Never/Always do not consume the reference. Ignore animated values
            // so they cannot split Vulkan pipelines or NXShader recipes.
            alpha_test_ref = 0;
        }
    }

    size_t Hash() const noexcept;

    bool operator==(const FixedPipelineState& rhs) const noexcept;

    bool operator!=(const FixedPipelineState& rhs) const noexcept {
        return !operator==(rhs);
    }

    size_t Size() const noexcept {
        if (xfb_enabled) {
            // When transform feedback is enabled, use the whole struct
            return sizeof(*this);
        }
        if (dynamic_vertex_input && extended_dynamic_state_3_blend) {
            // Exclude dynamic state and attributes
            return offsetof(FixedPipelineState, dynamic_state);
        }
        if (dynamic_vertex_input) {
            // Exclude dynamic state
            return offsetof(FixedPipelineState, attributes);
        }
        if (extended_dynamic_state && !vertex_stride_workaround) {
            // Exclude dynamic state
            return offsetof(FixedPipelineState, vertex_strides);
        }
        // Default
        return offsetof(FixedPipelineState, xfb_state);
    }

    /// Clears what cannot change a draw but is left over from earlier ones, so draws that differ
    /// only there share a pipeline: the attributes the vertex shader does not declare (they compile
    /// as disabled inputs), with static vertex input the streams no remaining attribute reads, and
    /// the write masks and blending of render targets without a format.
    /// type_mask has both type bits of each declared attribute set (VideoCommon::DeclaredInputTypeMask).
    void MaskUnusedState(uint64_t type_mask) noexcept;

    /// What Refresh keeps from draw to draw and MaskUnusedState may clear.
    struct MaskedFields {
        uint64_t attribute_types{};
        std::array<BlendingAttachment, Maxwell::NumRenderTargets> attachments{};
        std::array<VertexAttribute, Maxwell::NumVertexAttributes> attributes{};
        std::array<uint32_t, Maxwell::NumVertexArrays> binding_divisors{};
    };

    /// Refresh only updates what changed, so the previous draw's mask comes off first.
    void RestoreMaskedFields(const MaskedFields& fields) noexcept;
    void SaveMaskedFields(MaskedFields& fields) const noexcept;

    uint32_t DynamicAttributeType(size_t index) const noexcept {
        return (attribute_types >> (index * 2)) & 0b11;
    }
};
static_assert(std::has_unique_object_representations_v<FixedPipelineState>);
static_assert(std::is_trivially_copyable_v<FixedPipelineState>);
static_assert(std::is_trivially_constructible_v<FixedPipelineState>);

// Prototype of the guest state needed by every current fixed-state projection.
// `complete` always uses the all-static guest representation, with no host flags.
// This is an in-memory model, NOT a serialized C++ struct or a frozen public V2 ABI.
struct GuestPipelineState {
    static constexpr size_t WordCount = 278;
    FixedPipelineState complete{};
    uint32_t enabled_vertex_streams{};

    static GuestPipelineState Capture(const Maxwell& regs, Maxwell::PrimitiveTopology topology,
                                      Tegra::Engines::Maxwell3D::EngineHint hint);
    /// The same from the blocks of a draw
    static GuestPipelineState Capture(const VideoCommon::IR::DrawBlocks& blocks);
    /// Follows the blocks of the next draw, which differ from the last ones in these groups
    void Refresh(const VideoCommon::IR::DrawBlocks& blocks, VideoCommon::IR::GroupMask changes);
    [[nodiscard]] FixedPipelineState Project(const DynamicFeatures& features) const;
    // Field-wise words; no pointers, addresses, padding or shader instructions.
    [[nodiscard]] std::vector<uint32_t> Words() const;
    void WriteWords(std::span<uint32_t, WordCount> words) const;
    [[nodiscard]] static std::optional<GuestPipelineState> FromWords(std::span<const uint32_t> words);
};

} // namespace Vulkan

namespace std {

template <>
struct hash<Vulkan::FixedPipelineState> {
    size_t operator()(const Vulkan::FixedPipelineState& k) const noexcept {
        return k.Hash();
    }
};

} // namespace std
