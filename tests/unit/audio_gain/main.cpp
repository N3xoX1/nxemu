// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cmath>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace PairedBench {
using Clock = std::chrono::steady_clock;

inline void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", message);
        std::exit(1);
    }
}

template <class Before, class After>
void Compare(const char* name, size_t count, size_t operations, Before before, After after) {
    const decltype(before()) expected = before();
    Check(expected == after(), name);
    std::array<double, 9> old_ns{}, new_ns{};
    auto time = [&](auto& fn) {
        const Clock::time_point start = Clock::now();
        const decltype(fn()) sum = fn();
        const Clock::duration elapsed = Clock::now() - start;
        Check(sum == expected, name);
        return std::chrono::duration<double, std::nano>(elapsed).count() / operations;
    };
    for (size_t i = 0; i < old_ns.size(); ++i) {
        if (i % 2) {
            new_ns[i] = time(after);
            old_ns[i] = time(before);
        } else {
            old_ns[i] = time(before);
            new_ns[i] = time(after);
        }
    }
    std::sort(old_ns.begin(), old_ns.end());
    std::sort(new_ns.begin(), new_ns.end());
    std::printf("%s,%zu,%.3f,%.3f,%.3f,%llu\n", name, count, old_ns[4], new_ns[4],
                old_ns[4] / new_ns[4], static_cast<unsigned long long>(expected));
}
} // namespace PairedBench
#include "nxemu-audio/renderer/command/mix/gain.h"

