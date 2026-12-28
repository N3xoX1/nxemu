// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/shader_runtime_state.h"

#include "module_common/assert_format.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"

namespace VideoCommon {

Shader::CompareFunction ToCompareFunction(Maxwell::ComparisonOp comparison) {
    switch (comparison) {
    case Maxwell::ComparisonOp::Never_D3D:
    case Maxwell::ComparisonOp::Never_GL:
        return Shader::CompareFunction::Never;
    case Maxwell::ComparisonOp::Less_D3D:
    case Maxwell::ComparisonOp::Less_GL:
        return Shader::CompareFunction::Less;
    case Maxwell::ComparisonOp::Equal_D3D:
    case Maxwell::ComparisonOp::Equal_GL:
        return Shader::CompareFunction::Equal;
    case Maxwell::ComparisonOp::LessEqual_D3D:
    case Maxwell::ComparisonOp::LessEqual_GL:
        return Shader::CompareFunction::LessThanEqual;
    case Maxwell::ComparisonOp::Greater_D3D:
    case Maxwell::ComparisonOp::Greater_GL:
        return Shader::CompareFunction::Greater;
    case Maxwell::ComparisonOp::NotEqual_D3D:
    case Maxwell::ComparisonOp::NotEqual_GL:
        return Shader::CompareFunction::NotEqual;
    case Maxwell::ComparisonOp::GreaterEqual_D3D:
    case Maxwell::ComparisonOp::GreaterEqual_GL:
        return Shader::CompareFunction::GreaterThanEqual;
    case Maxwell::ComparisonOp::Always_D3D:
    case Maxwell::ComparisonOp::Always_GL:
        return Shader::CompareFunction::Always;
    }
    UNIMPLEMENTED_MSG("Unimplemented comparison op={}", comparison);
    return Shader::CompareFunction::Always;
}

Shader::InputTopology ToInputTopology(Maxwell::PrimitiveTopology topology) {
    switch (topology) {
    case Maxwell::PrimitiveTopology::Points:
        return Shader::InputTopology::Points;
    case Maxwell::PrimitiveTopology::Lines:
    case Maxwell::PrimitiveTopology::LineLoop:
    case Maxwell::PrimitiveTopology::LineStrip:
        return Shader::InputTopology::Lines;
    case Maxwell::PrimitiveTopology::Triangles:
    case Maxwell::PrimitiveTopology::TriangleStrip:
    case Maxwell::PrimitiveTopology::TriangleFan:
    case Maxwell::PrimitiveTopology::Quads:
    case Maxwell::PrimitiveTopology::QuadStrip:
    case Maxwell::PrimitiveTopology::Polygon:
    case Maxwell::PrimitiveTopology::Patches:
        return Shader::InputTopology::Triangles;
    case Maxwell::PrimitiveTopology::LinesAdjacency:
    case Maxwell::PrimitiveTopology::LineStripAdjacency:
        return Shader::InputTopology::LinesAdjacency;
    case Maxwell::PrimitiveTopology::TrianglesAdjacency:
    case Maxwell::PrimitiveTopology::TriangleStripAdjacency:
        return Shader::InputTopology::TrianglesAdjacency;
    }
    return Shader::InputTopology::Triangles;
}

std::optional<Shader::VtgTopology> ToVtgTopology(Maxwell::PrimitiveTopology topology) {
    switch (topology) {
    case Maxwell::PrimitiveTopology::Points:
        return Shader::VtgTopology::Points;
    case Maxwell::PrimitiveTopology::Lines:
        return Shader::VtgTopology::Lines;
    case Maxwell::PrimitiveTopology::LineLoop:
        return Shader::VtgTopology::LineLoop;
    case Maxwell::PrimitiveTopology::LineStrip:
        return Shader::VtgTopology::LineStrip;
    case Maxwell::PrimitiveTopology::Triangles:
        return Shader::VtgTopology::Triangles;
    case Maxwell::PrimitiveTopology::TriangleStrip:
        return Shader::VtgTopology::TriangleStrip;
    case Maxwell::PrimitiveTopology::TriangleFan:
    case Maxwell::PrimitiveTopology::Polygon:
        return Shader::VtgTopology::TriangleFan;
    case Maxwell::PrimitiveTopology::Quads:
        return Shader::VtgTopology::Quads;
    case Maxwell::PrimitiveTopology::QuadStrip:
        return Shader::VtgTopology::QuadStrip;
    case Maxwell::PrimitiveTopology::LinesAdjacency:
        return Shader::VtgTopology::LinesAdjacency;
    case Maxwell::PrimitiveTopology::LineStripAdjacency:
        return Shader::VtgTopology::LineStripAdjacency;
    case Maxwell::PrimitiveTopology::TrianglesAdjacency:
        return Shader::VtgTopology::TrianglesAdjacency;
    case Maxwell::PrimitiveTopology::TriangleStripAdjacency:
        return Shader::VtgTopology::TriangleStripAdjacency;
    case Maxwell::PrimitiveTopology::Patches:
        break;
    }
    return std::nullopt;
}

Shader::TessPrimitive ToTessPrimitive(Maxwell::Tessellation::DomainType domain) {
    switch (domain) {
    case Maxwell::Tessellation::DomainType::Isolines:
        return Shader::TessPrimitive::Isolines;
    case Maxwell::Tessellation::DomainType::Triangles:
        return Shader::TessPrimitive::Triangles;
    case Maxwell::Tessellation::DomainType::Quads:
        return Shader::TessPrimitive::Quads;
    }
    ASSERT(false);
    return Shader::TessPrimitive::Triangles;
}

Shader::TessSpacing ToTessSpacing(Maxwell::Tessellation::Spacing spacing) {
    switch (spacing) {
    case Maxwell::Tessellation::Spacing::Integer:
        return Shader::TessSpacing::Equal;
    case Maxwell::Tessellation::Spacing::FractionalOdd:
        return Shader::TessSpacing::FractionalOdd;
    case Maxwell::Tessellation::Spacing::FractionalEven:
        return Shader::TessSpacing::FractionalEven;
    }
    ASSERT(false);
    return Shader::TessSpacing::Equal;
}

void SetPreviousStage(Shader::RuntimeInfo& info, const Shader::IR::Program* previous_program) {
    if (previous_program) {
        info.previous_stage_stores = previous_program->info.stores;
        info.previous_stage_legacy_stores_mapping = previous_program->info.legacy_stores_mapping;
        if (previous_program->is_geometry_passthrough) {
            info.previous_stage_stores.mask |= previous_program->info.passthrough.mask;
        }
    } else {
        info.previous_stage_stores.mask.set();
    }
}

void SetInputAttachments(Shader::IR::Program& program, uint32_t mask) {
    program.info.input_attachment_mask = mask;
    if (mask != 0) {
        return;
    }
    for (Shader::TextureDescriptor& desc : program.info.texture_descriptors) {
        desc.pixel_local_read = Shader::PixelLocalRead::None;
    }
}

} // namespace VideoCommon
