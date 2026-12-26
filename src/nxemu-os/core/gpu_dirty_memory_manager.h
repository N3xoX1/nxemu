// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace Core {

class GPUDirtyMemoryManager {
public:
    GPUDirtyMemoryManager() : current{default_transform} {
        back_buffer.reserve(256);
        front_buffer.reserve(256);
    }

    ~GPUDirtyMemoryManager() = default;

    void Collect(uint64_t address, uint64_t size) {
        // The mask represents one 2-KiB window. A CPU block write can cross
        // that boundary (including a full 4-KiB guest page), so retain each part.
        while (size != 0) {
            const uint64_t chunk = std::min(size, page_size - (address & page_mask));
            CollectSingleWindow(address, chunk);
            address += chunk;
            size -= chunk;
        }
    }

    // Collect widens writes to 64-byte blocks. A block can also hold GPU writes not downloaded
    // yet, which invalidating it would replace with stale guest memory: keep known ranges exact.
    void CollectExact(uint64_t address, uint64_t size) {
        std::scoped_lock lk(guard);
        if (!exact_back_buffer.empty()) {
            auto& [last_address, last_size] = exact_back_buffer.back();
            if (address >= last_address && address <= last_address + last_size) {
                last_size = std::max(last_size, address + size - last_address);
                return;
            }
        }
        exact_back_buffer.emplace_back(address, size);
    }

    void CollectCoarse(uint64_t address, uint64_t size) {
        std::scoped_lock lk(guard);
        coarse_back_buffer.emplace_back(address, size);
    }

    void Gather(ICacheInvalidator * invalidator)
    {
        // Video decode and GPU cache flushes can gather from different threads.
        // Protect the entire traversal, not only the buffer swap, because the
        // front buffers are reused by the next Gather call.
        std::scoped_lock gather_lock(gather_guard);
        {
            std::scoped_lock lk(guard);
            TransformAddress t = current.exchange(default_transform, std::memory_order_relaxed);
            front_buffer.swap(back_buffer);
            exact_front_buffer.swap(exact_back_buffer);
            coarse_front_buffer.swap(coarse_back_buffer);
            if (IsValid(t.address)) {
                front_buffer.emplace_back(t);
            }
        }
        for (const auto& [address, size] : exact_front_buffer) {
            invalidator->OnCacheInvalidation(address, static_cast<uint32_t>(size));
        }
        exact_front_buffer.clear();
        for (const auto& [address, size] : coarse_front_buffer) {
            invalidator->OnCoarseCacheInvalidation(address, static_cast<uint32_t>(size));
        }
        coarse_front_buffer.clear();
        for (auto& transform : front_buffer) {
            uint64_t offset = 0;
            uint64_t mask = transform.mask;
            while (mask != 0) {
                const uint64_t empty_bits = std::countr_zero(mask);
                offset += empty_bits << align_bits;
                mask = mask >> empty_bits;

                const uint64_t continuous_bits = std::countr_one(mask);
                invalidator->OnCacheInvalidation((static_cast<uint64_t>(transform.address) << page_bits) + offset, (uint32_t)(continuous_bits << align_bits));
                mask = continuous_bits < align_size ? (mask >> continuous_bits) : 0;
                offset += continuous_bits << align_bits;
            }
        }
        front_buffer.clear();
    }

private:
    struct alignas(8) TransformAddress {
        uint32_t address;
        uint32_t mask;
    };

    constexpr static uint64_t DEVICE_PAGEBITS = 12ULL;
    constexpr static uint64_t page_bits = DEVICE_PAGEBITS - 1;
    constexpr static uint64_t page_size = 1ULL << page_bits;
    constexpr static uint64_t page_mask = page_size - 1;

    constexpr static uint64_t align_bits = 6U;
    constexpr static uint64_t align_size = 1U << align_bits;
    constexpr static uint64_t align_mask = align_size - 1;
    constexpr static TransformAddress default_transform = {.address = ~0U, .mask = 0U};

    bool IsValid(uint64_t address) {
        // TransformAddress stores a 2-KiB window index, not a byte address.
        // In particular, the all-ones empty sentinel must not be considered valid.
        return address < (1ULL << (39 - page_bits));
    }

    template <typename T>
    T CreateMask(uint64_t top_bit, uint64_t minor_bit) {
        // Non-empty fragments guarantee 1 <= top_bit <= width and minor_bit < width.
        // Two shifts suffice, including a full-window mask, without a width-sized shift.
        return (~T{0} >> (sizeof(T) * 8 - top_bit)) & (~T{0} << minor_bit);
    }

    TransformAddress BuildTransform(uint64_t address, uint64_t size) {
        const uint64_t minor_address = address & page_mask;
        const uint64_t minor_bit = minor_address >> align_bits;
        const uint64_t top_bit = (minor_address + size + align_mask) >> align_bits;
        TransformAddress result{};
        result.address = static_cast<uint32_t>(address >> page_bits);
        result.mask = CreateMask<uint32_t>(top_bit, minor_bit);
        return result;
    }

    void CollectSingleWindow(uint64_t address, uint64_t size) {
        TransformAddress t = BuildTransform(address, size);
        TransformAddress tmp, original;
        for (;;) {
            tmp = current.load(std::memory_order_acquire);
            original = tmp;
            if (tmp.address != t.address) {
                if (IsValid(tmp.address)) {
                    std::scoped_lock lk(guard);
                    // The value can change while waiting for the buffer lock.
                    // Exchange would overwrite another collector's range; only
                    // retire the value we actually observed.
                    back_buffer.emplace_back(tmp);
                    if (current.compare_exchange_strong(original, t, std::memory_order_release,
                                                        std::memory_order_relaxed)) {
                        return;
                    }
                    back_buffer.pop_back();
                    continue;
                }
                tmp.address = t.address;
                tmp.mask = 0;
            }
            if ((tmp.mask | t.mask) == tmp.mask) {
                return;
            }
            tmp.mask |= t.mask;
            if (current.compare_exchange_weak(original, tmp, std::memory_order_release,
                                              std::memory_order_relaxed)) {
                return;
            }
        }
    }

    std::atomic<TransformAddress> current{};
    std::mutex guard;
    std::mutex gather_guard;
    std::vector<TransformAddress> back_buffer;
    std::vector<TransformAddress> front_buffer;
    std::vector<std::pair<uint64_t, uint64_t>> exact_back_buffer;
    std::vector<std::pair<uint64_t, uint64_t>> exact_front_buffer;
    std::vector<std::pair<uint64_t, uint64_t>> coarse_back_buffer;
    std::vector<std::pair<uint64_t, uint64_t>> coarse_front_buffer;
};

} // namespace Core
