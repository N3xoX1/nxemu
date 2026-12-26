// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Shader::Optimization {
// A selected handle field must fit entirely in the bound constant buffer.
constexpr uint32_t BindlessDescriptorCount(uint32_t buffer_size, uint32_t base_offset, uint32_t size_shift) {
    constexpr uint32_t word_size = static_cast<uint32_t>(sizeof(uint32_t));
    if (size_shift > 31 || base_offset > buffer_size || buffer_size - base_offset < word_size) {
        return 0;
    }
    return 1 + (buffer_size - base_offset - word_size) / (1U << size_shift);
}

// Handles may be fields inside structures whose byte stride is not a power of two.
constexpr uint32_t BindlessDescriptorCountStrided(uint32_t buffer_size, uint32_t base_offset, uint32_t stride) {
    constexpr uint32_t word_size = static_cast<uint32_t>(sizeof(uint32_t));
    if (stride == 0 || base_offset > buffer_size || buffer_size - base_offset < word_size) {
        return 0;
    }
    return 1 + (buffer_size - base_offset - word_size) / stride;
}
}
