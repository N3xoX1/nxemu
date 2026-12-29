// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include "common/scratch_buffer.h"
#include "module_common/log.h"
#include "nxemu-audio/renderer/command/data_source/decode.h"
#include "nxemu-audio/renderer/command/resample/resample.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/guest_memory.h"
#include <nxemu-module-spec/cpu.h>

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "nxemu-audio/renderer/simd_x64.h"
#endif

namespace
{
void ConvertFloatMonoToPcm16(int16_t * dst, const float * src, uint32_t count) noexcept
{
    constexpr float scale_val = static_cast<float>(std::numeric_limits<int16_t>::max());
    constexpr float min_val = static_cast<float>(std::numeric_limits<int16_t>::min());
    uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    const float32x4_t vmax = vdupq_n_f32(scale_val);
    const float32x4_t vmin = vdupq_n_f32(min_val);
    for (; i + 8 <= count; i += 8)
    {
        const float32x4_t f0 = vmaxq_f32(vmin, vminq_f32(vmax, vmulq_f32(vld1q_f32(src + i), vmax)));
        const float32x4_t f1 = vmaxq_f32(vmin, vminq_f32(vmax, vmulq_f32(vld1q_f32(src + i + 4), vmax)));
        vst1q_s16(dst + i, vqmovn_high_s32(vqmovn_s32(vcvtq_s32_f32(f0)), vcvtq_s32_f32(f1)));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128 vmax = _mm_set1_ps(scale_val);
    const __m128 vmin = _mm_set1_ps(min_val);
    for (; i + 8 <= count; i += 8)
    {
        const __m128 f0 = _mm_max_ps(vmin, _mm_min_ps(vmax, _mm_mul_ps(_mm_loadu_ps(src + i), vmax)));
        const __m128 f1 = _mm_max_ps(vmin, _mm_min_ps(vmax, _mm_mul_ps(_mm_loadu_ps(src + i + 4), vmax)));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i),
                         _mm_packs_epi32(_mm_cvttps_epi32(f0), _mm_cvttps_epi32(f1)));
    }
#endif
    constexpr int32_t min_i16{std::numeric_limits<int16_t>::min()};
    constexpr int32_t max_i16{std::numeric_limits<int16_t>::max()};
    for (; i < count; ++i)
    {
        const int32_t sample{static_cast<int32_t>(src[i] * scale_val)};
        dst[i] = static_cast<int16_t>(std::clamp(sample, min_i16, max_i16));
    }
}

void DeinterleaveStereoInt16(int16_t * dst, const int16_t * src, uint32_t count, uint32_t target_channel) noexcept
{
    uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; i + 16 <= count; i += 16)
    {
        const int16x8x2_t d0 = vld2q_s16(src + i * 2);
        const int16x8x2_t d1 = vld2q_s16(src + (i + 8) * 2);
        vst1q_s16(dst + i, d0.val[target_channel]);
        vst1q_s16(dst + i + 8, d1.val[target_channel]);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const int shift = target_channel == 0 ? 16 : 0;
    for (; i + 8 <= count; i += 8)
    {
        __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 2));
        __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 2 + 8));
        if (shift != 0)
        {
            a = _mm_slli_epi32(a, 16);
            b = _mm_slli_epi32(b, 16);
        }
        a = _mm_srai_epi32(a, 16);
        b = _mm_srai_epi32(b, 16);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_packs_epi32(a, b));
    }
#endif
    for (; i < count; ++i)
    {
        dst[i] = src[i * 2 + target_channel];
    }
}
} // namespace

constexpr uint32_t TempBufferSize = 0x3F00;
constexpr std::array<uint8_t, 3> PitchBySrcQuality = {4, 8, 4};

