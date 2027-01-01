// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "core/host_memory.h"
#include "yuzu_common/typed_address.h"
#include <nxemu-module-spec/operating_system.h>

namespace Core {

namespace DramMemoryMap {
enum : uint64_t {
    Base = 0x80000000ULL,
    KernelReserveBase = Base + 0x60000,
    SlabHeapBase = KernelReserveBase + 0x85000,
};
}; // namespace DramMemoryMap

class DeviceMemory :
    public IDeviceMemory
{
public:
    explicit DeviceMemory();
    ~DeviceMemory();

    DeviceMemory& operator=(const DeviceMemory&) = delete;
    DeviceMemory(const DeviceMemory&) = delete;

    //IDeviceMemory
    const uint8_t * BackingBasePointer() const
    {
        return buffer.BackingBasePointer();
    }

    uint64_t BackingSize() const
    {
        return buffer.BackingSize();
    }

    uint8_t * VirtualBasePointer()
    {
        return buffer.VirtualBasePointer();
    }

    void EnableDirectMappedAddress()
    {
        buffer.EnableDirectMappedAddress();
    }

    void MarkBackingPinned(uint64_t physical_offset, uint64_t length) const
    {
        buffer.MarkBackingPinned(static_cast<size_t>(physical_offset), static_cast<size_t>(length));
    }

    void UnmarkBackingPinned(uint64_t physical_offset, uint64_t length) const
    {
        buffer.UnmarkBackingPinned(static_cast<size_t>(physical_offset), static_cast<size_t>(length));
    }

    template <typename T>
    Common::PhysicalAddress GetPhysicalAddr(const T* ptr) const {
        return (reinterpret_cast<uintptr_t>(ptr) -
                reinterpret_cast<uintptr_t>(buffer.BackingBasePointer())) +
               DramMemoryMap::Base;
    }

    template <typename T>
    uint64_t GetRawPhysicalAddr(const T* ptr) const {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr) -
                                  reinterpret_cast<uintptr_t>(buffer.BackingBasePointer()));
    }

    template <typename T>
    T* GetPointer(Common::PhysicalAddress addr) {
        return reinterpret_cast<T*>(buffer.BackingBasePointer() +
                                    (addr.GetValue() - DramMemoryMap::Base));
    }

    template <typename T>
    const T* GetPointer(Common::PhysicalAddress addr) const {
        return reinterpret_cast<T*>(buffer.BackingBasePointer() +
                                    (addr.GetValue() - DramMemoryMap::Base));
    }

    template <typename T>
    T* GetPointerFromRaw(uint64_t addr) {
        return reinterpret_cast<T*>(buffer.BackingBasePointer() + addr);
    }

    template <typename T>
    const T* GetPointerFromRaw(uint64_t addr) const {
        return reinterpret_cast<T*>(buffer.BackingBasePointer() + addr);
    }

    /// Guest memory the process working set counts more than once (see
    /// HostMemory::DuplicateResidentBytes). Measured every 10 s on a background thread while
    /// callers keep asking; the first calls return 0.
    [[nodiscard]] uint64_t DuplicateResidentBytes();

    /// Asks the background thread to look for zero pages, within about a minute.
    void NotifyTrimActivity();

    Common::HostMemory buffer;

private:
    void MaintainGuestMemory(std::stop_token stop);
    void MeasureDuplicates(std::stop_token stop);

    std::mutex trim_wake_mutex;
    std::condition_variable_any trim_wake_cv;
    std::atomic<uint64_t> duplicate_bytes{0};
    std::atomic<int64_t> duplicate_asked_ms{0};
    std::once_flag duplicate_start;
    std::mutex duplicate_wake_mutex;
    std::condition_variable_any duplicate_wake_cv;
    std::atomic<bool> trim_requested{false};
    // Destroyed before buffer, stopping all reclamation before its mappings go away.
    std::jthread memory_maintenance_thread;
    std::jthread duplicate_thread;
};

} // namespace Core
