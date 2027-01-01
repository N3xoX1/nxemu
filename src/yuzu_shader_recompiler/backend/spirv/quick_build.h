// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <spirv/unified1/spirv.hpp11>

namespace Shader::Backend::SPIRV {

/// From this many buffer checks, inlining the helpers of global memory takes most of a build.
/// Below it, a build with calls is not faster.
constexpr size_t MIN_QUICK_BUILD_CHECKS = 128;

/// A module that does the same work with calls to its helpers, where the driver would copy them
/// into every access. It builds much faster and runs slower, so it is only good until the real one
/// is built. Empty when the module has too few calls to gain from it.
[[nodiscard]] inline std::vector<uint32_t> QuickBuildModule(std::span<const uint32_t> code,
                                                            size_t num_buffers) {
    constexpr size_t header_words{5};
    std::vector<size_t> controls;
    uint32_t entry_point{};
    size_t num_calls{};
    for (size_t i = header_words; i < code.size();) {
        const size_t num_words{code[i] >> spv::WordCountShift};
        if (num_words == 0 || num_words > code.size() - i) {
            return {};
        }
        switch (static_cast<spv::Op>(code[i] & spv::OpCodeMask)) {
        case spv::Op::OpEntryPoint:
            entry_point = code[i + 2];
            break;
        case spv::Op::OpFunction:
            if (code[i + 2] != entry_point) {
                controls.push_back(i + 3);
            }
            break;
        case spv::Op::OpFunctionCall:
            ++num_calls;
            break;
        default:
            break;
        }
        i += num_words;
    }
    if (num_calls * num_buffers < MIN_QUICK_BUILD_CHECKS) {
        return {};
    }
    std::vector<uint32_t> result(code.begin(), code.end());
    for (const size_t control : controls) {
        result[control] &= ~static_cast<uint32_t>(spv::FunctionControlMask::Inline);
        result[control] |= static_cast<uint32_t>(spv::FunctionControlMask::DontInline);
    }
    return result;
}

} // namespace Shader::Backend::SPIRV
