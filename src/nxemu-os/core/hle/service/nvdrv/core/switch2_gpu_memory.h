// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <cstdint>
#include "yuzu_common/nvdata.h"
#include <nxemu-module-spec/video.h>

namespace Service::Nvidia::NvCore {

// Switch 2 processes never map through nvhost-as-gpu: nx2:gpu makes memory GPU accessible at
// GPU VA == CPU VA and maps it at chosen GPU addresses. Every address space they create gets each
// mapping, including the ones made before it existed.
class Switch2GpuMemory {
public:
    explicit Switch2GpuMemory(IVideo& video);
    ~Switch2GpuMemory();

    void Map(uint64_t gpu_address, uint64_t cpu_address, uint64_t size);
    void Unmap(uint64_t gpu_address, uint64_t size);

    void AddAddressSpace(uint32_t gmmu, Core::Asid asid);
    void RemoveAddressSpace(uint32_t gmmu);

    std::optional<DAddr> DeviceAddressOfGpu(uint64_t gpu_address);
    std::optional<DAddr> DeviceAddressOfCpu(uint64_t cpu_address);

private:
    // Mappings of the same memory share one device range, so the caches see a single copy of it.
    struct DeviceRange {
        DeviceRange(IVideo& video, uint64_t cpu_address, uint64_t size, uint32_t asid);
        ~DeviceRange();

        bool Contains(uint64_t address, uint64_t length) const;

        IVideo& video;
        uint64_t cpu_address;
        uint64_t size;
        DAddr device_address;
    };

    struct Mapping {
        uint64_t cpu_address;
        uint64_t size;
        std::shared_ptr<DeviceRange> range;

        DAddr DeviceAddress() const;
    };

    void ClearRange(uint64_t gpu_address, uint64_t size);
    void MapDevice(Mapping& mapping);
    void MapGpu(uint32_t gmmu, uint64_t gpu_address, const Mapping& mapping);
    void UnmapGpu(uint64_t gpu_address, uint64_t size, const Mapping& mapping);

    IVideo& video;
    std::mutex mutex;
    std::map<uint64_t, Mapping> mappings;
    std::vector<std::weak_ptr<DeviceRange>> device_ranges;
    std::vector<uint32_t> address_spaces;
    std::optional<Core::Asid> asid;
};

} // namespace Service::Nvidia::NvCore
