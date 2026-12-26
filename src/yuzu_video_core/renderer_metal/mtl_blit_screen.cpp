// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#include "nxemu-core/video/sharpening_strength.h"
#include "common/div_ceil.h"
#include "yuzu_common/logging/log.h"
#include "video_settings.h"
#include "yuzu_video_core/host_shaders/fxaa_frag_spv.h"
#include "yuzu_video_core/host_shaders/fxaa_vert_spv.h"
#include "yuzu_video_core/host_shaders/present_area_frag_spv.h"
#include "yuzu_video_core/host_shaders/present_bicubic_frag_spv.h"
#include "yuzu_video_core/host_shaders/present_catmull_rom_frag_spv.h"
#include "yuzu_video_core/host_shaders/present_gaussian_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_cas_catmull_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_cas_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_easu_fp16_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_rcas_fp16_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_scaleforce_fast_fp16_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_scaleforce_fp16_frag_spv.h"
#include "yuzu_video_core/host_shaders/vulkan_present_vert_spv.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/present.h"
#include "yuzu_video_core/present_sharpening.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_screen.h"
#include "yuzu_video_core/smaa_area_tex.h"
#include "yuzu_video_core/smaa_search_tex.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"
#ifdef NXEMU_ENABLE_INTEL_CMAA2
#include "yuzu_video_core/host_shaders/intel_cmaa2_apply_frag_spv.h"
#include "yuzu_video_core/host_shaders/intel_cmaa2_apply_vert_spv.h"
#include "3rd_party/intel_cmaa2/spirv/intel_cmaa2_args_spv.h"
#include "3rd_party/intel_cmaa2/spirv/intel_cmaa2_candidates_spv.h"
#include "3rd_party/intel_cmaa2/spirv/intel_cmaa2_edges_spv.h"
#endif