template <typename T>
static uint32_t DecodePcm(IMemory & memory, std::span<int16_t> out_buffer, const DecodeArg & req)
{
    constexpr int32_t min{std::numeric_limits<int16_t>::min()};
    constexpr int32_t max{std::numeric_limits<int16_t>::max()};

    if (req.buffer == 0 || req.buffer_size == 0)
    {
        return 0;
    }

    if (req.start_offset >= req.end_offset)
    {
        return 0;
    }

    uint32_t samples_to_decode{std::min(req.samples_to_read, req.end_offset - req.start_offset - req.offset)};
    uint32_t channel_count{static_cast<uint32_t>(req.channel_count)};

    switch (req.channel_count)
    {
    default:
    {
        const CpuAddr source{req.buffer + (((req.start_offset + req.offset) * channel_count) * sizeof(T))};
        const uint64_t size{channel_count * samples_to_decode};

        GuestMemory<IMemory, T, ::GuestMemoryFlags::UnsafeRead> samples(memory, source, size);
        if constexpr (std::is_floating_point_v<T>)
        {
            for (uint32_t i = 0; i < samples_to_decode; i++)
            {
                int32_t sample{static_cast<int32_t>(samples[i * channel_count + req.target_channel] * std::numeric_limits<int16_t>::max())};
                out_buffer[i] = static_cast<int16_t>(std::clamp(sample, min, max));
            }
        }
        else if (channel_count == 2 && (req.target_channel == 0 || req.target_channel == 1))
        {
            DeinterleaveStereoInt16(out_buffer.data(), samples.data(), samples_to_decode,
                                    static_cast<uint32_t>(req.target_channel));
        }
        else
        {
            for (uint32_t i = 0; i < samples_to_decode; i++)
            {
                out_buffer[i] = samples[i * channel_count + req.target_channel];
            }
        }
    }
    break;

    case 1:
        if (req.target_channel != 0)
        {
            LOG_ERROR(Service_Audio, "Invalid target channel, expected 0, got {}", req.target_channel);
            return 0;
        }

        const CpuAddr source{req.buffer + ((req.start_offset + req.offset) * sizeof(T))};
        GuestMemory<IMemory, T, ::GuestMemoryFlags::UnsafeRead> samples(memory, source, samples_to_decode);

        if constexpr (std::is_floating_point_v<T>)
        {
            ConvertFloatMonoToPcm16(out_buffer.data(), samples.data(), samples_to_decode);
        }
        else
        {
            std::memcpy(out_buffer.data(), samples.data(), samples_to_decode * sizeof(int16_t));
        }
        break;
    }

    return samples_to_decode;
}

static int16_t DecodeAdpcmSample(int32_t code, uint8_t scale, int32_t coeff0, int32_t coeff1, int16_t & yn0, int16_t & yn1)
{
    const int32_t xn = code * (1 << scale);
    const int32_t prediction = coeff0 * yn0 + coeff1 * yn1;
    const int32_t sample = ((xn << 11) + 0x400 + prediction) >> 11;
    const int32_t saturated = std::clamp<int32_t>(sample, -0x8000, 0x7FFF);
    yn1 = yn0;
    yn0 = static_cast<int16_t>(saturated);
    return yn0;
}

static uint32_t DecodeAdpcm(IMemory & memory, std::span<int16_t> out_buffer, const DecodeArg & req)
{
    constexpr uint32_t SamplesPerFrame{14};
    constexpr uint32_t NibblesPerFrame{16};

    if (req.buffer == 0 || req.buffer_size == 0)
    {
        return 0;
    }

    if (req.end_offset < req.start_offset)
    {
        return 0;
    }

    uint32_t end{(req.end_offset % SamplesPerFrame) + NibblesPerFrame * (req.end_offset / SamplesPerFrame)};
    if (req.end_offset % SamplesPerFrame)
    {
        end += 3;
    }
    else
    {
        end += 1;
    }

    if (req.buffer_size < end / 2)
    {
        return 0;
    }

    uint32_t start_pos{req.start_offset + req.offset};
    uint32_t samples_to_process{std::min(req.end_offset - start_pos, req.samples_to_read)};
    if (samples_to_process == 0)
    {
        return 0;
    }

    uint32_t samples_to_read{samples_to_process};
    uint32_t samples_remaining_in_frame{start_pos % SamplesPerFrame};
    uint32_t position_in_frame{(start_pos / SamplesPerFrame) * NibblesPerFrame + samples_remaining_in_frame};

    if (samples_remaining_in_frame)
    {
        position_in_frame += 2;
    }

    const uint32_t size{std::max((samples_to_process / 8U) * SamplesPerFrame, 8U)};
    GuestMemory<IMemory, uint8_t, ::GuestMemoryFlags::UnsafeRead> wavebuffer(memory, req.buffer + position_in_frame / 2, size);

    VoiceState::AdpcmContext * context{req.adpcm_context};
    uint16_t header{context->header};
    uint8_t coeff_index{static_cast<uint8_t>((header >> 4U) & 0x7U)};
    uint8_t scale{static_cast<uint8_t>(header & 0xFU)};
    int32_t coeff0{req.coefficients[coeff_index * 2 + 0]};
    int32_t coeff1{req.coefficients[coeff_index * 2 + 1]};

    int16_t yn0{context->yn0};
    int16_t yn1{context->yn1};

    static constexpr std::array<int32_t, 16> Steps{
        0,
        1,
        2,
        3,
        4,
        5,
        6,
        7,
        -8,
        -7,
        -6,
        -5,
        -4,
        -3,
        -2,
        -1,
    };

    uint32_t read_index{0};
    uint32_t write_index{0};

    while (samples_to_read > 0)
    {
        if ((position_in_frame % NibblesPerFrame) == 0)
        {
            header = wavebuffer[read_index++];
            coeff_index = (header >> 4) & 0x7;
            scale = header & 0xF;
            coeff0 = req.coefficients[coeff_index * 2 + 0];
            coeff1 = req.coefficients[coeff_index * 2 + 1];
            position_in_frame += 2;

            if (samples_to_read >= SamplesPerFrame)
            {
                for (uint32_t i = 0; i < SamplesPerFrame / 2; i++)
                {
                    int32_t code0{Steps[(wavebuffer[read_index] >> 4) & 0xF]};
                    int32_t code1{Steps[wavebuffer[read_index] & 0xF]};
                    read_index++;

                    out_buffer[write_index++] = DecodeAdpcmSample(code0, scale, coeff0, coeff1, yn0, yn1);
                    out_buffer[write_index++] = DecodeAdpcmSample(code1, scale, coeff0, coeff1, yn0, yn1);
                }

                position_in_frame += SamplesPerFrame;
                samples_to_read -= SamplesPerFrame;
                continue;
            }
        }

        uint8_t code{wavebuffer[read_index]};
        if (position_in_frame & 1)
        {
            code &= 0xF;
            read_index++;
        }
        else
        {
            code >>= 4;
        }

        out_buffer[write_index++] = DecodeAdpcmSample(Steps[code], scale, coeff0, coeff1, yn0, yn1);

        position_in_frame++;
        samples_to_read--;
    }

    context->header = header;
    context->yn0 = yn0;
    context->yn1 = yn1;

    return samples_to_process;
}

