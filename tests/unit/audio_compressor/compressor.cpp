#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "nxemu-audio/renderer/command/effect/compressor.cpp"

static int failures = 0;

static void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static CompressorParameterVersion2 MonoParameter(float threshold, float ratio, float out_gain)
{
    CompressorParameterVersion2 params{};
    params.inputs = {0};
    params.outputs = {1};
    params.channel_count_max = 1;
    params.channel_count = 1;
    params.threshold = threshold;
    params.compressor_ratio = ratio;
    params.input_coefficient = 0.1f;
    params.attack_coefficient = 0.1f;
    params.release_coefficient = 0.1f;
    params.out_gain = out_gain;
    return params;
}

static std::vector<int32_t> Run(const CompressorParameterVersion2 & params, CompressorState & state, bool enabled, const std::vector<int32_t> & input)
{
    std::vector<int32_t> output(input.size(), -1);
    std::array<std::span<const int32_t>, 1> inputs{std::span<const int32_t>{input}};
    std::array<std::span<int32_t>, 1> outputs{std::span<int32_t>{output}};
    ApplyCompressorEffect(params, state, enabled, inputs, outputs, static_cast<uint32_t>(input.size()));
    return output;
}

static std::vector<int32_t> SquareWave(int32_t amplitude, uint32_t count)
{
    std::vector<int32_t> samples(count);
    for (uint32_t i = 0; i < count; i++)
    {
        samples[i] = (i & 1) != 0 ? -amplitude : amplitude;
    }
    return samples;
}

int main()
{
    {
        const CompressorParameterVersion2 params{MonoParameter(-20.0f, 4.0f, 0.0f)};
        CompressorState state{};
        InitializeCompressorEffect(params, state);
        const std::vector<int32_t> input{SquareWave(1000, 64)};
        Check(Run(params, state, false, input) == input, "a disabled compressor copies its input");
    }
    {
        const CompressorParameterVersion2 params{MonoParameter(-20.0f, 4.0f, 0.0f)};
        CompressorState state{};
        InitializeCompressorEffect(params, state);
        const std::vector<int32_t> input{SquareWave(1000, 4000)};
        Check(Run(params, state, true, input) == input, "a signal below the threshold passes unchanged");
    }
    {
        // -6 dBFS against -20 dB at 4:1 settles at (1/4 - 1) * 14 dB of gain.
        const CompressorParameterVersion2 params{MonoParameter(-20.0f, 4.0f, 0.0f)};
        CompressorState state{};
        InitializeCompressorEffect(params, state);
        const std::vector<int32_t> output{Run(params, state, true, SquareWave(16384, 4000))};
        const float level{20.0f * std::log10(16384.0f / 32768.0f)};
        const float expected{16384.0f * std::pow(10.0f, (0.25f - 1.0f) * (level + 20.0f) / 20.0f)};
        Check(std::abs(static_cast<float>(output.back()) + expected) < expected * 0.01f, "a loud signal settles at the ratio's gain");
    }
    {
        const CompressorParameterVersion2 params{MonoParameter(-20.0f, 4.0f, 0.0f)};
        CompressorState state{};
        InitializeCompressorEffect(params, state);
        Run(params, state, true, std::vector<int32_t>(4000, 0));
        const std::vector<int32_t> input{SquareWave(1000, 16)};
        Check(Run(params, state, true, input) == input, "silence leaves the gain at unity");
    }
    {
        const CompressorParameterVersion2 params{MonoParameter(-20.0f, 4.0f, 6.0f)};
        CompressorState state{};
        InitializeCompressorEffect(params, state);
        const std::vector<int32_t> output{Run(params, state, true, SquareWave(1000, 16))};
        Check(std::abs(output[0] - 1995) <= 1, "the output gain is applied in decibels");
    }
    return failures == 0 ? 0 : 1;
}