namespace Metal {
namespace {
// Buffer slot of the host shaders' push constants, in both stages.
constexpr uint32_t PUSH_CONSTANTS_INDEX = 1;
// Fragment-side constant, SMAA's edge threshold or search steps.
constexpr uint32_t SMAA_PARAMS_INDEX = 2;

// SMAA. Not shared with Vulkan: host_shaders/smaa.glsl translated to MSL gives the same
// image but takes 12 to 17% longer on an M4 Pro. Every pass draws one oversized triangle,
// no diagonal seam, no vertex buffer, positions come from the vertex id.
constexpr const char* SMAA_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VertexOut {
    float4 position [[position]];
    float2 uv;
};

vertex VertexOut smaa_vertex(uint vid [[vertex_id]]) {
    // Clip-space triangle covering [-1,1] with UVs covering [0,1].
    const float2 positions[3] = { float2(-1.0, -3.0), float2(-1.0, 1.0), float2(3.0, 1.0) };
    const float2 uvs[3]       = { float2( 0.0,  2.0), float2( 0.0, 0.0), float2(2.0, 0.0) };

    VertexOut out;
    out.position = float4(positions[vid], 0.0, 1.0);
    out.uv = uvs[vid];
    return out;
}

// ---------------------------------------------------------------------------
// SMAA 1x, ULTRA preset. Ported from host_shaders/smaa.glsl, which is
// Jorge Jimenez et al.'s reference implementation.
//
// Three passes, each with its own entry point below: colour edge detection into
// an RG target, blending-weight calculation into an RGBA target (this is the
// pass that needs the two precomputed lookup textures), then neighbourhood
// blending back into the frame.
//
// The offsets the reference computes in its vertex shaders are computed in the
// fragment shaders here instead, so the three passes share one vertex function.
// ---------------------------------------------------------------------------

constant float SMAA_THRESHOLD = 0.05f;
constant int SMAA_MAX_SEARCH_STEPS = 32;
constant int SMAA_MAX_SEARCH_STEPS_DIAG = 16;
constant float SMAA_CORNER_ROUNDING_NORM = 25.0f / 100.0f;
constant float SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR = 2.0f;
constant float SMAA_AREATEX_MAX_DISTANCE = 16.0f;
constant float SMAA_AREATEX_MAX_DISTANCE_DIAG = 20.0f;
constant float2 SMAA_AREATEX_PIXEL_SIZE = float2(1.0f / 160.0f, 1.0f / 560.0f);
constant float SMAA_AREATEX_SUBTEX_SIZE = 1.0f / 7.0f;
constant float2 SMAA_SEARCHTEX_SIZE = float2(66.0f, 33.0f);
constant float2 SMAA_SEARCHTEX_PACKED_SIZE = float2(64.0f, 16.0f);

inline void smaa_movc2(bool2 cond, thread float2& variable, float2 value) {
    if (cond.x) variable.x = value.x;
    if (cond.y) variable.y = value.y;
}

inline void smaa_movc4(bool4 cond, thread float4& variable, float4 value) {
    if (cond.x) variable.x = value.x;
    if (cond.y) variable.y = value.y;
    if (cond.z) variable.z = value.z;
    if (cond.w) variable.w = value.w;
}

/// Pass 1: colour edge detection. Writes RG - a horizontal and a vertical edge
/// flag - and returns zero where the reference discards, since this pass owns
/// its target and clears it to zero anyway.
fragment float2 smaa_edges(VertexOut in [[stage_in]],
                           texture2d<float> source [[texture(0)]],
                           sampler source_sampler [[sampler(0)]],
                           constant float4& params [[buffer(2)]]) {
    const float2 rt = 1.0f / float2(source.get_width(), source.get_height());
    const float2 uv = in.uv;
    const float4 offset0 = fma(rt.xyxy, float4(-1.0f, 0.0f, 0.0f, -1.0f), uv.xyxy);
    const float4 offset1 = fma(rt.xyxy, float4(1.0f, 0.0f, 0.0f, 1.0f), uv.xyxy);
    const float4 offset2 = fma(rt.xyxy, float4(-2.0f, 0.0f, 0.0f, -2.0f), uv.xyxy);

    const float2 threshold = float2(params.x > 0.0f ? params.x : SMAA_THRESHOLD);
    float4 delta;
    const float3 C = source.sample(source_sampler, uv, level(0.0f)).rgb;

    float3 t = abs(C - source.sample(source_sampler, offset0.xy, level(0.0f)).rgb);
    delta.x = max(max(t.r, t.g), t.b);
    t = abs(C - source.sample(source_sampler, offset0.zw, level(0.0f)).rgb);
    delta.y = max(max(t.r, t.g), t.b);

    float2 edges = step(threshold, delta.xy);
    if (dot(edges, float2(1.0f)) == 0.0f) {
        return float2(0.0f);
    }

    t = abs(C - source.sample(source_sampler, offset1.xy, level(0.0f)).rgb);
    delta.z = max(max(t.r, t.g), t.b);
    t = abs(C - source.sample(source_sampler, offset1.zw, level(0.0f)).rgb);
    delta.w = max(max(t.r, t.g), t.b);

    float2 max_delta = max(delta.xy, delta.zw);

    t = abs(C - source.sample(source_sampler, offset2.xy, level(0.0f)).rgb);
    delta.z = max(max(t.r, t.g), t.b);
    t = abs(C - source.sample(source_sampler, offset2.zw, level(0.0f)).rgb);
    delta.w = max(max(t.r, t.g), t.b);

    max_delta = max(max_delta.xy, delta.zw);
    const float final_delta = max(max_delta.x, max_delta.y);

    edges.xy *= step(final_delta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);
    return edges;
}

inline float2 smaa_decode_diag2(float2 e) {
    e.r = e.r * abs(5.0f * e.r - 5.0f * 0.75f);
    return round(e);
}

inline float4 smaa_decode_diag4(float4 e) {
    e.rb = e.rb * abs(5.0f * e.rb - 5.0f * 0.75f);
    return round(e);
}

inline float2 smaa_search_diag1(texture2d<float> edges, sampler s, float2 rt, float2 uv,
                                float2 dir, float max_diag_steps, thread float2& e) {
    float4 coord = float4(uv, -1.0f, 1.0f);
    const float3 t = float3(rt, 1.0f);
    while (coord.z < (max_diag_steps - 1.0f) && coord.w > 0.9f) {
        coord.xyz = fma(t, float3(dir, 1.0f), coord.xyz);
        e = edges.sample(s, coord.xy, level(0.0f)).rg;
        coord.w = dot(e, float2(0.5f));
    }
    return coord.zw;
}

inline float2 smaa_search_diag2(texture2d<float> edges, sampler s, float2 rt, float2 uv,
                                float2 dir, float max_diag_steps, thread float2& e) {
    float4 coord = float4(uv, -1.0f, 1.0f);
    coord.x += 0.25f * rt.x;
    const float3 t = float3(rt, 1.0f);
    while (coord.z < (max_diag_steps - 1.0f) && coord.w > 0.9f) {
        coord.xyz = fma(t, float3(dir, 1.0f), coord.xyz);
        e = edges.sample(s, coord.xy, level(0.0f)).rg;
        e = smaa_decode_diag2(e);
        coord.w = dot(e, float2(0.5f));
    }
    return coord.zw;
}

inline float2 smaa_area_diag(texture2d<float> area_tex, sampler s, float2 dist, float2 e,
                             float offset) {
    float2 uv = fma(float2(SMAA_AREATEX_MAX_DISTANCE_DIAG), e, dist);
    uv = fma(SMAA_AREATEX_PIXEL_SIZE, uv, 0.5f * SMAA_AREATEX_PIXEL_SIZE);
    uv.x += 0.5f;
    uv.y += SMAA_AREATEX_SUBTEX_SIZE * offset;
    return area_tex.sample(s, uv, level(0.0f)).rg;
}

inline float2 smaa_calculate_diag_weights(texture2d<float> edges, texture2d<float> area_tex,
                                          sampler s, float2 rt, float2 uv, float2 e,
                                          float4 subsample, float max_diag_steps) {
    float2 weights = float2(0.0f);
    float4 d;
    float2 end;

    if (e.r > 0.0f) {
        d.xz = smaa_search_diag1(edges, s, rt, uv, float2(-1.0f, 1.0f), max_diag_steps, end);
        d.x += float(end.y > 0.9f);
    } else {
        d.xz = float2(0.0f);
    }
    d.yw = smaa_search_diag1(edges, s, rt, uv, float2(1.0f, -1.0f), max_diag_steps, end);

    if (d.x + d.y > 2.0f) {
        const float4 coords = fma(float4(-d.x + 0.25f, d.x, d.y, -d.y - 0.25f), rt.xyxy, uv.xyxy);
        float4 c;
        c.xy = edges.sample(s, coords.xy, level(0.0f), int2(-1, 0)).rg;
        c.zw = edges.sample(s, coords.zw, level(0.0f), int2(1, 0)).rg;
        const float4 decoded = smaa_decode_diag4(c);
        c = float4(decoded.y, decoded.x, decoded.w, decoded.z);
        float2 cc = fma(float2(2.0f), c.xz, c.yw);
        smaa_movc2(bool2(step(0.9f, d.zw)), cc, float2(0.0f));
        weights += smaa_area_diag(area_tex, s, d.xy, cc, subsample.z);
    }

    d.xz = smaa_search_diag2(edges, s, rt, uv, float2(-1.0f, -1.0f), max_diag_steps, end);
    if (edges.sample(s, uv, level(0.0f), int2(1, 0)).r > 0.0f) {
        d.yw = smaa_search_diag2(edges, s, rt, uv, float2(1.0f, 1.0f), max_diag_steps, end);
        d.y += float(end.y > 0.9f);
    } else {
        d.yw = float2(0.0f);
    }

    if (d.x + d.y > 2.0f) {
        const float4 coords = fma(float4(-d.x, -d.x, d.y, d.y), rt.xyxy, uv.xyxy);
        float4 c;
        c.x = edges.sample(s, coords.xy, level(0.0f), int2(-1, 0)).g;
        c.y = edges.sample(s, coords.xy, level(0.0f), int2(0, -1)).r;
        c.zw = edges.sample(s, coords.zw, level(0.0f), int2(1, 0)).gr;
        float2 cc = fma(float2(2.0f), c.xz, c.yw);
        smaa_movc2(bool2(step(0.9f, d.zw)), cc, float2(0.0f));
        weights += smaa_area_diag(area_tex, s, d.xy, cc, subsample.w).gr;
    }
    return weights;
}

inline float smaa_search_length(texture2d<float> search_tex, sampler s, float2 e, float offset) {
    float2 scale = SMAA_SEARCHTEX_SIZE * float2(0.5f, -1.0f);
    float2 bias = SMAA_SEARCHTEX_SIZE * float2(offset, 1.0f);
    scale += float2(-1.0f, 1.0f);
    bias += float2(0.5f, -0.5f);
    scale *= 1.0f / SMAA_SEARCHTEX_PACKED_SIZE;
    bias *= 1.0f / SMAA_SEARCHTEX_PACKED_SIZE;
    return search_tex.sample(s, fma(scale, e, bias), level(0.0f)).r;
}

inline float smaa_search_x_left(texture2d<float> edges, texture2d<float> search_tex, sampler s,
                                float2 rt, float2 uv, float end) {
    float2 e = float2(0.0f, 1.0f);
    while (uv.x > end && e.g > 0.8281f && e.r == 0.0f) {
        e = edges.sample(s, uv, level(0.0f)).rg;
        uv = fma(-float2(2.0f, 0.0f), rt, uv);
    }
    const float offset = fma(-(255.0f / 127.0f), smaa_search_length(search_tex, s, e, 0.0f), 3.25f);
    return fma(rt.x, offset, uv.x);
}

inline float smaa_search_x_right(texture2d<float> edges, texture2d<float> search_tex, sampler s,
                                 float2 rt, float2 uv, float end) {
    float2 e = float2(0.0f, 1.0f);
    while (uv.x < end && e.g > 0.8281f && e.r == 0.0f) {
        e = edges.sample(s, uv, level(0.0f)).rg;
        uv = fma(float2(2.0f, 0.0f), rt, uv);
    }
    const float offset = fma(-(255.0f / 127.0f), smaa_search_length(search_tex, s, e, 0.5f), 3.25f);
    return fma(-rt.x, offset, uv.x);
}

inline float smaa_search_y_up(texture2d<float> edges, texture2d<float> search_tex, sampler s,
                              float2 rt, float2 uv, float end) {
    float2 e = float2(1.0f, 0.0f);
    while (uv.y > end && e.r > 0.8281f && e.g == 0.0f) {
        e = edges.sample(s, uv, level(0.0f)).rg;
        uv = fma(-float2(0.0f, 2.0f), rt, uv);
    }
    const float offset =
        fma(-(255.0f / 127.0f), smaa_search_length(search_tex, s, e.gr, 0.0f), 3.25f);
    return fma(rt.y, offset, uv.y);
}

inline float smaa_search_y_down(texture2d<float> edges, texture2d<float> search_tex, sampler s,
                                float2 rt, float2 uv, float end) {
    float2 e = float2(1.0f, 0.0f);
    while (uv.y < end && e.r > 0.8281f && e.g == 0.0f) {
        e = edges.sample(s, uv, level(0.0f)).rg;
        uv = fma(float2(0.0f, 2.0f), rt, uv);
    }
    const float offset =
        fma(-(255.0f / 127.0f), smaa_search_length(search_tex, s, e.gr, 0.5f), 3.25f);
    return fma(-rt.y, offset, uv.y);
}

inline float2 smaa_area(texture2d<float> area_tex, sampler s, float2 dist, float e1, float e2,
                        float offset) {
    float2 uv = fma(float2(SMAA_AREATEX_MAX_DISTANCE), round(4.0f * float2(e1, e2)), dist);
    uv = fma(SMAA_AREATEX_PIXEL_SIZE, uv, 0.5f * SMAA_AREATEX_PIXEL_SIZE);
    uv.y = fma(SMAA_AREATEX_SUBTEX_SIZE, offset, uv.y);
    return area_tex.sample(s, uv, level(0.0f)).rg;
}

inline void smaa_corner_horizontal(texture2d<float> edges, sampler s, thread float2& weights,
                                   float4 uv, float2 d) {
    const float2 left_right = step(d.xy, d.yx);
    float2 rounding = (1.0f - SMAA_CORNER_ROUNDING_NORM) * left_right;
    rounding /= left_right.x + left_right.y;
    float2 factor = float2(1.0f);
    factor.x -= rounding.x * edges.sample(s, uv.xy, level(0.0f), int2(0, 1)).r;
    factor.x -= rounding.y * edges.sample(s, uv.zw, level(0.0f), int2(1, 1)).r;
    factor.y -= rounding.x * edges.sample(s, uv.xy, level(0.0f), int2(0, -2)).r;
    factor.y -= rounding.y * edges.sample(s, uv.zw, level(0.0f), int2(1, -2)).r;
    weights *= saturate(factor);
}

inline void smaa_corner_vertical(texture2d<float> edges, sampler s, thread float2& weights,
                                 float4 uv, float2 d) {
    const float2 left_right = step(d.xy, d.yx);
    float2 rounding = (1.0f - SMAA_CORNER_ROUNDING_NORM) * left_right;
    rounding /= left_right.x + left_right.y;
    float2 factor = float2(1.0f);
    factor.x -= rounding.x * edges.sample(s, uv.xy, level(0.0f), int2(1, 0)).g;
    factor.x -= rounding.y * edges.sample(s, uv.zw, level(0.0f), int2(1, 1)).g;
    factor.y -= rounding.x * edges.sample(s, uv.xy, level(0.0f), int2(-2, 0)).g;
    factor.y -= rounding.y * edges.sample(s, uv.zw, level(0.0f), int2(-2, 1)).g;
    weights *= saturate(factor);
}

/// Pass 2: blending weights. edges at texture(0), the area LUT at texture(1),
/// the search LUT at texture(2).
fragment float4 smaa_weights(VertexOut in [[stage_in]],
                             texture2d<float> edges [[texture(0)]],
                             texture2d<float> area_tex [[texture(1)]],
                             texture2d<float> search_tex [[texture(2)]],
                             sampler s [[sampler(0)]],
                             constant float4& params [[buffer(2)]]) {
    const float2 size = float2(edges.get_width(), edges.get_height());
    const float2 rt = 1.0f / size;
    const float2 uv = in.uv;
    const float2 pixcoord = uv * size;
    const float4 subsample = float4(0.0f); // SMAA 1x
    const float max_steps = params.x > 0.0f ? params.x : float(SMAA_MAX_SEARCH_STEPS);
    const float max_diag_steps = params.y > 0.0f ? params.y : float(SMAA_MAX_SEARCH_STEPS_DIAG);

    const float4 offset0 = fma(rt.xyxy, float4(-0.25f, -0.125f, 1.25f, -0.125f), uv.xyxy);
    const float4 offset1 = fma(rt.xyxy, float4(-0.125f, -0.25f, -0.125f, 1.25f), uv.xyxy);
    const float4 offset2 =
        fma(float4(rt.x, rt.x, rt.y, rt.y),
            float4(-2.0f, 2.0f, -2.0f, 2.0f) * max_steps,
            float4(offset0.x, offset0.z, offset1.y, offset1.w));

    float4 weights = float4(0.0f);
    float2 e = edges.sample(s, uv).rg;

    if (e.g > 0.0f) {
        weights.rg = smaa_calculate_diag_weights(edges, area_tex, s, rt, uv, e, subsample,
                                                 max_diag_steps);
        if (weights.r == -weights.g) {
            float2 d;
            float3 coords;
            coords.x = smaa_search_x_left(edges, search_tex, s, rt, offset0.xy, offset2.x);
            coords.y = offset1.y;
            d.x = coords.x;
            const float e1 = edges.sample(s, coords.xy, level(0.0f)).r;
            coords.z = smaa_search_x_right(edges, search_tex, s, rt, offset0.zw, offset2.y);
            d.y = coords.z;
            d = abs(round(fma(float2(size.x), d, -pixcoord.xx)));
            const float2 sqrt_d = sqrt(d);
            const float e2 = edges.sample(s, coords.zy, level(0.0f), int2(1, 0)).r;
            weights.rg = smaa_area(area_tex, s, sqrt_d, e1, e2, subsample.y);
            coords.y = uv.y;
            float2 w = weights.rg;
            smaa_corner_horizontal(edges, s, w, float4(coords.x, coords.y, coords.z, coords.y), d);
            weights.rg = w;
        } else {
            e.r = 0.0f;
        }
    }

    if (e.r > 0.0f) {
        float2 d;
        float3 coords;
        coords.y = smaa_search_y_up(edges, search_tex, s, rt, offset1.xy, offset2.z);
        coords.x = offset0.x;
        d.x = coords.y;
        const float e1 = edges.sample(s, coords.xy, level(0.0f)).g;
        coords.z = smaa_search_y_down(edges, search_tex, s, rt, offset1.zw, offset2.w);
        d.y = coords.z;
        d = abs(round(fma(float2(size.y), d, -pixcoord.yy)));
        const float2 sqrt_d = sqrt(d);
        const float e2 = edges.sample(s, coords.xz, level(0.0f), int2(0, 1)).g;
        weights.ba = smaa_area(area_tex, s, sqrt_d, e1, e2, subsample.x);
        coords.x = uv.x;
        float2 w = weights.ba;
        smaa_corner_vertical(edges, s, w, float4(coords.x, coords.y, coords.x, coords.z), d);
        weights.ba = w;
    }

    return weights;
}

/// Pass 3: neighbourhood blending. The frame at texture(0), the weights at
/// texture(1).
fragment float4 smaa_blend(VertexOut in [[stage_in]],
                           texture2d<float> source [[texture(0)]],
                           texture2d<float> blend_tex [[texture(1)]],
                           sampler s [[sampler(0)]]) {
    const float2 rt = 1.0f / float2(source.get_width(), source.get_height());
    const float2 uv = in.uv;
    const float4 offset = fma(rt.xyxy, float4(1.0f, 0.0f, 0.0f, 1.0f), uv.xyxy);

    float4 a;
    a.x = blend_tex.sample(s, offset.xy).a;
    a.y = blend_tex.sample(s, offset.zw).g;
    a.wz = blend_tex.sample(s, uv).xz;

    float4 colour;
    if (dot(a, float4(1.0f)) < 1e-5f) {
        colour = source.sample(s, uv, level(0.0f));
    } else {
        const bool h = max(a.x, a.z) > max(a.y, a.w);
        float4 blending_offset = float4(0.0f, a.y, 0.0f, a.w);
        float2 blending_weight = a.yw;
        smaa_movc4(bool4(h), blending_offset, float4(a.x, 0.0f, a.z, 0.0f));
        smaa_movc2(bool2(h), blending_weight, a.xz);
        blending_weight /= dot(blending_weight, float2(1.0f));

        const float4 coord = fma(blending_offset, float4(rt.x, rt.y, -rt.x, -rt.y), uv.xyxy);
        colour = blending_weight.x * source.sample(s, coord.xy, level(0.0f));
        colour += blending_weight.y * source.sample(s, coord.zw, level(0.0f));
    }

    return colour;
}
)MSL";

Owned<MTL::SamplerState> MakeSampler(const Device& device, MTL::SamplerMinMagFilter filter) {
    ScopedAutoreleasePool pool;

    MTL::SamplerDescriptor* descriptor = MTL::SamplerDescriptor::alloc()->init();
    descriptor->setMinFilter(filter);
    descriptor->setMagFilter(filter);
    descriptor->setMipFilter(MTL::SamplerMipFilterNotMipmapped);
    // Clamp, sampling outside the crop rectangle must not wrap the image.
    descriptor->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
    descriptor->setTAddressMode(MTL::SamplerAddressModeClampToEdge);

    Owned<MTL::SamplerState> sampler = Adopt(device.GetDevice()->newSamplerState(descriptor));
    descriptor->release();
    return sampler;
}

using HostShader = std::span<const uint32_t>;

// What a filter runs: an entry point of SMAA_MSL, or the shaders the Vulkan renderer
// presents with, so a setting gives the same image on both.
struct FilterProgram {
    const char* name;
    HostShader vertex{};
    HostShader fragment{};
};

FilterProgram ProgramOf(BlitScreen::Filter filter) {
    using Filter = BlitScreen::Filter;
    const HostShader present{VULKAN_PRESENT_VERT_SPV};
    switch (filter) {
    case Filter::Bicubic:
        return {"bicubic", present, PRESENT_BICUBIC_FRAG_SPV};
    case Filter::Gaussian:
        return {"gaussian", present, PRESENT_GAUSSIAN_FRAG_SPV};
    case Filter::CatmullRom:
        return {"catmull-rom", present, PRESENT_CATMULL_ROM_FRAG_SPV};
    case Filter::Area:
        return {"area", present, PRESENT_AREA_FRAG_SPV};
    case Filter::ScaleForce:
        return {"scaleforce", present, VULKAN_PRESENT_SCALEFORCE_FP16_FRAG_SPV};
    case Filter::ScaleForceFast:
        return {"scaleforce fast", present, VULKAN_PRESENT_SCALEFORCE_FAST_FP16_FRAG_SPV};
    case Filter::FsrEasu:
        return {"easu", present, VULKAN_PRESENT_EASU_FP16_FRAG_SPV};
    case Filter::FsrRcas:
        return {"rcas", present, VULKAN_PRESENT_RCAS_FP16_FRAG_SPV};
    case Filter::Cas:
        return {"cas", present, VULKAN_PRESENT_CAS_FRAG_SPV};
    case Filter::CasCatmullRom:
        return {"cas catmull-rom", present, VULKAN_PRESENT_CAS_CATMULL_FRAG_SPV};
    case Filter::Fxaa:
        return {"fxaa", FXAA_VERT_SPV, FXAA_FRAG_SPV};
#ifdef NXEMU_ENABLE_INTEL_CMAA2
    case Filter::Cmaa2Apply:
        return {"cmaa2 apply", INTEL_CMAA2_APPLY_VERT_SPV, INTEL_CMAA2_APPLY_FRAG_SPV};
#endif
    case Filter::SmaaEdges:
        return {"smaa_edges"};
    case Filter::SmaaWeights:
        return {"smaa_weights"};
    case Filter::SmaaBlend:
        return {"smaa_blend"};
    case Filter::Standard:
        break;
    }
    return {"standard", present, VULKAN_PRESENT_FRAG_SPV};
}

// Settings with no entry (nearest, bilinear, MetalFx) are a plain sample, their
// sampler does the rest.
BlitScreen::Filter FilterOf(ScalingFilter setting) {
    using Setting = ScalingFilter;
    using Filter = BlitScreen::Filter;
    switch (setting) {
    case Setting::Bicubic:
        return Filter::Bicubic;
    case Setting::CatmullRom:
    case Setting::CatmullRomFast:
        return Filter::CatmullRom;
    case Setting::CasNearest:
    case Setting::CasBilinear:
        return Filter::Cas;
    case Setting::CasCatmullRom:
    case Setting::CasCatmullRomFast:
        return Filter::CasCatmullRom;
    case Setting::Gaussian:
        return Filter::Gaussian;
    case Setting::Area:
        return Filter::Area;
    case Setting::ScaleForce:
        return Filter::ScaleForce;
    case Setting::ScaleForceFast:
        return Filter::ScaleForceFast;
    case Setting::Fsr:
        return Filter::FsrRcas;
    case Setting::FsrEasu:
        return Filter::FsrEasu;
    default:
        return Filter::Standard;
    }
}

} // Anonymous namespace

