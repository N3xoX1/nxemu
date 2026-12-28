// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "nxemu-core/video/fsr_sharpness.h"
#include "nxemu-module-spec/video.h"
#include "yuzu_video_core/present.h"

enum class PresentSharpening
{
    None,
    Cas,
    Rcas
};

// EASU-only explicitly disables RCAS. FSR uses its own strength rather than
// stacking CAS on top. Other filters share the independent CAS control.
constexpr PresentSharpening GetPresentSharpening(ScalingFilter requested, int cas, int fsr)
{
    if (requested == ScalingFilter::AutoQuality) requested = ScalingFilter::Fsr;
    if (requested == ScalingFilter::FsrEasu) return PresentSharpening::None;
    if (requested == ScalingFilter::Fsr)
    {
        return SharpeningStrength::FromLegacyRcas(fsr).IsOff() ? PresentSharpening::None
                                                              : PresentSharpening::Rcas;
    }
    return SharpeningStrength::FromPercent(cas).IsOff() ? PresentSharpening::None : PresentSharpening::Cas;
}

// A frame that is not upscaled is sharpened by the pass that draws it.
constexpr ScalingFilter ResolvePresentFilter(const PresentScaleSelection & selection, PresentSharpening sharpening)
{
    if (selection.mode == PresentScaleMode::Upscale || sharpening == PresentSharpening::None) return selection.filter;
    return sharpening == PresentSharpening::Cas ? ScalingFilter::CasBilinear : ScalingFilter::Fsr;
}

// Whether that pass must read the frame already reduced to the output size, never the original
// high-resolution texels. Bilinear+CAS already reconstructs its output-pixel cross in one pass.
// Area is evaluated once per output pixel; RCAS needs texelFetch on an actual output-sized image,
// so it also needs a copy when a 1:1 crop is not texel-aligned.
static inline bool NeedsPresentDownscalePass(const PresentScaleSelection & selection, PresentSharpening sharpening,
                                             uint32_t width, uint32_t height, const Common::Rectangle<float> & crop)
{
    if (selection.mode == PresentScaleMode::Native)
    {
        return sharpening == PresentSharpening::Rcas && !IsPresentCropTexelAligned(width, height, crop);
    }
    return selection.mode == PresentScaleMode::Downscale && sharpening != PresentSharpening::None &&
           (selection.filter == ScalingFilter::Area || sharpening == PresentSharpening::Rcas);
}
