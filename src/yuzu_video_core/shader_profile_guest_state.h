// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <cstdint>
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/textures/texture.h"

// NXShader stores Switch 1 guest state as the guest itself defines it, never
// in an emulator's own layout: Maxwell 3D (class B197) register values for the
// pipeline state, texture descriptor (TIC) fields for texture queries.
namespace VideoCommon::ShaderProfile::GuestState
{
// Keys past the register file: what a draw adds to the registers.
inline constexpr uint32_t TopologyKey = 0x10000;   // Maxwell 3D primitive topology of the draw.
inline constexpr uint32_t EngineHintKey = 0x10001; // 1: the draw comes from a high-level macro.
inline constexpr uint32_t RegisterCount = 0xE00;
// Sorted by key, values never 0: a key that is absent is 0.
using Registers = std::vector<std::pair<uint32_t, uint32_t>>;
// The registers of a recipe's guest words (the in-memory 278-word state).
// nullopt when no register set gives these words back.
std::optional<Registers> FromWords(std::span<const uint32_t> words);
// The canonical guest words of a register set; nullopt for an invalid set.
std::optional<std::vector<uint32_t>> ToWords(const Registers & registers);

// What the registers of a recipe say about its draw.
struct RecordedDraw
{
    VideoCommon::IR::TargetsBlock targets{};
    VideoCommon::IR::RasterBlock raster{};
    VideoCommon::IR::DepthStencilBlock depth_stencil{};
    VideoCommon::IR::BlendBlock blend{};
    VideoCommon::IR::VertexInputBlock vertex_input{};
    VideoCommon::IR::VertexBuffersBlock vertex_buffers{};
    VideoCommon::IR::Topology topology{};
    VideoCommon::IR::DrawParameterSource parameter_source{};
    Tegra::Texture::MsaaMode samples{}; // of the framebuffer
    bool has_depth{};
    bool captures_outputs{};
};
RecordedDraw LowerRecorded(const Registers & registers);

// Texture type: TIC texture type (bits 0-3) | normalized coordinates (bit 4).
uint32_t TextureTypeCode(uint32_t shader_texture_type);
std::optional<uint32_t> ShaderTextureType(uint32_t code);
// Texture format: TIC word 0 bits 0-18 (format, then red, green, blue and
// alpha component types) | sRGB (bit 19).
std::optional<uint32_t> TextureFormatCode(uint32_t pixel_format);
std::optional<uint32_t> PixelFormat(uint32_t code);
} // namespace VideoCommon::ShaderProfile::GuestState
