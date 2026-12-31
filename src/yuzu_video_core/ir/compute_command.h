// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace VideoCommon::IR {

/// One launch. The grid remains available for backends without indirect dispatch.
/// With indirect dispatch the GPU reads three counts at execution time.
struct ComputeCommand {
    using Dimensions = std::array<std::uint32_t, 3>;
    static constexpr std::uint32_t ArgumentBytes = 3 * sizeof(std::uint32_t);

    Dimensions grid;
    Dimensions workgroup;
    std::optional<std::uint64_t> indirect_address;
    std::uint32_t shared_memory_size;
    std::uint32_t texture_table_size;
    std::array<std::uint32_t, 8> constant_buffer_sizes;
    std::array<std::uint64_t, 8> constant_buffer_addresses{};
    std::uint64_t program_base{};
    std::uint64_t texture_table{};
    std::uint64_t sampler_table{};
    std::uint32_t program_start{};
    std::uint32_t local_memory_size{};
    /// The call return stack part of local_memory_size. Converted Switch 2 programs keep it at
    /// the top of the 24-bit local address space.
    std::uint32_t local_crs_size{};
    std::uint32_t sampler_table_size{};
    std::uint32_t texture_buffer_index{};
    std::uint32_t constant_buffer_mask{};
    bool linked_samplers{};

    [[nodiscard]] constexpr bool Enabled(std::uint32_t bank) const noexcept {
        return bank < constant_buffer_sizes.size() && ((constant_buffer_mask >> bank) & 1U);
    }

    [[nodiscard]] constexpr std::uint32_t TextureTableLimit() const noexcept {
        return texture_table_size > 0 ? texture_table_size - 1 : 0;
    }

    [[nodiscard]] constexpr std::uint32_t SamplerTableLimit() const noexcept {
        return sampler_table_size > 0 ? sampler_table_size - 1 : 0;
    }

    /// Only sizes observed by this shader participate in the pipeline key.
    [[nodiscard]] constexpr std::array<std::uint32_t, 8> PipelineSizes(std::uint32_t mask) const {
        std::array<std::uint32_t, 8> sizes{};
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            if ((mask & (1U << i)) != 0) {
                sizes[i] = constant_buffer_sizes[i];
            }
        }
        return sizes;
    }
};

} // namespace VideoCommon::IR
