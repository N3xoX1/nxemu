// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>

#include "common/system_memory.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace Common
{

namespace
{

// 0 when the line is missing
uint64_t MemInfoBytes(std::string_view text, std::string_view name) noexcept
{
    const size_t line = text.find(name);
    if (line == std::string_view::npos)
    {
        return 0;
    }
    const size_t digits = text.find_first_not_of(" \t", line + name.size());
    if (digits == std::string_view::npos)
    {
        return 0;
    }
    uint64_t kilobytes = 0;
    std::from_chars(text.data() + digits, text.data() + text.size(), kilobytes);
    return kilobytes * 1024;
}

#ifdef __APPLE__
bool KernelSeesPressure() noexcept
{
    int level = 0;
    size_t size = sizeof(level);
    // 1 is normal, 2 a warning and 4 critical
    return sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, nullptr, 0) == 0 &&
           level > 1;
}
#endif

} // Anonymous namespace

SystemMemory ParseMemInfo(std::string_view text) noexcept
{
    const SystemMemory memory{
        .total = MemInfoBytes(text, "MemTotal:"),
        .available = MemInfoBytes(text, "MemAvailable:"),
    };
    // Linux gives both since 3.14: without the second, nothing is known
    return memory.available != 0 ? memory : SystemMemory{};
}

SystemMemory QuerySystemMemory() noexcept
{
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status))
    {
        return {};
    }
    return {.total = status.ullTotalPhys, .available = status.ullAvailPhys};
#elif defined(__APPLE__)
    uint64_t total = 0;
    size_t size = sizeof(total);
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page = 0;
    const mach_port_t host = mach_host_self();
    const bool known =
        sysctlbyname("hw.memsize", &total, &size, nullptr, 0) == 0 &&
        host_page_size(host, &page) == KERN_SUCCESS &&
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) ==
            KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!known)
    {
        return {};
    }
    const uint64_t used =
        (uint64_t{vm.active_count} + vm.wire_count + vm.compressor_page_count) * page;
    return {.total = total, .available = total - std::min(used, total)};
#else
    std::FILE * const file = std::fopen("/proc/meminfo", "r");
    if (file == nullptr)
    {
        return {};
    }
    // Both values are in the first lines
    std::array<char, 512> text;
    const size_t length = std::fread(text.data(), 1, text.size(), file);
    std::fclose(file);
    return ParseMemInfo({text.data(), length});
#endif
}

SystemMemory RecentSystemMemory() noexcept
{
    using Clock = std::chrono::steady_clock;
    static constexpr int64_t MaxAgeMs = 500;
    static std::atomic<int64_t> next_sample_ms{0};
    static std::atomic<uint64_t> total{0};
    static std::atomic<uint64_t> available{0};

    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count();
    int64_t next_ms = next_sample_ms.load(std::memory_order_relaxed);
    // One thread takes the new sample, the others keep the last one meanwhile
    if (now_ms >= next_ms && next_sample_ms.compare_exchange_strong(next_ms, now_ms + MaxAgeMs,
                                                                    std::memory_order_relaxed))
    {
        SystemMemory memory = QuerySystemMemory();
#ifdef __APPLE__
        if (!KernelSeesPressure())
        {
            memory.available = std::max(memory.available, memory.Reserve());
        }
#endif
        available.store(memory.available, std::memory_order_relaxed);
        total.store(memory.total, std::memory_order_release);
    }
    const uint64_t known_total = total.load(std::memory_order_acquire);
    return {.total = known_total, .available = available.load(std::memory_order_relaxed)};
}

} // namespace Common
