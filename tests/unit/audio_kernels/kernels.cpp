// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Each SIMD kernel of the audio commands must give the samples of the plain code, whatever the CPU of
// the build machine would pick.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <vector>

#include "nxemu-audio/renderer/command/data_source/decode.cpp"
#include "nxemu-audio/renderer/command/resample/downmix_6ch_to_2ch.cpp"
#include "nxemu-audio/renderer/command/resample/resample.cpp"
#include "nxemu-audio/renderer/command/resample/upsample.cpp"
#include "nxemu-audio/renderer/command/sink/device.cpp"

// Only the sink command needs it, and no test runs that command.
AudioSinkStream * CommandListProcessor::GetOutputSinkStream() const
{
    return nullptr;
}

namespace
{
using Ratio = Common::FixedPoint<49, 15>;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::exit(1);
    }
}

template <typename T>
std::vector<T> Random(std::mt19937 & rng, size_t count)
{
    std::vector<T> values(count);
    for (T & value : values)
    {
        value = static_cast<T>(rng());
    }
    values.front() = std::numeric_limits<T>::min();
    values.back() = std::numeric_limits<T>::max();
    return values;
}

template <uint32_t Taps>
std::vector<int32_t> ResamplePlain(const std::vector<int16_t> & input, const std::vector<float> & lut, const Ratio & ratio, Ratio & fraction, uint32_t count)
{
    std::vector<int32_t> output(count);
    uint32_t read_index = 0;
    for (int32_t & sample : output)
    {
        const int64_t lut_index = (fraction.get_frac() >> 8) * Taps;
        Common::FixedPoint<56, 8> sum{0};
        for (uint32_t tap = 0; tap < Taps; ++tap)
        {
            sum += Common::FixedPoint<56, 8>{input[read_index + tap] * lut[lut_index + tap]};
        }
        sample = sum.to_int_floor();
        fraction += ratio;
        read_index += static_cast<uint32_t>(fraction.to_int_floor());
        fraction.clear_int();
    }
    return output;
}

#if defined(__aarch64__) || defined(_M_ARM64)
template <int32_t (*Fir)(const int16_t *, const float *) noexcept, uint32_t Taps>
void ResampleNeon(int32_t * output, const int16_t * input, const float * lut, const Ratio & ratio, Ratio & fraction, uint32_t count) noexcept
{
    uint32_t read_index = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        output[i] = Fir(input + read_index, lut + (fraction.get_frac() >> 8) * Taps);
        fraction += ratio;
        read_index += static_cast<uint32_t>(fraction.to_int_floor());
        fraction.clear_int();
    }
}
#endif

using ResampleFunction = void (*)(int32_t *, const int16_t *, const float *, const Ratio &, Ratio &, uint32_t) noexcept;

template <uint32_t Taps>
void TestResample(const std::vector<ResampleFunction> & kernels)
{
    std::mt19937 rng{1};
    std::uniform_real_distribution<float> coefficient{-1.0f, 1.0f};
    std::vector<float> lut(128 * Taps);
    std::ranges::generate(lut, [&] { return coefficient(rng); });
    const std::vector<int16_t> input = Random<int16_t>(rng, 1000);
    for (const float speed : {0.25f, 0.9187f, 1.0f, 1.5f, 2.9f})
    {
        const Ratio ratio{speed};
        Ratio plain_fraction{0.3f};
        const std::vector<int32_t> expected = ResamplePlain<Taps>(input, lut, ratio, plain_fraction, 240);
        for (const ResampleFunction kernel : kernels)
        {
            Ratio fraction{0.3f};
            std::vector<int32_t> actual(240);
            kernel(actual.data(), input.data(), lut.data(), ratio, fraction, 240);
            Check(actual == expected && fraction == plain_fraction, "resample");
        }
    }
}

using DotFunction = int64_t (*)(const int32_t *, const int32_t *) noexcept;

void TestUpsample(const std::vector<DotFunction> & kernels)
{
    std::mt19937 rng{2};
    for (int round = 0; round < 1000; ++round)
    {
        std::array<int32_t, 24> window{}, coefficients{};
        for (int i = 0; i < 20; ++i)
        {
            window[i] = static_cast<int32_t>(rng());
            coefficients[i] = static_cast<int32_t>(rng() % 65536) - 32768;
        }
        for (const DotFunction kernel : kernels)
        {
            Check(kernel(window.data(), coefficients.data()) == Dot20Portable(window.data(), coefficients.data()), "upsample");
        }
    }
}

using DownmixFunction = uint32_t (*)(int32_t *, int32_t *, const int32_t *, const int32_t *, const int32_t *, const int32_t *,
                                     const int32_t *, const int32_t *, uint32_t, int32_t, int32_t, int32_t, int32_t) noexcept;

