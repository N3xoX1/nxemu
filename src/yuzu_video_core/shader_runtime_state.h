// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Guest state that the shader compiler has to know, the same for every host

#include <optional>

#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_shader_recompiler/vtg_as_compute.h"
#include "yuzu_video_core/ir/graphics_state.h"

namespace Shader::IR {
struct Program;
}

namespace VideoCommon {


[[nodiscard]] Shader::CompareFunction ToCompareFunction(VideoCommon::IR::CompareOp comparison);

/// What one geometry shader invocation reads
[[nodiscard]] Shader::InputTopology ToInputTopology(VideoCommon::IR::Topology topology);

/// Null for patches, which the stages run as compute do not take
[[nodiscard]] std::optional<Shader::VtgTopology> ToVtgTopology(VideoCommon::IR::Topology topology);

[[nodiscard]] Shader::TessPrimitive ToTessPrimitive(VideoCommon::IR::TessPrimitive domain);
[[nodiscard]] Shader::TessSpacing ToTessSpacing(VideoCommon::IR::TessSpacing spacing);

/// What the stage before left for this one to read. Without one, everything may be there.
void SetPreviousStage(Shader::RuntimeInfo& info, const Shader::IR::Program* previous_program);

/// The color attachments the host lets a fragment shader read at its own pixel. Without any, its
/// pixel local texture reads stay texture reads.
void SetInputAttachments(Shader::IR::Program& program, uint32_t mask);

} // namespace VideoCommon
