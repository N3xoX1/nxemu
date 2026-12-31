// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <type_traits>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/surface.h"

namespace Metal {

constexpr size_t MAX_VERTEX_ATTRIBUTES = 32;
constexpr size_t MAX_VERTEX_BUFFERS = 32;
constexpr size_t MAX_COLOR_ATTACHMENTS = 8;

/// A Metal enum stored in `Storage`: metal-cpp's enums are 8 bytes wide, and the pipeline
/// key is copied, compared and hashed bytewise on every draw.
template <typename Enum, typename Storage>
struct PackedEnum {
    Storage raw{};

    constexpr PackedEnum() = default;
    constexpr PackedEnum(Enum value) noexcept : raw{static_cast<Storage>(value)} {}

    constexpr operator Enum() const noexcept {
        return static_cast<Enum>(raw);
    }

    [[nodiscard]] constexpr bool operator==(const PackedEnum&) const noexcept = default;
    [[nodiscard]] constexpr bool operator==(Enum value) const noexcept {
        return raw == static_cast<Storage>(value);
    }
};

#pragma pack(push, 1)
struct FixedPipelineState {
    /// Pipeline caches on disk hold the numbers of the Maxwell registers: 0x200 is Never, and a
    /// number under it counts from 1
    void SetAlphaTestFunc(VideoCommon::IR::CompareOp op) noexcept {
        alpha_test_func = 0x200 + static_cast<uint32_t>(op);
    }
    [[nodiscard]] VideoCommon::IR::CompareOp AlphaTestFunc() const noexcept {
        return static_cast<VideoCommon::IR::CompareOp>(
            alpha_test_func - (alpha_test_func >= 0x200 ? 0x200U : 1U));
    }

    struct VertexAttribute {
        uint32_t buffer_index{};
        uint32_t offset{};
        PackedEnum<MTL::VertexFormat, uint8_t> format{MTL::VertexFormatInvalid};

        [[nodiscard]] bool operator==(const VertexAttribute&) const noexcept = default;
    };

    struct VertexBinding {
        uint32_t stride{};
        uint32_t divisor{};
        bool instanced{};
        bool enabled{};

        [[nodiscard]] bool operator==(const VertexBinding&) const noexcept = default;
    };

    struct ColorAttachment {
        PackedEnum<MTL::PixelFormat, uint16_t> format{MTL::PixelFormatInvalid};
        PackedEnum<MTL::ColorWriteMask, uint8_t> write_mask{MTL::ColorWriteMaskAll};

        bool blend_enable{};
        PackedEnum<MTL::BlendFactor, uint8_t> src_rgb{MTL::BlendFactorOne};
        PackedEnum<MTL::BlendFactor, uint8_t> dst_rgb{MTL::BlendFactorZero};
        PackedEnum<MTL::BlendOperation, uint8_t> rgb_op{MTL::BlendOperationAdd};
        PackedEnum<MTL::BlendFactor, uint8_t> src_alpha{MTL::BlendFactorOne};
        PackedEnum<MTL::BlendFactor, uint8_t> dst_alpha{MTL::BlendFactorZero};
        PackedEnum<MTL::BlendOperation, uint8_t> alpha_op{MTL::BlendOperationAdd};

        [[nodiscard]] bool operator==(const ColorAttachment&) const noexcept = default;
    };

    std::array<VertexAttribute, MAX_VERTEX_ATTRIBUTES> attributes{};
    std::array<VertexBinding, MAX_VERTEX_BUFFERS> bindings{};
    std::array<ColorAttachment, MAX_COLOR_ATTACHMENTS> color_attachments{};

    uint32_t num_color_attachments{};
    uint32_t sample_count{1};
    uint32_t alpha_test_func{}; ///< SetAlphaTestFunc: the files of players hold this number
    uint32_t alpha_test_ref{};
    uint8_t dual_source_blend{};
    bool guest_depth_d24{};
    bool d24_frag_depth_equal{};
    bool depth_equal_readonly{};
    uint32_t point_size{};
    std::array<uint8_t, MAX_VERTEX_ATTRIBUTES> attribute_types{};
    std::array<uint8_t, MAX_COLOR_ATTACHMENTS> color_output_types{};

