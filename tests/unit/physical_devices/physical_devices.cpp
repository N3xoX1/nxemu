// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A device index names the same GPU whatever order the driver returns, lists that change while
// they are read are handled, and a GPU that fails to start is replaced by the next one.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yuzu_video_core/vulkan_common/physical_devices.h"

namespace {

using namespace Vulkan;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition);                      \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

constexpr VkPhysicalDeviceType Discrete = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
constexpr VkPhysicalDeviceType Integrated = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
constexpr VkPhysicalDeviceType Cpu = VK_PHYSICAL_DEVICE_TYPE_CPU;

struct Gpu {
    const char* name;
    uint32_t vendor;
    VkPhysicalDeviceType type;
};

// The driver: what vkEnumeratePhysicalDevices returns now, and what it returns next.
std::vector<Gpu> driver_gpus;
std::vector<Gpu> next_driver_gpus;
VkResult driver_result = VK_SUCCESS;

VKAPI_ATTR VkResult VKAPI_CALL Enumerate(VkInstance, uint32_t* count, VkPhysicalDevice* devices) {
    if (driver_result != VK_SUCCESS) {
        return driver_result;
    }
    const uint32_t available = static_cast<uint32_t>(driver_gpus.size());
    if (devices == nullptr) {
        *count = available;
        if (!next_driver_gpus.empty()) {
            driver_gpus = std::exchange(next_driver_gpus, {});
        }
        return VK_SUCCESS;
    }
    const uint32_t written = std::min(*count, available);
    for (uint32_t i = 0; i < written; ++i) {
        devices[i] = reinterpret_cast<VkPhysicalDevice>(&driver_gpus[i]);
    }
    *count = written;
    return written < available ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL GetProperties(VkPhysicalDevice device,
                                         VkPhysicalDeviceProperties* properties) {
    const Gpu& gpu = *reinterpret_cast<const Gpu*>(device);
    *properties = {};
    properties->vendorID = gpu.vendor;
    properties->deviceType = gpu.type;
    std::snprintf(properties->deviceName, sizeof(properties->deviceName), "%s", gpu.name);
}

std::vector<std::string> List(std::vector<Gpu> gpus) {
    driver_gpus = std::move(gpus);
    std::vector<PhysicalDeviceEntry> devices;
    CHECK(ListPhysicalDevices(VK_NULL_HANDLE, Enumerate, GetProperties, devices) == VK_SUCCESS);
    std::vector<std::string> names;
    for (const PhysicalDeviceEntry& device : devices) {
        names.emplace_back(device.properties.deviceName);
        CHECK(names.back() == driver_gpus[device.driver_index].name);
    }
    return names;
}

// The sorting passes the renderer used before they were merged into one. Saved settings refer to
// that order, so it must not change.
void SortInPasses(std::vector<Gpu>& gpus) {
    const auto pass = [&gpus](auto&& before) { std::stable_sort(gpus.begin(), gpus.end(), before); };
    const auto dozen = [](const Gpu& gpu) {
        return std::string_view{gpu.name}.find("Microsoft") != std::string_view::npos;
    };
    pass([](const Gpu& a, const Gpu& b) { return std::string_view{a.name} > std::string_view{b.name}; });
    pass([](const Gpu& a, const Gpu& b) { return a.type == Discrete && b.type != Discrete; });
    for (const uint32_t vendor : {0x8086u, 0x1002u, 0x10DEu}) {
        pass([vendor](const Gpu& a, const Gpu& b) { return a.vendor == vendor && b.vendor != vendor; });
    }
    pass([&dozen](const Gpu& a, const Gpu& b) { return dozen(b) && !dozen(a); });
}

void TestOrder() {
    const Gpu nvidia{"NVIDIA GeForce RTX 3050 Ti Laptop GPU", 0x10DE, Discrete};
    const Gpu amd{"AMD Radeon(TM) Graphics", 0x1002, Integrated};
    const std::vector<std::string> expected{nvidia.name, amd.name};
    CHECK(List({nvidia, amd}) == expected);
    CHECK(List({amd, nvidia}) == expected);
    CHECK(List({amd}) == std::vector<std::string>{amd.name});
    CHECK(List({}).empty());

    const std::vector<Gpu> all{
        nvidia,
        amd,
        {"NVIDIA GeForce GTX 1080", 0x10DE, Discrete},
        {"NVIDIA GeForce GTX 1650", 0x10DE, Discrete},
        {"AMD Radeon RX 6600", 0x1002, Discrete},
        {"Intel(R) UHD Graphics", 0x8086, Integrated},
        {"Intel(R) Arc(TM) A750", 0x8086, Discrete},
        {"Apple M1", 0x106B, Integrated},
        {"llvmpipe", 0x10005, Cpu},
        {"Microsoft Direct3D12 (NVIDIA GeForce GTX 1650)", 0x10DE, Discrete},
        {"Microsoft Direct3D12 (AMD Radeon RX 6600)", 0x1002, Discrete},
    };
    std::mt19937 random{1};
    for (int round = 0; round < 2000; ++round) {
        std::vector<Gpu> gpus = all;
        std::shuffle(gpus.begin(), gpus.end(), random);
        gpus.resize(1 + random() % all.size());
        const std::vector<std::string> listed = List(gpus);
        SortInPasses(gpus);
        std::vector<std::string> before;
        for (const Gpu& gpu : gpus) {
            before.emplace_back(gpu.name);
        }
        CHECK(listed == before);
    }
}

void TestEnumeration() {
    const Gpu nvidia{"NVIDIA", 0x10DE, Discrete};
    const Gpu amd{"AMD", 0x1002, Integrated};

    // A GPU appears or disappears between the count and the list.
    next_driver_gpus = {amd, nvidia};
    CHECK((List({amd}) == std::vector<std::string>{"NVIDIA", "AMD"}));
    next_driver_gpus = {amd};
    CHECK((List({amd, nvidia}) == std::vector<std::string>{"AMD"}));

    std::vector<PhysicalDeviceEntry> devices(3);
    driver_result = VK_ERROR_INITIALIZATION_FAILED;
    CHECK(ListPhysicalDevices(VK_NULL_HANDLE, Enumerate, GetProperties, devices) ==
          VK_ERROR_INITIALIZATION_FAILED);
    CHECK(devices.empty());
    driver_result = VK_SUCCESS;

    // Fails only when the items are read.
    std::vector<int> items;
    CHECK(EnumerateVulkan(items, [](uint32_t* count, int* data) {
              *count = 2;
              return data != nullptr ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
          }) == VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(items.empty());

    // Never complete: ends, with what was read.
    int calls = 0;
    CHECK(EnumerateVulkan(items, [&calls](uint32_t* count, int* data) {
              ++calls;
              *count = 2;
              return data != nullptr ? VK_INCOMPLETE : VK_SUCCESS;
          }) == VK_SUCCESS);
    CHECK(items.size() == 2 && calls <= 8);
}

void TestSelection() {
    // Tries the devices whose bit is set in `broken` without success.
    const auto select = [](int32_t requested, uint32_t count, uint32_t broken,
                           const std::vector<uint32_t>& expected_tries,
                           VkResult error = VK_ERROR_INITIALIZATION_FAILED) {
        std::vector<uint32_t> tries;
        const DeviceSelection selection = SelectPhysicalDevice(requested, count, [&](uint32_t index) {
            tries.push_back(index);
            return (broken >> index & 1) != 0 ? error : VK_SUCCESS;
        });
        CHECK(tries == expected_tries);
        CHECK(selection.index.has_value() == (selection.result == VK_SUCCESS));
        CHECK(!selection.index || *selection.index == expected_tries.back());
        return selection;
    };

    // The requested device alone is used when it works.
    CHECK(select(0, 2, 0b00, {0}).index == 0u);
    CHECK(select(1, 2, 0b00, {1}).index == 1u);
    CHECK(select(1, 2, 0b01, {1}).index == 1u);
    CHECK(select(0, 1, 0b0, {0}).index == 0u);
    // An index that names no device, such as after a GPU was removed.
    CHECK(select(5, 2, 0b00, {0}).index == 0u);
    CHECK(select(-1, 2, 0b00, {0}).index == 0u);
    // Fallback, each device once.
    CHECK(select(0, 2, 0b01, {0, 1}).index == 1u);
    CHECK(select(1, 2, 0b10, {1, 0}).index == 0u);
    CHECK(select(2, 4, 0b0101, {2, 0, 1}).index == 1u);
    CHECK(select(1, 4, 0b0111, {1, 0, 2, 3}).index == 3u);
    // Nothing works: the error is kept.
    CHECK(select(0, 1, 0b1, {0}, VK_ERROR_DEVICE_LOST).result == VK_ERROR_DEVICE_LOST);
    CHECK(select(1, 3, 0b111, {1, 0, 2}).result == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(!select(0, 0, 0, {}).index);
    // Out of memory is not the fault of the device.
    CHECK(select(0, 2, 0b01, {0}, VK_ERROR_OUT_OF_HOST_MEMORY).result == VK_ERROR_OUT_OF_HOST_MEMORY);
}

} // namespace

int main() {
    TestOrder();
    TestEnumeration();
    TestSelection();
    std::puts("PASS: physical devices");
    return 0;
}
