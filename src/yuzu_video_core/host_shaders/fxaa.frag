// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FXAA 3.11 Quality (Timothy Lottes).
// Matches Metal's present_fxaa: 3x3 edge-orientation detection, bounded edge
// walk stopping at true edge endpoints, and a single <= 0.5 texel bilinear
// shift along the edge normal so thin UI text stays sharp.

#version 460

#ifdef VULKAN

#define BINDING_COLOR_TEXTURE 1

#else // ^^^ Vulkan ^^^ // vvv OpenGL vvv

#define BINDING_COLOR_TEXTURE 0

#endif

layout (location = 0) in vec4 posPos;

layout (location = 0) out vec4 frag_color;

layout (binding = BINDING_COLOR_TEXTURE) uniform sampler2D input_texture;

const float EDGE_THRESHOLD_MIN = 0.0312;
const float EDGE_THRESHOLD_MAX = 0.125;
const float SUBPIX_QUALITY = 0.50;

float FxaaLuma(vec3 rgb) {
    return dot(rgb, vec3(0.299, 0.587, 0.114));
}

void main() {
    const vec2 uv = posPos.xy;
    const vec2 inv = 1.0 / vec2(textureSize(input_texture, 0));

    const vec4 rgbaM = textureLod(input_texture, uv, 0.0);
    const float lumaM = FxaaLuma(rgbaM.rgb);
    const float lumaN = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(0, -1)).rgb);
    const float lumaS = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(0, 1)).rgb);
    const float lumaW = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(-1, 0)).rgb);
    const float lumaE = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(1, 0)).rgb);

    const float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));
    const float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));
    const float lumaRange = lumaMax - lumaMin;

    if (lumaRange < max(EDGE_THRESHOLD_MIN, lumaMax * EDGE_THRESHOLD_MAX)) {
        frag_color = rgbaM;
        return;
    }

    const float lumaNW = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(-1, -1)).rgb);
    const float lumaNE = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(1, -1)).rgb);
    const float lumaSW = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(-1, 1)).rgb);
    const float lumaSE = FxaaLuma(textureLodOffset(input_texture, uv, 0.0, ivec2(1, 1)).rgb);

    const float lumaNS = lumaN + lumaS;
    const float lumaWE = lumaW + lumaE;
    const float lumaNWSW = lumaNW + lumaSW;
    const float lumaNESE = lumaNE + lumaSE;
    const float lumaNWNE = lumaNW + lumaNE;
    const float lumaSWSE = lumaSW + lumaSE;

    const float edgeHorz = abs(-2.0 * lumaW + lumaNWSW) +
                           abs(-2.0 * lumaM + lumaNS) * 2.0 +
                           abs(-2.0 * lumaE + lumaNESE);
    const float edgeVert = abs(-2.0 * lumaN + lumaNWNE) +
                           abs(-2.0 * lumaM + lumaWE) * 2.0 +
                           abs(-2.0 * lumaS + lumaSWSE);
    const bool isHorizontal = edgeHorz >= edgeVert;

    const float luma1 = isHorizontal ? lumaN : lumaW;
    const float luma2 = isHorizontal ? lumaS : lumaE;
    const float gradient1 = abs(luma1 - lumaM);
    const float gradient2 = abs(luma2 - lumaM);
    const bool is1Steepest = gradient1 >= gradient2;
    const float gradientScaled = 0.25 * max(gradient1, gradient2);

    float stepLength = isHorizontal ? inv.y : inv.x;
    float lumaLocalAvg = 0.0;
    if (is1Steepest) {
        stepLength = -stepLength;
        lumaLocalAvg = 0.5 * (luma1 + lumaM);
    } else {
        lumaLocalAvg = 0.5 * (luma2 + lumaM);
    }

    vec2 currentUv = uv;
    if (isHorizontal) {
        currentUv.y += stepLength * 0.5;
    } else {
        currentUv.x += stepLength * 0.5;
    }

    const vec2 offset = isHorizontal ? vec2(inv.x, 0.0) : vec2(0.0, inv.y);
    vec2 uv1 = currentUv - offset;
    vec2 uv2 = currentUv + offset;

    float lumaEnd1 = FxaaLuma(textureLod(input_texture, uv1, 0.0).rgb) - lumaLocalAvg;
    float lumaEnd2 = FxaaLuma(textureLod(input_texture, uv2, 0.0).rgb) - lumaLocalAvg;

    bool reached1 = abs(lumaEnd1) >= gradientScaled;
    bool reached2 = abs(lumaEnd2) >= gradientScaled;
    bool reachedBoth = reached1 && reached2;

    if (!reached1) {
        uv1 -= offset;
    }
    if (!reached2) {
        uv2 += offset;
    }

    if (!reachedBoth) {
        const float kQuality[5] = float[5](1.5, 2.0, 2.0, 2.0, 4.0);
        for (int i = 0; i < 5; ++i) {
            if (!reached1) {
                lumaEnd1 = FxaaLuma(textureLod(input_texture, uv1, 0.0).rgb) - lumaLocalAvg;
                reached1 = abs(lumaEnd1) >= gradientScaled;
            }
            if (!reached2) {
                lumaEnd2 = FxaaLuma(textureLod(input_texture, uv2, 0.0).rgb) - lumaLocalAvg;
                reached2 = abs(lumaEnd2) >= gradientScaled;
            }
            reachedBoth = reached1 && reached2;
            if (reachedBoth) {
                break;
            }
            if (!reached1) {
                uv1 -= offset * kQuality[i];
            }
            if (!reached2) {
                uv2 += offset * kQuality[i];
            }
        }
    }

    const float dist1 = isHorizontal ? (uv.x - uv1.x) : (uv.y - uv1.y);
    const float dist2 = isHorizontal ? (uv2.x - uv.x) : (uv2.y - uv.y);
    const bool isDirection1 = dist1 < dist2;
    const float distFinal = min(dist1, dist2);
    const float edgeThickness = dist1 + dist2;
    const float pixelOffset = -distFinal / edgeThickness + 0.5;

    const bool isLumaCenterSmaller = lumaM < lumaLocalAvg;
    const bool correctVariation =
        ((isDirection1 ? lumaEnd1 : lumaEnd2) < 0.0) != isLumaCenterSmaller;
    const float edgeOffset = correctVariation ? pixelOffset : 0.0;

    const float lumaAvg = (1.0 / 12.0) * (2.0 * (lumaNS + lumaWE) + lumaNWSW + lumaNESE);
    const float subpixOffset1 = clamp(abs(lumaAvg - lumaM) / lumaRange, 0.0, 1.0);
    const float subpixOffset2 = (-2.0 * subpixOffset1 + 3.0) * subpixOffset1 * subpixOffset1;
    const float subpixOffset = subpixOffset2 * subpixOffset2 * SUBPIX_QUALITY;

    const float finalOffset = max(edgeOffset, subpixOffset);
    vec2 finalUv = uv;
    if (isHorizontal) {
        finalUv.y += finalOffset * stepLength;
    } else {
        finalUv.x += finalOffset * stepLength;
    }
    frag_color = vec4(textureLod(input_texture, finalUv, 0.0).rgb, rgbaM.a);
}
