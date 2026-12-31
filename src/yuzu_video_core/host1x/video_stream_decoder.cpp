// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <vector>

#include "yuzu_common/logging/log.h"
#include "video_settings.h"
#include "yuzu_video_core/host1x/ffmpeg/ffmpeg.h"
#include "yuzu_video_core/host1x/video_stream_decoder.h"

#ifdef __ANDROID__
#include <algorithm>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#endif

extern "C" {
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace Tegra::Host1x {

namespace {

constexpr size_t MAX_PENDING_TIMESTAMPS = 64;

std::optional<NvdecCommon::VideoCodec> CodecOf(std::string_view mime_type) {
    if (mime_type.find("vp9") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::VP9;
    }
    if (mime_type.find("vp8") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::VP8;
    }
    if (mime_type.find("av1") != std::string_view::npos || mime_type.find("av01") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::AV1;
    }
    if (mime_type.find("avc") != std::string_view::npos || mime_type.find("264") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::H264;
    }
    return std::nullopt;
}

AVPixelFormat PixelFormatOf(VideoStreamFormat format) {
    switch (format) {
    case VideoStreamFormat::Nv12:
        return AV_PIX_FMT_NV12;
    case VideoStreamFormat::Bgra8:
        return AV_PIX_FMT_BGRA;
    default:
        return AV_PIX_FMT_RGBA;
    }
}

int ColorSpaceOf(const AVFrame& frame) {
    constexpr int MIN_HD_HEIGHT = 720;
    switch (frame.colorspace) {
    case AVCOL_SPC_BT709:
        return SWS_CS_ITU709;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return SWS_CS_BT2020;
    case AVCOL_SPC_UNSPECIFIED:
        return frame.height >= MIN_HD_HEIGHT ? SWS_CS_ITU709 : SWS_CS_ITU601;
    default:
        return SWS_CS_ITU601;
    }
}

void CopyRows(uint8_t* out, uint64_t out_pitch, const uint8_t* in, int in_pitch, uint32_t row_size, uint32_t rows) {
    for (uint32_t row = 0; row < rows; ++row) {
        std::memcpy(out + row * out_pitch, in + static_cast<ptrdiff_t>(row) * in_pitch, row_size);
    }
}

// Copies a frame that needs no conversion other than interleaving its chroma. FFmpeg's scaler
// leaves the chroma of an NV12 to NV12 copy at zero.
bool CopyToNv12(const AVFrame& frame, const VideoStreamImage& image, uint8_t* out) {
    if (static_cast<uint32_t>(frame.width) != image.width || static_cast<uint32_t>(frame.height) != image.height ||
        frame.color_range == AVCOL_RANGE_JPEG) {
        return false;
    }
    const uint32_t chroma_width = (image.width + 1) / 2;
    const uint32_t chroma_height = (image.height + 1) / 2;
    uint8_t* const chroma = out + image.chromaOffset;
    if (frame.format == AV_PIX_FMT_NV12) {
        CopyRows(out, image.pitch, frame.data[0], frame.linesize[0], image.width, image.height);
        CopyRows(chroma, image.pitch, frame.data[1], frame.linesize[1], chroma_width * 2, chroma_height);
        return true;
    }
    if (frame.format != AV_PIX_FMT_YUV420P) {
        return false;
    }
    CopyRows(out, image.pitch, frame.data[0], frame.linesize[0], image.width, image.height);
    for (uint32_t y = 0; y < chroma_height; ++y) {
        const uint8_t* const u = frame.data[1] + static_cast<ptrdiff_t>(y) * frame.linesize[1];
        const uint8_t* const v = frame.data[2] + static_cast<ptrdiff_t>(y) * frame.linesize[2];
        uint8_t* const row = chroma + y * image.pitch;
        for (uint32_t x = 0; x < chroma_width; ++x) {
            row[x * 2] = u[x];
            row[x * 2 + 1] = v[x];
        }
    }
    return true;
}

// Decodes the elementary streams Switch 2 games hand to the system's video decoder service.
class VideoStreamDecoder final : public IVideoStreamDecoder {
public:
    VideoStreamDecoder(NvdecCommon::VideoCodec codec, bool use_gpu);

    bool IsOpen() const {
        return m_is_open;
    }

    // IVideoStreamDecoder
    void Decode(const uint8_t* data, uint32_t size, uint64_t timestamp) override;
    void Drain() override;
    void Reset() override;
    bool GetPicture(uint32_t index, VideoStreamPicture& picture) override;
    void DropPicture() override;
    bool Render(const VideoStreamImage& image, uint8_t* out, uint64_t size) override;
    void Release() override;

private:
    struct Picture {
        uint64_t timestamp;
        std::unique_ptr<FFmpeg::Frame> frame;
    };

    ~VideoStreamDecoder();

    void ReceivePictures();
    uint64_t TakeTimestamp(const AVFrame& frame);

    std::optional<FFmpeg::Decoder> m_decoder;
    std::optional<FFmpeg::HardwareContext> m_hardware;
    std::optional<FFmpeg::DecoderContext> m_context;
    SwsContext* m_scaler{};
    bool m_is_open{};
    // Timestamps of packets that have not given a picture. A picture from a GPU decoder loses its own.
    std::multiset<uint64_t> m_pending_timestamps;
    std::deque<Picture> m_pictures;
    std::vector<uint8_t> m_packet;
};

#ifdef __ANDROID__
// Android's FFmpeg has no AV1 decoder: decode with the system's MediaCodec (hardware or Google's software
// decoder) and keep each picture as NV12.
class MediaCodecStreamDecoder final : public IVideoStreamDecoder {
public:
    explicit MediaCodecStreamDecoder(const char* mime) {
        m_codec = AMediaCodec_createDecoderByType(mime);
        if (m_codec == nullptr) {
            return;
        }
        AMediaFormat* format = AMediaFormat_new();
        AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, 1920);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, 1080);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, COLOR_FORMAT_YUV420_FLEXIBLE);
        m_is_open = AMediaCodec_configure(m_codec, format, nullptr, nullptr, 0) == AMEDIA_OK &&
                    AMediaCodec_start(m_codec) == AMEDIA_OK;
        AMediaFormat_delete(format);
        if (char* name = nullptr; m_is_open && AMediaCodec_getName(m_codec, &name) == AMEDIA_OK) {
            LOG_INFO(HW_GPU, "Movie decoder: MediaCodec {}", name);
            AMediaCodec_releaseName(m_codec, name);
        }
    }

    bool IsOpen() const {
        return m_is_open;
    }

    void Decode(const uint8_t* data, uint32_t size, uint64_t timestamp) override {
        if (size == 0) {
            return;
        }
        for (int attempt = 0; attempt < 100; ++attempt) {
            const ssize_t index = AMediaCodec_dequeueInputBuffer(m_codec, 2000);
            if (index >= 0) {
                size_t capacity = 0;
                uint8_t* buffer = AMediaCodec_getInputBuffer(m_codec, static_cast<size_t>(index), &capacity);
                const size_t copied = std::min<size_t>(size, capacity);
                std::memcpy(buffer, data, copied);
                AMediaCodec_queueInputBuffer(m_codec, static_cast<size_t>(index), 0, copied,
                                             static_cast<uint64_t>(timestamp), 0);
                break;
            }
            ReceivePictures(0);
        }
        ReceivePictures(0);
    }

    void Drain() override {
        for (int attempt = 0; attempt < 100; ++attempt) {
            const ssize_t index = AMediaCodec_dequeueInputBuffer(m_codec, 2000);
            if (index >= 0) {
                AMediaCodec_queueInputBuffer(m_codec, static_cast<size_t>(index), 0, 0, 0,
                                             AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                break;
            }
            ReceivePictures(0);
        }
        for (int attempt = 0; attempt < 200 && !ReceivePictures(5000); ++attempt) {
        }
        AMediaCodec_flush(m_codec);
    }

    void Reset() override {
        AMediaCodec_flush(m_codec);
        m_pictures.clear();
    }

    bool GetPicture(uint32_t index, VideoStreamPicture& picture) override {
        if (index >= m_pictures.size()) {
            return false;
        }
        picture.width = m_pictures[index].width;
        picture.height = m_pictures[index].height;
        picture.timestamp = m_pictures[index].timestamp;
        return true;
    }

    void DropPicture() override {
        if (!m_pictures.empty()) {
            m_pictures.pop_front();
        }
    }

    bool Render(const VideoStreamImage& image, uint8_t* out, uint64_t size) override {
        if (m_pictures.empty() || image.width == 0 || image.height == 0) {
            return false;
        }
        const bool is_nv12 = image.format == VideoStreamFormat::Nv12;
        const uint64_t rows_end = image.pitch * image.height;
        const uint64_t end = is_nv12 ? image.chromaOffset + image.pitch * ((uint64_t{image.height} + 1) / 2) : rows_end;
        if (size < end || size < rows_end) {
            return false;
        }
        const Nv12Picture& picture = m_pictures.front();
        const uint8_t* const luma = picture.pixels.data();
        const uint8_t* const chroma = luma + size_t{picture.width} * picture.height;
        if (is_nv12 && image.width == picture.width && image.height == picture.height) {
            CopyRows(out, image.pitch, luma, static_cast<int>(picture.width), picture.width, picture.height);
            CopyRows(out + image.chromaOffset, image.pitch, chroma, static_cast<int>(picture.width),
                     (picture.width + 1) / 2 * 2, (picture.height + 1) / 2);
            return true;
        }
        m_scaler = sws_getCachedContext(m_scaler, static_cast<int>(picture.width), static_cast<int>(picture.height),
                                        AV_PIX_FMT_NV12, static_cast<int>(image.width), static_cast<int>(image.height),
                                        PixelFormatOf(image.format), SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (m_scaler == nullptr) {
            return false;
        }
        const int* const coefficients =
            sws_getCoefficients(picture.height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601);
        sws_setColorspaceDetails(m_scaler, coefficients, 0, coefficients, !is_nv12, 0, 1 << 16, 1 << 16);
        const std::array<const uint8_t*, 4> in_planes{luma, chroma, nullptr, nullptr};
        const std::array<int, 4> in_strides{static_cast<int>(picture.width), static_cast<int>(picture.width), 0, 0};
        const std::array<uint8_t*, 4> planes{out, is_nv12 ? out + image.chromaOffset : nullptr, nullptr, nullptr};
        const std::array<int, 4> strides{static_cast<int>(image.pitch), is_nv12 ? static_cast<int>(image.pitch) : 0,
                                         0, 0};
        sws_scale(m_scaler, in_planes.data(), in_strides.data(), 0, static_cast<int>(picture.height), planes.data(),
                  strides.data());
        return true;
    }

    void Release() override {
        delete this;
    }

private:
    static constexpr int32_t COLOR_FORMAT_YUV420_PLANAR = 19;
    static constexpr int32_t COLOR_FORMAT_YUV420_SEMI_PLANAR = 21;
    static constexpr int32_t COLOR_FORMAT_YUV420_FLEXIBLE = 0x7F420888;
    static constexpr int32_t COLOR_FORMAT_QCOM_SEMI_PLANAR_32M = 0x7FA30C04;

    struct Nv12Picture {
        uint32_t width;
        uint32_t height;
        uint64_t timestamp;
        std::vector<uint8_t> pixels;
    };

    ~MediaCodecStreamDecoder() {
        if (m_codec != nullptr) {
            AMediaCodec_stop(m_codec);
            AMediaCodec_delete(m_codec);
        }
        sws_freeContext(m_scaler);
    }

    void ReadOutputFormat() {
        AMediaFormat* format = AMediaCodec_getOutputFormat(m_codec);
        int32_t value = 0;
        if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &value)) m_width = value;
        if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &value)) m_height = value;
        m_stride = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_STRIDE, &value) && value > 0 ? value : m_width;
        m_slice_height =
            AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &value) && value > 0 ? value : m_height;
        if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &value)) m_color_format = value;
        int32_t left = 0, top = 0, right = 0, bottom = 0;
        m_crop_width = m_width;
        m_crop_height = m_height;
        if (AMediaFormat_getRect(format, AMEDIAFORMAT_KEY_DISPLAY_CROP, &left, &top, &right, &bottom)) {
            m_crop_width = right - left + 1;
            m_crop_height = bottom - top + 1;
        }
        LOG_INFO(HW_GPU, "Movie decoder output: {}x{} (crop {}x{}), stride {}, slice height {}, color format {:#x}",
                 m_width, m_height, m_crop_width, m_crop_height, m_stride, m_slice_height, m_color_format);
        AMediaFormat_delete(format);
    }

    // Takes the pictures the codec has ready. True once the end of the stream came out.
    bool ReceivePictures(int64_t timeout_us) {
        for (;;) {
            AMediaCodecBufferInfo info{};
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(m_codec, &info, timeout_us);
            if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                ReadOutputFormat();
                continue;
            }
            if (index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                continue;
            }
            if (index < 0) {
                return false;
            }
            size_t capacity = 0;
            const uint8_t* buffer = AMediaCodec_getOutputBuffer(m_codec, static_cast<size_t>(index), &capacity);
            if (buffer != nullptr && info.size > 0 && m_crop_width > 0 && m_crop_height > 0) {
                StorePicture(buffer + info.offset, static_cast<size_t>(info.size),
                             static_cast<uint64_t>(info.presentationTimeUs));
            }
            AMediaCodec_releaseOutputBuffer(m_codec, static_cast<size_t>(index), false);
            if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0) {
                return true;
            }
            timeout_us = 0;
        }
    }

    void StorePicture(const uint8_t* data, size_t size, uint64_t timestamp) {
        const uint32_t width = static_cast<uint32_t>(m_crop_width) & ~1u;
        const uint32_t height = static_cast<uint32_t>(m_crop_height) & ~1u;
        const size_t stride = static_cast<size_t>(m_stride);
        const size_t luma_size = stride * static_cast<size_t>(m_slice_height);
        Nv12Picture picture{width, height, timestamp, std::vector<uint8_t>(size_t{width} * height * 3 / 2)};
        uint8_t* const luma = picture.pixels.data();
        uint8_t* const chroma = luma + size_t{width} * height;
        if (luma_size + stride * (height / 2) > size + stride) {
            return;
        }
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(luma + size_t{y} * width, data + y * stride, width);
        }
        if (m_color_format == COLOR_FORMAT_YUV420_PLANAR) {
            const size_t chroma_stride = stride / 2;
            const uint8_t* const u = data + luma_size;
            const uint8_t* const v = u + chroma_stride * static_cast<size_t>(m_slice_height / 2);
            for (uint32_t y = 0; y < height / 2; ++y) {
                for (uint32_t x = 0; x < width / 2; ++x) {
                    chroma[size_t{y} * width + x * 2] = u[y * chroma_stride + x];
                    chroma[size_t{y} * width + x * 2 + 1] = v[y * chroma_stride + x];
                }
            }
        } else {
            // NV12 (semi-planar, including Qualcomm's 32m layout and flexible YUV on Qualcomm)
            for (uint32_t y = 0; y < height / 2; ++y) {
                std::memcpy(chroma + size_t{y} * width, data + luma_size + y * stride, width);
            }
        }
        m_pictures.push_back(std::move(picture));
    }

    AMediaCodec* m_codec{};
    bool m_is_open{};
    int32_t m_width{};
    int32_t m_height{};
    int32_t m_crop_width{};
    int32_t m_crop_height{};
    int32_t m_stride{};
    int32_t m_slice_height{};
    int32_t m_color_format{COLOR_FORMAT_YUV420_SEMI_PLANAR};
    SwsContext* m_scaler{};
    std::deque<Nv12Picture> m_pictures;
};
#endif

} // Anonymous namespace

