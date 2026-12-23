// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include <vulkan/vulkan_core.h>

namespace Vulkan {

/// The view formats of a mutable swapchain: its image format first, then the format with the same
/// channel order and the other encoding (UNORM or sRGB). The second one is VK_FORMAT_UNDEFINED
/// when the image format has no such twin, and the swapchain must then not be mutable.
constexpr std::array<VkFormat, 2> SwapchainViewFormats(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
        return {format, VK_FORMAT_R8G8B8A8_SRGB};
    case VK_FORMAT_R8G8B8A8_SRGB:
        return {format, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_B8G8R8A8_UNORM:
        return {format, VK_FORMAT_B8G8R8A8_SRGB};
    case VK_FORMAT_B8G8R8A8_SRGB:
        return {format, VK_FORMAT_B8G8R8A8_UNORM};
    default:
        return {format, VK_FORMAT_UNDEFINED};
    }
}

/// The format the presenter writes the swapchain images with: the UNORM format of the image's
/// channel order (frames are already gamma encoded), or the image format itself when it has no
/// UNORM twin. Frames are copied to the swapchain image when it can't be blitted to, so the
/// channel order has to match the image's.
constexpr VkFormat SwapchainImageViewFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return VK_FORMAT_B8G8R8A8_UNORM;
    default:
        return format;
    }
}

} // namespace Vulkan