namespace {
using PairedBench::Check;
using AudioCore::Renderer::ApplyGain;

template <size_t Q, bool Accumulate>
int32_t Reference(std::span<int32_t> output, std::span<const int32_t> input, float volume, float ramp, uint32_t count) {
    using Fixed = Common::FixedPoint<64 - Q, Q>;
    Fixed gain{volume}, step{ramp}, sample{0};
    for (size_t i = 0; i < count; ++i) {
        sample = input[i] * gain;
        if constexpr (Accumulate) {
            output[i] = (output[i] + sample).to_int();
        } else {
            output[i] = sample.to_int();
        }
        gain += step;
    }
    if constexpr (!Accumulate) return count ? output[count - 1] : 0;
    return sample.to_int();
}

using AudioCore::Renderer::GainDetail::Kernel;

// All the kernels that this CPU can run, not only the one that ApplyGain takes.
template <size_t Q, bool Accumulate>
std::vector<Kernel> Kernels() {
    namespace Detail = AudioCore::Renderer::GainDetail;
#if defined(__aarch64__) || defined(_M_ARM64)
    return {Detail::Neon<Q, Accumulate>};
#elif defined(__x86_64__) || defined(_M_X64)
    std::vector<Kernel> kernels;
    if (Common::GetCPUCaps().sse4_1) kernels.push_back(Detail::Sse41<Q, Accumulate>);
    if (Common::GetCPUCaps().avx2) kernels.push_back(Detail::Avx2<Q, Accumulate>);
    return kernels;
#else
    return {};
#endif
}

template <size_t Q, bool Accumulate>
void TestKernels() {
    std::mt19937 rng{46};
    std::array<int32_t, 64> input{}, start{};
    for (const Kernel kernel : Kernels<Q, Accumulate>()) {
        for (uint32_t n = 8; n <= input.size(); ++n) {
            for (int32_t& sample : input) sample = static_cast<int32_t>(rng());
            for (int32_t& sample : start) sample = static_cast<int32_t>(rng());
            input[0] = INT32_MIN;
            input[1] = INT32_MAX;
            for (const int32_t gain : {0, 1 << 15, -(1 << 15), 1 << 23, 123456789, -INT32_MAX}) {
                for (const int32_t step : {0, -3, 977}) {
                    std::array<int32_t, 64> expected = start, actual = start;
                    const int32_t last = AudioCore::Renderer::GainDetail::Portable<Q, Accumulate>(
                        expected.data(), input.data(), n, static_cast<uint64_t>(int64_t{gain}),
                        static_cast<uint64_t>(int64_t{step}));
                    if (!std::in_range<int32_t>(int64_t{gain} + int64_t{step} * n)) continue;
                    Check(kernel(actual.data(), input.data(), n, gain, step) == last && expected == actual,
                          "a gain kernel differs from the portable one");
                }
            }
        }
    }
}

template <size_t Q, bool Accumulate>
void Test() {
    std::mt19937 rng{45};
    std::array<int32_t, 257> input{}, expected{}, actual{};
    for (uint32_t n = 0; n <= 256; ++n) {
        for (int32_t& sample : input) sample = static_cast<int32_t>(rng());
        for (int32_t& sample : expected) sample = static_cast<int32_t>(rng());
        input[0] = INT32_MIN;
        input[1] = INT32_MAX;
        for (float volume : {0.0f, 1.0f, -1.0f, 0.667f, -0.75f, 1024.0f, -1024.5f}) {
            for (float step : {0.0f, -0.001f, 0.015f}) {
                // Very wide Q23 gains need smaller samples to keep the reference
                // fixed-point operations inside the signed 64-bit domain.
                std::array<int32_t, 257> source = input;
                if (Q == 23 && std::abs(volume) > 256) {
                    for (int32_t& x : source) x /= 8;
                }
                const bool inplace = n % 2 && std::abs(volume) < 2;
                actual = expected;
                const int32_t ref = Reference<Q, Accumulate>(expected, inplace ? expected : source,
                                                            volume, step, n);
                const int32_t out = ApplyGain<Q, Accumulate>(actual, inplace ? actual : source,
                                                            volume, step, n);
                Check(ref == out && expected == actual, "gain, tail and final sample");
            }
        }
    }
    // Partial overlap, including a write that feeds the next input sample.
    for (size_t shift : {1U, 5U}) {
        for (int32_t& sample : expected) sample = static_cast<int32_t>(rng()) / 512;
        actual = expected;
        const int32_t ref = Reference<Q, Accumulate>(std::span{expected}.subspan(shift), expected,
                                                   0.86f, -0.003f, 240);
        const int32_t out = ApplyGain<Q, Accumulate>(std::span{actual}.subspan(shift), actual,
                                                   0.86f, -0.003f, 240);
        Check(ref == out && expected == actual, "overlapping channels");
    }

}

template <size_t Q>
void Measure(const char* label, uint32_t n) {
    std::mt19937 rng{55};
    std::array<int32_t, 240> input{};
    for (int32_t& x : input) x = static_cast<int32_t>(rng()) / 256;
    const auto run = [&](auto fn) {
        std::array<int32_t, 240> output{};
        uint64_t sum = 0;
        for (size_t i = 0; i < 2048; ++i) {
            sum += static_cast<uint32_t>(fn(output, input, 0.612f, -0.001f, n));
            sum += static_cast<uint32_t>(output[i % n]);
        }
        return sum;
    };
    PairedBench::Compare(label, n, 2048 * n, [&] { return run(Reference<Q, true>); },
                         [&] { return run(ApplyGain<Q, true>); });
}
} // namespace

int main(int argc, char** argv) {
    TestKernels<15, false>();
    TestKernels<15, true>();
    TestKernels<23, false>();
    TestKernels<23, true>();
    Test<15, false>();
    Test<15, true>();
    Test<23, false>();
    Test<23, true>();
    if (argc > 1 && std::string_view{argv[1]} == "--benchmark") {
        std::puts("case,count,before_ns,after_ns,speedup,checksum");
        const bool simd = AudioCore::Renderer::GainDetail::Select<15, true>() != nullptr;
#if defined(__aarch64__)
        const char* mode = simd ? "neon" : "portable";
#else
        const char* mode = simd ? "avx2" : "portable";
#endif
        for (uint32_t n : {160, 240}) {
            Measure<15>((std::string{"mix15_"} + mode).c_str(), n);
            Measure<23>((std::string{"mix23_"} + mode).c_str(), n);
        }
    }
}
