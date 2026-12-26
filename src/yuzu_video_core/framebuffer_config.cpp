// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_common/assert_format.h"
#include "yuzu_video_core/framebuffer_config.h"

namespace Tegra {

Common::Rectangle<float> NormalizeCrop(const FramebufferConfig& framebuffer, uint32_t texture_width,
                                     uint32_t texture_height) {
    float left, top, right, bottom;

    if (!framebuffer.crop_rect.IsEmpty()) {
        // If crop rectangle is not empty, apply properties from rectangle.
        left = static_cast<float>(framebuffer.crop_rect.left);
        top = static_cast<float>(framebuffer.crop_rect.top);
        right = static_cast<float>(framebuffer.crop_rect.right);
        bottom = static_cast<float>(framebuffer.crop_rect.bottom);
    } else {
        // Otherwise, fall back to framebuffer dimensions.
        left = 0;
        top = 0;
        right = static_cast<float>(framebuffer.width);
        bottom = static_cast<float>(framebuffer.height);
    }

    // Apply transformation flags.
    Service::android::BufferTransformFlags framebuffer_transform_flags = framebuffer.transform_flags;

    if (True(framebuffer_transform_flags & Service::android::BufferTransformFlags::FlipH)) {
        // Switch left and right.
        std::swap(left, right);
    }
    if (True(framebuffer_transform_flags & Service::android::BufferTransformFlags::FlipV)) {
        // Switch top and bottom.
        std::swap(top, bottom);
    }

    framebuffer_transform_flags &= ~Service::android::BufferTransformFlags::FlipH;
    framebuffer_transform_flags &= ~Service::android::BufferTransformFlags::FlipV;
    if (True(framebuffer_transform_flags)) {
        UNIMPLEMENTED_MSG("Unsupported framebuffer_transform_flags={}",
                          static_cast<uint32_t>(framebuffer_transform_flags));
    }

    // Normalize coordinate space.
    left /= static_cast<float>(texture_width);
    top /= static_cast<float>(texture_height);
    right /= static_cast<float>(texture_width);
    bottom /= static_cast<float>(texture_height);

    return Common::Rectangle<float>(left, top, right, bottom);
}

} // namespace Tegra
