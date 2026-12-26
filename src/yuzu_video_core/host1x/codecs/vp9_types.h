// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Tegra {

namespace Decoder {
struct Vp9FrameDimensions {
    int16_t width;
    int16_t height;
    int16_t luma_pitch;
    int16_t chroma_pitch;
};
static_assert(sizeof(Vp9FrameDimensions) == 0x8, "Vp9 Vp9FrameDimensions is an invalid size");

enum class FrameFlags : uint32_t {
    IsKeyFrame = 1 << 0,
    LastFrameIsKeyFrame = 1 << 1,
    FrameSizeChanged = 1 << 2,
    ErrorResilientMode = 1 << 3,
    LastShowFrame = 1 << 4,
    IntraOnly = 1 << 5,
};
DECLARE_ENUM_FLAG_OPERATORS(FrameFlags)

enum class TxSize {
    Tx4x4 = 0,   // 4x4 transform
    Tx8x8 = 1,   // 8x8 transform
    Tx16x16 = 2, // 16x16 transform
    Tx32x32 = 3, // 32x32 transform
    TxSizes = 4
};

enum class TxMode {
    Only4X4 = 0,      // Only 4x4 transform used
    Allow8X8 = 1,     // Allow block transform size up to 8x8
    Allow16X16 = 2,   // Allow block transform size up to 16x16
    Allow32X32 = 3,   // Allow block transform size up to 32x32
    TxModeSelect = 4, // Transform specified for each block
    TxModes = 5
};

struct Segmentation {
    uint8_t enabled;
    uint8_t update_map;
    uint8_t temporal_update;
    uint8_t abs_delta;
    std::array<std::array<uint8_t, 4>, 8> feature_enabled;
    std::array<std::array<int16_t, 4>, 8> feature_data;
};
static_assert(sizeof(Segmentation) == 0x64, "Segmentation is an invalid size");

struct LoopFilter {
    uint8_t mode_ref_delta_enabled;
    std::array<int8_t, 4> ref_deltas;
    std::array<int8_t, 2> mode_deltas;
};
static_assert(sizeof(LoopFilter) == 0x7, "LoopFilter is an invalid size");

struct Vp9EntropyProbs {
    std::array<uint8_t, 36> y_mode_prob;           ///< 0x0000
    std::array<uint8_t, 64> partition_prob;        ///< 0x0024
    std::array<uint8_t, 1728> coef_probs;          ///< 0x0064
    std::array<uint8_t, 8> switchable_interp_prob; ///< 0x0724
    std::array<uint8_t, 28> inter_mode_prob;       ///< 0x072C
    std::array<uint8_t, 4> intra_inter_prob;       ///< 0x0748
    std::array<uint8_t, 5> comp_inter_prob;        ///< 0x074C
    std::array<uint8_t, 10> single_ref_prob;       ///< 0x0751
    std::array<uint8_t, 5> comp_ref_prob;          ///< 0x075B
    std::array<uint8_t, 6> tx_32x32_prob;          ///< 0x0760
    std::array<uint8_t, 4> tx_16x16_prob;          ///< 0x0766
    std::array<uint8_t, 2> tx_8x8_prob;            ///< 0x076A
    std::array<uint8_t, 3> skip_probs;             ///< 0x076C
    std::array<uint8_t, 3> joints;                 ///< 0x076F
    std::array<uint8_t, 2> sign;                   ///< 0x0772
    std::array<uint8_t, 20> classes;               ///< 0x0774
    std::array<uint8_t, 2> class_0;                ///< 0x0788
    std::array<uint8_t, 20> prob_bits;             ///< 0x078A
    std::array<uint8_t, 12> class_0_fr;            ///< 0x079E
    std::array<uint8_t, 6> fr;                     ///< 0x07AA
    std::array<uint8_t, 2> class_0_hp;             ///< 0x07B0
    std::array<uint8_t, 2> high_precision;         ///< 0x07B2
};
static_assert(sizeof(Vp9EntropyProbs) == 0x7B4, "Vp9EntropyProbs is an invalid size");

struct Vp9PictureInfo {
    uint32_t bitstream_size;
    std::array<uint64_t, 4> frame_offsets;
    std::array<int8_t, 4> ref_frame_sign_bias;
    int32_t base_q_index;
    int32_t y_dc_delta_q;
    int32_t uv_dc_delta_q;
    int32_t uv_ac_delta_q;
    int32_t transform_mode;
    int32_t interp_filter;
    int32_t reference_mode;
    int32_t log2_tile_cols;
    int32_t log2_tile_rows;
    std::array<int8_t, 4> ref_deltas;
    std::array<int8_t, 2> mode_deltas;
    Vp9EntropyProbs entropy;
    Vp9FrameDimensions frame_size;
    uint8_t first_level;
    uint8_t sharpness_level;
    bool is_key_frame;
    bool intra_only;
    bool last_frame_was_key;
    bool error_resilient_mode;
    bool last_frame_shown;
    bool show_frame;
    bool lossless;
    bool allow_high_precision_mv;
    Segmentation segmentation;
    std::array<uint8_t, 7> segmentation_tree_probs;
    std::array<uint8_t, 3> segmentation_pred_probs;
    bool mode_ref_delta_enabled;
};

struct Vp9FrameContainer {
    Vp9PictureInfo info{};
    std::vector<uint8_t> bit_stream;
};

struct PictureInfo {
    INSERT_PADDING_WORDS_NOINIT(12);       ///< 0x00
    uint32_t bitstream_size;                    ///< 0x30
    INSERT_PADDING_WORDS_NOINIT(5);        ///< 0x34
    Vp9FrameDimensions last_frame_size;    ///< 0x48
    Vp9FrameDimensions golden_frame_size;  ///< 0x50
    Vp9FrameDimensions alt_frame_size;     ///< 0x58
    Vp9FrameDimensions current_frame_size; ///< 0x60
    FrameFlags vp9_flags;                  ///< 0x68
    std::array<int8_t, 4> ref_frame_sign_bias; ///< 0x6C
    uint8_t first_level;                        ///< 0x70
    uint8_t sharpness_level;                    ///< 0x71
    uint8_t base_q_index;                       ///< 0x72
    uint8_t y_dc_delta_q;                       ///< 0x73
    uint8_t uv_ac_delta_q;                      ///< 0x74
    uint8_t uv_dc_delta_q;                      ///< 0x75
    uint8_t lossless;                           ///< 0x76
    uint8_t tx_mode;                            ///< 0x77
    uint8_t allow_high_precision_mv;            ///< 0x78
    uint8_t interp_filter;                      ///< 0x79
    uint8_t reference_mode;                     ///< 0x7A
    INSERT_PADDING_BYTES_NOINIT(3);        ///< 0x7B
    uint8_t log2_tile_cols;                     ///< 0x7E
    uint8_t log2_tile_rows;                     ///< 0x7F
    Segmentation segmentation;             ///< 0x80
    LoopFilter loop_filter;                ///< 0xE4
    INSERT_PADDING_BYTES_NOINIT(21);       ///< 0xEB

