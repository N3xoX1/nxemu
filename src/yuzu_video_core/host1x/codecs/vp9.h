// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <utility>
#include <vector>

#include <cstdint>
#include "common/scratch_buffer.h"
#include "yuzu_video_core/host1x/codecs/stream.h"
#include "yuzu_video_core/host1x/codecs/vp9_types.h"
#include "yuzu_video_core/host1x/nvdec_common.h"

namespace Tegra {

namespace Host1x {
class Host1x;
} // namespace Host1x

namespace Decoder {

/// The VpxRangeEncoder, and VpxBitStreamWriter classes are used to compose the
/// VP9 header bitstreams.

class VpxRangeEncoder {
public:
    VpxRangeEncoder();
    ~VpxRangeEncoder();

    VpxRangeEncoder(const VpxRangeEncoder&) = delete;
    VpxRangeEncoder& operator=(const VpxRangeEncoder&) = delete;

    VpxRangeEncoder(VpxRangeEncoder&&) = default;
    VpxRangeEncoder& operator=(VpxRangeEncoder&&) = default;

    /// Writes the rightmost value_size bits from value into the stream
    void Write(int32_t value, int32_t value_size);

    /// Writes a single bit with half probability
    void Write(bool bit);

    /// Writes a bit to the base_stream encoded with probability
    void Write(bool bit, int32_t probability);

    /// Signal the end of the bitstream
    void End();

    [[nodiscard]] std::vector<uint8_t>& GetBuffer() {
        return base_stream.GetBuffer();
    }

    [[nodiscard]] const std::vector<uint8_t>& GetBuffer() const {
        return base_stream.GetBuffer();
    }

private:
    uint8_t PeekByte();
    Common::Stream base_stream{};
    uint32_t low_value{};
    uint32_t range{0xff};
    int32_t count{-24};
    int32_t half_probability{128};
};

class VpxBitStreamWriter {
public:
    VpxBitStreamWriter();
    ~VpxBitStreamWriter();

    VpxBitStreamWriter(const VpxBitStreamWriter&) = delete;
    VpxBitStreamWriter& operator=(const VpxBitStreamWriter&) = delete;

    VpxBitStreamWriter(VpxBitStreamWriter&&) = default;
    VpxBitStreamWriter& operator=(VpxBitStreamWriter&&) = default;

    /// Write an unsigned integer value
    void WriteU(uint32_t value, uint32_t value_size);

    /// Write a signed integer value
    void WriteS(int32_t value, uint32_t value_size);

    /// Based on 6.2.10 of VP9 Spec, writes a delta coded value
    void WriteDeltaQ(uint32_t value);

    /// Write a single bit.
    void WriteBit(bool state);

    /// Pushes current buffer into buffer_array, resets buffer
    void Flush();

    /// Returns byte_array
    [[nodiscard]] std::vector<uint8_t>& GetByteArray();

    /// Returns const byte_array
    [[nodiscard]] const std::vector<uint8_t>& GetByteArray() const;

private:
    /// Write bit_count bits from value into buffer
    void WriteBits(uint32_t value, uint32_t bit_count);

    /// Gets next available position in buffer, invokes Flush() if buffer is full
    int32_t GetFreeBufferBits();

    int32_t buffer_size{8};

    int32_t buffer{};
    int32_t buffer_pos{};
    std::vector<uint8_t> byte_array;
};

class VP9 {
public:
    explicit VP9(Host1x::Host1x& host1x);
    ~VP9();

    VP9(const VP9&) = delete;
    VP9& operator=(const VP9&) = delete;

    VP9(VP9&&) = default;
    VP9& operator=(VP9&&) = delete;

    /// Composes the VP9 frame from the GPU state information.
    /// Based on the official VP9 spec documentation
    void ComposeFrame(const Host1x::NvdecCommon::NvdecRegisters& state);

