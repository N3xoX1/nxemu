// SPDX-License-Identifier: GPL-2.0-or-later
// The light limiter lowers a loud sound to its threshold and then gives the volume back. The
// expected samples come from the same steps in double precision.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "nxemu-audio/renderer/command/effect/light_limiter.cpp"

static int failures = 0;

static void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static constexpr int32_t LOOK_AHEAD{48};

static LightLimiterParameterVersion2 MonoParameter(float threshold, float attack, float release)
{
    LightLimiterParameterVersion2 params{};
    params.inputs = {0};
    params.outputs = {1};
    params.channel_count_max = 1;
    params.channel_count = 1;
    params.attack_coeff = attack;
    params.release_coeff = release;
    params.threshold = threshold;
    params.input_gain = 1.0f;
    params.output_gain = 1.0f;
    params.look_ahead_samples_min = LOOK_AHEAD;
    params.look_ahead_samples_max = LOOK_AHEAD;
    return params;
}

static std::vector<int32_t> Run(const LightLimiterParameterVersion2 & params, const std::vector<int32_t> & input, LightLimiterStatistics * statistics = nullptr)
{
    LightLimiterState state{};
    InitializeLightLimiterEffect(params, state, 0);
    std::vector<int32_t> output(input.size(), -1);
    std::array<std::span<const int32_t>, 1> inputs{std::span<const int32_t>{input}};
    std::array<std::span<int32_t>, 1> outputs{std::span<int32_t>{output}};
    ApplyLightLimiterEffect(params, state, true, inputs, outputs, static_cast<uint32_t>(input.size()), statistics);
    return output;
}

static std::vector<int32_t> Reference(const LightLimiterParameterVersion2 & params, const std::vector<int32_t> & input)
{
    std::vector<double> delay(LOOK_AHEAD, 0.0);
    std::vector<int32_t> output;
    double average{0.0}, gain{1.0};
    size_t position{0};
    for (const int32_t value : input)
    {
        const double sample{value / 32768.0 * params.input_gain};
        const double level{std::abs(sample)};
        average += (level - average) * (level > average ? params.attack_coeff : params.release_coeff);
        const double wanted{average > params.threshold ? params.threshold / average : 1.0};
        gain += (wanted - gain) * (wanted < gain ? params.attack_coeff : params.release_coeff);
        output.push_back(static_cast<int32_t>(delay[position] * gain * params.output_gain * 32768.0));
        delay[position] = sample;
        position = (position + 1) % LOOK_AHEAD;
    }
    return output;
}

static void SquareWave(std::vector<int32_t> & samples, int32_t amplitude, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
    {
        samples.push_back((i & 1) != 0 ? -amplitude : amplitude);
    }
}

// Two units of a 16-bit sample, plus what single precision loses on a sample above that range
static bool Matches(const std::vector<int32_t> & output, const std::vector<int32_t> & expected)
{
    for (size_t i = 0; i < output.size(); i++)
    {
        const double allowed{2.0 + std::abs(static_cast<double>(expected[i])) * 1e-4};
        if (std::abs(static_cast<double>(output[i]) - expected[i]) > allowed)
        {
            std::fprintf(stderr, "sample %zu: expected %d, got %d\n", i, expected[i], output[i]);
            return false;
        }
    }
    return true;
}

int main()
{
    for (const LightLimiterProcessingMode mode : {LightLimiterProcessingMode::Mode0, LightLimiterProcessingMode::Mode1})
    {
        LightLimiterParameterVersion2 params{MonoParameter(0.5f, 0.05f, 0.0005f)};
        params.processing_mode = mode;
        std::vector<int32_t> input;
        SquareWave(input, 1000, 1000);
        const std::vector<int32_t> quiet{Run(params, input)};
        bool same{true};
        for (size_t i = 0; i < input.size(); i++)
        {
            same = same && quiet[i] == (i < LOOK_AHEAD ? 0 : input[i - LOOK_AHEAD]);
        }
        Check(same, "a sound below the threshold passes unchanged, delayed by the look ahead");

        // Loud, then quiet for two seconds: the volume must come back.
        SquareWave(input, 60000, 4800);
        SquareWave(input, 15000, 96000);
        const std::vector<int32_t> output{Run(params, input)};
        Check(std::abs(output[5000]) < 16700, "a loud sound settles at the threshold");
        Check(std::abs(output.back()) >= 14998, "the volume comes back after a loud sound");
        Check(Matches(output, Reference(params, input)), "the samples match the reference");
    }
    {
        LightLimiterParameterVersion2 params{MonoParameter(0.25f, 0.1f, 0.001f)};
        params.statistics_reset_required = true;
        std::vector<int32_t> input;
        SquareWave(input, 32768, 4000);
        LightLimiterStatistics statistics{};
        Run(params, input, &statistics);
        Check(statistics.channel_max_sample[0] == 1.0f, "the loudest sample is reported");
        Check(std::abs(statistics.channel_compression_gain_min[0] - 0.25f) < 0.001f, "the lowest gain is reported");
    }
    return failures == 0 ? 0 : 1;
}