    [[nodiscard]] Vp9PictureInfo Convert() const {
        return {
            .bitstream_size = bitstream_size,
            .frame_offsets{},
            .ref_frame_sign_bias = ref_frame_sign_bias,
            .base_q_index = base_q_index,
            .y_dc_delta_q = y_dc_delta_q,
            .uv_dc_delta_q = uv_dc_delta_q,
            .uv_ac_delta_q = uv_ac_delta_q,
            .transform_mode = tx_mode,
            .interp_filter = interp_filter,
            .reference_mode = reference_mode,
            .log2_tile_cols = log2_tile_cols,
            .log2_tile_rows = log2_tile_rows,
            .ref_deltas = loop_filter.ref_deltas,
            .mode_deltas = loop_filter.mode_deltas,
            .entropy{},
            .frame_size = current_frame_size,
            .first_level = first_level,
            .sharpness_level = sharpness_level,
            .is_key_frame = True(vp9_flags & FrameFlags::IsKeyFrame),
            .intra_only = True(vp9_flags & FrameFlags::IntraOnly),
            .last_frame_was_key = True(vp9_flags & FrameFlags::LastFrameIsKeyFrame),
            .error_resilient_mode = True(vp9_flags & FrameFlags::ErrorResilientMode),
            .last_frame_shown = True(vp9_flags & FrameFlags::LastShowFrame),
            .show_frame = true,
            .lossless = lossless != 0,
            .allow_high_precision_mv = allow_high_precision_mv != 0,
            .segmentation = segmentation,
            .segmentation_tree_probs{},
            .segmentation_pred_probs{},
            .mode_ref_delta_enabled = loop_filter.mode_ref_delta_enabled != 0,
        };
    }
};
static_assert(sizeof(PictureInfo) == 0x100, "PictureInfo is an invalid size");

struct EntropyProbs {
    INSERT_PADDING_BYTES_NOINIT(0x387);                ///< 0x0000
    std::array<uint8_t, 7> mb_segment_tree_probs;           ///< 0x0387
    std::array<uint8_t, 3> segment_pred_probs;              ///< 0x038E
    INSERT_PADDING_BYTES_NOINIT(0x6F);                 ///< 0x0391
    std::array<uint8_t, 28> inter_mode_prob;                ///< 0x0400
    std::array<uint8_t, 4> intra_inter_prob;                ///< 0x041C
    INSERT_PADDING_BYTES_NOINIT(80);                   ///< 0x0420
    std::array<uint8_t, 2> tx_8x8_prob;                     ///< 0x0470
    std::array<uint8_t, 4> tx_16x16_prob;                   ///< 0x0472
    std::array<uint8_t, 6> tx_32x32_prob;                   ///< 0x0476
    std::array<uint8_t, 4> y_mode_prob_e8;                  ///< 0x047C
    std::array<std::array<uint8_t, 8>, 4> y_mode_prob_e0e7; ///< 0x0480
    INSERT_PADDING_BYTES_NOINIT(64);                   ///< 0x04A0
    std::array<uint8_t, 64> partition_prob;                 ///< 0x04E0
    INSERT_PADDING_BYTES_NOINIT(10);                   ///< 0x0520
    std::array<uint8_t, 8> switchable_interp_prob;          ///< 0x052A
    std::array<uint8_t, 5> comp_inter_prob;                 ///< 0x0532
    std::array<uint8_t, 3> skip_probs;                      ///< 0x0537
    INSERT_PADDING_BYTES_NOINIT(1);                    ///< 0x053A
    std::array<uint8_t, 3> joints;                          ///< 0x053B
    std::array<uint8_t, 2> sign;                            ///< 0x053E
    std::array<uint8_t, 2> class_0;                         ///< 0x0540
    std::array<uint8_t, 6> fr;                              ///< 0x0542
    std::array<uint8_t, 2> class_0_hp;                      ///< 0x0548
    std::array<uint8_t, 2> high_precision;                  ///< 0x054A
    std::array<uint8_t, 20> classes;                        ///< 0x054C
    std::array<uint8_t, 12> class_0_fr;                     ///< 0x0560
    std::array<uint8_t, 20> pred_bits;                      ///< 0x056C
    std::array<uint8_t, 10> single_ref_prob;                ///< 0x0580
    std::array<uint8_t, 5> comp_ref_prob;                   ///< 0x058A
    INSERT_PADDING_BYTES_NOINIT(17);                   ///< 0x058F
    std::array<uint8_t, 2304> coef_probs;                   ///< 0x05A0

