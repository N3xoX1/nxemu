// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <map>
#include <memory>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace Kernel {
class KEvent;
}

namespace Service::Nvidia {
class Module;
namespace NvCore {
class Switch2GpuMemory;
}
} // namespace Service::Nvidia

namespace Service::Switch2 {

// The range NVN reserves GPU virtual addresses in, which NvRm's AllocAsEx also covers.
inline constexpr uint64_t GPU_VA_START = 0x8000000ULL;
inline constexpr uint64_t GPU_VA_END = 0xC000000000ULL;

// nn::gpu::sdk, handed out by gsv 497. Command 22 opens a second session on the same object, whose
// jobs complete through the per-id events of the first.
class IGpuSession final : public ServiceFramework<IGpuSession> {
public:
    explicit IGpuSession(Core::System& system_);
    ~IGpuSession() override;

private:
    static constexpr uint32_t EVENT_ID_COUNT = 32;
    static constexpr uint32_t GRAPHICS_DEVICE_COUNT = 8;

    struct GpuAccessibleMemory {
        uint64_t address;
        uint64_t size;
    };

    void Handshake(HLERequestContext& ctx);
    void GetIdRange(HLERequestContext& ctx);
    void GetIdEvent(HLERequestContext& ctx);
    void Start(HLERequestContext& ctx);
    void OpenSubSession(HLERequestContext& ctx);
    void GetAddressSpaceCount(HLERequestContext& ctx);
    void CreateGraphicsDevice(HLERequestContext& ctx);
    void DestroyGraphicsDevice(HLERequestContext& ctx);
    void GetUserPartition(HLERequestContext& ctx);
    void GetGsvPartition(HLERequestContext& ctx);
    void GetVaRange(HLERequestContext& ctx);
    void CreateGpuAccessibleMemory(HLERequestContext& ctx);
    void DestroyGpuAccessibleMemory(HLERequestContext& ctx);
    void ModifyMemoryKind(HLERequestContext& ctx);
    void ExecuteSparseMapRequests(HLERequestContext& ctx);
    void MapGpuMemory(HLERequestContext& ctx);
    void MapMemory(uint64_t gpu_address, uint64_t size, uint32_t handle, uint64_t offset);
    void UnmapGpuMemory(HLERequestContext& ctx);

    template <size_t JobSlotWord>
    void CompleteJob(HLERequestContext& ctx);

    Kernel::KEvent* EventFor(uint32_t id);

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<Nvidia::Module> m_nvdrv;
    Nvidia::NvCore::Switch2GpuMemory& m_gpu_memory;
    std::array<Kernel::KEvent*, EVENT_ID_COUNT> m_events{};
    std::array<bool, GRAPHICS_DEVICE_COUNT> m_devices{};
    std::map<uint32_t, GpuAccessibleMemory> m_memory;
    uint32_t m_next_memory_handle{1};
};

} // namespace Service::Switch2