BlitScreen::BlitScreen(const Device& device_, Scheduler& scheduler_)
    : device{device_}, scheduler{scheduler_} {
    // Both up front, the filter can change at any time and a sampler is cheap.
    sampler_linear = MakeSampler(device, MTL::SamplerMinMagFilterLinear);
    sampler_nearest = MakeSampler(device, MTL::SamplerMinMagFilterNearest);

    // The plain sample is what every other filter falls back to.
    const FilterProgram standard = ProgramOf(Filter::Standard);
    is_valid = HostLibrary(standard.vertex, standard.name) != nullptr &&
               HostLibrary(standard.fragment, standard.name) != nullptr;
}

BlitScreen::~BlitScreen() = default;

MTL::Library* BlitScreen::HostLibrary(std::span<const uint32_t> spirv, const char* name) {
    const auto [it, is_new] = host_libraries.try_emplace(spirv.data());
    if (is_new) {
        it->second = BuildHostLibrary(device, spirv, name, PUSH_CONSTANTS_INDEX);
    }
    return it->second.get();
}

MTL::Library* BlitScreen::SmaaLibrary() {
    if (!smaa_library) {
        ScopedAutoreleasePool pool;
        NS::Error* error = nullptr;
        MTL::CompileOptions* options = MTL::CompileOptions::alloc()->init();
        smaa_library =
            Adopt(device.GetDevice()->newLibrary(ToNSString(SMAA_MSL), options, &error));
        options->release();
        if (!smaa_library) {
            LOG_ERROR(Render_Metal, "Failed to compile the SMAA shader library: {}",
                      DescribeError(error));
        }
    }
    return smaa_library.get();
}

