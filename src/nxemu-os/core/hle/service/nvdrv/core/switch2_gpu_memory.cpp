// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <iterator>

#include <nxemu-module-spec/video.h>

#include "common/alignment.h"
#include "yuzu_common/logging/log.h"
#include "core/hle/service/nvdrv/core/switch2_gpu_memory.h"

namespace Service::Nvidia::NvCore {

namespace {
constexpr uint64_t DEVICE_ALLOCATION_ALIGNMENT = 0x20000;
constexpr uint16_t GENERIC_KIND = 0;
} // namespace

Switch2GpuMemory::Switch2GpuMemory(IVideo& video_) : video{video_} {}

Switch2GpuMemory::~Switch2GpuMemory() {
    for (const auto& [gpu_address, mapping] : mappings) {
        UnmapGpu(gpu_address, mapping.size, mapping);
    }
}

void Switch2GpuMemory::Map(uint64_t gpu_address, uint64_t cpu_address, uint64_t size) {
    std::scoped_lock lock{mutex};
    ClearRange(gpu_address, size);
    Mapping& mapping = mappings[gpu_address] = {cpu_address, size, nullptr};
    if (!asid) {
        return;
    }
    MapDevice(mapping);
    for (const uint32_t gmmu : address_spaces) {
        MapGpu(gmmu, gpu_address, mapping);
    }
}

void Switch2GpuMemory::Unmap(uint64_t gpu_address, uint64_t size) {
    std::scoped_lock lock{mutex};
    ClearRange(gpu_address, size);
}

// Unmaps what overlaps the range, and keeps the parts of those mappings outside it.
void Switch2GpuMemory::ClearRange(uint64_t gpu_address, uint64_t size) {
    const uint64_t end = gpu_address + size;
    auto it = mappings.lower_bound(gpu_address);
    if (it != mappings.begin()) {
        const auto previous = std::prev(it);
        if (previous->first + previous->second.size > gpu_address) {
            it = previous;
        }
    }
    while (it != mappings.end() && it->first < end) {
        const uint64_t first = it->first;
        const Mapping mapping = it->second;
        const uint64_t mapping_end = first + mapping.size;
        const uint64_t clear_start = std::max(first, gpu_address);
        const uint64_t clear_end = std::min(mapping_end, end);
        UnmapGpu(clear_start, clear_end - clear_start, mapping);
        it = mappings.erase(it);
        if (first < clear_start) {
            mappings[first] = {mapping.cpu_address, clear_start - first, mapping.range};
        }
        if (clear_end < mapping_end) {
            mappings[clear_end] = {mapping.cpu_address + (clear_end - first), mapping_end - clear_end, mapping.range};
        }
    }
}

void Switch2GpuMemory::AddAddressSpace(uint32_t gmmu, Core::Asid process_asid) {
    std::scoped_lock lock{mutex};
    if (!asid) {
        asid = process_asid;
    }
    address_spaces.push_back(gmmu);
    for (auto& [gpu_address, mapping] : mappings) {
        if (!mapping.range) {
            MapDevice(mapping);
        }
        MapGpu(gmmu, gpu_address, mapping);
    }
}

void Switch2GpuMemory::RemoveAddressSpace(uint32_t gmmu) {
    std::scoped_lock lock{mutex};
    std::erase(address_spaces, gmmu);
}

std::optional<DAddr> Switch2GpuMemory::DeviceAddressOfGpu(uint64_t gpu_address) {
    std::scoped_lock lock{mutex};
    auto it = mappings.upper_bound(gpu_address);
    if (it == mappings.begin()) {
        return std::nullopt;
    }
    --it;
    const uint64_t offset = gpu_address - it->first;
    if (offset >= it->second.size || !it->second.range) {
        return std::nullopt;
    }
    return it->second.DeviceAddress() + offset;
}

std::optional<DAddr> Switch2GpuMemory::DeviceAddressOfCpu(uint64_t cpu_address) {
    std::scoped_lock lock{mutex};
    for (const std::weak_ptr<DeviceRange>& weak_range : device_ranges) {
        if (const auto range = weak_range.lock(); range && range->Contains(cpu_address, 1)) {
            return range->device_address + (cpu_address - range->cpu_address);
        }
    }
    return std::nullopt;
}

Switch2GpuMemory::DeviceRange::DeviceRange(IVideo& video_, uint64_t cpu_address_, uint64_t size_, uint32_t asid)
    : video{video_}, cpu_address{cpu_address_}, size{size_},
      device_address{video_.Host1xMemoryAllocate(Common::AlignUp(size_, DEVICE_ALLOCATION_ALIGNMENT))} {
    if (device_address == 0) {
        LOG_CRITICAL(Service_NVDRV, "Ran out of SMMU address space for {:#x} bytes", size);
        return;
    }
    video.Host1xMemoryMap(device_address, cpu_address, size, asid, true);
}

Switch2GpuMemory::DeviceRange::~DeviceRange() {
    if (device_address == 0) {
        return;
    }
    video.Host1xMemoryUnmap(device_address, size);
    video.Host1xFree(device_address, Common::AlignUp(size, DEVICE_ALLOCATION_ALIGNMENT));
}

bool Switch2GpuMemory::DeviceRange::Contains(uint64_t address, uint64_t length) const {
    return address >= cpu_address && length <= size && address - cpu_address <= size - length;
}

DAddr Switch2GpuMemory::Mapping::DeviceAddress() const {
    return range->device_address + (cpu_address - range->cpu_address);
}

void Switch2GpuMemory::MapDevice(Mapping& mapping) {
    std::erase_if(device_ranges, [](const auto& range) { return range.expired(); });
    for (const std::weak_ptr<DeviceRange>& weak_range : device_ranges) {
        if (auto range = weak_range.lock(); range && range->Contains(mapping.cpu_address, mapping.size)) {
            mapping.range = std::move(range);
            return;
        }
    }
    auto range = std::make_shared<DeviceRange>(video, mapping.cpu_address, mapping.size, asid->id);
    if (range->device_address != 0) {
        device_ranges.push_back(range);
        mapping.range = std::move(range);
    }
}

void Switch2GpuMemory::MapGpu(uint32_t gmmu, uint64_t gpu_address, const Mapping& mapping) {
    if (mapping.range) {
        video.MapBufferEx(gmmu, gpu_address, mapping.DeviceAddress(), mapping.size, GENERIC_KIND, false);
    }
}

void Switch2GpuMemory::UnmapGpu(uint64_t gpu_address, uint64_t size, const Mapping& mapping) {
    if (!mapping.range) {
        return;
    }
    for (const uint32_t gmmu : address_spaces) {
        video.Unmap(gmmu, gpu_address, size);
    }
}

} // namespace Service::Nvidia::NvCore
