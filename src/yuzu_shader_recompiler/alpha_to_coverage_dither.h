// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cmath>
#include <cstdint>

namespace Shader {

// Interleaved Gradient Noise, Jorge Jimenez, SIGGRAPH 2014:
// https://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare/
// Evaluate at host pixel centers, never guest-resolution coordinates or a frame-dependent seed.
// Supersampling then averages fine coverage instead of enlarging guest-sized dither blocks.
constexpr float IGN_X = 0.06711056f;
constexpr float IGN_Y = 0.00583715f;
constexpr float IGN_MULTIPLIER = 52.9829189f;

inline float InterleavedGradientNoise(uint32_t x, uint32_t y) {
    const float gradient = (static_cast<float>(x) + 0.5f) * IGN_X +
                         (static_cast<float>(y) + 0.5f) * IGN_Y;
    const float value = IGN_MULTIPLIER * (gradient - std::floor(gradient));
    return value - std::floor(value);
}

inline bool AlphaToCoverageDitherKeeps(float alpha, uint32_t x, uint32_t y) {
    // Ordered comparison also drops NaN/negative/zero alpha, and keeps alpha >= 1.
    return alpha > InterleavedGradientNoise(x, y);
}

} // namespace Shader
