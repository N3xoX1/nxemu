// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/sink/device.h"
#include "nxemu-audio/sink/sink.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace
{
void ClampPackMono(int16_t * dst, const int32_t * src, uint32_t frames) noexcept
{
    uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; i + 8 <= frames; i += 8)
    {
        const int16x4_t lo = vqmovn_s32(vld1q_s32(src + i));
        const int16x8_t packed = vqmovn_high_s32(lo, vld1q_s32(src + i + 4));
        vst1q_s16(dst + i, packed);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    for (; i + 8 <= frames; i += 8)
    {
        const __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        const __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i + 4));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_packs_epi32(lo, hi));
    }
#endif
    constexpr int32_t min = std::numeric_limits<int16_t>::min();
    constexpr int32_t max = std::numeric_limits<int16_t>::max();
    for (; i < frames; ++i)
    {
        dst[i] = static_cast<int16_t>(std::clamp(src[i], min, max));
    }
}

void ClampInterleaveStereo(int16_t * dst, const int32_t * left, const int32_t * right, uint32_t frames) noexcept
{
    uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; i + 8 <= frames; i += 8)
    {
        const int16x8_t l = vqmovn_high_s32(vqmovn_s32(vld1q_s32(left + i)), vld1q_s32(left + i + 4));
        const int16x8_t r = vqmovn_high_s32(vqmovn_s32(vld1q_s32(right + i)), vld1q_s32(right + i + 4));
        const int16x8x2_t pair{{l, r}};
        vst2q_s16(dst + i * 2, pair);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    for (; i + 8 <= frames; i += 8)
    {
        const __m128i l = _mm_packs_epi32(
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(left + i)),
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(left + i + 4)));
        const __m128i r = _mm_packs_epi32(
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(right + i)),
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(right + i + 4)));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i * 2), _mm_unpacklo_epi16(l, r));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i * 2 + 8), _mm_unpackhi_epi16(l, r));
    }
#endif
    constexpr int32_t min = std::numeric_limits<int16_t>::min();
    constexpr int32_t max = std::numeric_limits<int16_t>::max();
    for (; i < frames; ++i)
    {
        dst[i * 2 + 0] = static_cast<int16_t>(std::clamp(left[i], min, max));
        dst[i * 2 + 1] = static_cast<int16_t>(std::clamp(right[i], min, max));
    }
}
} // namespace

void DeviceSinkCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DeviceSinkCommand\n\t{} session {} input_count {}\n\tinputs: ", std::string_view(name), session_id, input_count);
    for (uint32_t i = 0; i < input_count; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n";
}

void DeviceSinkCommand::Process(const CommandListProcessor & processor)
{
    constexpr int32_t min = std::numeric_limits<int16_t>::min();
    constexpr int32_t max = std::numeric_limits<int16_t>::max();

    AudioSinkStream * stream{processor.GetOutputSinkStream()};
    stream->SetSystemChannels(input_count);

    AudioSinkBuffer out_buffer{
        .frames{TargetSampleCount},
        .frames_played{0},
        .tag{0},
        .consumed{false},
    };

    const std::span<const int32_t> sample_buffer_{processor.WorkbufferAt<int32_t>(sample_buffer), sample_buffer_count};
    std::array<int16_t, TargetSampleCount * MaxChannels> samples{};
    // An input comes from the game: it can be negative, or past the end of the samples. Such a channel stays silent.
    const auto channel_samples = [&](uint32_t channel) -> const int32_t * {
        const int64_t offset{static_cast<int64_t>(inputs[channel]) * static_cast<int64_t>(out_buffer.frames)};
        if (offset < 0 || static_cast<uint64_t>(offset) + out_buffer.frames > sample_buffer_.size())
        {
            return nullptr;
        }
        return sample_buffer_.data() + offset;
    };
    const int32_t * const first{input_count == 1 || input_count == 2 ? channel_samples(0) : nullptr};
    const int32_t * const second{input_count == 2 ? channel_samples(1) : nullptr};
    if (first && second)
    {
        ClampInterleaveStereo(samples.data(), first, second, out_buffer.frames);
    }
    else if (first && input_count == 1)
    {
        ClampPackMono(samples.data(), first, out_buffer.frames);
    }
    else
    {
        for (uint32_t channel = 0; channel < input_count; channel++)
        {
            const int32_t * const source{channel_samples(channel)};
            if (!source)
            {
                continue;
            }

            for (uint32_t index = 0; index < out_buffer.frames; index++)
            {
                samples[index * input_count + channel] = static_cast<int16_t>(std::clamp(source[index], min, max));
            }
        }
    }

    out_buffer.tag = reinterpret_cast<uint64_t>(samples.data());
    stream->AppendBuffer(out_buffer, {samples.data(), out_buffer.frames * input_count});

    if (stream->IsPaused())
    {
        stream->Start();
    }
}

bool DeviceSinkCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
