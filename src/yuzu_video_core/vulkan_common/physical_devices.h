// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Listing, ordering and choice of the Vulkan devices. The interface, its settings and the
// renderer each have their own instance, and the driver order can be anything, so all of them
// go through here: a device index has to name the same GPU everywhere.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Vulkan {

/// Runs a Vulkan query that is called once for the count and once for the items. The count may
/// change between both calls, so an incomplete list is read again. `items` is empty on failure.
template <typename T, typename Query>
[[nodiscard]] VkResult EnumerateVulkan(std::vector<T>& items, Query&& query) {
    constexpr int max_attempts = 4;
    VkResult result = VK_INCOMPLETE;
    for (int attempt = 0; attempt < max_attempts && result == VK_INCOMPLETE; ++attempt) {
        uint32_t count = 0;
        items.clear();
        result = query(&count, static_cast<T*>(nullptr));
        if (result != VK_SUCCESS || count == 0) {
            break;
        }
        items.resize(count);
        result = query(&count, items.data());
        items.resize(std::min<size_t>(count, items.size()));
    }
    if (result < VK_SUCCESS) {
        items.clear();
        return result;
    }
    // A list that still grows after all attempts is usable as it is.
    return VK_SUCCESS;
}

struct PhysicalDeviceEntry {
    VkPhysicalDevice handle = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    uint32_t driver_index = 0; ///< Position in the order Vulkan returned
};

/// Sorts the devices in the order that device indices refer to.
inline void SortPhysicalDevices(std::vector<PhysicalDeviceEntry>& devices) {
    const auto rank = [](const VkPhysicalDeviceProperties& properties) {
        // Microsoft's Dozen devices go last. Then Nvidia, AMD, Intel and the rest.
        const bool dozen = std::strstr(properties.deviceName, "Microsoft") != nullptr;
        const int vendor = properties.vendorID == 0x10DE   ? 0
                           : properties.vendorID == 0x1002 ? 1
                           : properties.vendorID == 0x8086 ? 2
                                                           : 3;
        const bool discrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        return (dozen ? 8 : 0) + vendor * 2 + (discrete ? 0 : 1);
    };
    std::stable_sort(devices.begin(), devices.end(),
                     [&rank](const PhysicalDeviceEntry& lhs, const PhysicalDeviceEntry& rhs) {
                         const int lhs_rank = rank(lhs.properties);
                         const int rhs_rank = rank(rhs.properties);
                         if (lhs_rank != rhs_rank) {
                             return lhs_rank < rhs_rank;
                         }
                         // Higher numbers first (e.g. a GTX 1650 is listed before a GTX 1080).
                         return std::string_view{lhs.properties.deviceName} >
                                std::string_view{rhs.properties.deviceName};
                     });
}

/// Lists the devices of an instance in the order that device indices refer to.
[[nodiscard]] inline VkResult ListPhysicalDevices(
    VkInstance instance, PFN_vkEnumeratePhysicalDevices enumerate,
    PFN_vkGetPhysicalDeviceProperties get_properties, std::vector<PhysicalDeviceEntry>& devices) {
    devices.clear();
    std::vector<VkPhysicalDevice> handles;
    const VkResult result = EnumerateVulkan(handles, [&](uint32_t* count, VkPhysicalDevice* data) {
        return enumerate(instance, count, data);
    });
    for (const VkPhysicalDevice handle : handles) {
        PhysicalDeviceEntry& entry = devices.emplace_back();
        entry.handle = handle;
        entry.driver_index = static_cast<uint32_t>(devices.size() - 1);
        get_properties(handle, &entry.properties);
    }
    SortPhysicalDevices(devices);
    return result;
}

[[nodiscard]] inline std::string DescribePhysicalDevice(const PhysicalDeviceEntry& device) {
    const VkPhysicalDeviceProperties& properties = device.properties;
    const char* const type =
        properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? "discrete"
        : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated"
                                                                          : "other";
    return fmt::format("{} (vendor {:#06x}, device {:#06x}, {}, Vulkan {}.{}.{}, driver {:#x}, "
                       "enumerated as {})",
                       properties.deviceName, properties.vendorID, properties.deviceID, type,
                       VK_API_VERSION_MAJOR(properties.apiVersion),
                       VK_API_VERSION_MINOR(properties.apiVersion),
                       VK_API_VERSION_PATCH(properties.apiVersion), properties.driverVersion,
                       device.driver_index);
}

struct DeviceSelection {
    std::optional<uint32_t> index;      ///< Device that works, if any
    VkResult result = VK_SUCCESS;       ///< Why the last device failed when there is none
};

/// Calls `try_device(index)` for the requested device, then for the others in order, until one
/// returns VK_SUCCESS. An index that names no device counts as the first one.
template <typename TryDevice>
[[nodiscard]] DeviceSelection SelectPhysicalDevice(int32_t requested, uint32_t count,
                                                   TryDevice&& try_device) {
    const uint32_t first =
        requested >= 0 && static_cast<uint32_t>(requested) < count ? static_cast<uint32_t>(requested) : 0;
    DeviceSelection selection{std::nullopt, VK_ERROR_INITIALIZATION_FAILED};
    for (uint32_t attempt = 0; attempt < count; ++attempt) {
        const uint32_t index = attempt == 0 ? first : attempt <= first ? attempt - 1 : attempt;
        selection.result = try_device(index);
        if (selection.result == VK_SUCCESS) {
            selection.index = index;
            break;
        }
        if (selection.result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            // Not the fault of the device: the next one would fail as well.
            break;
        }
    }
    return selection;
}

} // namespace Vulkan