    PackedEnum<MTL::PrimitiveTopologyClass, uint8_t> topology_class{MTL::PrimitiveTopologyClassTriangle};
    uint8_t topology{};

    uint8_t constant_binding{};

    bool alpha_to_coverage{};
    bool alpha_to_one{};
    bool rasterizer_discard{};
    bool uses_constant_attributes{};
    bool alpha_to_coverage_dither{};
    bool y_direction_negate{};
    bool force_early_z{};
    bool ndc_minus_one_to_one{};
    bool xfb_enabled{};
    uint8_t tessellation_domain{};
    uint8_t tessellation_spacing{};
    uint8_t tessellation_clockwise{};
    uint8_t patch_control_points{};

    /// Single-sample targets cannot represent the 2x2 alpha-to-coverage dither: the
    /// fragment shader emulates it with IGN dithering and host alpha-to-coverage is off.
    [[nodiscard]] bool EmulatesAlphaToCoverageDither() const noexcept {
        return alpha_to_coverage && alpha_to_coverage_dither && sample_count <= 1;
    }

    [[nodiscard]] bool operator==(const FixedPipelineState&) const noexcept = default;

    [[nodiscard]] size_t Hash() const noexcept;
};
#pragma pack(pop)

static_assert(sizeof(FixedPipelineState) < 800,
              "Keep the pipeline key small, it is compared per draw");
static_assert(std::has_unique_object_representations_v<FixedPipelineState>,
              "FixedPipelineState must be flat so it can be hashed and compared bytewise");

struct PipelineAttachments {
    std::array<MTL::PixelFormat, MAX_COLOR_ATTACHMENTS> formats{};
    uint32_t num_color{};
    uint32_t sample_count{1};
    MTL::Texture* depth_texture{};
    bool assume_readable_depth_2d{};
};

/// The part of a draw that pipelines are made for
struct PipelineBlocks {
    const VideoCommon::IR::TargetsBlock& targets;
    const VideoCommon::IR::RasterBlock& raster;
    const VideoCommon::IR::DepthStencilBlock& depth_stencil;
    const VideoCommon::IR::BlendBlock& blend;
    const VideoCommon::IR::VertexInputBlock& vertex_input;
    const VideoCommon::IR::VertexBuffersBlock& vertex_buffers;
    VideoCommon::IR::Topology topology;
    bool captures_outputs;
    bool has_geometry_stage;
};

/// @param supports_d24s8 What Device::SupportsDepth24Stencil8 says: without it, D24 is
///                       stored as D32F
[[nodiscard]] FixedPipelineState BuildFixedPipelineState(bool supports_d24s8,
                                                         const PipelineBlocks& blocks,
                                                         const PipelineAttachments& attachments);

struct DepthStencilState {
    struct StencilFace {
        MTL::CompareFunction compare{MTL::CompareFunctionAlways};
        MTL::StencilOperation fail{MTL::StencilOperationKeep};
        MTL::StencilOperation depth_fail{MTL::StencilOperationKeep};
        MTL::StencilOperation pass{MTL::StencilOperationKeep};
        uint32_t read_mask{0xFFFFFFFF};
        uint32_t write_mask{0xFFFFFFFF};

        [[nodiscard]] bool operator==(const StencilFace&) const noexcept = default;
    };

    MTL::CompareFunction depth_compare{MTL::CompareFunctionAlways};
    bool depth_write{};
    bool stencil_enable{};
    StencilFace front{};
    StencilFace back{};

    [[nodiscard]] bool operator==(const DepthStencilState&) const noexcept = default;

    [[nodiscard]] size_t Hash() const noexcept;
};

} // namespace Metal

namespace std {

template <>
struct hash<Metal::FixedPipelineState> {
    size_t operator()(const Metal::FixedPipelineState& state) const noexcept {
        return state.Hash();
    }
};

template <>
struct hash<Metal::DepthStencilState> {
    size_t operator()(const Metal::DepthStencilState& state) const noexcept {
        return state.Hash();
    }
};

} // namespace std
