// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>

#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/scratch_buffer.h"
#include "yuzu_video_core/host1x/nvdec_common.h"

namespace Tegra {

namespace Host1x {
class Host1x;
} // namespace Host1x

namespace Decoder {

class VP8 {
public:
    explicit VP8(Host1x::Host1x& host1x);
    ~VP8();

    /// Compose the VP8 frame for FFmpeg decoding
    [[nodiscard]] std::span<const uint8_t> ComposeFrame(
        const Host1x::NvdecCommon::NvdecRegisters& state);

private:
    Common::ScratchBuffer<uint8_t> frame;
    Host1x::Host1x& host1x;

    struct VP8PictureInfo {
        INSERT_PADDING_WORDS_NOINIT(14);
        uint16_t frame_width;  // actual frame width
        uint16_t frame_height; // actual frame height
        uint8_t key_frame;
        uint8_t version;
        union {
            uint8_t raw;
            BitField<0, 2, uint8_t> tile_format;
            BitField<2, 3, uint8_t> gob_height;
            BitField<5, 3, uint8_t> reserved_surface_format;
        };
        uint8_t error_conceal_on;  // 1: error conceal on; 0: off
        uint32_t first_part_size;  // the size of first partition(frame header and mb header partition)
        uint32_t hist_buffer_size; // in units of 256
        uint32_t vld_buffer_size;  // in units of 1
        // Current frame buffers
        std::array<uint32_t, 2> frame_stride; // [y_c]
        uint32_t luma_top_offset;             // offset of luma top field in units of 256
        uint32_t luma_bot_offset;             // offset of luma bottom field in units of 256
        uint32_t luma_frame_offset;           // offset of luma frame in units of 256
        uint32_t chroma_top_offset;           // offset of chroma top field in units of 256
        uint32_t chroma_bot_offset;           // offset of chroma bottom field in units of 256
        uint32_t chroma_frame_offset;         // offset of chroma frame in units of 256

        INSERT_PADDING_BYTES_NOINIT(0x1c); // NvdecDisplayParams

        // Decode picture buffer related
        int8_t current_output_memory_layout;
        // output NV12/NV24 setting. index 0: golden; 1: altref; 2: last
        std::array<int8_t, 3> output_memory_layout;

        uint8_t segmentation_feature_data_update;
        INSERT_PADDING_BYTES_NOINIT(3);

        // ucode return result
        uint32_t result_value;
        std::array<uint32_t, 8> partition_offset;
        INSERT_PADDING_WORDS_NOINIT(3);
    };
    static_assert(sizeof(VP8PictureInfo) == 0xc0, "PictureInfo is an invalid size");
};

} // namespace Decoder
} // namespace Tegra
