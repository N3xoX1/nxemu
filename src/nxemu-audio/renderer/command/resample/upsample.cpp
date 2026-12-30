// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdint>
#include <cstring>

#include "module_common/log.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/resample/upsample.h"
#include "nxemu-audio/renderer/upsampler/upsampler_info.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include "common/x64/cpu_detect.h"
#include <immintrin.h>
#endif

namespace
{
using UpsampleKernel = std::array<int32_t, 24>;

consteval UpsampleKernel MakeCombinedKernel(const std::array<Common::FixedPoint<17, 15>, 10> & coeffs1,
                                            const std::array<Common::FixedPoint<17, 15>, 10> & coeffs2)
{
    UpsampleKernel k{};
    for (size_t i = 0; i < 10; ++i)
    {
        k[i] = coeffs1[9 - i].to_raw();
        k[10 + i] = coeffs2[i].to_raw();
    }
    return k;
}

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_UPSAMPLE_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_UPSAMPLE_TARGET(isa) __attribute__((target(isa), noinline))
#endif

NXEMU_UPSAMPLE_TARGET("sse4.1")
int64_t Dot20Sse41(const int32_t * h, const int32_t * k) noexcept
{
    __m128i acc = _mm_setzero_si128();
    for (int i = 0; i < 20; i += 4)
    {
        const __m128i vh = _mm_loadu_si128(reinterpret_cast<const __m128i *>(h + i));
        const __m128i vk = _mm_loadu_si128(reinterpret_cast<const __m128i *>(k + i));
        const __m128i p_even = _mm_mul_epi32(vh, vk);
        const __m128i p_odd = _mm_mul_epi32(_mm_srli_epi64(vh, 32), _mm_srli_epi64(vk, 32));
        acc = _mm_add_epi64(acc, _mm_add_epi64(p_even, p_odd));
    }
    const __m128i hi = _mm_unpackhi_epi64(acc, acc);
    return _mm_cvtsi128_si64(_mm_add_epi64(acc, hi));
}

NXEMU_UPSAMPLE_TARGET("avx2")
int64_t Dot20Avx2(const int32_t * h, const int32_t * k) noexcept
{
    __m256i acc = _mm256_setzero_si256();
    // 24 padded elements (lanes 20..23 are zero in both h and k)
    for (int i = 0; i < 24; i += 8)
    {
        const __m256i vh = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(h + i));
        const __m256i vk = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(k + i));
        const __m256i p_even = _mm256_mul_epi32(vh, vk);
        const __m256i p_odd = _mm256_mul_epi32(_mm256_srli_epi64(vh, 32), _mm256_srli_epi64(vk, 32));
        acc = _mm256_add_epi64(acc, _mm256_add_epi64(p_even, p_odd));
    }
    const __m128i lo = _mm256_castsi256_si128(acc);
    const __m128i hi = _mm256_extracti128_si256(acc, 1);
    const __m128i sum2 = _mm_add_epi64(lo, hi);
    const int64_t total = _mm_cvtsi128_si64(_mm_add_epi64(sum2, _mm_unpackhi_epi64(sum2, sum2)));
    _mm256_zeroupper();
    return total;
}
#undef NXEMU_UPSAMPLE_TARGET
#endif

inline void GatherHistoryWindow(const UpsamplerState & state, int32_t (&window)[24]) noexcept
{
    const uint32_t start = (state.history_output_index + 11U) % UpsamplerState::HistorySize;
    const uint32_t first_len = UpsamplerState::HistorySize - start;
    const int32_t * raw = reinterpret_cast<const int32_t *>(state.history.data());
    std::memcpy(window, raw + start, first_len * sizeof(int32_t));
    if (start > 0)
    {
        std::memcpy(window + first_len, raw, start * sizeof(int32_t));
    }
    window[20] = 0;
    window[21] = 0;
    window[22] = 0;
    window[23] = 0;
}