VideoStreamDecoder::VideoStreamDecoder(NvdecCommon::VideoCodec codec, bool use_gpu) {
    m_decoder.emplace(codec);
    if (m_decoder->GetCodec() == nullptr) {
        return;
    }
    m_context.emplace(*m_decoder);
    if (use_gpu) {
        m_hardware.emplace();
        m_hardware->InitializeForDecoder(*m_context, *m_decoder);
    }
    m_is_open = m_context->OpenContext(*m_decoder);
}

VideoStreamDecoder::~VideoStreamDecoder() {
    sws_freeContext(m_scaler);
}

void VideoStreamDecoder::Decode(const uint8_t* data, uint32_t size, uint64_t timestamp) {
    if (size == 0) {
        return;
    }
    // FFmpeg reads past the end of the packet
    m_packet.assign(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    std::memcpy(m_packet.data(), data, size);
    FFmpeg::Packet packet{std::span<const uint8_t>{m_packet.data(), size}};
    if (!packet.IsValid()) {
        return;
    }
    packet.GetPacket()->pts = static_cast<int64_t>(timestamp);
    // Hidden frames give no picture
    if (m_pending_timestamps.size() >= MAX_PENDING_TIMESTAMPS) {
        m_pending_timestamps.erase(m_pending_timestamps.begin());
    }
    m_pending_timestamps.insert(timestamp);
    m_context->SendPacket(packet);
    ReceivePictures();
}

void VideoStreamDecoder::Drain() {
    avcodec_send_packet(m_context->GetCodecContext(), nullptr);
    ReceivePictures();
    avcodec_flush_buffers(m_context->GetCodecContext());
    m_pending_timestamps.clear();
}

void VideoStreamDecoder::Reset() {
    avcodec_flush_buffers(m_context->GetCodecContext());
    m_pending_timestamps.clear();
    m_pictures.clear();
}

void VideoStreamDecoder::ReceivePictures() {
    bool is_interlaced = false;
    while (std::unique_ptr<FFmpeg::Frame> frame = m_context->ReceiveFrame(&is_interlaced)) {
        const uint64_t timestamp = TakeTimestamp(*frame->GetFrame());
        m_pictures.push_back({timestamp, std::move(frame)});
    }
}

uint64_t VideoStreamDecoder::TakeTimestamp(const AVFrame& frame) {
    const int64_t stamp = frame.best_effort_timestamp != AV_NOPTS_VALUE ? frame.best_effort_timestamp : frame.pts;
    if (stamp != AV_NOPTS_VALUE) {
        const uint64_t timestamp = static_cast<uint64_t>(stamp);
        if (const auto it = m_pending_timestamps.find(timestamp); it != m_pending_timestamps.end()) {
            m_pending_timestamps.erase(it);
        }
        return timestamp;
    }
    if (m_pending_timestamps.empty()) {
        return 0;
    }
    const uint64_t timestamp = *m_pending_timestamps.begin();
    m_pending_timestamps.erase(m_pending_timestamps.begin());
    return timestamp;
}

bool VideoStreamDecoder::GetPicture(uint32_t index, VideoStreamPicture& picture) {
    if (index >= m_pictures.size()) {
        return false;
    }
    const Picture& queued = m_pictures[index];
    picture.width = static_cast<uint32_t>(queued.frame->GetWidth());
    picture.height = static_cast<uint32_t>(queued.frame->GetHeight());
    picture.timestamp = queued.timestamp;
    return true;
}

void VideoStreamDecoder::DropPicture() {
    if (!m_pictures.empty()) {
        m_pictures.pop_front();
    }
}

bool VideoStreamDecoder::Render(const VideoStreamImage& image, uint8_t* out, uint64_t size) {
    if (m_pictures.empty() || image.width == 0 || image.height == 0) {
        return false;
    }
    const bool is_nv12 = image.format == VideoStreamFormat::Nv12;
    const uint64_t rows_end = image.pitch * image.height;
    const uint64_t end = is_nv12 ? image.chromaOffset + image.pitch * ((uint64_t{image.height} + 1) / 2) : rows_end;
    const uint64_t min_pitch = is_nv12 ? (uint64_t{image.width} + 1) / 2 * 2 : uint64_t{image.width} * 4;
    if (image.pitch < min_pitch || size < end || size < rows_end) {
        return false;
    }
    const AVFrame& frame = *m_pictures.front().frame->GetFrame();
    if (is_nv12 && CopyToNv12(frame, image, out)) {
        return true;
    }

    m_scaler = sws_getCachedContext(m_scaler, frame.width, frame.height, static_cast<AVPixelFormat>(frame.format),
                                    static_cast<int>(image.width), static_cast<int>(image.height),
                                    PixelFormatOf(image.format), SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (m_scaler == nullptr) {
        LOG_ERROR(HW_GPU, "Cannot convert a {} video frame",
                  av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame.format)));
        return false;
    }
    const int* const coefficients = sws_getCoefficients(ColorSpaceOf(frame));
    sws_setColorspaceDetails(m_scaler, coefficients, frame.color_range == AVCOL_RANGE_JPEG, coefficients, !is_nv12, 0,
                             1 << 16, 1 << 16);
    const std::array<uint8_t*, 4> planes{out, is_nv12 ? out + image.chromaOffset : nullptr, nullptr, nullptr};
    const std::array<int, 4> strides{static_cast<int>(image.pitch), is_nv12 ? static_cast<int>(image.pitch) : 0, 0, 0};
    sws_scale(m_scaler, frame.data, frame.linesize, 0, frame.height, planes.data(), strides.data());
    return true;
}