MTL::RenderPipelineState* BlitScreen::GetPipeline(MTL::PixelFormat target_format, Filter filter,
                                                  Tegra::BlendMode blending) {
    const uint64_t key = (static_cast<uint64_t>(target_format) << 32) |
                    (static_cast<uint64_t>(blending) << 16) | static_cast<uint64_t>(filter);
    if (const std::unordered_map<uint64_t, Owned<MTL::RenderPipelineState>>::iterator it = pipelines.find(key); it != pipelines.end()) {
        // Cached nulls included. A filter whose pipeline failed once fails every
        // frame, and retrying would recompile on every present.
        return it->second.get();
    }
    const FilterProgram program = ProgramOf(filter);
    const bool is_host = !program.fragment.empty();
    MTL::Library* const vertex =
        is_host ? HostLibrary(program.vertex, program.name) : SmaaLibrary();
    MTL::Library* const fragment = is_host ? HostLibrary(program.fragment, program.name) : vertex;
    if (vertex == nullptr || fragment == nullptr) {
        return pipelines.emplace(key, Owned<MTL::RenderPipelineState>{}).first->second.get();
    }
    ScopedAutoreleasePool pool;

    MTL4::RenderPipelineDescriptor* descriptor = MTL4::RenderPipelineDescriptor::alloc()->init();
    descriptor->setVertexFunctionDescriptor(
        MakeFunctionDescriptor(vertex, is_host ? "main0" : "smaa_vertex"));
    descriptor->setFragmentFunctionDescriptor(
        MakeFunctionDescriptor(fragment, is_host ? "main0" : program.name));

    MTL4::RenderPipelineColorAttachmentDescriptor* attachment =
        MTL4::RenderPipelineColorAttachmentDescriptor::alloc()->init();
    attachment->setPixelFormat(target_format);

    // Overlay layers (applet UI) carry a guest-chosen blend mode and have to be
    // combined with the game frame underneath. These factors mirror the Vulkan
    // present pipelines, see CreateWrappedPremultipliedBlendingPipeline.
    if (blending != Tegra::BlendMode::Opaque) {
        attachment->setBlendingState(MTL4::BlendStateEnabled);
        attachment->setRgbBlendOperation(MTL::BlendOperationAdd);
        attachment->setAlphaBlendOperation(MTL::BlendOperationAdd);
        // Premultiplied layers already had alpha folded into the colour so we
        // take the source as-is, coverage layers still need scaling by it. Both
        // leave the destination alpha at the source's, which is what an opaque
        // drawable expects.
        attachment->setSourceRGBBlendFactor(blending == Tegra::BlendMode::Premultiplied
                                                ? MTL::BlendFactorOne
                                                : MTL::BlendFactorSourceAlpha);
        attachment->setDestinationRGBBlendFactor(MTL::BlendFactorOneMinusSourceAlpha);
        attachment->setSourceAlphaBlendFactor(MTL::BlendFactorOne);
        attachment->setDestinationAlphaBlendFactor(MTL::BlendFactorZero);
    }
    // No vertex descriptor, positions come from the vertex id.
    descriptor->colorAttachments()->setObject(attachment, 0);
    attachment->release();

    NS::Error* error = nullptr;
    Owned<MTL::RenderPipelineState> pipeline =
        device.NewRenderPipelineState(descriptor, &error);
    descriptor->release();

    if (!pipeline) {
        LOG_ERROR(Render_Metal, "Failed to create the {} present pipeline: {}",
                  program.name, DescribeError(error));
    } else {
        LOG_INFO(Render_Metal, "Present pipeline ready ({})", program.name);
    }
    return pipelines.emplace(key, std::move(pipeline)).first->second.get();
}

void BlitScreen::EnsureSmaaLuts() {
    if (smaa_area_lut && smaa_search_lut) {
        return;
    }
    ScopedAutoreleasePool pool;

    const auto make_lut = [this](MTL::PixelFormat format, uint32_t width, uint32_t height,
                                 const void* data, uint32_t bytes_per_row) -> Owned<MTL::Texture> {
        MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
        descriptor->setTextureType(MTL::TextureType2D);
        descriptor->setPixelFormat(format);
        descriptor->setWidth(width);
        descriptor->setHeight(height);
        descriptor->setMipmapLevelCount(1);
        descriptor->setUsage(MTL::TextureUsageShaderRead);
        // Shared, written once from the CPU and only sampled afterwards.
        descriptor->setStorageMode(MTL::StorageModeShared);
        Owned<MTL::Texture> texture = Adopt(device.GetDevice()->newTexture(descriptor));
        descriptor->release();
        if (texture) {
            device.AddResidentAllocation(texture.get());
            device.CommitResidency();
            texture->replaceRegion(MTL::Region::Make2D(0, 0, width, height), 0, data,
                                   bytes_per_row);
        }
        return texture;
    };

    // The reference stores both tables bottom-up, so upload them in that same
    // order. Flipping here would break how the shader samples them.
    smaa_area_lut = make_lut(MTL::PixelFormatRG8Unorm, AREATEX_WIDTH, AREATEX_HEIGHT,
                             areaTexBytes, AREATEX_PITCH);
    smaa_search_lut = make_lut(MTL::PixelFormatR8Unorm, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                               searchTexBytes, SEARCHTEX_PITCH);
    if (!smaa_area_lut || !smaa_search_lut) {
        LOG_ERROR(Render_Metal, "Failed to allocate the SMAA lookup textures");
    }
}

