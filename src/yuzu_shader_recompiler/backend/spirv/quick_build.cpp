// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include <spirv/unified1/spirv.hpp11>

#include "yuzu_shader_recompiler/backend/spirv/quick_build.h"

namespace Shader::Backend::SPIRV {

std::vector<uint32_t> QuickBuildModule(std::span<const uint32_t> code, size_t num_buffers) {
    constexpr size_t header_words{5};
    struct Helper {
        uint32_t id;
        size_t control;
    };
    std::vector<Helper> helpers;
    std::vector<uint32_t> calls;
    Helper function{};
    uint32_t address_type{};
    bool is_first_parameter{};
    for (size_t i = header_words; i < code.size();) {
        const size_t num_words{code[i] >> spv::WordCountShift};
        if (num_words == 0 || num_words > code.size() - i) {
            return {};
        }
        const auto has_words{[num_words](size_t count) { return num_words >= count; }};
        switch (static_cast<spv::Op>(code[i] & spv::OpCodeMask)) {
        case spv::Op::OpTypeInt:
            if (!has_words(4)) {
                return {};
            }
            if (code[i + 2] == 64 && code[i + 3] == 0) {
                address_type = code[i + 1];
            }
            break;
        case spv::Op::OpFunction:
            if (!has_words(5)) {
                return {};
            }
            function = {.id = code[i + 2], .control = i + 3};
            is_first_parameter = true;
            break;
        case spv::Op::OpFunctionParameter:
            if (!has_words(3)) {
                return {};
            }
            // Only the helpers of global memory take a 64-bit address, always first
            if (is_first_parameter && code[i + 1] == address_type) {
                helpers.push_back(function);
            }
            is_first_parameter = false;
            break;
        case spv::Op::OpFunctionCall:
            if (!has_words(4)) {
                return {};
            }
            calls.push_back(code[i + 3]);
            break;
        default:
            break;
        }
        i += num_words;
    }
    const size_t num_calls{static_cast<size_t>(std::ranges::count_if(calls, [&](uint32_t id) {
        return std::ranges::find(helpers, id, &Helper::id) != helpers.end();
    }))};
    if (num_calls * num_buffers < MIN_QUICK_BUILD_CHECKS) {
        return {};
    }
    std::vector<uint32_t> result(code.begin(), code.end());
    for (const Helper& helper : helpers) {
        result[helper.control] &= ~static_cast<uint32_t>(spv::FunctionControlMask::Inline);
        result[helper.control] |= static_cast<uint32_t>(spv::FunctionControlMask::DontInline);
    }
    return result;
}

} // namespace Shader::Backend::SPIRV
