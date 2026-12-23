// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>

#include "yuzu_common/logging/log.h"
#include "frontend/emu_window.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_surface.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

vk::SurfaceKHR CreateSurface(
    const vk::Instance& instance,
    [[maybe_unused]] const Core::Frontend::EmuWindow::WindowSystemInfo& window_info) {
    [[maybe_unused]] const vk::InstanceDispatch& dld = instance.Dispatch();
    VkSurfaceKHR unsafe_surface = nullptr;

#ifdef _WIN32
    if (window_info.type == Core::Frontend::WindowSystemType::Windows) {
        const HWND hWnd = static_cast<HWND>(window_info.render_surface);
        const VkWin32SurfaceCreateInfoKHR win32_ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                                                   nullptr, 0, nullptr, hWnd};
        const PFN_vkCreateWin32SurfaceKHR vkCreateWin32SurfaceKHR = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
            dld.vkGetInstanceProcAddr(*instance, "vkCreateWin32SurfaceKHR"));
        const VkResult result = !vkCreateWin32SurfaceKHR
                                    ? VK_ERROR_INITIALIZATION_FAILED
                                    : vkCreateWin32SurfaceKHR(*instance, &win32_ci, nullptr, &unsafe_surface);
        if (result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Win32 surface: {}", string_VkResult(result));
            throw vk::Exception(result);
        }
    }
#elif defined(__APPLE__)
    if (window_info.type == Core::Frontend::WindowSystemType::Cocoa) {
        if (window_info.render_surface == nullptr) {
            LOG_ERROR(Render_Vulkan, "No CAMetalLayer available for the render window");
            throw vk::Exception(VK_ERROR_INITIALIZATION_FAILED);
        }
        const VkMetalSurfaceCreateInfoEXT macos_ci = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pNext = nullptr,
            .flags = 0,
            .pLayer = static_cast<const CAMetalLayer*>(window_info.render_surface),
        };
        const PFN_vkCreateMetalSurfaceEXT vkCreateMetalSurfaceEXT = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(
            dld.vkGetInstanceProcAddr(*instance, "vkCreateMetalSurfaceEXT"));
        const VkResult result = !vkCreateMetalSurfaceEXT
                                    ? VK_ERROR_INITIALIZATION_FAILED
                                    : vkCreateMetalSurfaceEXT(*instance, &macos_ci, nullptr, &unsafe_surface);
        if (result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Metal surface: {}", string_VkResult(result));
            throw vk::Exception(result);
        }
    }
#elif defined(__ANDROID__)
    if (window_info.type == Core::Frontend::WindowSystemType::Android) {
        const VkAndroidSurfaceCreateInfoKHR android_ci{
            VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0,
            reinterpret_cast<ANativeWindow*>(window_info.render_surface)};
        const PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
            dld.vkGetInstanceProcAddr(*instance, "vkCreateAndroidSurfaceKHR"));
        const VkResult result = !vkCreateAndroidSurfaceKHR
                                    ? VK_ERROR_INITIALIZATION_FAILED
                                    : vkCreateAndroidSurfaceKHR(*instance, &android_ci, nullptr, &unsafe_surface);
        if (result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Android surface: {}", string_VkResult(result));
            throw vk::Exception(result);
        }
    }
#else
    if (window_info.type == Core::Frontend::WindowSystemType::Wayland) {
        const VkWaylandSurfaceCreateInfoKHR wayland_ci{
            VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, nullptr, 0,
            static_cast<wl_display*>(window_info.display_connection),
            static_cast<wl_surface*>(window_info.render_surface)};
        const PFN_vkCreateWaylandSurfaceKHR vkCreateWaylandSurfaceKHR = reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(
            dld.vkGetInstanceProcAddr(*instance, "vkCreateWaylandSurfaceKHR"));
        const VkResult result = !vkCreateWaylandSurfaceKHR
                                    ? VK_ERROR_INITIALIZATION_FAILED
                                    : vkCreateWaylandSurfaceKHR(*instance, &wayland_ci, nullptr, &unsafe_surface);
        if (result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Wayland surface: {}", string_VkResult(result));
            throw vk::Exception(result);
        }
    }
    if (window_info.type == Core::Frontend::WindowSystemType::X11) {
        // VkXlibSurfaceCreateInfoKHR without the Xlib headers.
        struct XlibSurfaceCreateInfo {
            VkStructureType sType;
            const void* pNext;
            VkFlags flags;
            void* dpy;
            unsigned long window;
        };
        using CreateXlibSurface = VkResult(VKAPI_PTR*)(VkInstance, const XlibSurfaceCreateInfo*,
                                                       const VkAllocationCallbacks*, VkSurfaceKHR*);
        const XlibSurfaceCreateInfo xlib_ci{
            VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, nullptr, 0,
            window_info.display_connection,
            static_cast<unsigned long>(reinterpret_cast<uintptr_t>(window_info.render_surface))};
        const CreateXlibSurface vkCreateXlibSurfaceKHR = reinterpret_cast<CreateXlibSurface>(
            dld.vkGetInstanceProcAddr(*instance, "vkCreateXlibSurfaceKHR"));
        const VkResult result = !vkCreateXlibSurfaceKHR || xlib_ci.dpy == nullptr || xlib_ci.window == 0
                                    ? VK_ERROR_INITIALIZATION_FAILED
                                    : vkCreateXlibSurfaceKHR(*instance, &xlib_ci, nullptr, &unsafe_surface);
        if (result != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Xlib surface: {}", string_VkResult(result));
            throw vk::Exception(result);
        }
    }
#endif

    if (!unsafe_surface) {
        LOG_ERROR(Render_Vulkan, "Presentation not supported on this platform");
        throw vk::Exception(VK_ERROR_INITIALIZATION_FAILED);
    }
    return vk::SurfaceKHR(unsafe_surface, *instance, dld);
}

} // namespace Vulkan
