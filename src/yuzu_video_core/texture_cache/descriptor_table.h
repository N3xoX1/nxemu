// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <vector>

#include "yuzu_common/common_types.h"
#include "yuzu_common/div_ceil.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/texture_cache/descriptor_snapshot.h"

namespace VideoCommon {

template <typename Descriptor>
class DescriptorTable {
public:
    explicit DescriptorTable(Tegra::MemoryManager& gpu_memory_) : gpu_memory{gpu_memory_} {}

    [[nodiscard]] bool Synchronize(GPUVAddr gpu_addr, u32 limit) {
        [[likely]] if (current_gpu_addr == gpu_addr && current_limit == limit) { return false; }
        Refresh(gpu_addr, limit);
        return true;
    }

    void Invalidate() noexcept {
        std::ranges::fill(read_descriptors, 0);
        std::ranges::fill(clean_descriptors, 0);
    }

    void InvalidateClean() noexcept {
        std::ranges::fill(clean_descriptors, 0);
    }

    [[nodiscard]] bool IsClean(u32 index) const noexcept {
        return (clean_descriptors[index / 64] & (1ULL << (index % 64))) != 0;
    }

    void MarkClean(u32 index) noexcept {
        clean_descriptors[index / 64] |= 1ULL << (index % 64);
    }

    [[nodiscard]] std::pair<Descriptor, bool> Read(u32 index) {
        DEBUG_ASSERT(index <= current_limit);
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(Descriptor);
        std::pair<Descriptor, bool> result;
        // TIC/TSC reads are on the draw hot path. Within the smallest emulated
        // memory page, one address lookup and memcpy replace the generic page walk.
        // Cross-page, unmapped and non-backed entries retain the original reader.
        constexpr u64 min_page_size = 4096;
        const bool one_page = (gpu_addr & (min_page_size - 1)) + sizeof(Descriptor) <=
                              min_page_size;
        if (const u8* const host = one_page ? gpu_memory.GetPointer(gpu_addr) : nullptr) {
            std::memcpy(&result.first, host, sizeof(Descriptor));
        } else {
            gpu_memory.ReadBlockUnsafe(gpu_addr, &result.first, sizeof(Descriptor));
        }
        result.second = UpdateCachedDescriptor(index, result.first);
        return result;
    }

    [[nodiscard]] bool UpdateCachedDescriptor(u32 index, const Descriptor& descriptor) {
        if (IsDescriptorRead(index) && descriptors[index] == descriptor) {
            return false;
        }
        MarkDescriptorAsRead(index);
        descriptors[index] = descriptor;
        return true;
    }

    // Compare the actual guest bytes even when no CPU/GPU write notification was received.
    [[nodiscard]] bool UpdateSnapshot(size_t count, std::vector<Descriptor>& snapshot,
                                      std::vector<Descriptor>& scratch) const {
        count = std::min(count, static_cast<size_t>(current_limit) + 1);
        return RefreshDescriptorSnapshot(gpu_memory, current_gpu_addr, count, snapshot, scratch);
    }

    [[nodiscard]] u32 Limit() const noexcept {
        return current_limit;
    }

private:
    void Refresh(GPUVAddr gpu_addr, u32 limit) {
        current_gpu_addr = gpu_addr;
        current_limit = limit;

        const size_t num_descriptors = static_cast<size_t>(limit) + 1;
        read_descriptors.clear();
        read_descriptors.resize(Common::DivCeil(num_descriptors, 64U), 0);
        clean_descriptors.clear();
        clean_descriptors.resize(read_descriptors.size(), 0);
        descriptors.resize(num_descriptors);
    }

    void MarkDescriptorAsRead(u32 index) noexcept {
        read_descriptors[index / 64] |= 1ULL << (index % 64);
    }

    [[nodiscard]] bool IsDescriptorRead(u32 index) const noexcept {
        return (read_descriptors[index / 64] & (1ULL << (index % 64))) != 0;
    }

    Tegra::MemoryManager& gpu_memory;
    GPUVAddr current_gpu_addr{};
    u32 current_limit{};
    std::vector<u64> read_descriptors;
    std::vector<u64> clean_descriptors;
    std::vector<Descriptor> descriptors;
};

} // namespace VideoCommon
