// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <map>
#include <optional>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ir/attribute.h"
#include "yuzu_shader_recompiler/varying_state.h"

namespace Shader {

enum class AttributeType : uint8_t {
    Float,
    SignedInt,
    UnsignedInt,
    SignedScaled,
    UnsignedScaled,
    Disabled,
};

enum class InputTopology {
    Points,
    Lines,
    LinesAdjacency,
    Triangles,
    TrianglesAdjacency,
};

struct InputTopologyVertices {
    static uint32_t vertices(InputTopology input_topology) {
        switch (input_topology) {
        case InputTopology::Lines:
            return 2;
        case InputTopology::LinesAdjacency:
            return 4;
        case InputTopology::Triangles:
            return 3;
        case InputTopology::TrianglesAdjacency:
            return 6;
        case InputTopology::Points:
        default:
            return 1;
        }
    }
};

enum class CompareFunction {
    Never,
    Less,
    Equal,
    LessThanEqual,
    Greater,
    NotEqual,
    GreaterThanEqual,
    Always,
};

enum class TessPrimitive {
    Isolines,
    Triangles,
    Quads,
};

enum class TessSpacing {
    Equal,
    FractionalOdd,
    FractionalEven,
};

struct TransformFeedbackVarying {
    uint32_t buffer{};
    uint32_t stride{};
    uint32_t offset{};
    uint32_t components{};
};

struct RuntimeInfo {
    std::array<AttributeType, 32> generic_input_types{};
    /// Dense host locations for sparse guest vertex inputs on devices with limited slots.
    std::optional<std::array<uint32_t, 32>> vertex_input_locations;
    VaryingState previous_stage_stores;
    /// Fragment stage after a mesh program: generic inputs it writes per primitive.
    std::bitset<32> per_primitive_generics{};
    std::map<IR::Attribute, IR::Attribute> previous_stage_legacy_stores_mapping;

    bool convert_depth_mode{};
    bool force_early_z{};
    /// Quantize custom gl_FragDepth to 24-bit UNORM when the host promotes guest D24 to D32F.
    bool quantize_d24_frag_depth{};

    TessPrimitive tess_primitive{};
    TessSpacing tess_spacing{};
    bool tess_clockwise{};

    /// Generic output copied into the layer at the end of the vertex stage, standing in for an
    /// eliminated geometry shader
    std::optional<IR::Attribute> forwarded_layer_attribute;

    InputTopology input_topology{};

    std::optional<float> fixed_state_point_size;
    std::optional<CompareFunction> alpha_test_func;
    float alpha_test_reference{};
    /// Approximate single-sample alpha-to-coverage with stable host-pixel IGN coverage
    bool alpha_to_coverage_dither{};

    /// Static Y negate value
    bool y_negate{};

    /// Transform feedback state for each varying
    std::array<TransformFeedbackVarying, 256> xfb_varyings{};
    uint32_t xfb_count{0};

    // Vulkan requires fragment outputs to match the attachment scalar type.
    // Float remains the default for other backends.
    std::array<AttributeType, 8> color_output_types{};
    /// Fragment outputs bound to 8-bit normalized color attachments.
    std::array<bool, 8> color_output_unorm8{};

    /// Whether fragment outputs 0 and 1 are the primary and secondary sources for attachment 0.
    bool dual_source_blend{};
};

} // namespace Shader
