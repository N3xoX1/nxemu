// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/renderer/memory/memory_pool_info.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace AudioCore::Renderer {

/**
 * Represents a region of mapped or unmapped memory.
 */
class AddressInfo {
public:
    AddressInfo() = default;
    AddressInfo(uint64_t cpu_address_, uint64_t size_) : cpu_address{cpu_address_}, size{size_} {}

    /**
     * Setup a new AddressInfo.
     *
     * @param cpu_address_ - The CPU address of this region.
     * @param size_        - The size of this region.
     */
    void Setup(uint64_t cpu_address_, uint64_t size_) {
        cpu_address = cpu_address_;
        size = size_;
        memory_pool = nullptr;
        dsp_address = 0;
    }

    /**
     * Get the CPU address.
     *
     * @return The CPU address
     */
    uint64_t GetCpuAddr() const {
        return cpu_address;
    }

    /**
     * Assign this region to a memory pool.
     *
     * @param memory_pool_ - Memory pool to assign.
     */
    void SetPool(MemoryPoolInfo* memory_pool_) {
        memory_pool = memory_pool_;
    }

    /**
     * Get the size of this region.
     *
     * @return The size of this region.
     */
    uint64_t GetSize() const {
        return size;
    }

    /**
     * Get the ADSP address for this region.
     *
     * @return The ADSP address for this region.
     */
    uint64_t GetForceMappedDspAddr() const {
        return dsp_address;
    }

    /**
     * Set the ADSP address for this region.
     *
     * @param dsp_addr - The new ADSP address for this region.
     */
    void SetForceMappedDspAddr(uint64_t dsp_addr) {
        dsp_address = dsp_addr;
    }

    /**
     * Check whether this region has an active memory pool.
     *
     * @return True if this region has a mapped memory pool, otherwise false.
     */
    bool HasMappedMemoryPool() const {
        return memory_pool != nullptr && memory_pool->GetDspAddress() != 0;
    }

    /**
     * Check whether this region is mapped to the ADSP.
     *
     * @return True if this region is mapped, otherwise false.
     */
    bool IsMapped() const {
        return HasMappedMemoryPool() || dsp_address != 0;
    }

    /**
     * Get a usable reference to this region of memory.
     *
     * @param mark_in_use - Whether this region should be marked as being in use.
     * @return A valid memory address if valid, otherwise 0.
     */
    uint64_t GetReference(bool mark_in_use) {
        if (!HasMappedMemoryPool()) {
            return dsp_address;
        }

        if (mark_in_use) {
            memory_pool->SetUsed(true);
        }

        return memory_pool->Translate(cpu_address, size);
    }

    // The pools are those of the renderer: the address points to one of them.
    void Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools);

private:
    /// CPU address of this region
    uint64_t cpu_address;
    /// Size of this region
    uint64_t size;
    /// The memory this region is mapped to
    MemoryPoolInfo* memory_pool;
    /// ADSP address of this region
    uint64_t dsp_address;
};

} // namespace AudioCore::Renderer
