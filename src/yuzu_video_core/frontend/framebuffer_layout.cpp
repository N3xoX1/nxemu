// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>

#include "frontend/framebuffer_layout.h"
#include "nxemu-os/os_settings_identifiers.h"
#include "video_settings.h"
#include "common/asserts.h"
#include <nxemu-module-spec/operating_system.h>

extern IModuleSettings * g_settings;

namespace Layout
{

// Finds the largest size subrectangle contained in window area that is confined to the aspect ratio
template <class T>
static Common::Rectangle<T> MaxRectangle(Common::Rectangle<T> window_area, float screen_aspect_ratio)
{
    const float scale = std::min(static_cast<float>(window_area.GetWidth()), static_cast<float>(window_area.GetHeight()) / screen_aspect_ratio);
    return Common::Rectangle<T>{0, 0, static_cast<T>(std::round(scale)), static_cast<T>(std::round(scale * screen_aspect_ratio))};
}

FramebufferLayout DefaultFrameLayout(uint32_t width, uint32_t height)
{
    ASSERT(width > 0);
    ASSERT(height > 0);
    // The drawing code needs at least somewhat valid values for both screens
    // so just calculate them both even if the other isn't showing.
    FramebufferLayout res{
        .width = width,
        .height = height,
        .screen = {},
        .is_srgb = false,
    };

    const float window_aspect_ratio = static_cast<float>(height) / static_cast<float>(width);
    const float emulation_aspect_ratio = EmulationAspectRatio(static_cast<AspectRatio>(videoSettings.aspect_ratio), window_aspect_ratio);

    const Common::Rectangle<uint32_t> screen_window_area{0, 0, width, height};
    Common::Rectangle<uint32_t> screen = MaxRectangle(screen_window_area, emulation_aspect_ratio);

    if (window_aspect_ratio < emulation_aspect_ratio)
    {
        screen = screen.TranslateX((screen_window_area.GetWidth() - screen.GetWidth()) / 2);
    }
    else
    {
        screen = screen.TranslateY((height - screen.GetHeight()) / 2);
    }

    res.screen = screen;
    return res;
}

FramebufferLayout FrameLayoutFromResolutionScale(float res_scale)
{
    const bool is_docked = g_settings->GetInt(NXOsSetting::GameDockedMode) == static_cast<int32_t>(DockedMode::Docked);
    const uint32_t screen_width = is_docked ? ScreenDocked::Width : ScreenUndocked::Width;
    const uint32_t screen_height = is_docked ? ScreenDocked::Height : ScreenUndocked::Height;

    const uint32_t width = static_cast<uint32_t>(static_cast<float>(screen_width) * res_scale);
    const uint32_t height = static_cast<uint32_t>(static_cast<float>(screen_height) * res_scale);

    return DefaultFrameLayout(width, height);
}

float EmulationAspectRatio(AspectRatio aspect, float window_aspect_ratio)
{
    switch (aspect)
    {
    case AspectRatio::R16_9:
        return static_cast<float>(ScreenUndocked::Height) / ScreenUndocked::Width;
    case AspectRatio::R4_3:
        return 3.0f / 4.0f;
    case AspectRatio::R21_9:
        return 9.0f / 21.0f;
    case AspectRatio::R16_10:
        return 10.0f / 16.0f;
    case AspectRatio::Stretch:
        return window_aspect_ratio;
    default:
        return static_cast<float>(ScreenUndocked::Height) / ScreenUndocked::Width;
    }
}

} // namespace Layout
