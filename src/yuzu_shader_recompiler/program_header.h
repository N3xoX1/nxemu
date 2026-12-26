// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Shader {

enum class OutputTopology : uint32_t {
    PointList = 1,
    LineStrip = 6,
    TriangleStrip = 7,
};

enum class PixelImap : uint8_t {
    Unused = 0,
    Constant = 1,
    Perspective = 2,
    ScreenLinear = 3,
};

// Documentation in:
// http://download.nvidia.com/open-gpu-doc/Shader-Program-Header/1/Shader-Program-Header.html
struct ProgramHeader {
    union {
        BitField<0, 5, uint32_t> sph_type;
        BitField<5, 5, uint32_t> version;
        BitField<10, 4, uint32_t> shader_type;
        BitField<14, 1, uint32_t> mrt_enable;
        BitField<15, 1, uint32_t> kills_pixels;
        BitField<16, 1, uint32_t> does_global_store;
        BitField<17, 4, uint32_t> sass_version;
        BitField<21, 2, uint32_t> reserved1;
        BitField<24, 1, uint32_t> geometry_passthrough;
        BitField<25, 1, uint32_t> reserved2;
        BitField<26, 1, uint32_t> does_load_or_store;
        BitField<27, 1, uint32_t> does_fp64;
        BitField<28, 4, uint32_t> stream_out_mask;
    } common0;

    union {
        BitField<0, 24, uint32_t> shader_local_memory_low_size;
        BitField<24, 8, uint32_t> per_patch_attribute_count;
    } common1;

    union {
        BitField<0, 24, uint32_t> shader_local_memory_high_size;
        BitField<24, 8, uint32_t> threads_per_input_primitive;
    } common2;

    union {
        BitField<0, 24, uint32_t> shader_local_memory_crs_size;
        BitField<24, 4, OutputTopology> output_topology;
        BitField<28, 4, uint32_t> reserved;
    } common3;

    union {
        BitField<0, 12, uint32_t> max_output_vertices;
        BitField<12, 8, uint32_t> store_req_start; // NOTE: not used by geometry shaders.
        BitField<20, 4, uint32_t> reserved;
        BitField<24, 8, uint32_t> store_req_end; // NOTE: not used by geometry shaders.
    } common4;

    union {
        struct {
            INSERT_PADDING_BYTES_NOINIT(3); // ImapSystemValuesA

            union {
                BitField<0, 1, uint8_t> primitive_array_id;
                BitField<1, 1, uint8_t> rt_array_index;
                BitField<2, 1, uint8_t> viewport_index;
                BitField<3, 1, uint8_t> point_size;
                BitField<4, 1, uint8_t> position_x;
                BitField<5, 1, uint8_t> position_y;
                BitField<6, 1, uint8_t> position_z;
                BitField<7, 1, uint8_t> position_w;
                uint8_t raw;
            } imap_systemb;

            std::array<uint8_t, 16> imap_generic_vector;

            INSERT_PADDING_BYTES_NOINIT(2); // ImapColor
            union {
                BitField<0, 8, uint16_t> clip_distances;
                BitField<8, 1, uint16_t> point_sprite_s;
                BitField<9, 1, uint16_t> point_sprite_t;
                BitField<10, 1, uint16_t> fog_coordinate;
                BitField<12, 1, uint16_t> tessellation_eval_point_u;
                BitField<13, 1, uint16_t> tessellation_eval_point_v;
                BitField<14, 1, uint16_t> instance_id;
                BitField<15, 1, uint16_t> vertex_id;
            };
            INSERT_PADDING_BYTES_NOINIT(5); // ImapFixedFncTexture[10]
            INSERT_PADDING_BYTES_NOINIT(1); // ImapReserved
            INSERT_PADDING_BYTES_NOINIT(3); // OmapSystemValuesA

            union {
                BitField<0, 1, uint8_t> primitive_array_id;
                BitField<1, 1, uint8_t> rt_array_index;
                BitField<2, 1, uint8_t> viewport_index;
                BitField<3, 1, uint8_t> point_size;
                BitField<4, 1, uint8_t> position_x;
                BitField<5, 1, uint8_t> position_y;
                BitField<6, 1, uint8_t> position_z;
                BitField<7, 1, uint8_t> position_w;
                uint8_t raw;
            } omap_systemb;

