// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Shader::Backend::SPIRV {

/// From this many buffer checks, inlining the helpers of global memory takes most of a build.
/// Below it, a build with calls is not faster.
constexpr size_t MIN_QUICK_BUILD_CHECKS = 128;

/// A module that does the same work with calls to its helpers of global memory, where the driver
/// would copy them into every access. It builds much faster and runs slower, so it is only good
/// until the real one is built. Empty when the module has too few calls to gain from it.
[[nodiscard]] std::vector<uint32_t> QuickBuildModule(std::span<const uint32_t> code,
                                                     size_t num_buffers);

} // namespace Shader::Backend::SPIRV
