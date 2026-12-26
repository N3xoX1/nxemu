// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Shader::Backend {

struct Bindings {
    uint32_t unified{};
    uint32_t texture_table{};
    uint32_t texture_scaling_index{};
    uint32_t image_scaling_index{};
    /// Graphics pipelines reserve set zero whenever the device has a global heap.
    uint32_t descriptor_set{};
    bool bindless_textures{};
    /// Next packed slot in push constants: the stages take theirs in order
    uint32_t bindless_index{};
};

/// Binding of the sampler array in the global set, after one sampled image array per kind
constexpr uint32_t BINDLESS_SAMPLER_BINDING = 9;

/// Binding of the global image array a sampled texture of type reads (Shader::TextureType, without
/// the include). VideoCommon::Bindless::KindOf gives the same order.
template <typename TextureType>
[[nodiscard]] constexpr uint32_t BindlessImageBinding(TextureType type, bool multisample) noexcept {
    switch (type) {
    case TextureType::Color1D:
        return 0;
    case TextureType::ColorArray1D:
        return 1;
    case TextureType::ColorArray2D:
        return multisample ? 8 : 3;
    case TextureType::Color3D:
        return 4;
    case TextureType::ColorCube:
        return 5;
    case TextureType::ColorArrayCube:
        return 6;
    default:
        return multisample ? 7 : 2;
    }
}

} // namespace Shader::Backend