void TestDownmix(const std::vector<DownmixFunction> & kernels)
{
    std::mt19937 rng{3};
    std::array<std::vector<int32_t>, 6> in;
    for (std::vector<int32_t> & channel : in)
    {
        channel = Random<int32_t>(rng, 243);
        std::ranges::for_each(channel, [](int32_t & sample) { sample /= 256; });
    }
    const std::array<Common::FixedPoint<48, 16>, 4> gains{1.0f, 0.7071f, 0.251f, -0.5f};
    for (const uint32_t count : {0U, 3U, 4U, 9U, 160U, 243U})
    {
        for (const DownmixFunction kernel : kernels)
        {
            std::vector<int32_t> left(243), right(243);
            const uint32_t done = kernel(left.data(), right.data(), in[0].data(), in[1].data(), in[2].data(), in[3].data(), in[4].data(), in[5].data(), count,
                                         static_cast<int32_t>(gains[0].to_raw()), static_cast<int32_t>(gains[1].to_raw()),
                                         static_cast<int32_t>(gains[2].to_raw()), static_cast<int32_t>(gains[3].to_raw()));
            Check(done <= count && count - done < 8, "downmix count");
            for (uint32_t i = 0; i < done; ++i)
            {
                const int32_t expected_left = (in[0][i] * gains[0] + in[2][i] * gains[1] + in[3][i] * gains[2] + in[4][i] * gains[3]).to_int();
                const int32_t expected_right = (in[1][i] * gains[0] + in[2][i] * gains[1] + in[3][i] * gains[2] + in[5][i] * gains[3]).to_int();
                Check(left[i] == expected_left && right[i] == expected_right, "downmix");
            }
        }
    }
}

void TestPack()
{
    std::mt19937 rng{4};
    std::vector<int32_t> left = Random<int32_t>(rng, 243), right = Random<int32_t>(rng, 243);
    for (size_t i = 0; i < left.size(); i += 2)
    {
        left[i] >>= 16;
        right[i] >>= 15;
    }
    const std::vector<int16_t> pcm = Random<int16_t>(rng, 2 * 243);
    std::uniform_real_distribution<float> level{-1.5f, 1.5f};
    std::vector<float> floats(243);
    std::ranges::generate(floats, [&] { return level(rng); });
    const auto clamp = [](int32_t sample) { return static_cast<int16_t>(std::clamp<int32_t>(sample, INT16_MIN, INT16_MAX)); };
    for (const uint32_t count : {0U, 1U, 7U, 8U, 17U, 240U, 243U})
    {
        std::vector<int16_t> mono(243), stereo(2 * 243), first(243), second(243), converted(243);
        ClampPackMono(mono.data(), left.data(), count);
        ClampInterleaveStereo(stereo.data(), left.data(), right.data(), count);
        DeinterleaveStereoInt16(first.data(), pcm.data(), count, 0);
        DeinterleaveStereoInt16(second.data(), pcm.data(), count, 1);
        ConvertFloatMonoToPcm16(converted.data(), floats.data(), count);
        for (uint32_t i = 0; i < 243; ++i)
        {
            const bool is_written = i < count;
            Check(mono[i] == (is_written ? clamp(left[i]) : 0), "mono sink");
            Check(stereo[i * 2] == (is_written ? clamp(left[i]) : 0) && stereo[i * 2 + 1] == (is_written ? clamp(right[i]) : 0), "stereo sink");
            Check(first[i] == (is_written ? pcm[i * 2] : 0) && second[i] == (is_written ? pcm[i * 2 + 1] : 0), "stereo source");
            Check(converted[i] == (is_written ? clamp(static_cast<int32_t>(floats[i] * 32767.0f)) : 0), "float source");
        }
    }
}
} // namespace

int main()
{
#if defined(__aarch64__) || defined(_M_ARM64)
    TestResample<4>({ResampleNeon<Fir4Tap, 4>});
    TestResample<8>({ResampleNeon<Fir8Tap, 8>});
    TestUpsample({Dot20Neon});
    TestDownmix({DownMix6chTo2chNeon});
#elif defined(__x86_64__) || defined(_M_X64)
    std::vector<ResampleFunction> resample4{Resample4TapSse2}, resample8{Resample8TapSse2};
    std::vector<DotFunction> upsample;
    std::vector<DownmixFunction> downmix;
    if (Common::GetCPUCaps().sse4_1)
    {
        resample4.push_back(Resample4TapSse41);
        upsample.push_back(Dot20Sse41);
        downmix.push_back(DownMix6chTo2chSse41);
    }
    if (Common::GetCPUCaps().avx2)
    {
        resample8.push_back(Resample8TapAvx2);
        upsample.push_back(Dot20Avx2);
        downmix.push_back(DownMix6chTo2chAvx2);
    }
    TestResample<4>(resample4);
    TestResample<8>(resample8);
    TestUpsample(upsample);
    TestDownmix(downmix);
#endif
    TestPack();
    std::puts("PASS");
}