MTL::Texture* BlitScreen::SmaaAntiAlias(MTL::Texture* source, bool ultra) {
    if (source == nullptr) {
        return source;
    }
    const uint32_t width = static_cast<uint32_t>(source->width());
    const uint32_t height = static_cast<uint32_t>(source->height());
    if (width == 0 || height == 0) {
        return source;
    }

    EnsureSmaaLuts();
    if (!smaa_area_lut || !smaa_search_lut) {
        return source;
    }

    if (!smaa_edges || !smaa_output || smaa_width != width || smaa_height != height ||
        smaa_output->pixelFormat() != source->pixelFormat()) {
        ScopedAutoreleasePool pool;
        const auto make_target = [this, width, height](MTL::PixelFormat format,
                                                       const char* label) {
            MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
            descriptor->setTextureType(MTL::TextureType2D);
            descriptor->setPixelFormat(format);
            descriptor->setWidth(width);
            descriptor->setHeight(height);
            descriptor->setMipmapLevelCount(1);
            descriptor->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
            descriptor->setStorageMode(MTL::StorageModePrivate);
            Owned<MTL::Texture> texture = Adopt(device.GetDevice()->newTexture(descriptor));
            descriptor->release();
            if (texture) {
                texture->setLabel(ToNSString(label));
                device.AddResidentAllocation(texture.get());
                device.CommitResidency();
            }
            return texture;
        };
        // Has to outlive the recorded frames that may still sample it, see
        // Scheduler::KeepAlive.
        if (smaa_edges) {
            scheduler.KeepAlive(smaa_edges.get(), smaa_edges.get());
        }
        if (smaa_weights) {
            scheduler.KeepAlive(smaa_weights.get(), smaa_weights.get());
        }
        if (smaa_output) {
            scheduler.KeepAlive(smaa_output.get(), smaa_output.get());
        }
        smaa_edges = make_target(MTL::PixelFormatRG8Unorm, "nxemu SMAA edges");
        smaa_weights = make_target(MTL::PixelFormatRGBA8Unorm, "nxemu SMAA weights");
        // The blend pass can't write into the texture it samples, so its result
        // goes to a third target instead of back over the source.
        smaa_output = make_target(source->pixelFormat(), "nxemu SMAA output");
        if (!smaa_edges || !smaa_weights || !smaa_output) {
            LOG_ERROR(Render_Metal, "Failed to allocate the {}x{} SMAA targets", width, height);
            if (smaa_edges) {
                device.RemoveResidentAllocation(smaa_edges.get());
            }
            if (smaa_weights) {
                device.RemoveResidentAllocation(smaa_weights.get());
            }
            if (smaa_output) {
                device.RemoveResidentAllocation(smaa_output.get());
            }
            device.CommitResidency();
            smaa_edges = {};
            smaa_weights = {};
            smaa_output = {};
            smaa_width = smaa_height = 0;
            return source;
        }
        smaa_width = width;
        smaa_height = height;
    }

    MTL::RenderPipelineState* edge_pipeline =
        GetPipeline(MTL::PixelFormatRG8Unorm, Filter::SmaaEdges);
    MTL::RenderPipelineState* weight_pipeline =
        GetPipeline(MTL::PixelFormatRGBA8Unorm, Filter::SmaaWeights);
    MTL::RenderPipelineState* blend_pipeline =
        GetPipeline(source->pixelFormat(), Filter::SmaaBlend);
    if (edge_pipeline == nullptr || weight_pipeline == nullptr || blend_pipeline == nullptr) {
        return source;
    }

    MTL::SamplerState* const sampler = sampler_linear.get();

    const auto run_pass = [&](MTL::Texture* target, MTL::RenderPipelineState* pipeline,
                              MTL::Texture* tex0, MTL::Texture* tex1, MTL::Texture* tex2,
                              bool clear, const std::array<float, 4>* params) {
        RenderPassState pass{};
        pass.num_color = 1;
        pass.color[0].texture = target;
        // Edge and weight targets get read where nothing was written, so clear
        // them instead of leaving them undefined. The blend pass covers every
        // pixel and doesn't need it.
        pass.color[0].load_action = clear ? LoadAction::Clear : LoadAction::DontCare;
        pass.color[0].clear_color = {0.0, 0.0, 0.0, 0.0};
        pass.color[0].store_action = StoreAction::Store;
        pass.render_area_width = width;
        pass.render_area_height = height;

        const std::array<float, 4> params_value = params != nullptr ? *params : std::array<float, 4>{};
        const bool has_params = params != nullptr;

        scheduler.RequestRenderPass(pass);
        scheduler.Record([pipeline, tex0, tex1, tex2, sampler, width, height, params_value,
                          has_params](CommandContext& context) {
            RenderEncoder encoder = context.CurrentRender();
            if (encoder == nullptr) {
                return;
            }
            // Binds straight onto the open encoder and skips RenderCache(), so
            // the draw path's idea of what's bound has to be thrown away.
            context.InvalidateRenderCache();
            MTL::Viewport viewport{};
            viewport.width = static_cast<double>(width);
            viewport.height = static_cast<double>(height);
            viewport.znear = 0.0;
            viewport.zfar = 1.0;
            encoder->setViewport(viewport);
            encoder->setRenderPipelineState(pipeline);
            encoder->setFragmentSamplerState(sampler, 0);
            encoder->setFragmentTexture(tex0, 0);
            if (tex1 != nullptr) {
                encoder->setFragmentTexture(tex1, 1);
            }
            if (tex2 != nullptr) {
                encoder->setFragmentTexture(tex2, 2);
            }
            if (has_params) {
                encoder->setFragmentBytes(params_value.data(), params_value.size() * sizeof(float),
                                          SMAA_PARAMS_INDEX);
            }
            encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger{0}, NS::UInteger{3});
        });
        scheduler.RequestOutsideRenderPassOperationContext();
    };

    const std::array<float, 4> edge_params{ultra ? 0.05f : 0.1f, 0.0f, 0.0f, 0.0f};
    const std::array<float, 4> weight_params{ultra ? 32.0f : 16.0f, ultra ? 16.0f : 8.0f, 0.0f, 0.0f};
    run_pass(smaa_edges.get(), edge_pipeline, source, nullptr, nullptr, true,
             &edge_params);
    run_pass(smaa_weights.get(), weight_pipeline, smaa_edges.get(), smaa_area_lut.get(),
             smaa_search_lut.get(), true, &weight_params);
    run_pass(smaa_output.get(), blend_pipeline, source, smaa_weights.get(), nullptr, false,
             nullptr);

    return smaa_output.get();
}

#ifdef NXEMU_ENABLE_INTEL_CMAA2
MTL::ComputePipelineState* BlitScreen::EnsureCmaa2Pipelines(uint32_t candidate_capacity) {
    if (const auto it = cmaa2_args_pipelines.find(candidate_capacity);
        it != cmaa2_args_pipelines.end()) {
        return cmaa2_edges_pipeline && cmaa2_candidates_pipeline ? it->second.get() : nullptr;
    }

    const auto build = [this](const char* name, std::span<const uint32_t> spirv,
                              std::optional<uint32_t> specialization = {}) {
        const Owned<MTL::Library> cmaa2_library =
            BuildHostLibrary(device, spirv, name, PUSH_CONSTANTS_INDEX, specialization);
        return BuildComputePipeline(device, cmaa2_library.get(), "main0", name);
    };

    if (!cmaa2_pipelines_attempted) {
        cmaa2_pipelines_attempted = true;
        cmaa2_edges_pipeline = build("nxemu CMAA2 edges", INTEL_CMAA2_EDGES_SPV);
        cmaa2_candidates_pipeline = build("nxemu CMAA2 candidates", INTEL_CMAA2_CANDIDATES_SPV);
    }
    if (!cmaa2_edges_pipeline || !cmaa2_candidates_pipeline) {
        return nullptr;
    }
    // Its only specialization constant is the candidates it may dispatch, 1 unless set.
    // Failures are kept too, or every frame would compile again.
    MTL::ComputePipelineState* const args =
        cmaa2_args_pipelines
            .emplace(candidate_capacity,
                     build("nxemu CMAA2 args", INTEL_CMAA2_ARGS_SPV, candidate_capacity))
            .first->second.get();
    if (args != nullptr) {
        LOG_INFO(Render_Metal, "Intel CMAA2 Metal compute pipelines ready ({} candidates)",
                 candidate_capacity);
    }
    return args;
}