void VideoStreamDecoder::Release() {
    delete this;
}

IVideoStreamDecoder* CreateVideoStreamDecoder(const char* mime_type) {
    const std::optional<NvdecCommon::VideoCodec> codec = CodecOf(mime_type);
    if (!codec) {
        LOG_ERROR(HW_GPU, "No decoder for \"{}\" video", mime_type);
        return nullptr;
    }
#ifdef __ANDROID__
    if (*codec == NvdecCommon::VideoCodec::AV1) {
        MediaCodecStreamDecoder* const decoder = new MediaCodecStreamDecoder("video/av01");
        if (!decoder->IsOpen()) {
            LOG_ERROR(HW_GPU, "MediaCodec cannot decode \"{}\" video", mime_type);
            decoder->Release();
            return nullptr;
        }
        return decoder;
    }
#endif
    // FFmpeg decodes AV1 on the GPU only
    const bool use_gpu = *codec == NvdecCommon::VideoCodec::AV1 || videoSettings.nvdec_emulation == NvdecEmulation::Gpu;
    VideoStreamDecoder* const decoder = new VideoStreamDecoder(*codec, use_gpu);
    if (!decoder->IsOpen()) {
        LOG_ERROR(HW_GPU, "Could not open a decoder for \"{}\" video", mime_type);
        decoder->Release();
        return nullptr;
    }
    return decoder;
}

} // namespace Tegra::Host1x
