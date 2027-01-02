// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>

extern "C" {
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include <libswscale/swscale.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

#include "common/state_archive.h"
#include "module_common/assert_format.h"
#include "common/bit_field.h"
#include <cstdint>
#include "module_common/assert_format.h"
#include "module_common/log.h"

#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/nvdec.h"
#include "yuzu_video_core/host1x/vic.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/textures/decoders.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "yuzu_video_core/simd_x64.h"
#endif

namespace Tegra {

namespace Host1x {

namespace {
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_VIC_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_VIC_TARGET(isa) __attribute__((target(isa), noinline))
#endif

inline std::size_t InterleaveChromaSse2(uint8_t* dst, const uint8_t* cb, const uint8_t* cr,
                                        std::size_t count) noexcept {
    std::size_t x = 0;
    for (; x + 16 <= count; x += 16) {
        const __m128i u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + x));
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cr + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 2), _mm_unpacklo_epi8(u, v));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 2 + 16), _mm_unpackhi_epi8(u, v));
    }
    return x;
}

NXEMU_VIC_TARGET("avx2")
inline std::size_t InterleaveChromaAvx2(uint8_t* dst, const uint8_t* cb, const uint8_t* cr,
                                        std::size_t count) noexcept {
    std::size_t x = 0;
    for (; x + 32 <= count; x += 32) {
        const __m256i u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cb + x));
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cr + x));
        const __m256i lo = _mm256_unpacklo_epi8(u, v);
        const __m256i hi = _mm256_unpackhi_epi8(u, v);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x * 2),
                            _mm256_permute2x128_si256(lo, hi, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x * 2 + 32),
                            _mm256_permute2x128_si256(lo, hi, 0x31));
    }
    _mm256_zeroupper();
    return x + InterleaveChromaSse2(dst + x * 2, cb + x, cr + x, count - x);
}
#undef NXEMU_VIC_TARGET
#endif

inline void InterleaveChromaRow(uint8_t* dst, const uint8_t* cb, const uint8_t* cr,
                                std::size_t count) noexcept {
    std::size_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; x + 16 <= count; x += 16) {
        const uint8x16x2_t pair{{vld1q_u8(cb + x), vld1q_u8(cr + x)}};
        vst2q_u8(dst + x * 2, pair);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    using InterleaveFunction =
        std::size_t (*)(uint8_t*, const uint8_t*, const uint8_t*, std::size_t) noexcept;
    static const InterleaveFunction fn =
        Common::X64Simd::DetectFeatures().avx2 ? InterleaveChromaAvx2 : InterleaveChromaSse2;
    x = fn(dst, cb, cr, count);
#endif
    for (; x < count; ++x) {
        dst[x * 2] = cb[x];
        dst[x * 2 + 1] = cr[x];
    }
}

enum class VideoPixelFormat : u64_le {
    RGBA8 = 0x1f,
    BGRA8 = 0x20,
    RGBX8 = 0x23,
    YUV420 = 0x44,
};
} // Anonymous namespace

union VicConfig {
    u64_le raw{};
    BitField<0, 7, VideoPixelFormat> pixel_format;
    BitField<7, 2, u64_le> chroma_loc_horiz;
    BitField<9, 2, u64_le> chroma_loc_vert;
    BitField<11, 4, u64_le> block_linear_kind;
    BitField<15, 4, u64_le> block_linear_height_log2;
    BitField<32, 14, u64_le> surface_width_minus1;
    BitField<46, 14, u64_le> surface_height_minus1;
};

Vic::Vic(Host1x & host1x_, std::shared_ptr<Nvdec> nvdec_processor_) :
    host1x(host1x_),
    nvdec_processor(std::move(nvdec_processor_)), 
    converted_frame_buffer{nullptr, av_free}
{
}

Vic::~Vic() = default;

void Vic::ProcessMethod(Method method, uint32_t argument) {
    LOG_DEBUG(HW_GPU, "Vic method 0x{:X}", static_cast<uint32_t>(method));
    const uint64_t arg = static_cast<uint64_t>(argument) << 8;
    switch (method) {
    case Method::Execute:
        Execute();
        break;
    case Method::SetConfigStructOffset:
        config_struct_address = arg;
        break;
    case Method::SetOutputSurfaceLumaOffset:
        output_surface_luma_address = arg;
        break;
    case Method::SetOutputSurfaceChromaOffset:
        output_surface_chroma_address = arg;
        break;
    default:
        break;
    }
}