MTL::Texture* BlitScreen::Cmaa2AntiAlias(MTL::Texture* source) {
    if (source == nullptr) {
        return source;
    }
    const uint32_t width = static_cast<uint32_t>(source->width());
    const uint32_t height = static_cast<uint32_t>(source->height());
    const MTL::PixelFormat format = source->pixelFormat();
    // Intel packs candidate coordinates as (x << 18) | y, with 14 bits for y.
    if (width == 0 || height == 0 || width > 16384 || height > 16384) {
        return source;
    }
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    const uint32_t candidate_capacity = static_cast<uint32_t>(std::max<uint64_t>(1, pixels / 4));
    MTL::ComputePipelineState* const args_pso = EnsureCmaa2Pipelines(candidate_capacity);
    if (args_pso == nullptr) {
        return source;
    }
    MTL::RenderPipelineState* apply_pipeline = GetPipeline(format, Filter::Cmaa2Apply);
    if (apply_pipeline == nullptr) {
        return source;
    }

    const uint32_t candidate_bytes = candidate_capacity * static_cast<uint32_t>(sizeof(uint32_t));
    constexpr uint32_t location_bytes = 16u;
    const uint32_t item_bytes = static_cast<uint32_t>(std::max<uint64_t>(1, pixels / 2) * 2 * sizeof(uint32_t));

    if (!cmaa2_output || !cmaa2_edges || !cmaa2_heads || cmaa2_width != width ||
        cmaa2_height != height || cmaa2_format != format) {
        ScopedAutoreleasePool pool;
        const auto keep_tex = [this](Owned<MTL::Texture>& tex) {
            if (tex) {
                scheduler.KeepAlive(tex.get(), tex.get());
                tex = {};
            }
        };
        const auto keep_buf = [this](Owned<MTL::Buffer>& buf) {
            if (buf) {
                scheduler.KeepAlive(buf.get(), buf.get());
                buf = {};
            }
        };
        keep_tex(cmaa2_edges);
        keep_tex(cmaa2_heads);
        keep_tex(cmaa2_output);
        keep_buf(cmaa2_candidates);
        keep_buf(cmaa2_locations);
        keep_buf(cmaa2_items);
        keep_buf(cmaa2_control);
        keep_buf(cmaa2_indirect);

        const auto make_tex = [this](uint32_t w, uint32_t h, MTL::PixelFormat fmt, MTL::TextureUsage usage,
                                     const char* label) -> Owned<MTL::Texture> {
            MTL::TextureDescriptor* desc = MTL::TextureDescriptor::alloc()->init();
            desc->setTextureType(MTL::TextureType2D);
            desc->setPixelFormat(fmt);
            desc->setWidth(w);
            desc->setHeight(h);
            desc->setMipmapLevelCount(1);
            desc->setUsage(usage);
            desc->setStorageMode(MTL::StorageModePrivate);
            Owned<MTL::Texture> tex = Adopt(device.GetDevice()->newTexture(desc));
            desc->release();
            if (tex) {
                tex->setLabel(ToNSString(label));
                device.AddResidentAllocation(tex.get());
            }
            return tex;
        };
        const auto make_buf = [this](uint32_t size, MTL::ResourceOptions opts,
                                     const char* label) -> Owned<MTL::Buffer> {
            Owned<MTL::Buffer> buf = Adopt(device.GetDevice()->newBuffer(size, opts));
            if (buf) {
                buf->setLabel(ToNSString(label));
                device.AddResidentAllocation(buf.get());
            }
            return buf;
        };

        cmaa2_edges = make_tex(Common::DivCeil(width, 2u), height, MTL::PixelFormatR8Uint,
                               MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite,
                               "nxemu CMAA2 edges");
        cmaa2_heads = make_tex(Common::DivCeil(width, 2u), Common::DivCeil(height, 2u), MTL::PixelFormatR32Uint,
                               MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite |
                                   MTL::TextureUsageShaderAtomic,
                               "nxemu CMAA2 heads");
        cmaa2_output = make_tex(width, height, format,
                                MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead,
                                "nxemu CMAA2 output");
        cmaa2_candidates = make_buf(candidate_bytes, MTL::ResourceStorageModePrivate,
                                    "nxemu CMAA2 candidates");
        cmaa2_locations = make_buf(location_bytes, MTL::ResourceStorageModePrivate,
                                   "nxemu CMAA2 locations");
        cmaa2_items = make_buf(item_bytes, MTL::ResourceStorageModePrivate, "nxemu CMAA2 items");
        cmaa2_control = make_buf(64u, MTL::ResourceStorageModeShared, "nxemu CMAA2 control");
        cmaa2_indirect = make_buf(16u, MTL::ResourceStorageModePrivate, "nxemu CMAA2 indirect");
        device.CommitResidency();

        if (!cmaa2_edges || !cmaa2_heads || !cmaa2_output || !cmaa2_candidates ||
            !cmaa2_locations || !cmaa2_items || !cmaa2_control || !cmaa2_indirect) {
            LOG_ERROR(Render_Metal, "Failed to allocate {}x{} CMAA2 intermediates", width, height);
            cmaa2_width = cmaa2_height = 0;
            cmaa2_format = MTL::PixelFormatInvalid;
            return source;
        }
        std::memset(cmaa2_control->contents(), 0, 64u);
        cmaa2_width = width;
        cmaa2_height = height;
        cmaa2_format = format;
        cmaa2_candidate_bytes = candidate_bytes;
        cmaa2_item_bytes = item_bytes;
    }

    MTL::ComputePipelineState* const edges_pso = cmaa2_edges_pipeline.get();
    MTL::ComputePipelineState* const candidates_pso = cmaa2_candidates_pipeline.get();
    MTL::Texture* const edges_tex = cmaa2_edges.get();
    MTL::Texture* const heads_tex = cmaa2_heads.get();
    MTL::Texture* const output_tex = cmaa2_output.get();
    MTL::Buffer* const candidates_buf = cmaa2_candidates.get();
    MTL::Buffer* const locations_buf = cmaa2_locations.get();
    MTL::Buffer* const items_buf = cmaa2_items.get();
    MTL::Buffer* const control_buf = cmaa2_control.get();
    MTL::Buffer* const indirect_buf = cmaa2_indirect.get();
    MTL::SamplerState* const nearest_samp = sampler_nearest.get();
    const std::array<uint32_t, 9> buffer_sizes{
        0u, 0u, cmaa2_candidate_bytes, location_bytes, cmaa2_item_bytes, 0u, 64u, 16u, 0u};
    const uint32_t edge_groups_x = Common::DivCeil(width, 28u);
    const uint32_t edge_groups_y = Common::DivCeil(height, 28u);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([=](CommandContext& context) {
        ComputeEncoder encoder = context.RequestCompute();
        if (encoder == nullptr) {
            return;
        }
        encoder->setBytes(buffer_sizes.data(), sizeof(buffer_sizes), HOST_SHADER_SIZES_INDEX);
        encoder->setBuffer(candidates_buf, 0, 2);
        encoder->setBuffer(locations_buf, 0, 3);
        encoder->setBuffer(items_buf, 0, 4);
        encoder->setBuffer(control_buf, 0, 6);
        encoder->setBuffer(indirect_buf, 0, 7);
        encoder->setTexture(edges_tex, 1);
        encoder->setTexture(heads_tex, 5);
        encoder->setTexture(source, 8);
        encoder->setSamplerState(nearest_samp, 12);

        encoder->setComputePipelineState(edges_pso);
        encoder->dispatchThreadgroups(MTL::Size::Make(edge_groups_x, edge_groups_y, 1),
                                      MTL::Size::Make(16, 16, 1));
        encoder->barrierAfterEncoderStages(MTL::StageDispatch, MTL::StageDispatch);

        encoder->setComputePipelineState(args_pso);
        encoder->dispatchThreadgroups(MTL::Size::Make(2, 1, 1), MTL::Size::Make(1, 1, 1));
        encoder->barrierAfterEncoderStages(MTL::StageDispatch, MTL::StageDispatch);

        encoder->setComputePipelineState(candidates_pso);
        encoder->dispatchThreadgroups(indirect_buf, 0, MTL::Size::Make(128, 1, 1));
    });

    RenderPassState pass{};
    pass.num_color = 1;
    pass.color[0].texture = output_tex;
    pass.color[0].load_action = LoadAction::DontCare;
    pass.color[0].store_action = StoreAction::Store;
    pass.render_area_width = width;
    pass.render_area_height = height;

    scheduler.NotifyRenderPassOpened(pass);
    scheduler.Record([=](CommandContext& context) {
        RenderEncoder encoder = context.RequestRender(pass);
        if (encoder == nullptr) {
            return;
        }
        MTL::Viewport viewport{};
        viewport.width = static_cast<double>(width);
        viewport.height = static_cast<double>(height);
        viewport.znear = 0.0;
        viewport.zfar = 1.0;
        encoder->setViewport(viewport);
        encoder->setRenderPipelineState(apply_pipeline);
        encoder->setCullMode(MTL::CullModeNone);
        encoder->setFragmentBuffer(items_buf, 0, 4);
        encoder->setFragmentBytes(buffer_sizes.data(), sizeof(buffer_sizes),
                                  HOST_SHADER_SIZES_INDEX);
        encoder->setFragmentTexture(heads_tex, 5);
        encoder->setFragmentTexture(source, 8);
        encoder->setFragmentSamplerState(nearest_samp, 12);
        encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger{0}, NS::UInteger{3});
    });

    return output_tex;
}
#endif