    void Convert(Vp9EntropyProbs& fc) {
        fc.inter_mode_prob = inter_mode_prob;
        fc.intra_inter_prob = intra_inter_prob;
        fc.tx_8x8_prob = tx_8x8_prob;
        fc.tx_16x16_prob = tx_16x16_prob;
        fc.tx_32x32_prob = tx_32x32_prob;

        for (std::size_t i = 0; i < 4; i++) {
            for (std::size_t j = 0; j < 9; j++) {
                fc.y_mode_prob[j + 9 * i] = j < 8 ? y_mode_prob_e0e7[i][j] : y_mode_prob_e8[i];
            }
        }

        fc.partition_prob = partition_prob;
        fc.switchable_interp_prob = switchable_interp_prob;
        fc.comp_inter_prob = comp_inter_prob;
        fc.skip_probs = skip_probs;
        fc.joints = joints;
        fc.sign = sign;
        fc.class_0 = class_0;
        fc.fr = fr;
        fc.class_0_hp = class_0_hp;
        fc.high_precision = high_precision;
        fc.classes = classes;
        fc.class_0_fr = class_0_fr;
        fc.prob_bits = pred_bits;
        fc.single_ref_prob = single_ref_prob;
        fc.comp_ref_prob = comp_ref_prob;

        // Skip the 4th element as it goes unused
        for (std::size_t i = 0; i < coef_probs.size(); i += 4) {
            const std::size_t j = i - i / 4;
            fc.coef_probs[j] = coef_probs[i];
            fc.coef_probs[j + 1] = coef_probs[i + 1];
            fc.coef_probs[j + 2] = coef_probs[i + 2];
        }
    }
};
static_assert(offsetof(EntropyProbs, mb_segment_tree_probs) == 0x387);
static_assert(offsetof(EntropyProbs, segment_pred_probs) == 0x38E);
static_assert(offsetof(Segmentation, feature_enabled) == 0x4);
static_assert(offsetof(Segmentation, feature_data) == 0x24);
static_assert(sizeof(EntropyProbs) == 0xEA0, "EntropyProbs is an invalid size");

enum class Ref { Last, Golden, AltRef };

struct RefPoolElement {
    int64_t frame{};
    Ref ref{};
    bool refresh{};
};

#define ASSERT_POSITION(field_name, position)                                                      \
    static_assert(offsetof(Vp9EntropyProbs, field_name) == position,                               \
                  "Field " #field_name " has invalid position")

ASSERT_POSITION(partition_prob, 0x0024);
ASSERT_POSITION(switchable_interp_prob, 0x0724);
ASSERT_POSITION(sign, 0x0772);
ASSERT_POSITION(class_0_fr, 0x079E);
ASSERT_POSITION(high_precision, 0x07B2);
#undef ASSERT_POSITION

#define ASSERT_POSITION(field_name, position)                                                      \
    static_assert(offsetof(PictureInfo, field_name) == position,                                   \
                  "Field " #field_name " has invalid position")

ASSERT_POSITION(bitstream_size, 0x30);
ASSERT_POSITION(last_frame_size, 0x48);
ASSERT_POSITION(first_level, 0x70);
ASSERT_POSITION(segmentation, 0x80);
ASSERT_POSITION(loop_filter, 0xE4);
#undef ASSERT_POSITION

#define ASSERT_POSITION(field_name, position)                                                      \
    static_assert(offsetof(EntropyProbs, field_name) == position,                                  \
                  "Field " #field_name " has invalid position")

ASSERT_POSITION(inter_mode_prob, 0x400);
ASSERT_POSITION(tx_8x8_prob, 0x470);
ASSERT_POSITION(partition_prob, 0x4E0);
ASSERT_POSITION(class_0, 0x540);
ASSERT_POSITION(class_0_fr, 0x560);
ASSERT_POSITION(coef_probs, 0x5A0);
#undef ASSERT_POSITION

}; // namespace Decoder
}; // namespace Tegra
