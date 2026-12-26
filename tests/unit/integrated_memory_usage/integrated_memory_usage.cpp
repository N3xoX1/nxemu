// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>
#include <vector>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "common/literals.h"
#include <cstdint>

using namespace Common::Literals;

namespace
{

void Require(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

struct Heap
{
    uint64_t usage;
    uint64_t budget;
};

class FakePhysicalDevice
{
public:
    VkPhysicalDeviceMemoryProperties2 GetMemoryProperties(void * next_structures) const
    {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT * const budget =
            static_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT *>(next_structures);
        Require(budget->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT,
                "the usage is read from VK_EXT_memory_budget");
        for (size_t index = 0; index < VK_MAX_MEMORY_HEAPS; ++index)
        {
            const bool exists = index < heaps.size();
            budget->heapUsage[index] = exists ? heaps[index].usage : 0;
            budget->heapBudget[index] = exists ? heaps[index].budget : 0;
        }
        return VkPhysicalDeviceMemoryProperties2{};
    }

    std::vector<Heap> heaps;
};

} // Anonymous namespace

class Device
{
public:
    uint64_t GetDeviceMemoryUsage() const;

    FakePhysicalDevice physical;
    std::vector<size_t> valid_heap_memory{0};
    bool is_integrated{};
    uint64_t device_access_memory{};
};

#include "get_device_memory_usage.inc"

namespace
{

constexpr uint64_t OdinLimit = 4_GiB;
constexpr uint64_t EmulatorUsage = 551_MiB;

// Turnip's budget, measured on the Odin 2 (Adreno 740).
uint64_t TurnipBudget(uint64_t usage, uint64_t mem_available)
{
    return usage + mem_available / 10 * 9;
}

Device OdinDevice(uint64_t mem_available)
{
    Device device;
    device.is_integrated = true;
    device.device_access_memory = OdinLimit;
    device.physical.heaps = {{EmulatorUsage, TurnipBudget(EmulatorUsage, mem_available)}};
    return device;
}

void ReportsUsageWhileTheBudgetCoversTheLimit()
{
    const Device device = OdinDevice(7000_MiB);
    Require(device.GetDeviceMemoryUsage() == EmulatorUsage,
            "an integrated GPU with memory to spare reports the driver's usage");
}

void CountsTheLimitTheSystemNoLongerHas()
{
    const uint64_t mem_available = 3000_MiB;
    const Device device = OdinDevice(mem_available);
    const uint64_t budget = TurnipBudget(EmulatorUsage, mem_available);
    Require(device.GetDeviceMemoryUsage() == EmulatorUsage + (OdinLimit - budget),
            "the part of the limit outside the budget counts as used");
}

void ReachesTheCachePressureLevels()
{
    const uint64_t texture_cache_expected_memory = OdinLimit - OdinLimit * 6 / 10;
    const uint64_t texture_cache_critical_memory = OdinLimit - OdinLimit * 2 / 10;
    Require(OdinDevice(7000_MiB).GetDeviceMemoryUsage() < texture_cache_expected_memory,
            "no pressure while the system has memory to spare");
    Require(OdinDevice(2048_MiB).GetDeviceMemoryUsage() >= texture_cache_expected_memory,
            "high priority collection when 2 GiB of system memory is left");
    Require(OdinDevice(768_MiB).GetDeviceMemoryUsage() >= texture_cache_critical_memory,
            "aggressive collection when 768 MiB of system memory is left");
}

void CountsUsageBeyondTheBudget()
{
    Device device;
    device.is_integrated = true;
    device.device_access_memory = OdinLimit;
    device.physical.heaps = {{3_GiB, 2_GiB}};
    Require(device.GetDeviceMemoryUsage() == 3_GiB + (OdinLimit - 2_GiB),
            "usage over the budget counts the whole limit outside the budget");
}

void SumsEveryHeapOfAnIntegratedGpu()
{
    Device device;
    device.is_integrated = true;
    device.device_access_memory = OdinLimit;
    device.valid_heap_memory = {0, 1};
    device.physical.heaps = {{100_MiB, 1_GiB}, {200_MiB, 1_GiB}};
    Require(device.GetDeviceMemoryUsage() == 300_MiB + (OdinLimit - 2_GiB),
            "the usage and budget of every heap the GPU uses are added up");
}

void LeavesDiscreteGpusAlone()
{
    Device device;
    device.is_integrated = false;
    device.device_access_memory = 7_GiB;
    device.valid_heap_memory = {0};
    device.physical.heaps = {{EmulatorUsage, 2_GiB}, {8_GiB, 16_GiB}};
    Require(device.GetDeviceMemoryUsage() == EmulatorUsage,
            "a discrete GPU reports the usage of its device local heaps only");
}

} // Anonymous namespace

int main()
{
    ReportsUsageWhileTheBudgetCoversTheLimit();
    CountsTheLimitTheSystemNoLongerHas();
    ReachesTheCachePressureLevels();
    CountsUsageBeyondTheBudget();
    SumsEveryHeapOfAnIntegratedGpu();
    LeavesDiscreteGpusAlone();
    std::puts("integrated GPU memory usage: OK");
    return 0;
}
