// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The pipeline key from the registers of a Maxwell GPU. Draws take it from the GPU IR
// (FixedPipelineState::RefreshFromBlocks): only recorded registers and the checks need this.

#include <cstdint>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/guest_pipeline_state.h"

namespace VideoCommon {

/// Same key as FixedPipelineState::RefreshFromBlocks
void RefreshFromRegisters(FixedPipelineState& state, const Tegra::Engines::Maxwell3D::Regs& regs,
                          IR::Topology topology, IR::DrawParameterSource source,
                          const DynamicFeatures& features, FixedPipelineState::RefreshFlags& dirty);

[[nodiscard]] GuestPipelineState CaptureRegisters(const Tegra::Engines::Maxwell3D::Regs& regs,
                                                  IR::Topology topology,
                                                  IR::DrawParameterSource source);

/// Between the values of the registers and the numbers in a key, which are the ones of the GPU IR
namespace RegisterNumbers {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

uint32_t PackComparisonOp(Maxwell::ComparisonOp op) noexcept;
Maxwell::ComparisonOp UnpackComparisonOp(uint32_t packed) noexcept;
uint32_t PackStencilOp(Maxwell::StencilOp::Op op) noexcept;
Maxwell::StencilOp::Op UnpackStencilOp(uint32_t packed) noexcept;
uint32_t PackCullFace(Maxwell::CullFace cull) noexcept;
Maxwell::CullFace UnpackCullFace(uint32_t packed) noexcept;
uint32_t PackFrontFace(Maxwell::FrontFace face) noexcept;
Maxwell::FrontFace UnpackFrontFace(uint32_t packed) noexcept;
uint32_t PackPolygonMode(Maxwell::PolygonMode mode) noexcept;
Maxwell::PolygonMode UnpackPolygonMode(uint32_t packed) noexcept;
uint32_t PackLogicOp(Maxwell::LogicOp::Op op) noexcept;
Maxwell::LogicOp::Op UnpackLogicOp(uint32_t packed) noexcept;
uint32_t PackBlendEquation(Maxwell::Blend::Equation equation) noexcept;
Maxwell::Blend::Equation UnpackBlendEquation(uint32_t packed) noexcept;
uint32_t PackBlendFactor(Maxwell::Blend::Factor factor) noexcept;
Maxwell::Blend::Factor UnpackBlendFactor(uint32_t packed) noexcept;

[[nodiscard]] bool UsesDualSourceBlend(const Maxwell& regs) noexcept;

} // namespace RegisterNumbers

} // namespace VideoCommon
