// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

/// NVN compiles some tessellation control shaders to write their outputs straight to the output
/// buffer with STG, instead of AST. The buffer has a component of every lane, then the next
/// component. The host has no such buffer: its address reads as zero, the values below describe
/// its layout to the shader, and DirectOutputWritePass turns the stores back into attributes.
namespace Shader::DirectOutput {

constexpr uint32_t LANES{32};
/// Bytes of patch attributes in the buffer, after the first component.
constexpr uint32_t HEADER_SIZE{12};

/// Where a shader reads the two values in the internal stage buffer of its outputs.
constexpr uint32_t HEADER_SIZE_ADDRESS{0x7E};
constexpr uint32_t LANES_ADDRESS{0x7F};

} // namespace Shader::DirectOutput