inline int64_t Dot20Portable(const int32_t * h, const int32_t * k) noexcept
{
    int64_t sum = 0;
    for (int i = 0; i < 20; ++i)
    {
        sum += static_cast<int64_t>(h[i]) * static_cast<int64_t>(k[i]);
    }
    return sum;
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline int64_t Dot20Neon(const int32_t * h, const int32_t * k) noexcept
{
    int64x2_t acc0 = vdupq_n_s64(0);
    int64x2_t acc1 = vdupq_n_s64(0);
    for (int i = 0; i < 20; i += 4)
    {
        const int32x4_t vh = vld1q_s32(h + i);
        const int32x4_t vk = vld1q_s32(k + i);
        acc0 = vmlal_s32(acc0, vget_low_s32(vh), vget_low_s32(vk));
        acc1 = vmlal_high_s32(acc1, vh, vk);
    }
    return vaddvq_s64(vaddq_s64(acc0, acc1));
}
#endif

using DotKernel = int64_t (*)(const int32_t *, const int32_t *) noexcept;

DotKernel SelectDot20() noexcept
{
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    return Dot20Neon;
#elif defined(__x86_64__) || defined(_M_X64)
    const Common::CPUCaps & caps = Common::GetCPUCaps();
    if (caps.avx2)
    {
        return Dot20Avx2;
    }
    if (caps.sse4_1)
    {
        return Dot20Sse41;
    }
    return Dot20Portable;
#else
    return Dot20Portable;
#endif
}

inline int32_t InterpolateFromWindow(const int32_t (&window)[24], const UpsampleKernel & kernel, DotKernel dot) noexcept
{
    return static_cast<int32_t>(static_cast<uint64_t>(dot(window, kernel.data())) >> (8 + 15));
}
} // namespace

static void PushSample(UpsamplerState & state, int32_t sample)
{
    state.history[state.history_input_index] = sample;
    state.history_input_index = static_cast<uint16_t>((state.history_input_index + 1) % UpsamplerState::HistorySize);
    state.history_output_index = static_cast<uint16_t>((state.history_output_index + 1) % UpsamplerState::HistorySize);
}

// Input must be 8K, 16K or 32K; output is 48K.
static void SrcProcessFrame(std::span<int32_t> output, std::span<const int32_t> input, const uint32_t target_sample_count, const uint32_t source_sample_count, UpsamplerState * state)
{
    static constexpr uint32_t WindowSize = 10;
    static constexpr std::array<Common::FixedPoint<17, 15>, WindowSize> WindowedSinc1{
        0.95376587f,
        -0.12872314f,
        0.060028076f,
        -0.032470703f,
        0.017669678f,
        -0.009124756f,
        0.004272461f,
        -0.001739502f,
        0.000579834f,
        -0.000091552734f,
    };
    static constexpr std::array<Common::FixedPoint<17, 15>, WindowSize> WindowedSinc2{
        0.8230896f,
        -0.19161987f,
        0.093444824f,
        -0.05090332f,
        0.027557373f,
        -0.014038086f,
        0.0064697266f,
        -0.002532959f,
        0.00079345703f,
        -0.00012207031f,
    };
    static constexpr std::array<Common::FixedPoint<17, 15>, WindowSize> WindowedSinc3{
        0.6298828f,
        -0.19274902f,
        0.09725952f,
        -0.05319214f,
        0.028625488f,
        -0.014373779f,
        0.006500244f,
        -0.0024719238f,
        0.0007324219f,
        -0.000091552734f,
    };
    static constexpr std::array<Common::FixedPoint<17, 15>, WindowSize> WindowedSinc4{
        0.4057312f,
        -0.1468811f,
        0.07601929f,
        -0.041656494f,
        0.022216797f,
        -0.011016846f,
        0.004852295f,
        -0.0017700195f,
        0.00048828125f,
        -0.000030517578f,
    };
    static constexpr std::array<Common::FixedPoint<17, 15>, WindowSize> WindowedSinc5{
        0.1854248f,
        -0.075164795f,
        0.03967285f,
        -0.021728516f,
        0.011474609f,
        -0.005584717f,
        0.0024108887f,
        -0.0008239746f,
        0.00021362305f,
        0.0f,
    };
    static constexpr UpsampleKernel Kernel15 = MakeCombinedKernel(WindowedSinc1, WindowedSinc5);
    static constexpr UpsampleKernel Kernel24 = MakeCombinedKernel(WindowedSinc2, WindowedSinc4);
    static constexpr UpsampleKernel Kernel33 = MakeCombinedKernel(WindowedSinc3, WindowedSinc3);
    static constexpr UpsampleKernel Kernel42 = MakeCombinedKernel(WindowedSinc4, WindowedSinc2);
    static constexpr UpsampleKernel Kernel51 = MakeCombinedKernel(WindowedSinc5, WindowedSinc1);

    if (!state->initialized)
    {
        switch (source_sample_count)
        {
        case 40:
            state->window_size = WindowSize;
            state->ratio = 6.0f;
            state->history.fill(0);
            break;

        case 80:
            state->window_size = WindowSize;
            state->ratio = 3.0f;
            state->history.fill(0);
            break;

        case 160:
            state->window_size = WindowSize;
            state->ratio = 1.5f;
            state->history.fill(0);
            break;

        default:
            LOG_ERROR(Service_Audio, "Invalid upsampling source count {}!", source_sample_count);
            // Carry on as if the source were 160 samples.
            state->window_size = WindowSize;
            state->ratio = 1.5f;
            state->history.fill(0);
            break;
        }

        state->history_input_index = 0;
        state->history_output_index = 9;
        state->history_start_index = 0;
        state->history_end_index = UpsamplerState::HistorySize - 1;
        state->initialized = true;
    }

    if (target_sample_count == 0)
    {
        return;
    }

    static const DotKernel dot_kernel = SelectDot20();
    const DotKernel dot = dot_kernel;
    uint32_t read_index{0};
    alignas(32) int32_t window[24];
    bool window_valid = false;

    switch (state->ratio.to_int_floor())
    {
    // 40 -> 240
    case 6:
        for (uint32_t write_index = 0; write_index < target_sample_count; write_index++)
        {
            switch (state->sample_index)
            {
            case 0:
                PushSample(*state, input[read_index++]);
                output[write_index] = state->history[state->history_output_index].to_int_floor();
                window_valid = false;
                break;

            case 1:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel15, dot);
                break;

            case 2:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel24, dot);
                break;

            case 3:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel33, dot);
                break;

            case 4:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel42, dot);
                break;

            case 5:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel51, dot);
                break;
            }
            state->sample_index = static_cast<uint8_t>((state->sample_index + 1) % 6);
        }
        break;

    // 80 -> 240
    case 3:
        for (uint32_t write_index = 0; write_index < target_sample_count; write_index++)
        {
            switch (state->sample_index)
            {
            case 0:
                PushSample(*state, input[read_index++]);
                output[write_index] = state->history[state->history_output_index].to_int_floor();
                window_valid = false;
                break;

            case 1:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel24, dot);
                break;

            case 2:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel42, dot);
                break;
            }
            state->sample_index = static_cast<uint8_t>((state->sample_index + 1) % 3);
        }
        break;

    // 160 -> 240
    default:
        for (uint32_t write_index = 0; write_index < target_sample_count; write_index++)
        {
            switch (state->sample_index)
            {
            case 0:
                PushSample(*state, input[read_index++]);
                output[write_index] = state->history[state->history_output_index].to_int_floor();
                window_valid = false;
                break;

            case 1:
                if (!window_valid)
                {
                    GatherHistoryWindow(*state, window);
                    window_valid = true;
                }
                output[write_index] = InterpolateFromWindow(window, Kernel42, dot);
                break;

            case 2:
                PushSample(*state, input[read_index++]);
                GatherHistoryWindow(*state, window);
                window_valid = true;
                output[write_index] = InterpolateFromWindow(window, Kernel24, dot);
                break;
            }
            state->sample_index = static_cast<uint8_t>((state->sample_index + 1) % 3);
        }

        break;
    }
}

void UpsampleCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("UpsampleCommand\n\tsource_sample_count {} source_sample_rate {}", source_sample_count, source_sample_rate);
    UpsamplerInfo * const upsampler{processor.WorkbufferAt<UpsamplerInfo>(upsampler_info)};
    if (upsampler != nullptr)
    {
        string += fmt::format("\n\tUpsampler\n\t\tenabled {} sample count {}\n\tinputs: ", upsampler->enabled, upsampler->sample_count);
        for (uint32_t i = 0; i < upsampler->input_count; i++)
        {
            string += fmt::format("{:02X}, ", upsampler->inputs[i]);
        }
    }
    string += "\n";
}

void UpsampleCommand::Process(const CommandListProcessor & processor)
{
    UpsamplerInfo * const info{processor.WorkbufferAt<UpsamplerInfo>(upsampler_info)};
    const uint32_t input_count{std::min(info->input_count, buffer_count)};
    const std::span<const int16_t> inputs_{processor.WorkbufferAt<const int16_t>(inputs), input_count};

    for (uint32_t i = 0; i < input_count; i++)
    {
        const int16_t channel{inputs_[i]};

        if (channel >= 0 && channel < static_cast<int16_t>(processor.buffer_count))
        {
            UpsamplerState * state{&info->states[i]};
            std::span<int32_t> output{processor.WorkbufferAt<int32_t>(samples_buffer) + info->sample_count * channel, info->sample_count};
            std::span<int32_t> input{processor.mix_buffers.subspan(channel * processor.sample_count, processor.sample_count)};

            SrcProcessFrame(output, input, info->sample_count, source_sample_count, state);
        }
    }
}

bool UpsampleCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