MTL::Texture* BlitScreen::MetalFxUpscale(MTL::Texture* source, uint32_t target_width,
                                         uint32_t target_height, float crop_left, float crop_top,
                                         float crop_right, float crop_bottom) {
    if (source == nullptr || target_width == 0 || target_height == 0) {
        return source;
    }
    // We can only express the crop's extent, the scaler takes an input content
    // *size* and not a rectangle, so a crop that doesn't start at the top left
    // would scale the wrong region. The guest's usual case trims padding on the
    // right and bottom, which this does cover.
    if (crop_left != 0.0f || crop_top != 0.0f) {
        return source;
    }

    const uint32_t source_width = static_cast<uint32_t>(source->width());
    const uint32_t source_height = static_cast<uint32_t>(source->height());
    const uint32_t content_width =
        std::max(1u, static_cast<uint32_t>(static_cast<float>(source_width) * crop_right));
    const uint32_t content_height =
        std::max(1u, static_cast<uint32_t>(static_cast<float>(source_height) * crop_bottom));

    // Nothing to reconstruct when the frame isn't actually being enlarged, and
    // MetalFX is a spatial *upscaler*. Handing it a downscale is wasteful and
    // worse than a plain filtered blit.
    if (content_width >= target_width && content_height >= target_height) {
        return source;
    }

    const MTL::PixelFormat source_format = source->pixelFormat();
    // The content size is part of the key and not just per-frame state. The
    // scaler keeps upscaling the region it was first encoded with, so a
    // docked/handheld switch, which narrows the crop instead of resizing the
    // guest's buffer, would come out magnified and cropped at the window edges.
    const bool needs_rebuild =
        !metalfx_scaler_mtl4 || metalfx_input_width != source_width ||
        metalfx_input_height != source_height || metalfx_output_width != target_width ||
        metalfx_output_height != target_height || metalfx_input_format != source_format ||
        metalfx_content_width != content_width || metalfx_content_height != content_height;

    if (needs_rebuild) {
        ScopedAutoreleasePool pool;
        // Metal 4 command buffers don't retain the resources their commands
        // touch, so dropping the last reference to a texture an already-recorded
        // frame still samples frees it out from under the worker. See KeepAlive.
        if (metalfx_output) {
            scheduler.KeepAlive(metalfx_output.get(), metalfx_output.get());
        }
        metalfx_scaler_mtl4.reset();
        metalfx_output.reset();

        if (!MTLFX::SpatialScalerDescriptor::supportsDevice(device.GetDevice())) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                LOG_WARNING(Render_Metal, "MetalFX is unavailable on this device");
            }
            return source;
        }

        MTLFX::SpatialScalerDescriptor* descriptor =
            MTLFX::SpatialScalerDescriptor::alloc()->init();
        descriptor->setColorTextureFormat(source_format);
        descriptor->setOutputTextureFormat(source_format);
        descriptor->setInputWidth(source_width);
        descriptor->setInputHeight(source_height);
        descriptor->setOutputWidth(target_width);
        descriptor->setOutputHeight(target_height);
        // Perceptual, the guest's framebuffer holds display-referred values and
        // not linear light. Tell MetalFX otherwise and it reconstructs against
        // the wrong transfer curve, which shows up as haloing on high contrast.
        descriptor->setColorProcessingMode(
            MTLFX::SpatialScalerColorProcessingModePerceptual);

        metalfx_scaler_mtl4 =
            Adopt(descriptor->newSpatialScaler(device.GetDevice(),
                                               device.GetMTL4UtilityCompiler()));
        descriptor->release();

        if (!metalfx_scaler_mtl4) {
            LOG_ERROR(Render_Metal, "Failed to create the MetalFX spatial scaler");
            return source;
        }

        MTL::TextureDescriptor* output_descriptor = MTL::TextureDescriptor::alloc()->init();
        output_descriptor->setTextureType(MTL::TextureType2D);
        output_descriptor->setPixelFormat(source_format);
        output_descriptor->setWidth(target_width);
        output_descriptor->setHeight(target_height);
        output_descriptor->setMipmapLevelCount(1);
        // MetalFX writes it, the present pass samples it.
        output_descriptor->setUsage(MTL::TextureUsageRenderTarget |
                                    MTL::TextureUsageShaderRead |
                                    MTL::TextureUsageShaderWrite);
        output_descriptor->setStorageMode(MTL::StorageModePrivate);
        metalfx_output = Adopt(device.GetDevice()->newTexture(output_descriptor));
        output_descriptor->release();
        if (!metalfx_output) {
            LOG_ERROR(Render_Metal, "Failed to allocate the {}x{} MetalFX target", target_width,
                      target_height);
            metalfx_scaler_mtl4.reset();
            return source;
        }
        metalfx_output->setLabel(MTLSTR("nxemu MetalFX output"));
        device.AddResidentAllocation(metalfx_output.get());
        // Committed right away. Additions don't take effect until commit(), and
        // MetalFX encodes straight into the command buffer so nothing guarantees
        // a Flush before the GPU first reads this texture. A non-resident read is
        // unmapped memory with no validation error.
        device.CommitResidency();

        metalfx_input_width = source_width;
        metalfx_input_height = source_height;
        metalfx_output_width = target_width;
        metalfx_output_height = target_height;
        metalfx_input_format = source_format;
        metalfx_content_width = content_width;
        metalfx_content_height = content_height;
        LOG_INFO(Render_Metal, "MetalFX spatial: {}x{} (content {}x{}) -> {}x{}", source_width,
                 source_height, content_width, content_height, target_width, target_height);
    }

    // MetalFX encodes into the command buffer directly and not into an encoder,
    // so close every open encoder first.
    // RequestOutsideRenderPassOperationContext doesn't close compute or copy.
    scheduler.RequestCloseEncoders();

    MTL4FX::SpatialScaler* const scaler = metalfx_scaler_mtl4.get();
    MTL::Texture* const output = metalfx_output.get();
    scheduler.Record([scaler, source, output, content_width,
                      content_height](CommandContext& context) {
        scaler->setColorTexture(source);
        scaler->setOutputTexture(output);
        scaler->setInputContentWidth(content_width);
        scaler->setInputContentHeight(content_height);
        if (MTL4::CommandBuffer* const buffer = context.MTL4CommandBuffer()) {
            scaler->encodeToCommandBuffer(buffer);
        }
    });

    return output;
}

MTL::Texture* BlitScreen::PrepareTarget(Owned<MTL::Texture>& target, uint32_t width,
                                        uint32_t height, MTL::PixelFormat format,
                                        const char* label) {
    if (target && target->width() == width && target->height() == height &&
        target->pixelFormat() == format) {
        return target.get();
    }
    ScopedAutoreleasePool pool;
    MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
    descriptor->setTextureType(MTL::TextureType2D);
    descriptor->setPixelFormat(format);
    descriptor->setWidth(width);
    descriptor->setHeight(height);
    descriptor->setMipmapLevelCount(1);
    descriptor->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
    descriptor->setStorageMode(MTL::StorageModePrivate);
    // Has to outlive the recorded frames that may still sample it, see
    // Scheduler::KeepAlive.
    if (target) {
        scheduler.KeepAlive(target.get(), target.get());
    }
    target = Adopt(device.GetDevice()->newTexture(descriptor));
    descriptor->release();
    if (!target) {
        static std::atomic<uint32_t> reported{0};
        if (reported++ < 4) {
            LOG_ERROR(Render_Metal, "Failed to allocate the {}x{} target '{}'", width, height,
                      label);
        }
        return nullptr;
    }
    target->setLabel(ToNSString(label));
    device.AddResidentAllocation(target.get());
    device.CommitResidency();
    return target.get();
}

void BlitScreen::RecordFilter(const RenderPassState& pass, MTL::RenderPipelineState* pipeline,
                              MTL::Texture* source, MTL::SamplerState* sampler,
                              const VideoCore::PresentPushConstants& constants) {
    // Opened inside the recorded command and not before it. RequestRenderPass
    // and Record each take and release chunk_mutex separately, so anything
    // recording in between can end the encoder and drop this draw. Requesting on
    // the worker makes opening and drawing one step, at the cost of telling the
    // recording-side mirror by hand.
    scheduler.NotifyRenderPassOpened(pass);
    scheduler.Record([pass, pipeline, source, sampler, constants](CommandContext& context) {
        RenderEncoder encoder = context.RequestRender(pass);
        if (encoder == nullptr) {
            static std::atomic<uint32_t> reported{0};
            if (reported++ < 4) {
                LOG_ERROR(Render_Metal, "Present draw dropped: no render encoder");
            }
            return;
        }
        MTL::Viewport viewport{};
        viewport.width = static_cast<double>(pass.render_area_width);
        viewport.height = static_cast<double>(pass.render_area_height);
        viewport.znear = 0.0;
        viewport.zfar = 1.0;
        encoder->setViewport(viewport);
        encoder->setRenderPipelineState(pipeline);
        encoder->setCullMode(MTL::CullModeNone);
        encoder->setVertexBytes(&constants, sizeof(constants), PUSH_CONSTANTS_INDEX);
        encoder->setFragmentBytes(&constants, sizeof(constants), PUSH_CONSTANTS_INDEX);
        encoder->setFragmentTexture(source, 0);
        encoder->setFragmentSamplerState(sampler, 0);
        encoder->drawPrimitives(MTL::PrimitiveTypeTriangleStrip, NS::UInteger{0},
                                NS::UInteger{4});
    });
}

MTL::Texture* BlitScreen::Resample(Owned<MTL::Texture>& target, const char* label, Filter filter,
                                   MTL::Texture* source, uint32_t width, uint32_t height,
                                   const Common::Rectangle<float>& crop,
                                   VideoCore::PresentPushConstants constants) {
    // Two more bits than the 8-bit guest image, for half the bandwidth of RGBA16Float.
    constexpr MTL::PixelFormat FORMAT = MTL::PixelFormatRGB10A2Unorm;
    MTL::RenderPipelineState* const pipeline = GetPipeline(FORMAT, filter);
    if (pipeline == nullptr || !PrepareTarget(target, width, height, FORMAT, label)) {
        return nullptr;
    }
    RenderPassState pass{};
    pass.num_color = 1;
    pass.color[0].texture = target.get();
    pass.color[0].load_action = LoadAction::DontCare;
    pass.color[0].store_action = StoreAction::Store;
    pass.render_area_width = width;
    pass.render_area_height = height;

    VideoCore::SetPresentRect(constants, width, height, {0, 0, width, height}, crop);
    RecordFilter(pass, pipeline, source, sampler_linear.get(), constants);
    return target.get();
}

MTL::Texture* BlitScreen::FxaaAntiAlias(MTL::Texture* source) {
    if (source == nullptr) {
        return source;
    }

    const uint32_t width = static_cast<uint32_t>(source->width());
    const uint32_t height = static_cast<uint32_t>(source->height());
    const MTL::PixelFormat format = source->pixelFormat();
    if (width == 0 || height == 0) {
        return source;
    }

    // The source's own format, so the present pass after it doesn't need to know whether AA
    // ran. A failure is not worth a frame, present the source unfiltered.
    MTL::RenderPipelineState* const pipeline = GetPipeline(format, Filter::Fxaa);
    if (pipeline == nullptr ||
        !PrepareTarget(fxaa_texture, width, height, format, "nxemu FXAA")) {
        return source;
    }

    RenderPassState pass{};
    pass.num_color = 1;
    pass.color[0].texture = fxaa_texture.get();
    // Every pixel is written, so loading the previous frame is wasted bandwidth
    // on exactly the hardware that charges most for it.
    pass.color[0].load_action = LoadAction::DontCare;
    pass.color[0].store_action = StoreAction::Store;
    pass.render_area_width = width;
    pass.render_area_height = height;

    MTL::SamplerState* sampler = sampler_linear.get();
    MTL::Texture* const result = fxaa_texture.get();

    // Opened on the worker instead of through Scheduler::RequestRenderPass, so
    // the recording-side mirror has to be told or every later request to end the
    // pass records nothing.
    scheduler.NotifyRenderPassOpened(pass);
    scheduler.Record([pipeline, source, sampler, width, height, pass](CommandContext& context) {
        RenderEncoder encoder = context.RequestRender(pass);
        if (encoder == nullptr) {
            return;
        }

        MTL::Viewport viewport{};
        viewport.originX = 0.0;
        viewport.originY = 0.0;
        viewport.width = static_cast<double>(width);
        viewport.height = static_cast<double>(height);
        viewport.znear = 0.0;
        viewport.zfar = 1.0;
        encoder->setViewport(viewport);

        encoder->setRenderPipelineState(pipeline);
        encoder->setCullMode(MTL::CullModeNone);
        encoder->setVertexTexture(source, 0);
        encoder->setFragmentTexture(source, 1);
        encoder->setFragmentSamplerState(sampler, 1);

        encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger{0}, NS::UInteger{3});
    });

    return result;
}