void Vic::Serialize(Common::StateArchive& ar) {
    ar(config_struct_address, output_surface_luma_address, output_surface_chroma_address);
}

void Vic::Execute() {
    if (output_surface_luma_address == 0) {
        LOG_ERROR(Service_NVDRV, "VIC Luma address not set.");
        return;
    }
    const VicConfig config{host1x.GMMU().Read<uint64_t>(config_struct_address + 0x20)};
    std::unique_ptr<FFmpeg::Frame> frame = nvdec_processor->GetFrame();
    if (!frame) {
        return;
    }
    const uint64_t surface_width = config.surface_width_minus1 + 1;
    const uint64_t surface_height = config.surface_height_minus1 + 1;
    const uint64_t frame_width = static_cast<uint64_t>(frame->GetWidth());
    const uint64_t frame_height = static_cast<uint64_t>(frame->GetHeight());
    if ((frame_width != surface_width || frame_height != surface_height) &&
        (frame_width != mismatch_frame_width || frame_height != mismatch_frame_height ||
         surface_width != mismatch_surface_width || surface_height != mismatch_surface_height)) {
        // Decoders pad frames to whole macroblocks (1920x1080 decodes as 1920x1088), so this
        // repeats for every frame of a video. Log it once per size change.
        // TODO: Properly support multiple video streams with differing frame dimensions
        LOG_WARNING(Service_NVDRV, "Frame dimensions {}x{} don't match surface dimensions {}x{}",
                    frame_width, frame_height, surface_width, surface_height);
        mismatch_frame_width = frame_width;
        mismatch_frame_height = frame_height;
        mismatch_surface_width = surface_width;
        mismatch_surface_height = surface_height;
    }
    switch (config.pixel_format) {
    case VideoPixelFormat::RGBA8:
    case VideoPixelFormat::BGRA8:
    case VideoPixelFormat::RGBX8:
        WriteRGBFrame(std::move(frame), config);
        break;
    case VideoPixelFormat::YUV420:
        WriteYUVFrame(std::move(frame), config);
        break;
    default:
        UNIMPLEMENTED_MSG("Unknown video pixel format {:X}", config.pixel_format.Value());
        break;
    }
}

void Vic::WriteRGBFrame(std::unique_ptr<FFmpeg::Frame> frame, const VicConfig& config) {
    LOG_TRACE(Service_NVDRV, "Writing RGB Frame");

    const int frame_width = frame->GetWidth();
    const int frame_height = frame->GetHeight();
    const AVPixelFormat frame_format = frame->GetPixelFormat();

    if (!scaler_ctx || frame_width != scaler_width || frame_height != scaler_height) {
        const AVPixelFormat target_format = [pixel_format = config.pixel_format]() {
            switch (pixel_format) {
            case VideoPixelFormat::RGBA8:
                return AV_PIX_FMT_RGBA;
            case VideoPixelFormat::BGRA8:
                return AV_PIX_FMT_BGRA;
            case VideoPixelFormat::RGBX8:
                return AV_PIX_FMT_RGB0;
            default:
                return AV_PIX_FMT_RGBA;
            }
        }();

        sws_freeContext(scaler_ctx);
        // Frames are decoded into either YUV420 or NV12 formats. Convert to desired RGB format
        scaler_ctx = sws_getContext(frame_width, frame_height, frame_format, frame_width,
                                    frame_height, target_format, 0, nullptr, nullptr, nullptr);
        scaler_width = frame_width;
        scaler_height = frame_height;
        converted_frame_buffer.reset();
    }
    if (!converted_frame_buffer) {
        const size_t frame_size = frame_width * frame_height * 4;
        converted_frame_buffer = AVMallocPtr{static_cast<uint8_t*>(av_malloc(frame_size)), av_free};
    }
    const std::array<int, 4> converted_stride{frame_width * 4, frame_height * 4, 0, 0};
    uint8_t* const converted_frame_buf_addr{converted_frame_buffer.get()};
    sws_scale(scaler_ctx, frame->GetPlanes(), frame->GetStrides(), 0, frame_height,
              &converted_frame_buf_addr, converted_stride.data());

    // Use the minimum of surface/frame dimensions to avoid buffer overflow.
    const uint32_t surface_width = static_cast<uint32_t>(config.surface_width_minus1) + 1;
    const uint32_t surface_height = static_cast<uint32_t>(config.surface_height_minus1) + 1;
    const uint32_t width = std::min(surface_width, static_cast<uint32_t>(frame_width));
    const uint32_t height = std::min(surface_height, static_cast<uint32_t>(frame_height));
    const uint32_t blk_kind = static_cast<uint32_t>(config.block_linear_kind);
    if (blk_kind != 0) {
        // swizzle pitch linear to block linear
        const uint32_t block_height = static_cast<uint32_t>(config.block_linear_height_log2);
        const std::size_t size = Texture::CalculateSize(true, 4, width, height, 1, block_height, 0);
        luma_buffer.resize_destructive(size);
        std::span<const uint8_t> frame_buff(converted_frame_buf_addr, 4 * width * height);
        Texture::SwizzleSubrect(luma_buffer, frame_buff, 4, width, height, 1, 0, 0, width, height,
                                block_height, 0, width * 4);

        host1x.GMMU().WriteBlock(output_surface_luma_address, luma_buffer.data(), size);
    } else {
        // send pitch linear frame
        const size_t linear_size = width * height * 4;
        host1x.GMMU().WriteBlock(output_surface_luma_address, converted_frame_buf_addr,
                                 linear_size);
    }
}

