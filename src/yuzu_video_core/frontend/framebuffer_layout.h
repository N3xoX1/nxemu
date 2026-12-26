// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include "common/math_util.h"
#include "video_settings.h"
#include <nxemu-module-spec/video.h>

namespace Layout {

namespace MinimumSize {
constexpr uint32_t Width = 640;
constexpr uint32_t Height = 360;
} // namespace MinimumSize

namespace ScreenUndocked {
constexpr uint32_t Width = 1280;
constexpr uint32_t Height = 720;
} // namespace ScreenUndocked

namespace ScreenDocked {
constexpr uint32_t Width = 1920;
constexpr uint32_t Height = 1080;
} // namespace ScreenDocked

/// Describes the layout of the window framebuffer
struct FramebufferLayout {
    uint32_t width{ScreenUndocked::Width};
    uint32_t height{ScreenUndocked::Height};
    Common::Rectangle<uint32_t> screen;
    bool is_srgb{};
};

/**
 * Factory method for constructing a default FramebufferLayout
 * @param width Window framebuffer width in pixels
 * @param height Window framebuffer height in pixels
 * @return Newly created FramebufferLayout object with default screen regions initialized
 */
FramebufferLayout DefaultFrameLayout(uint32_t width, uint32_t height);

/**
 * Convenience method to get frame layout by resolution scale
 * @param res_scale resolution scale factor
 */
FramebufferLayout FrameLayoutFromResolutionScale(float res_scale);

/**
 * Convenience method to determine emulation aspect ratio
 * @param aspect Represents the index of aspect ratio stored in videoSettings.aspect_ratio
 * @param window_aspect_ratio Current window aspect ratio
 * @return Emulation render window aspect ratio
 */
float EmulationAspectRatio(AspectRatio aspect, float window_aspect_ratio);

} // namespace Layout
