// SPDX-License-Identifier: GPL-2.0-or-later
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "common/literals.h"
#include "common/system_memory.h"
#include "yuzu_video_core/memory_budget.h"
#include <algorithm>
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

Common::SystemMemory system_memory;

namespace Common
{

SystemMemory TestedSystemMemory() noexcept
{
    return system_memory;
}

} // namespace Common

// An atomic a test can copy
struct Limit
{
    Limit & operator=(uint64_t bytes)
    {
        value = bytes;
        return *this;
    }
    uint64_t load(std::memory_order) const
    {
        return value;
    }
    void store(uint64_t bytes, std::memory_order) const
    {
        value = bytes;
    }
    mutable uint64_t value{};
};

class Device
{
public:
    uint64_t GetDeviceMemoryUsage() const;

    FakePhysicalDevice physical;
    std::vector<size_t> valid_heap_memory{0};
    bool is_integrated{};
    Limit device_access_memory;
    uint64_t resolution_scale{1};
    bool fills_memory{};
};

#define RecentSystemMemory TestedSystemMemory
#include "get_device_memory_usage.inc"
#undef RecentSystemMemory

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

// A driver whose budget is a constant, whatever the system has left
Device FixedBudgetDevice()
{
    Device device;
    device.is_integrated = true;
    device.device_access_memory = 4_GiB;
    device.physical.heaps = {{2_GiB, 8_GiB}};
    return device;
}

void FollowsTheRamTheDriverIgnores()
{
    system_memory = {.total = 8_GiB, .available = 3_GiB};
    Require(FixedBudgetDevice().GetDeviceMemoryUsage() == 2_GiB, "enough RAM is left");
    system_memory.available = 256_MiB;
    Require(FixedBudgetDevice().GetDeviceMemoryUsage() == 2_GiB + 768_MiB,
            "the missing part of the RAM reserve counts as used");
    // Turnip already lowers its budget: the same RAM is not counted twice
    const Device odin = OdinDevice(256_MiB);
    const uint64_t budget = TurnipBudget(EmulatorUsage, 256_MiB);
    Require(odin.GetDeviceMemoryUsage() == EmulatorUsage + (OdinLimit - budget),
            "the larger of both shortages counts");
    system_memory = {};
    Require(FixedBudgetDevice().GetDeviceMemoryUsage() == 2_GiB, "unknown RAM changes nothing");
}

Device CardDevice(uint64_t usage, uint64_t budget)
{
    Device device;
    device.is_integrated = false;
    device.device_access_memory = 5_GiB;
    device.valid_heap_memory = {0};
    device.physical.heaps = {{usage, budget}, {8_GiB, 16_GiB}};
    return device;
}

void FollowsWhatOtherProgramsTakeOfACard()
{
    system_memory = {.total = 16_GiB, .available = 100_MiB};
    Device card = CardDevice(3_GiB, 15_GiB);
    Require(card.GetDeviceMemoryUsage() == 3_GiB, "the usage of its own memory only, whatever the RAM");
    Require(card.device_access_memory.value == 7_GiB, "the limit the emulator would start with");
    card.physical.heaps[0].budget = 6_GiB;
    Require(card.GetDeviceMemoryUsage() == 3_GiB, "what others took is not our usage");
    Require(card.device_access_memory.value == 6_GiB - 768_MiB, "the limit falls instead");
    card.physical.heaps[0].budget = 15_GiB;
    void(card.GetDeviceMemoryUsage());
    Require(card.device_access_memory.value == 7_GiB, "and comes back");
    system_memory = {};
}

void ShrinksBeforeACardIsFull()
{
    // The caches are at their last level before the emulator holds all that the driver lets it have
    constexpr VideoCommon::MemoryBudget::Floor floor{.expected = 512_MiB, .critical = 1_GiB};
    for (uint64_t budget = 2_GiB; budget <= 32_GiB; budget += 512_MiB)
    {
        const Device card = CardDevice(budget, budget);
        const uint64_t usage = card.GetDeviceMemoryUsage();
        Require(usage >= VideoCommon::MemoryBudget::From(card.device_access_memory.value, floor).emergency,
                "nothing is kept once the budget is used up");
    }
}

void IgnoresAMissingBudget()
{
    const Device card = CardDevice(1_GiB, 0);
    Require(card.GetDeviceMemoryUsage() == 1_GiB && card.device_access_memory.value == 5_GiB,
            "zero is not a budget");
}

void ReadsMemInfo()
{
    const Common::SystemMemory memory = Common::ParseMemInfo(
        "MemTotal:        7823412 kB\nMemFree:          184320 kB\nMemAvailable:    1048576 kB\n");
    Require(memory.total == 7823412_KiB && memory.available == 1_GiB, "both values are read");
    Require(Common::ParseMemInfo("MemTotal: 1024 kB\nMemFree: 1 kB\n").total == 0,
            "without MemAvailable, nothing is known");
    Require(Common::ParseMemInfo("").total == 0 && Common::ParseMemInfo("MemAvailable:").total == 0,
            "a cut text is not an error");
}

void KeepsAReserveOfRam()
{
    using Common::SystemMemory;
    Require(SystemMemory{}.Shortage() == 0 && !SystemMemory{}.IsCritical(), "unknown RAM");
    Require(SystemMemory{.total = 4_GiB}.Reserve() == 512_MiB, "a small phone");
    Require(SystemMemory{.total = 64_GiB}.Reserve() == 1536_MiB, "a large computer");
    const SystemMemory low{.total = 8_GiB, .available = 600_MiB};
    Require(low.Shortage() == 424_MiB && !low.IsCritical(), "part of the reserve is gone");
    Require(SystemMemory{.total = 8_GiB, .available = 500_MiB}.IsCritical(), "most of it is");
}

void AsksTheSystem()
{
    const Common::SystemMemory memory = Common::QuerySystemMemory();
    Require(memory.total != 0 && memory.available != 0 && memory.available <= memory.total,
            "the RAM of this computer is known");
}

} // Anonymous namespace

int main()
{
    ReportsUsageWhileTheBudgetCoversTheLimit();
    CountsTheLimitTheSystemNoLongerHas();
    ReachesTheCachePressureLevels();
    CountsUsageBeyondTheBudget();
    SumsEveryHeapOfAnIntegratedGpu();
    FollowsTheRamTheDriverIgnores();
    FollowsWhatOtherProgramsTakeOfACard();
    ShrinksBeforeACardIsFull();
    IgnoresAMissingBudget();
    ReadsMemInfo();
    KeepsAReserveOfRam();
    AsksTheSystem();
    std::puts("GPU memory usage: OK");
    return 0;
}
