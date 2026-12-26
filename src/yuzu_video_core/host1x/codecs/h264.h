// SPDX-FileCopyrightText: Ryujinx Team and Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <span>
#include <utility>
#include <vector>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>
#include "common/scratch_buffer.h"
#include "yuzu_video_core/host1x/nvdec_common.h"

namespace Tegra {

namespace Host1x {
class Host1x;
} // namespace Host1x

namespace Decoder {

class H264BitWriter {
public:
    H264BitWriter();
    ~H264BitWriter();

    /// The following Write methods are based on clause 9.1 in the H.264 specification.
    /// WriteSe and WriteUe write in the Exp-Golomb-coded syntax
    void WriteU(int32_t value, int32_t value_sz);
    void WriteSe(int32_t value);
    void WriteUe(uint32_t value);

    /// Finalize the bitstream
    void End();

    /// append a bit to the stream, equivalent value to the state parameter
    void WriteBit(bool state);

    /// Based on section 7.3.2.1.1.1 and Table 7-4 in the H.264 specification
    /// Writes the scaling matrices of the sream
    void WriteScalingList(Common::ScratchBuffer<uint8_t>& scan, std::span<const uint8_t> list, int32_t start,
                          int32_t count);

    /// Return the bitstream as a vector.
    [[nodiscard]] std::vector<uint8_t>& GetByteArray();
    [[nodiscard]] const std::vector<uint8_t>& GetByteArray() const;

private:
    void WriteBits(int32_t value, int32_t bit_count);
    void WriteExpGolombCodedInt(int32_t value);
    void WriteExpGolombCodedUInt(uint32_t value);
    [[nodiscard]] int32_t GetFreeBufferBits();
    void Flush();

    int32_t buffer_size{8};

    int32_t buffer{};
    int32_t buffer_pos{};
    std::vector<uint8_t> byte_array;
};

class H264 {
public:
    explicit H264(Host1x::Host1x& host1x);
    ~H264();

    /// Compose the H264 frame for FFmpeg decoding
    [[nodiscard]] std::span<const uint8_t> ComposeFrame(const Host1x::NvdecCommon::NvdecRegisters& state,
                                                   size_t* out_configuration_size,
                                                   bool is_first_frame = false);

    [[nodiscard]] std::pair<uint32_t, uint32_t> GetFrameDimensions() const {
        return {frame_width, frame_height};
    }

private:
    uint32_t frame_width{};
    uint32_t frame_height{};
    Common::ScratchBuffer<uint8_t> frame;
    Common::ScratchBuffer<uint8_t> scan;
    Host1x::Host1x& host1x;

    struct H264ParameterSet {
        int32_t log2_max_pic_order_cnt_lsb_minus4; ///< 0x00
        int32_t delta_pic_order_always_zero_flag;  ///< 0x04
        int32_t frame_mbs_only_flag;               ///< 0x08
        uint32_t pic_width_in_mbs;                  ///< 0x0C
        uint32_t frame_height_in_map_units;         ///< 0x10
        union {                                ///< 0x14
            BitField<0, 2, uint32_t> tile_format;
            BitField<2, 3, uint32_t> gob_height;
        };
        uint32_t entropy_coding_mode_flag;               ///< 0x18
        int32_t pic_order_present_flag;                 ///< 0x1C
        int32_t num_refidx_l0_default_active;           ///< 0x20
        int32_t num_refidx_l1_default_active;           ///< 0x24
        int32_t deblocking_filter_control_present_flag; ///< 0x28
        int32_t redundant_pic_cnt_present_flag;         ///< 0x2C
        uint32_t transform_8x8_mode_flag;                ///< 0x30
        uint32_t pitch_luma;                             ///< 0x34
        uint32_t pitch_chroma;                           ///< 0x38
        uint32_t luma_top_offset;                        ///< 0x3C
        uint32_t luma_bot_offset;                        ///< 0x40
        uint32_t luma_frame_offset;                      ///< 0x44
        uint32_t chroma_top_offset;                      ///< 0x48
        uint32_t chroma_bot_offset;                      ///< 0x4C
        uint32_t chroma_frame_offset;                    ///< 0x50
        uint32_t hist_buffer_size;                       ///< 0x54
        union {                                     ///< 0x58
            union {
                BitField<0, 1, uint64_t> mbaff_frame;
                BitField<1, 1, uint64_t> direct_8x8_inference;
                BitField<2, 1, uint64_t> weighted_pred;
                BitField<3, 1, uint64_t> constrained_intra_pred;
                BitField<4, 1, uint64_t> ref_pic;
                BitField<5, 1, uint64_t> field_pic;
                BitField<6, 1, uint64_t> bottom_field;
                BitField<7, 1, uint64_t> second_field;
            } flags;
            BitField<8, 4, uint64_t> log2_max_frame_num_minus4;
            BitField<12, 2, uint64_t> chroma_format_idc;
            BitField<14, 2, uint64_t> pic_order_cnt_type;
            BitField<16, 6, int64_t> pic_init_qp_minus26;
            BitField<22, 5, int64_t> chroma_qp_index_offset;
            BitField<27, 5, int64_t> second_chroma_qp_index_offset;
            BitField<32, 2, uint64_t> weighted_bipred_idc;
            BitField<34, 7, uint64_t> curr_pic_idx;
            BitField<41, 5, uint64_t> curr_col_idx;
            BitField<46, 16, uint64_t> frame_number;
            BitField<62, 1, uint64_t> frame_surfaces;
            BitField<63, 1, uint64_t> output_memory_layout;
        };
    };
    static_assert(sizeof(H264ParameterSet) == 0x60, "H264ParameterSet is an invalid size");