    /// Returns true if the most recent frame was a hidden frame.
    [[nodiscard]] bool WasFrameHidden() const {
        return !current_frame_info.show_frame;
    }

    /// Returns a const span to the composed frame data.
    [[nodiscard]] std::span<const uint8_t> GetFrameBytes() const {
        return frame;
    }

    [[nodiscard]] bool IsKeyFrame() const { return current_frame_info.is_key_frame; }

    [[nodiscard]] std::pair<uint32_t, uint32_t> GetFrameDimensions() const {
        return {static_cast<uint32_t>(current_frame_info.frame_size.width),
                static_cast<uint32_t>(current_frame_info.frame_size.height)};
    }

private:
    /// Generates compressed header probability updates in the bitstream writer
    template <typename T, std::size_t N>
    void WriteProbabilityUpdate(VpxRangeEncoder& writer, const std::array<T, N>& new_prob,
                                const std::array<T, N>& old_prob);

    /// Generates compressed header probability updates in the bitstream writer
    /// If probs are not equal, WriteProbabilityDelta is invoked
    void WriteProbabilityUpdate(VpxRangeEncoder& writer, uint8_t new_prob, uint8_t old_prob);

    /// Generates compressed header probability deltas in the bitstream writer
    void WriteProbabilityDelta(VpxRangeEncoder& writer, uint8_t new_prob, uint8_t old_prob);

    /// Inverse of 6.3.4 Decode term subexp
    void EncodeTermSubExp(VpxRangeEncoder& writer, int32_t value);

    /// Writes if the value is less than the test value
    bool WriteLessThan(VpxRangeEncoder& writer, int32_t value, int32_t test);

    /// Writes probability updates for the Coef probabilities
    void WriteCoefProbabilityUpdate(VpxRangeEncoder& writer, int32_t tx_mode,
                                    const std::array<uint8_t, 1728>& new_prob,
                                    const std::array<uint8_t, 1728>& old_prob);

    /// Write probabilities for 4-byte aligned structures
    template <typename T, std::size_t N>
    void WriteProbabilityUpdateAligned4(VpxRangeEncoder& writer, const std::array<T, N>& new_prob,
                                        const std::array<T, N>& old_prob);

    /// Write motion vector probability updates. 6.3.17 in the spec
    void WriteMvProbabilityUpdate(VpxRangeEncoder& writer, uint8_t new_prob, uint8_t old_prob);

    /// Returns VP9 information from NVDEC provided offset and size
    [[nodiscard]] Vp9PictureInfo GetVp9PictureInfo(
        const Host1x::NvdecCommon::NvdecRegisters& state);

    /// Read and convert NVDEC provided entropy probs to Vp9EntropyProbs struct
    void InsertEntropy(uint64_t offset, Vp9PictureInfo& dst);

    /// Reconstruct segmentation parameters from the buffered NVDEC frame snapshot.
    void WriteSegmentation(VpxBitStreamWriter& writer);

    /// Returns frame to be decoded after buffering
    [[nodiscard]] Vp9FrameContainer GetCurrentFrame(
        const Host1x::NvdecCommon::NvdecRegisters& state);

    /// Use NVDEC providied information to compose the headers for the current frame
    [[nodiscard]] std::vector<uint8_t> ComposeCompressedHeader();
    [[nodiscard]] VpxBitStreamWriter ComposeUncompressedHeader();

    Host1x::Host1x& host1x;
    Common::ScratchBuffer<uint8_t> frame;

    std::array<int8_t, 4> loop_filter_ref_deltas{};
    std::array<int8_t, 2> loop_filter_mode_deltas{};

    Vp9FrameContainer next_frame{};
    std::array<Vp9EntropyProbs, 4> frame_ctxs{};
    bool swap_ref_indices{};

    Segmentation last_segmentation{};
    Vp9PictureInfo current_frame_info{};
    Vp9EntropyProbs prev_frame_probs{};
};

} // namespace Decoder
} // namespace Tegra
