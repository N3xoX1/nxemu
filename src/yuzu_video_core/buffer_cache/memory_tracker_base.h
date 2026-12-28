// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <deque>
#include <limits>
#include <type_traits>
#include <utility>

#include "common/alignment.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "yuzu_video_core/buffer_cache/word_manager.h"

namespace VideoCommon {

template <typename DeviceTracker>
class MemoryTrackerBase {
    static constexpr size_t MAX_CPU_PAGE_BITS = 34;
    static constexpr size_t HIGHER_PAGE_BITS = 22;
    static constexpr size_t HIGHER_PAGE_SIZE = 1ULL << HIGHER_PAGE_BITS;
    static constexpr size_t HIGHER_PAGE_MASK = HIGHER_PAGE_SIZE - 1ULL;
    static constexpr size_t NUM_HIGH_PAGES = 1ULL << (MAX_CPU_PAGE_BITS - HIGHER_PAGE_BITS);
    static constexpr size_t MANAGER_POOL_SIZE = 32;
    static constexpr size_t WORDS_STACK_NEEDED = HIGHER_PAGE_SIZE / BYTES_PER_WORD;
    using Manager = WordManager<DeviceTracker, WORDS_STACK_NEEDED>;

public:
    MemoryTrackerBase(DeviceTracker& device_tracker_) : device_tracker{&device_tracker_} {}
    ~MemoryTrackerBase() = default;

    /// Returns true if a region has been modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(DAddr query_cpu_addr, uint64_t query_size) noexcept {
        return IteratePages<true>(
            query_cpu_addr, query_size, [](Manager* manager, uint64_t offset, size_t size) {
                return manager->template IsRegionModified<Type::CPU>(offset, size);
            });
    }

    /// Returns true if any page in the region is CPU-modified or untracked (including unallocated
    /// managers). Never allocates new managers.
    [[nodiscard]] bool HasCpuWork(DAddr query_cpu_addr, uint64_t query_size) const noexcept {
        std::size_t remaining_size{query_size};
        std::size_t page_index{query_cpu_addr >> HIGHER_PAGE_BITS};
        uint64_t page_offset{query_cpu_addr & HIGHER_PAGE_MASK};
        while (remaining_size > 0) {
            if (page_index >= NUM_HIGH_PAGES) {
                // Past the tracked address space: nothing tracks it
                return true;
            }
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            const Manager* const manager{top_tier[page_index]};
            if (!manager || manager->HasCpuWork(page_offset, copy_amount)) {
                return true;
            }
            ++page_index;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        return false;
    }

    /// Returns true if a region has been marked as Preflushable
    [[nodiscard]] bool IsRegionPreflushable(DAddr query_cpu_addr, uint64_t query_size) noexcept {
        return IteratePages<false>(
            query_cpu_addr, query_size, [](Manager* manager, uint64_t offset, size_t size) {
                return manager->template IsRegionModified<Type::Preflushable>(offset, size);
            });
    }

    /// Mark region as CPU modified, notifying the device_tracker about this change
    void MarkRegionAsCpuModified(DAddr dirty_cpu_addr, uint64_t query_size) {
        IteratePages<true>(dirty_cpu_addr, query_size,
                           [](Manager* manager, uint64_t offset, size_t size) {
                               manager->template ChangeRegionState<Type::CPU, true>(
                                   manager->GetCpuAddr() + offset, size);
                           });
    }

    void MarkRegionAsCpuModifiedKeepTracking(DAddr dirty_cpu_addr, uint64_t query_size) {
        IteratePages<true>(dirty_cpu_addr, query_size,
                           [](Manager* manager, uint64_t offset, size_t size) {
                               manager->MarkCpuModifiedKeepTracking(
                                   manager->GetCpuAddr() + offset, size);
                           });
    }

    /// Mark region as Preflushable
    void MarkRegionAsPreflushable(DAddr dirty_cpu_addr, uint64_t query_size) noexcept {
        IteratePages<true>(dirty_cpu_addr, query_size,
                           [](Manager* manager, uint64_t offset, size_t size) {
                               manager->template ChangeRegionState<Type::Preflushable, true>(
                                   manager->GetCpuAddr() + offset, size);
                           });
    }

    /// Call 'func' for each CPU modified range and unmark those pages as CPU modified
    template <typename Func>
    void ForEachUploadRange(DAddr query_cpu_range, uint64_t query_size, Func&& func) {
        IteratePages<true>(query_cpu_range, query_size,
                           [&func](Manager* manager, uint64_t offset, size_t size) {
                               manager->ForEachUploadRange(
                                   manager->GetCpuAddr() + offset, size, func);
                           });
    }

    /// Call 'func' for each range of pages the guest has not written since their last upload
    template <typename Func>
    void ForEachTrackedRange(DAddr query_cpu_range, uint64_t query_size, Func&& func) {
        IteratePages<false>(query_cpu_range, query_size,
                            [&func](Manager* manager, uint64_t offset, size_t size) {
                                manager->ForEachTrackedRange(manager->GetCpuAddr() + offset, size,
                                                             func);
                            });
    }

private:
    template <bool create_region_on_fail, typename Func>
    bool IteratePages(DAddr cpu_address, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, Manager*, uint64_t, size_t>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> HIGHER_PAGE_BITS};
        uint64_t page_offset{cpu_address & HIGHER_PAGE_MASK};
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            Manager* manager{top_tier[page_index]};
            if (manager) {
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        return false;
    }

    void CreateRegion(std::size_t page_index) {
        const DAddr base_cpu_addr = page_index << HIGHER_PAGE_BITS;
        top_tier[page_index] = GetNewManager(base_cpu_addr);
    }

    Manager* GetNewManager(DAddr base_cpu_address) {
        const auto on_return = [&] {
            Manager* new_manager = free_managers.front();
            new_manager->SetCpuAddress(base_cpu_address);
            free_managers.pop_front();
            return new_manager;
        };
        if (!free_managers.empty()) {
            return on_return();
        }
        manager_pool.emplace_back();
        std::array<Manager, MANAGER_POOL_SIZE>& last_pool = manager_pool.back();
        for (size_t i = 0; i < MANAGER_POOL_SIZE; i++) {
            new (&last_pool[i]) Manager(0, *device_tracker, HIGHER_PAGE_SIZE);
            free_managers.push_back(&last_pool[i]);
        }
        return on_return();
    }

    std::deque<std::array<Manager, MANAGER_POOL_SIZE>> manager_pool;
    std::deque<Manager*> free_managers;

    std::array<Manager*, NUM_HIGH_PAGES> top_tier{};

    DeviceTracker* device_tracker = nullptr;
};

} // namespace VideoCommon
