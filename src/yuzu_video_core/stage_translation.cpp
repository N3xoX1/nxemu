// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>

#include "module_common/log.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_video_core/shader_runtime_state.h"
#include "yuzu_video_core/stage_translation.h"

namespace VideoCommon {

namespace {
uint32_t StageStart(const Shader::Environment& env) {
    return static_cast<uint32_t>(env.StartAddress() + sizeof(Shader::ProgramHeader));
}
} // Anonymous namespace

void ReadProgramCode(ShaderPools& pools, Shader::Environment& env, uint32_t start,
                     bool exits_to_next) {
    Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, start, exits_to_next);
}

Shader::IR::Program TranslateStage(ShaderPools& pools, Shader::Environment& env,
                                   const Shader::HostTranslateInfo& host_info, bool is_vertex_a) {
    Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, StageStart(env), is_vertex_a);
    return Shader::Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, host_info);
}

Shader::IR::Program TranslateCompute(ShaderPools& pools, Shader::Environment& env,
                                     const Shader::HostTranslateInfo& host_info) {
    Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, env.StartAddress());
    return Shader::Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, host_info);
}

void TranslateGraphicsProgram(ShaderPools& pools, Shader::Environment& env,
                              const Shader::HostTranslateInfo& host_info,
                              GraphicsPrograms& programs, size_t index, bool uses_vertex_a) {
    Shader::IR::Program program = TranslateStage(pools, env, host_info, index == 0);
    if (uses_vertex_a && index == 1) {
        programs[index] = Shader::Maxwell::MergeDualVertexPrograms(programs[0], program, env);
    } else {
        programs[index] = std::move(program);
    }
}

std::optional<Shader::IR::Attribute> FoldLayerGeometry(
    GraphicsPrograms& programs, const std::array<uint64_t, VideoCommon::IR::MaxPrograms>& unique_hashes,
    VideoCommon::IR::Topology topology) {
    constexpr size_t vertex = static_cast<size_t>(VideoCommon::IR::ProgramSlot::VertexB);
    constexpr size_t geometry = static_cast<size_t>(VideoCommon::IR::ProgramSlot::Geometry);
    if (unique_hashes[geometry] == 0 || unique_hashes[vertex] == 0 ||
        unique_hashes[static_cast<size_t>(VideoCommon::IR::ProgramSlot::TessControl)] != 0 ||
        unique_hashes[static_cast<size_t>(VideoCommon::IR::ProgramSlot::TessEvaluation)] != 0) {
        return std::nullopt;
    }
    const uint32_t input_vertices = Shader::InputTopologyVertices::vertices(ToInputTopology(topology));
    const std::optional<Shader::IR::Attribute> layer =
        Shader::Optimization::FindForwardedLayerAttribute(programs[geometry], input_vertices);
    if (layer) {
        programs[vertex].info.stores.Set(Shader::IR::Attribute::Layer);
        LOG_INFO(HW_GPU, "Folding geometry shader {:016x} into vertex shader {:016x}",
                 unique_hashes[geometry], unique_hashes[vertex]);
    }
    return layer;
}

} // namespace VideoCommon
