// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Guest programs to the IR of the shader compiler, the same for every host. With
// shader_memory_writes.h, the only place that knows the instruction set of the guest GPU: another
// one gets its front end here.

#include <array>
#include <optional>

#include <cstdint>
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/attribute.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon {

struct ShaderPools {
    void ReleaseContents() {
        flow_block.ReleaseContents();
        block.ReleaseContents();
        inst.ReleaseContents();
    }

    Shader::ObjectPool<Shader::IR::Inst> inst{8192};
    Shader::ObjectPool<Shader::IR::Block> block{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block{32};
};

/// The programs of a draw, by IR::ProgramSlot
using GraphicsPrograms =
    std::array<Shader::IR::Program, VideoCommon::IR::MaxPrograms>;

/// Reads the code of a program without translating it: the environment then knows its size. Throws
/// what the translation would.
/// @param start Offset of the first instruction, after the header of a graphics program
void ReadProgramCode(ShaderPools& pools, Shader::Environment& env, uint32_t start,
                     bool exits_to_next = false);

/// One graphics program
[[nodiscard]] Shader::IR::Program TranslateStage(ShaderPools& pools, Shader::Environment& env,
                                                 const Shader::HostTranslateInfo& host_info,
                                                 bool is_vertex_a = false);

[[nodiscard]] Shader::IR::Program TranslateCompute(ShaderPools& pools, Shader::Environment& env,
                                                   const Shader::HostTranslateInfo& host_info);

// These work on the IR of the shader compiler, whatever the program came from
using Shader::Maxwell::ConvertLegacyToGeneric;
using Shader::Maxwell::GenerateGeometryPassthrough;
using Shader::Maxwell::GenerateVtgPassthroughVertex;

/// Translates one program of a draw into programs[index]. Vertex B takes in the vertex A program
/// translated before it.
void TranslateGraphicsProgram(ShaderPools& pools, Shader::Environment& env,
                              const Shader::HostTranslateInfo& host_info,
                              GraphicsPrograms& programs, size_t index, bool uses_vertex_a);

/// Without host geometry shaders, a geometry shader that only selects the layer of the triangle it
/// forwards is folded into the vertex shader. Returns the attribute the layer comes from, or
/// nothing when this draw has no such geometry shader.
[[nodiscard]] std::optional<Shader::IR::Attribute> FoldLayerGeometry(
    GraphicsPrograms& programs,
    const std::array<uint64_t, VideoCommon::IR::MaxPrograms>& unique_hashes,
    VideoCommon::IR::Topology topology);

} // namespace VideoCommon
