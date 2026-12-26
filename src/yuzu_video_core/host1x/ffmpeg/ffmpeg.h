// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// MediaCodec integration adapted for NXEmu on 2026-10-30.

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <queue>

#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_video_core/host1x/nvdec_common.h"

extern "C" {
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

namespace FFmpeg {

class Packet;
class Frame;
class Decoder;
class HardwareContext;
class DecoderContext;
class DeinterlaceFilter;

struct FrameInfo {
    uint32_t width{};
    uint32_t height{};
    bool key_frame{}; // VP9 reconstruction supplies this; H.264 uses the IDR NAL.
};

// Wraps an AVPacket, a container for compressed bitstream data.
class Packet {
public:
    YUZU_NON_COPYABLE(Packet);
    YUZU_NON_MOVEABLE(Packet);

    explicit Packet(std::span<const uint8_t> data);
    ~Packet();

    bool IsValid() const { return m_packet && m_packet->size > 0; }

    AVPacket* GetPacket() const {
        return m_packet;
    }

private:
    AVPacket* m_packet{};
};

// Wraps an AVFrame, a container for audio and video stream data.
class Frame {
public:
    YUZU_NON_COPYABLE(Frame);
    YUZU_NON_MOVEABLE(Frame);

    explicit Frame();
    ~Frame();

    int GetWidth() const {
        return m_frame->width;
    }

    int GetHeight() const {
        return m_frame->height;
    }

    AVPixelFormat GetPixelFormat() const {
        return static_cast<AVPixelFormat>(m_frame->format);
    }

    int GetStride(int plane) const {
        return m_frame->linesize[plane];
    }

    int* GetStrides() const {
        return m_frame->linesize;
    }

    uint8_t* GetData(int plane) const {
        return m_frame->data[plane];
    }

    uint8_t** GetPlanes() const {
        return m_frame->data;
    }

    void SetFormat(int format) {
        m_frame->format = format;
    }

    AVFrame* GetFrame() const {
        return m_frame;
    }

private:
    AVFrame* m_frame{};
};

// Wraps an AVCodec, a type containing information about a codec.
class Decoder {
public:
    YUZU_NON_COPYABLE(Decoder);
    YUZU_NON_MOVEABLE(Decoder);

    explicit Decoder(Tegra::Host1x::NvdecCommon::VideoCodec codec,
                     bool prefer_android_mediacodec = false);
    ~Decoder() = default;

    bool SupportsDecodingOnDevice(AVPixelFormat* out_pix_fmt, AVHWDeviceType type) const;

    const AVCodec* GetCodec() const {
        return m_codec;
    }

    bool IsAndroidMediaCodec() const {
        return m_android_mediacodec;
    }

private:
    const AVCodec* m_codec{};
    bool m_android_mediacodec{};
};

// Wraps AVBufferRef for an accelerated decoder.
class HardwareContext
{
public:
    YUZU_NON_COPYABLE(HardwareContext);
    YUZU_NON_MOVEABLE(HardwareContext);

    static std::vector<AVHWDeviceType> GetSupportedDeviceTypes();

    explicit HardwareContext() = default;
    ~HardwareContext();

    bool InitializeForDecoder(DecoderContext& decoder_context, const Decoder& decoder);

    AVBufferRef * GetBufferRef() const
    {
        return m_gpu_decoder;
    }

private:
    bool InitializeWithType(AVHWDeviceType type);

    AVBufferRef* m_gpu_decoder{};
};

// Wraps an AVCodecContext.
class DecoderContext
{
public:
    YUZU_NON_COPYABLE(DecoderContext);
    YUZU_NON_MOVEABLE(DecoderContext);

    explicit DecoderContext(const Decoder& decoder);
    ~DecoderContext();

    void InitializeHardwareDecoder(const HardwareContext & context, AVPixelFormat hw_pix_fmt);
    bool OpenContext(const Decoder & decoder, std::span<const uint8_t> extradata = {});
    int SendPacket(const Packet & packet);
    std::unique_ptr<Frame> ReceiveFrame(bool * out_is_interlaced, bool * out_decode_error = nullptr);

    AVCodecContext * GetCodecContext() const
    {
        return m_codec_context;
    }

private:
    AVCodecContext* m_codec_context{};
    AVPixelFormat m_hw_pix_fmt{AV_PIX_FMT_NONE};
};

// Wraps an AVFilterGraph.
class DeinterlaceFilter {
public:
    YUZU_NON_COPYABLE(DeinterlaceFilter);
    YUZU_NON_MOVEABLE(DeinterlaceFilter);

    explicit DeinterlaceFilter(const Frame & frame);
    ~DeinterlaceFilter();

    bool AddSourceFrame(const Frame & frame);
    std::unique_ptr<Frame> DrainSinkFrame();

private:
    AVFilterGraph * m_filter_graph{};
    AVFilterContext * m_source_context{};
    AVFilterContext * m_sink_context{};
    bool m_initialized{};
};

class DecodeApi 
{
public:
    YUZU_NON_COPYABLE(DecodeApi);
    YUZU_NON_MOVEABLE(DecodeApi);

    DecodeApi() = default;
    ~DecodeApi() = default;

    bool Initialize(Tegra::Host1x::NvdecCommon::VideoCodec codec);
    void Reset();

    bool SendPacket(std::span<const uint8_t> packet_data, size_t configuration_size,
                    FrameInfo info, std::queue<std::unique_ptr<Frame>>& frame_queue);
    // Drain all available output, not just one frame before retrying EAGAIN.
    bool ReceiveFrames(std::queue<std::unique_ptr<Frame>>& frame_queue);

private:
    bool SwitchToSoftwareDecoder(std::queue<std::unique_ptr<Frame>>& frame_queue);
    void QueueFrame(std::unique_ptr<Frame> frame,
                    std::queue<std::unique_ptr<Frame>>& frame_queue);

    std::optional<FFmpeg::Decoder> m_decoder;
    std::optional<FFmpeg::DecoderContext> m_decoder_context;
    std::optional<FFmpeg::HardwareContext> m_hardware_context;
    std::optional<FFmpeg::DeinterlaceFilter> m_deinterlace_filter;
    Tegra::Host1x::NvdecCommon::VideoCodec m_codec{};
    bool m_opened{};
    bool m_android_mediacodec{};
    bool m_waiting_for_keyframe{};
    bool m_software_fallback{};
    FrameInfo m_frame_info{};
    FrameInfo m_filter_info{};
    AVPixelFormat m_filter_format{AV_PIX_FMT_NONE};
    int64_t m_next_packet_pts{};
    std::vector<uint8_t> m_h264_parameter_sets;
};

} // namespace FFmpeg