void Vic::WriteYUVFrame(std::unique_ptr<FFmpeg::Frame> frame, const VicConfig& config) {
    LOG_TRACE(Service_NVDRV, "Writing YUV420 Frame");

    const std::size_t surface_width = config.surface_width_minus1 + 1;
    const std::size_t surface_height = config.surface_height_minus1 + 1;
    const std::size_t aligned_width = (surface_width + 0xff) & ~0xffUL;
    // Use the minimum of surface/frame dimensions to avoid buffer overflow.
    const size_t frame_width = std::min(surface_width, static_cast<size_t>(frame->GetWidth()));
    const size_t frame_height = std::min(surface_height, static_cast<size_t>(frame->GetHeight()));

    const size_t stride = static_cast<size_t>(frame->GetStride(0));

    luma_buffer.resize_destructive(aligned_width * surface_height);
    chroma_buffer.resize_destructive(aligned_width * surface_height / 2);

    // Populate luma buffer
    const uint8_t* luma_src = frame->GetData(0);
    for (std::size_t y = 0; y < frame_height; ++y) {
        const std::size_t src = y * stride;
        const std::size_t dst = y * aligned_width;
        std::memcpy(luma_buffer.data() + dst, luma_src + src, frame_width);
    }
    host1x.GMMU().WriteBlock(output_surface_luma_address, luma_buffer.data(), luma_buffer.size());

    // Chroma
    const std::size_t half_height = frame_height / 2;
    const size_t half_stride = static_cast<size_t>(frame->GetStride(1));

    switch (frame->GetPixelFormat()) {
    case AV_PIX_FMT_YUV420P: {
        // Frame from FFmpeg software
        // Populate chroma buffer from both channels with interleaving.
        const std::size_t half_width = frame_width / 2;
        uint8_t* chroma_buffer_data = chroma_buffer.data();
        const uint8_t* chroma_b_src = frame->GetData(1);
        const uint8_t* chroma_r_src = frame->GetData(2);
        for (std::size_t y = 0; y < half_height; ++y) {
            const std::size_t src = y * half_stride;
            const std::size_t dst = y * aligned_width;
            InterleaveChromaRow(chroma_buffer_data + dst, chroma_b_src + src, chroma_r_src + src,
                                half_width);
        }
        break;
    }
    case AV_PIX_FMT_NV12: {
        // Frame from VA-API hardware
        // This is already interleaved so just copy
        const uint8_t* chroma_src = frame->GetData(1);
        for (std::size_t y = 0; y < half_height; ++y) {
            const std::size_t src = y * stride;
            const std::size_t dst = y * aligned_width;
            std::memcpy(chroma_buffer.data() + dst, chroma_src + src, frame_width);
        }
        break;
    }
    default:
        ASSERT(false);
        break;
    }
    host1x.GMMU().WriteBlock(output_surface_chroma_address, chroma_buffer.data(),
                             chroma_buffer.size());
}

} // namespace Host1x

} // namespace Tegra
