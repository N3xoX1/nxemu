// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/texture_cache/sampler_info.h"

namespace VideoCommon {

SamplerInfo::SamplerInfo(const Tegra::Texture::TSCEntry& descriptor) noexcept
    : wrap_u{descriptor.wrap_u}, wrap_v{descriptor.wrap_v}, wrap_p{descriptor.wrap_p},
      mag_filter{descriptor.mag_filter}, min_filter{descriptor.min_filter},
      mipmap_filter{descriptor.mipmap_filter}, reduction_filter{descriptor.reduction_filter},
      depth_compare_func{descriptor.depth_compare_func},
      depth_compare_enabled{descriptor.depth_compare_enabled != 0}, lod_bias{descriptor.LodBias()},
      border_color{descriptor.BorderColor()},
      guest_anisotropy{std::uint32_t{1} << descriptor.max_anisotropy},
      max_anisotropy{descriptor.MaxAnisotropy()} {
    if (IsMipmapped()) {
        min_lod = descriptor.MinLod();
        max_lod = descriptor.MaxLod();
    }
}

} // namespace VideoCommon
