// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/texture_cache/image_base.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace Settings {
struct ResolutionScalingInfo;
}

namespace VideoCommon {

using ReinterpretCopies = boost::container::small_vector<ImageCopy, 16>;

/// Copies between formats whose texels differ in size, for a runtime that goes through a buffer.
/// They count destination texels, the X offset in the source too, and stay inside both images.
/// Copies that cannot be done are left out.
[[nodiscard]] ReinterpretCopies MakeReinterpretCopies(
    const ImageBase& dst, const ImageBase& src, std::span<const ImageCopy> copies,
    const Settings::ResolutionScalingInfo& resolution);

/// The same with the sizes the images have on the host
[[nodiscard]] ReinterpretCopies MakeReinterpretCopies(const ImageInfo& dst, Extent3D dst_size,
                                                      const ImageInfo& src, Extent3D src_size,
                                                      std::span<const ImageCopy> copies);

} // namespace VideoCommon