            std::array<uint8_t, 16> omap_generic_vector;

            INSERT_PADDING_BYTES_NOINIT(2); // OmapColor

            union {
                BitField<0, 8, uint16_t> clip_distances;
                BitField<8, 1, uint16_t> point_sprite_s;
                BitField<9, 1, uint16_t> point_sprite_t;
                BitField<10, 1, uint16_t> fog_coordinate;
                BitField<12, 1, uint16_t> tessellation_eval_point_u;
                BitField<13, 1, uint16_t> tessellation_eval_point_v;
                BitField<14, 1, uint16_t> instance_id;
                BitField<15, 1, uint16_t> vertex_id;
            } omap_systemc;

            INSERT_PADDING_BYTES_NOINIT(5); // OmapFixedFncTexture[10]
            INSERT_PADDING_BYTES_NOINIT(1); // OmapReserved

            [[nodiscard]] std::array<bool, 4> InputGeneric(size_t index) const noexcept {
                const int data{imap_generic_vector[index >> 1] >> ((index % 2) * 4)};
                return {
                    (data & 1) != 0,
                    (data & 2) != 0,
                    (data & 4) != 0,
                    (data & 8) != 0,
                };
            }

            [[nodiscard]] std::array<bool, 4> OutputGeneric(size_t index) const noexcept {
                const int data{omap_generic_vector[index >> 1] >> ((index % 2) * 4)};
                return {
                    (data & 1) != 0,
                    (data & 2) != 0,
                    (data & 4) != 0,
                    (data & 8) != 0,
                };
            }
        } vtg;

        struct {
            INSERT_PADDING_BYTES_NOINIT(3); // ImapSystemValuesA

            union {
                BitField<0, 1, uint8_t> primitive_array_id;
                BitField<1, 1, uint8_t> rt_array_index;
                BitField<2, 1, uint8_t> viewport_index;
                BitField<3, 1, uint8_t> point_size;
                BitField<4, 1, uint8_t> position_x;
                BitField<5, 1, uint8_t> position_y;
                BitField<6, 1, uint8_t> position_z;
                BitField<7, 1, uint8_t> position_w;
                BitField<0, 4, uint8_t> first;
                BitField<4, 4, uint8_t> position;
                uint8_t raw;
            } imap_systemb;

            union {
                BitField<0, 2, PixelImap> x;
                BitField<2, 2, PixelImap> y;
                BitField<4, 2, PixelImap> z;
                BitField<6, 2, PixelImap> w;
                uint8_t raw;
            } imap_generic_vector[32];

            INSERT_PADDING_BYTES_NOINIT(2);  // ImapColor
            INSERT_PADDING_BYTES_NOINIT(2);  // ImapSystemValuesC
            INSERT_PADDING_BYTES_NOINIT(10); // ImapFixedFncTexture[10]
            INSERT_PADDING_BYTES_NOINIT(2);  // ImapReserved

            struct {
                uint32_t target;
                union {
                    BitField<0, 1, uint32_t> sample_mask;
                    BitField<1, 1, uint32_t> depth;
                    BitField<2, 30, uint32_t> reserved;
                };
            } omap;

            [[nodiscard]] std::array<bool, 4> EnabledOutputComponents(uint32_t rt) const noexcept {
                const uint32_t bits{omap.target >> (rt * 4)};
                return {(bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0};
            }

            [[nodiscard]] bool HasOutputComponents(uint32_t rt) const noexcept {
                const uint32_t bits{omap.target >> (rt * 4)};
                return (bits & 0xf) != 0;
            }

            [[nodiscard]] std::array<PixelImap, 4> GenericInputMap(uint32_t attribute) const {
                const auto& vector{imap_generic_vector[attribute]};
                return {vector.x, vector.y, vector.z, vector.w};
            }

            [[nodiscard]] bool IsGenericVectorActive(size_t index) const {
                return imap_generic_vector[index].raw != 0;
            }
        } ps;

        std::array<uint32_t, 0xf> raw;
    };

    [[nodiscard]] uint64_t LocalMemorySize() const noexcept {
        return static_cast<uint64_t>(common1.shader_local_memory_low_size) |
               (static_cast<uint64_t>(common2.shader_local_memory_high_size) << 24);
    }
};
static_assert(sizeof(ProgramHeader) == 0x50, "Incorrect structure size");

} // namespace Shader
