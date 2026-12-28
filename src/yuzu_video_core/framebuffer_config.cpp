// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/framebuffer_config.h"
#include "module_common/assert_format.h"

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

    // Apply the flips. The rotation comes after them, in ScreenTexCoords.
    if (True(framebuffer.transform_flags & Service::android::BufferTransformFlags::FlipH)) {
        // Switch left and right.
        std::swap(left, right);
    }
    if (True(framebuffer.transform_flags & Service::android::BufferTransformFlags::FlipV)) {
        // Switch top and bottom.
        std::swap(top, bottom);
    }

    // Normalize coordinate space.
    left /= static_cast<float>(texture_width);
    top /= static_cast<float>(texture_height);
    right /= static_cast<float>(texture_width);
    bottom /= static_cast<float>(texture_height);

    return Common::Rectangle<float>(left, top, right, bottom);
}

std::array<std::array<float, 2>, 4> ScreenTexCoords(
    const Common::Rectangle<float>& crop, Service::android::BufferTransformFlags transform_flags) {
    if (True(transform_flags & Service::android::BufferTransformFlags::Rotate90)) {
        // Clockwise: the bottom left of the image goes to the top left of the screen
        return {{{crop.left, crop.bottom},
                 {crop.left, crop.top},
                 {crop.right, crop.bottom},
                 {crop.right, crop.top}}};
    }
    return {{{crop.left, crop.top},
             {crop.right, crop.top},
             {crop.left, crop.bottom},
             {crop.right, crop.bottom}}};
}

} // namespace Tegra
