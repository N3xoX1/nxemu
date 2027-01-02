// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "yuzu_shader_recompiler/frontend/ir/attribute.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/vtg_as_compute.h"

namespace Shader {
struct HostTranslateInfo;
}

namespace Shader::Optimization {

void CollectShaderInfoPass(Environment& env, IR::Program& program);
void ConditionalBarrierPass(IR::Program& program);
void ConstantPropagationPass(Environment& env, IR::Program& program);
void DeadCodeEliminationPass(IR::Program& program);
void GlobalMemoryToStorageBufferPass(IR::Program& program, const HostTranslateInfo& host_info);
void IdentityRemovalPass(IR::Program& program);
void LowerFp64ToFp32(IR::Program& program);
void LowerFp16ToFp32(IR::Program& program);
void LowerInt64ToInt32(IR::Program& program);
void RescalingPass(IR::Program& program);
void SsaCsePass(IR::Program& program);
void SsaRewritePass(IR::Program& program);
void PositionPass(Environment& env, IR::Program& program);
void TexturePass(Environment& env, IR::Program& program, const HostTranslateInfo& host_info);
// SPIR-V only: compact oversized compute shared memory when every live access fits XYZ.
// Preserves valid guest accesses; does not prove or repair guest out-of-bounds addresses.
// On failure the program is unchanged. Run after optimization and before SPIR-V emission.
[[nodiscard]] bool TryPackSharedMemory16To12(IR::Program& program, uint32_t max_shared_memory);
// Returns the input attribute a geometry shader copies into the layer when all it does is
// forward its input triangle unchanged and select the layer, so the previous stage can do it.
[[nodiscard]] std::optional<IR::Attribute> FindForwardedLayerAttribute(const IR::Program& program,
                                                                       uint32_t input_vertices);
// Turns a vertex shader into a compute shader pulling its attributes from the vertex buffers and
// writing its outputs to a storage buffer. On failure the program is unchanged.
[[nodiscard]] bool VtgVertexToCompute(ObjectPool<IR::Inst>& inst_pool,
                                      ObjectPool<IR::Block>& block_pool, IR::Program& program,
                                      const VtgVertexInputs& inputs,
                                      const VtgVaryingLayout& layout, VtgVertexBindings& bindings);
// Turns a vertex shader into a compute shader writing the outputs transform feedback captures
// to its buffers, one invocation per captured vertex. On failure the program is unchanged.
[[nodiscard]] bool VtgVertexToTransformFeedback(ObjectPool<IR::Inst>& inst_pool,
                                                ObjectPool<IR::Block>& block_pool,
                                                IR::Program& program, const VtgVertexInputs& inputs,
                                                const VtgTransformFeedback& xfb,
                                                VtgVertexBindings& bindings);
// Turns a geometry shader into a compute shader reading the outputs of the vertex stage and
// writing its vertices and a strip index buffer. On failure the program is unchanged.
[[nodiscard]] bool VtgGeometryToCompute(ObjectPool<IR::Inst>& inst_pool,
                                        ObjectPool<IR::Block>& block_pool, IR::Program& program,
                                        VtgTopology topology,
                                        uint32_t input_vertices, const VtgVaryingLayout& input_layout,
                                        const VtgVaryingLayout& output_layout,
                                        VtgGeometryBindings& bindings);
// Returns the generics a vertex stage writes as ((x + w) / 2, (w - y) / 2, z, w) of its position.
[[nodiscard]] uint32_t FindScreenPositionGenerics(const IR::Program& program);
// Marks the fragment shader textures only read at the fragment's own pixel.
// Returns true when any texture was marked.
bool FindPixelLocalTextureReads(IR::Program& program, uint32_t screen_position_generics);
void LayerPass(IR::Program& program, const HostTranslateInfo& host_info);
// Turns the stores of a tessellation control shader to its output buffer into attribute writes.
void DirectOutputWritePass(Environment& env, IR::Program& program);
void VendorWorkaroundPass(IR::Program& program);
void VerificationPass(const IR::Program& program);
/// Runs a constant propagation that was skipped because nothing reported a change since the last
/// one. Returns whether it changed the program, which means that a pass did not report a change.
[[nodiscard]] bool VerifySkippedConstantPropagation(Environment& env, IR::Program& program);

// Dual Vertex
void VertexATransformPass(IR::Program& program);
void VertexBTransformPass(IR::Program& program);
void JoinTextureInfo(Info& base, Info& source);
void AddNVNStorageBuffers(Info& info);
void JoinStorageInfo(Info& base, Info& source);

} // namespace Shader::Optimization
