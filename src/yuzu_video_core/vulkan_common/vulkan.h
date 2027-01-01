// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#define VK_NO_PROTOTYPES
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__APPLE__)
#define VK_USE_PLATFORM_METAL_EXT
#elif defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR
#else
#define VK_USE_PLATFORM_WAYLAND_KHR
#endif

#include <vulkan/vulkan.h>

#ifndef VK_EXT_primitive_restart_index
// Newer than the headers in external
#define VK_EXT_primitive_restart_index 1
#define VK_EXT_PRIMITIVE_RESTART_INDEX_EXTENSION_NAME "VK_EXT_primitive_restart_index"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_RESTART_INDEX_FEATURES_EXT                     \
    static_cast<VkStructureType>(1000678000)
struct VkPhysicalDevicePrimitiveRestartIndexFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 primitiveRestartIndex;
};
typedef void(VKAPI_PTR* PFN_vkCmdSetPrimitiveRestartIndexEXT)(VkCommandBuffer commandBuffer,
                                                              uint32_t primitiveRestartIndex);
#endif

// Sanitize macros
#undef CreateEvent
#undef CreateSemaphore
#undef Always
#undef BadValue
#undef False
#undef None
#undef Success
#undef True