static void EndWaveBuffer(VoiceState & voice_state, const WaveBufferVersion2 & wavebuffer, uint32_t & index, uint64_t & played_samples, uint32_t & consumed)
{
    voice_state.wave_buffer_valid[index] = false;
    voice_state.loop_count = 0;

    if (wavebuffer.stream_ended)
    {
        played_samples = 0;
    }

    index = (index + 1) % MaxWaveBuffers;
    consumed++;
}

void DecodeFromWaveBuffers(IMemory & memory, const DecodeFromWaveBuffersArgs & args)
{
    VoiceState & voice_state{*args.voice_state};
    uint32_t remaining_sample_count{args.sample_count};
    Common::FixedPoint<49, 15> fraction{voice_state.fraction};

    const Common::FixedPoint<49, 15> sample_rate_ratio{Common::FixedPoint<49, 15>((float)args.source_sample_rate / (float)args.target_sample_rate * (float)args.pitch)};

    // Guest pitch and rates can give a zero ratio, which would divide by zero below, or a
    // negative one, which would read backwards.
    if (sample_rate_ratio <= 0)
    {
        return;
    }

    const Common::FixedPoint<49, 15> size_required{fraction + remaining_sample_count * sample_rate_ratio};

    if (size_required < 0)
    {
        return;
    }

    uint8_t pitch{PitchBySrcQuality[static_cast<uint32_t>(args.src_quality)]};
    if (static_cast<uint32_t>(pitch + size_required.to_int_floor()) > TempBufferSize)
    {
        return;
    }

    uint32_t max_remaining_sample_count{((Common::FixedPoint<17, 15>(TempBufferSize) - fraction) / sample_rate_ratio).to_uint_floor()};
    max_remaining_sample_count = std::min(max_remaining_sample_count, remaining_sample_count);

    uint32_t wavebuffers_consumed{voice_state.wave_buffers_consumed};
    uint32_t wavebuffer_index{voice_state.wave_buffer_index};
    uint64_t played_sample_count{voice_state.played_sample_count};

    bool is_buffer_starved{false};
    uint32_t offset{voice_state.offset};

    std::span<int32_t> output_buffer{args.output};
    std::array<int16_t, TempBufferSize> temp_buffer{};

    while (remaining_sample_count > 0)
    {
        const uint32_t samples_to_write{std::min(remaining_sample_count, max_remaining_sample_count)};
        const uint32_t samples_to_read{(fraction + samples_to_write * sample_rate_ratio).to_uint_floor()};

        uint32_t temp_buffer_pos{0};

        if (!args.IsVoicePitchAndSrcSkippedSupported)
        {
            for (uint32_t i = 0; i < pitch; i++)
            {
                temp_buffer[i] = voice_state.sample_history[i];
            }
            temp_buffer_pos = pitch;
        }

        uint32_t samples_read{0};
        while (samples_read < samples_to_read)
        {
            if (wavebuffer_index >= MaxWaveBuffers)
            {
                LOG_ERROR(Service_Audio, "Invalid wavebuffer index! {}", wavebuffer_index);
                wavebuffer_index = 0;
                voice_state.wave_buffer_valid.fill(false);
                wavebuffers_consumed = MaxWaveBuffers;
            }

            if (!voice_state.wave_buffer_valid[wavebuffer_index])
            {
                is_buffer_starved = true;
                break;
            }

            WaveBufferVersion2 & wavebuffer{args.wave_buffers[wavebuffer_index]};

            if (offset == 0 && args.sample_format == SampleFormat::Adpcm && wavebuffer.context != 0)
            {
                memory.ReadBlockUnsafe(wavebuffer.context, &voice_state.adpcm_context, wavebuffer.context_size);
            }

            uint32_t start_offset{wavebuffer.start_offset};
            uint32_t end_offset{wavebuffer.end_offset};

            if (wavebuffer.loop && voice_state.loop_count > 0 && wavebuffer.loop_start_offset <= wavebuffer.loop_end_offset)
            {
                start_offset = wavebuffer.loop_start_offset;
                end_offset = wavebuffer.loop_end_offset;
            }

            DecodeArg decode_arg{
                .buffer{wavebuffer.buffer},
                .buffer_size{wavebuffer.buffer_size},
                .start_offset{start_offset},
                .end_offset{end_offset},
                .channel_count{args.channel_count},
                .coefficients{},
                .adpcm_context{nullptr},
                .target_channel{args.channel},
                .offset{offset},
                .samples_to_read{samples_to_read - samples_read},
            };

            int32_t samples_decoded{0};

            switch (args.sample_format)
            {
            case SampleFormat::PcmInt16:
                samples_decoded = DecodePcm<int16_t>(memory, {&temp_buffer[temp_buffer_pos], TempBufferSize - temp_buffer_pos}, decode_arg);
                break;

            case SampleFormat::PcmFloat:
                samples_decoded = DecodePcm<float>(memory, {&temp_buffer[temp_buffer_pos], TempBufferSize - temp_buffer_pos}, decode_arg);
                break;

            case SampleFormat::Adpcm:
            {
                decode_arg.adpcm_context = &voice_state.adpcm_context;
                memory.ReadBlockUnsafe(args.data_address, &decode_arg.coefficients, args.data_size);
                samples_decoded = DecodeAdpcm(memory, {&temp_buffer[temp_buffer_pos], TempBufferSize - temp_buffer_pos}, decode_arg);
            }
            break;

            default:
                LOG_ERROR(Service_Audio, "Invalid sample format to decode {}", static_cast<uint32_t>(args.sample_format));
                samples_decoded = 0;
                break;
            }

            played_sample_count += samples_decoded;
            samples_read += samples_decoded;
            temp_buffer_pos += samples_decoded;
            offset += samples_decoded;

            if (samples_decoded && offset < end_offset - start_offset)
            {
                continue;
            }

            offset = 0;
            if (wavebuffer.loop)
            {
                voice_state.loop_count++;
                if (wavebuffer.loop_count >= 0 && (voice_state.loop_count > wavebuffer.loop_count || samples_decoded == 0))
                {
                    EndWaveBuffer(voice_state, wavebuffer, wavebuffer_index, played_sample_count, wavebuffers_consumed);
                }

                if (samples_decoded == 0)
                {
                    is_buffer_starved = true;
                    break;
                }

                if (args.IsVoicePlayedSampleCountResetAtLoopPointSupported)
                {
                    played_sample_count = 0;
                }
            }
            else
            {
                EndWaveBuffer(voice_state, wavebuffer, wavebuffer_index, played_sample_count, wavebuffers_consumed);
            }
        }

        if (args.IsVoicePitchAndSrcSkippedSupported)
        {
            if (samples_read > output_buffer.size())
            {
                LOG_ERROR(Service_Audio, "Attempting to write past the end of output buffer!");
            }
            for (uint32_t i = 0; i < samples_read; i++)
            {
                output_buffer[i] = temp_buffer[i];
            }
        }
        else
        {
            std::memset(&temp_buffer[temp_buffer_pos], 0, (samples_to_read - samples_read) * sizeof(int16_t));

            Resample(output_buffer, temp_buffer, sample_rate_ratio, fraction, samples_to_write, args.src_quality);

            std::memcpy(voice_state.sample_history.data(), &temp_buffer[samples_to_read], pitch * sizeof(int16_t));
        }

        remaining_sample_count -= samples_to_write;
        if (remaining_sample_count != 0 && is_buffer_starved)
        {
            LOG_ERROR(Service_Audio, "Samples remaining but buffer is starving??");
            break;
        }

        output_buffer = output_buffer.subspan(samples_to_write);
    }

    voice_state.wave_buffers_consumed = wavebuffers_consumed;
    voice_state.played_sample_count = played_sample_count;
    voice_state.wave_buffer_index = wavebuffer_index;
    voice_state.offset = offset;
    voice_state.fraction = fraction;
}
