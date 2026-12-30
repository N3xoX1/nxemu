// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/shader_runtime_state.h"

#include "module_common/assert_format.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"

namespace VideoCommon {

Shader::CompareFunction ToCompareFunction(VideoCommon::IR::CompareOp comparison) {
    switch (comparison) {
    case VideoCommon::IR::CompareOp::Never:
        return Shader::CompareFunction::Never;
    case VideoCommon::IR::CompareOp::Less:
        return Shader::CompareFunction::Less;
    case VideoCommon::IR::CompareOp::Equal:
        return Shader::CompareFunction::Equal;
    case VideoCommon::IR::CompareOp::LessEqual:
        return Shader::CompareFunction::LessThanEqual;
    case VideoCommon::IR::CompareOp::Greater:
        return Shader::CompareFunction::Greater;
    case VideoCommon::IR::CompareOp::NotEqual:
        return Shader::CompareFunction::NotEqual;
    case VideoCommon::IR::CompareOp::GreaterEqual:
        return Shader::CompareFunction::GreaterThanEqual;
    case VideoCommon::IR::CompareOp::Always:
        return Shader::CompareFunction::Always;
    }
    UNIMPLEMENTED_MSG("Unimplemented comparison op={}", comparison);
    return Shader::CompareFunction::Always;
}

Shader::InputTopology ToInputTopology(VideoCommon::IR::Topology topology) {
    switch (topology) {
    case VideoCommon::IR::Topology::Points:
        return Shader::InputTopology::Points;
    case VideoCommon::IR::Topology::Lines:
    case VideoCommon::IR::Topology::LineLoop:
    case VideoCommon::IR::Topology::LineStrip:
        return Shader::InputTopology::Lines;
    case VideoCommon::IR::Topology::Triangles:
    case VideoCommon::IR::Topology::TriangleStrip:
    case VideoCommon::IR::Topology::TriangleFan:
    case VideoCommon::IR::Topology::Quads:
    case VideoCommon::IR::Topology::QuadStrip:
    case VideoCommon::IR::Topology::Polygon:
    case VideoCommon::IR::Topology::Patches:
        return Shader::InputTopology::Triangles;
    case VideoCommon::IR::Topology::LinesAdjacency:
    case VideoCommon::IR::Topology::LineStripAdjacency:
        return Shader::InputTopology::LinesAdjacency;
    case VideoCommon::IR::Topology::TrianglesAdjacency:
    case VideoCommon::IR::Topology::TriangleStripAdjacency:
        return Shader::InputTopology::TrianglesAdjacency;
    }
    return Shader::InputTopology::Triangles;
}

std::optional<Shader::VtgTopology> ToVtgTopology(VideoCommon::IR::Topology topology) {
    switch (topology) {
    case VideoCommon::IR::Topology::Points:
        return Shader::VtgTopology::Points;
    case VideoCommon::IR::Topology::Lines:
        return Shader::VtgTopology::Lines;
    case VideoCommon::IR::Topology::LineLoop:
        return Shader::VtgTopology::LineLoop;
    case VideoCommon::IR::Topology::LineStrip:
        return Shader::VtgTopology::LineStrip;
    case VideoCommon::IR::Topology::Triangles:
        return Shader::VtgTopology::Triangles;
    case VideoCommon::IR::Topology::TriangleStrip:
        return Shader::VtgTopology::TriangleStrip;
    case VideoCommon::IR::Topology::TriangleFan:
    case VideoCommon::IR::Topology::Polygon:
        return Shader::VtgTopology::TriangleFan;
    case VideoCommon::IR::Topology::Quads:
        return Shader::VtgTopology::Quads;
    case VideoCommon::IR::Topology::QuadStrip:
        return Shader::VtgTopology::QuadStrip;
    case VideoCommon::IR::Topology::LinesAdjacency:
        return Shader::VtgTopology::LinesAdjacency;
    case VideoCommon::IR::Topology::LineStripAdjacency:
        return Shader::VtgTopology::LineStripAdjacency;
    case VideoCommon::IR::Topology::TrianglesAdjacency:
        return Shader::VtgTopology::TrianglesAdjacency;
    case VideoCommon::IR::Topology::TriangleStripAdjacency:
        return Shader::VtgTopology::TriangleStripAdjacency;
    case VideoCommon::IR::Topology::Patches:
        break;
    }
    return std::nullopt;
}

Shader::TessPrimitive ToTessPrimitive(VideoCommon::IR::TessPrimitive domain) {
    switch (domain) {
    case VideoCommon::IR::TessPrimitive::Isolines:
        return Shader::TessPrimitive::Isolines;
    case VideoCommon::IR::TessPrimitive::Triangles:
        return Shader::TessPrimitive::Triangles;
    case VideoCommon::IR::TessPrimitive::Quads:
        return Shader::TessPrimitive::Quads;
    }
    ASSERT(false);
    return Shader::TessPrimitive::Triangles;
}

Shader::TessSpacing ToTessSpacing(VideoCommon::IR::TessSpacing spacing) {
    switch (spacing) {
    case VideoCommon::IR::TessSpacing::Equal:
        return Shader::TessSpacing::Equal;
    case VideoCommon::IR::TessSpacing::FractionalOdd:
        return Shader::TessSpacing::FractionalOdd;
    case VideoCommon::IR::TessSpacing::FractionalEven:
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