void BlitScreen::Draw(MTL::Texture* source, MTL::Texture* target, uint32_t target_width,
                      uint32_t target_height, float crop_left, float crop_top, float crop_right,
                      float crop_bottom, Tegra::BlendMode blending, bool is_base_layer,
                      const Common::Rectangle<uint32_t>& screen, bool apply_post_processing) {
    if (source == nullptr || target == nullptr) {
        return;
    }

    // The frame goes at the layout's screen rectangle, which isn't the whole
    // drawable whenever the window's aspect ratio differs from the guest's.
    // Only trusted when it describes a rectangle inside this drawable.
    const bool screen_usable =
        screen.GetWidth() != 0 && screen.GetHeight() != 0 &&
        static_cast<uint64_t>(screen.left) + screen.GetWidth() <= target_width &&
        static_cast<uint64_t>(screen.top) + screen.GetHeight() <= target_height;
    const uint32_t draw_width = screen_usable ? screen.GetWidth() : target_width;
    const uint32_t draw_height = screen_usable ? screen.GetHeight() : target_height;

    const bool run_post = is_base_layer && apply_post_processing;
    const ScalingFilter requested_filter = GetScalingFilter();
    const Common::Rectangle<float> crop_rect{crop_left, crop_top, crop_right, crop_bottom};
    const PresentScaleSelection resolved_scale =
        run_post ? ResolvePresentScale(requested_filter, GetDownscalingFilter() != 0,
                                       static_cast<uint32_t>(source->width()),
                                       static_cast<uint32_t>(source->height()), crop_rect, draw_width,
                                       draw_height)
                 : PresentScaleSelection{ScalingFilter::Bilinear, PresentScaleMode::Native};
    const ScalingFilter setting = resolved_scale.filter;

    // The scaling and anti-aliasing chain runs for the base layer only. Its
    // intermediates are single instances sized to whatever last went through
    // them, so two differently shaped layers would reallocate them every frame.
    // Overlay layers and applet captures use a plain bilinear blit.
    Filter filter = Filter::Standard;
    Common::Rectangle<float> crop = crop_rect;
    // Constants of @p for_filter reading what is currently the source.
    const auto constants_of = [&](Filter for_filter) {
        const uint32_t width = static_cast<uint32_t>(source->width());
        const uint32_t height = static_cast<uint32_t>(source->height());
        const SharpeningStrength cas =
            SharpeningStrength::FromPercent(videoSettings.cas_sharpening_slider);
        VideoCore::PresentPushConstants constants{};
        switch (for_filter) {
        case Filter::Area:
            VideoCore::SetAreaConstants(constants, width, height, crop, draw_width, draw_height);
            break;
        case Filter::CasCatmullRom:
            VideoCore::SetCasConstants(constants, cas);
            [[fallthrough]];
        case Filter::CatmullRom:
            VideoCore::SetCatmullRomConstants(constants, setting, width, height, crop, draw_width,
                                              draw_height);
            break;
        case Filter::Cas:
            VideoCore::SetCasConstants(constants, cas);
            break;
        case Filter::FsrEasu:
            VideoCore::SetEasuConstants(constants, width, height, crop, draw_width, draw_height);
            break;
        case Filter::FsrRcas:
            VideoCore::SetRcasConstants(
                constants, SharpeningStrength::FromLegacyRcas(videoSettings.fsr_sharpening_slider));
            break;
        default:
            break;
        }
        return constants;
    };
    // Resamples to the output size first, for a sharpening filter that works on output pixels.
    const auto resample = [&](Owned<MTL::Texture>& to, const char* label, Filter with) {
        MTL::Texture* const resampled = Resample(to, label, with, source, draw_width, draw_height,
                                                 crop, constants_of(with));
        if (resampled == nullptr) {
            return false;
        }
        source = resampled;
        crop = {0.0f, 0.0f, 1.0f, 1.0f};
        return true;
    };

    if (run_post) {
        // Before scaling and at source resolution, that's where an edge filter
        // still has the geometry it's trying to reconstruct.
        const AntiAliasing aa = GetAntiAliasing();
#ifdef NXEMU_ENABLE_INTEL_CMAA2
        if (aa == AntiAliasing::Cmaa2Intel) {
            MTL::Texture* const cmaa2_out = Cmaa2AntiAlias(source);
            // Fall back to FXAA if CMAA2 fails (matching Vulkan's Layer::ConfigureAntiAliasing).
            source = cmaa2_out != source ? cmaa2_out : FxaaAntiAlias(source);
        } else
#endif
        if (aa == AntiAliasing::Fxaa) {
            source = FxaaAntiAlias(source);
        } else if (aa == AntiAliasing::Smaa || aa == AntiAliasing::SmaaHigh) {
            source = SmaaAntiAlias(source, aa == AntiAliasing::Smaa);
        }
        const PresentSharpening sharpening =
            GetPresentSharpening(videoSettings.scaling_filter, videoSettings.cas_sharpening_slider,
                                 videoSettings.fsr_sharpening_slider);
        filter = FilterOf(ResolvePresentFilter(resolved_scale, sharpening));
        if (resolved_scale.mode == PresentScaleMode::Upscale) {
            if (filter == Filter::FsrRcas &&
                !resample(fsr_texture, "nxemu FSR EASU", Filter::FsrEasu)) {
                filter = Filter::Standard;
            }
        } else if (NeedsPresentDownscalePass(resolved_scale, sharpening,
                                             static_cast<uint32_t>(source->width()),
                                             static_cast<uint32_t>(source->height()), crop) &&
                   !resample(downscale_texture, "nxemu downscale", FilterOf(setting))) {
            filter = FilterOf(setting);
        }
    }

    // MetalFx is a scaling filter like any other and not a separate toggle, so
    // there's no precedence rule between it and Fsr. When MetalFX declines (not
    // actually upscaling, a crop it can't express, unsupported hardware) it
    // returns the source and we fall back to a bilinear blit.
    // NxEmu has no MetalFX filter choice yet.
    if (false) {
        MTL::Texture* const scaled = MetalFxUpscale(source, draw_width, draw_height,
                                                    crop_left, crop_top, crop_right, crop_bottom);
        if (scaled != source) {
            source = scaled;
            crop = {0.0f, 0.0f, 1.0f, 1.0f};
        }
        // Already at display resolution either way. After a successful upscale
        // there's nothing left to resample, and after a declined one there's no
        // MetalFX pass to run.
        filter = Filter::Standard;
    }

    MTL::RenderPipelineState* pipeline = GetPipeline(target->pixelFormat(), filter, blending);
    if (pipeline == nullptr && filter != Filter::Standard) {
        // A filter that won't compile must not cost us the frame.
        filter = Filter::Standard;
        pipeline = GetPipeline(target->pixelFormat(), filter, blending);
    }
    if (pipeline == nullptr) {
        return;
    }

    const bool nearest =
        setting == ScalingFilter::NearestNeighbor || setting == ScalingFilter::CasNearest;

    RenderPassState pass{};
    pass.num_color = 1;
    pass.color[0].texture = target;
    const Common::Rectangle<uint32_t> place =
        screen_usable ? screen : Common::Rectangle<uint32_t>{0, 0, target_width, target_height};
    const bool letterboxed = place.GetWidth() != target_width ||
                             place.GetHeight() != target_height || place.left != 0 ||
                             place.top != 0;
    if (is_base_layer) {
        // Cleared whenever the base layer is letterboxed OR blends. DontCare
        // leaves the drawable holding a recycled two-or-three-frame-old image,
        // which shows in the bars and ghosts on a blending base layer. Opaque
        // and full-screen stays DontCare, every pixel is overwritten and
        // skipping the clear skips a tile initialisation.
        const bool blends = blending != Tegra::BlendMode::Opaque;
        pass.color[0].load_action =
            (letterboxed || blends) ? LoadAction::Clear : LoadAction::DontCare;
        pass.color[0].clear_color = {
            static_cast<double>(videoSettings.bg_red) / 255.0,
            static_cast<double>(videoSettings.bg_green) / 255.0,
            static_cast<double>(videoSettings.bg_blue) / 255.0, 1.0};
    } else {
        pass.color[0].load_action = LoadAction::Load;
    }
    pass.color[0].store_action = StoreAction::Store;
    pass.render_area_width = target_width;
    pass.render_area_height = target_height;

    VideoCore::PresentPushConstants constants = constants_of(filter);
    VideoCore::SetPresentRect(constants, target_width, target_height, place, crop);
    RecordFilter(pass, pipeline, source, nearest ? sampler_nearest.get() : sampler_linear.get(),
                 constants);
}

} // namespace Metal