    struct H264DecoderContext {
        INSERT_PADDING_WORDS_NOINIT(18);       ///< 0x0000
        uint32_t stream_len;                        ///< 0x0048
        INSERT_PADDING_WORDS_NOINIT(3);        ///< 0x004C
        H264ParameterSet h264_parameter_set;   ///< 0x0058
        INSERT_PADDING_WORDS_NOINIT(66);       ///< 0x00B8
        std::array<uint8_t, 0x60> weight_scale;     ///< 0x01C0
        std::array<uint8_t, 0x80> weight_scale_8x8; ///< 0x0220
    };
    static_assert(sizeof(H264DecoderContext) == 0x2A0, "H264DecoderContext is an invalid size");

#define ASSERT_POSITION(field_name, position)                                                      \
    static_assert(offsetof(H264ParameterSet, field_name) == position,                              \
                  "Field " #field_name " has invalid position")

    ASSERT_POSITION(log2_max_pic_order_cnt_lsb_minus4, 0x00);
    ASSERT_POSITION(delta_pic_order_always_zero_flag, 0x04);
    ASSERT_POSITION(frame_mbs_only_flag, 0x08);
    ASSERT_POSITION(pic_width_in_mbs, 0x0C);
    ASSERT_POSITION(frame_height_in_map_units, 0x10);
    ASSERT_POSITION(tile_format, 0x14);
    ASSERT_POSITION(entropy_coding_mode_flag, 0x18);
    ASSERT_POSITION(pic_order_present_flag, 0x1C);
    ASSERT_POSITION(num_refidx_l0_default_active, 0x20);
    ASSERT_POSITION(num_refidx_l1_default_active, 0x24);
    ASSERT_POSITION(deblocking_filter_control_present_flag, 0x28);
    ASSERT_POSITION(redundant_pic_cnt_present_flag, 0x2C);
    ASSERT_POSITION(transform_8x8_mode_flag, 0x30);
    ASSERT_POSITION(pitch_luma, 0x34);
    ASSERT_POSITION(pitch_chroma, 0x38);
    ASSERT_POSITION(luma_top_offset, 0x3C);
    ASSERT_POSITION(luma_bot_offset, 0x40);
    ASSERT_POSITION(luma_frame_offset, 0x44);
    ASSERT_POSITION(chroma_top_offset, 0x48);
    ASSERT_POSITION(chroma_bot_offset, 0x4C);
    ASSERT_POSITION(chroma_frame_offset, 0x50);
    ASSERT_POSITION(hist_buffer_size, 0x54);
    ASSERT_POSITION(flags, 0x58);
#undef ASSERT_POSITION

#define ASSERT_POSITION(field_name, position)                                                      \
    static_assert(offsetof(H264DecoderContext, field_name) == position,                            \
                  "Field " #field_name " has invalid position")

    ASSERT_POSITION(stream_len, 0x48);
    ASSERT_POSITION(h264_parameter_set, 0x58);
    ASSERT_POSITION(weight_scale, 0x1C0);
#undef ASSERT_POSITION
};

} // namespace Decoder
} // namespace Tegra
