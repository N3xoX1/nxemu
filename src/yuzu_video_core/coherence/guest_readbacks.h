// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>

#include "yuzu_common/common_types.h"

namespace VideoCommon::Coherence {

/// The last ranges of guest memory that the caches wrote back from the GPU. Those writes are not
/// reported to the caches like the ones of the guest: whoever keeps a copy of guest memory asks
/// here what changed since. Bounded: a reader that waited for too long is told to reload it all.
class GuestReadbacks {
public:
    static constexpr size_t Capacity = 256;

    /// Changes with each write back. Take it before reading guest memory.
    [[nodiscard]] u64 Serial() const noexcept {
        return serial.load(std::memory_order_acquire);
    }

    /// Call it once the bytes are in guest memory. The owner is the image that they come from, 0
    /// for a buffer.
    void Record(DAddr begin, u64 size, u64 owner = 0) {
        if (size == 0) {
            return;
        }
        const DAddr end = begin + size;
        std::scoped_lock lock{mutex};
        const u64 next = serial.load(std::memory_order_relaxed) + 1;
        Entry& last = entries[newest];
        if (last.serial != 0 && last.owner == owner && begin <= last.end && end >= last.begin) {
            last.begin = (std::min)(last.begin, begin);
            last.end = (std::max)(last.end, end);
            last.serial = next;
        } else {
            newest = (newest + 1) % Capacity;
            forgotten = entries[newest].serial;
            entries[newest] = Entry{.begin = begin, .end = end, .owner = owner, .serial = next};
        }
        serial.store(next, std::memory_order_release);
    }

    /// Calls func(begin, end) for the parts of a range written back after a serial, except by its
    /// owner (never 0). Returns false when some of them are forgotten.
    template <typename Func>
    [[nodiscard]] bool ForEachSince(u64 since, DAddr begin, DAddr end, u64 owner, Func&& func) const {
        if (Serial() == since) {
            return true;
        }
        std::scoped_lock lock{mutex};
        if (forgotten > since) {
            return false;
        }
        for (const Entry& entry : entries) {
            if (entry.serial > since && entry.owner != owner && entry.begin < end &&
                entry.end > begin) {
                func((std::max)(entry.begin, begin), (std::min)(entry.end, end));
            }
        }
        return true;
    }

private:
    struct Entry {
        DAddr begin{};
        DAddr end{};
        u64 owner{};
        u64 serial{}; ///< 0 when unused
    };

    mutable std::mutex mutex;
    std::array<Entry, Capacity> entries{};
    size_t newest{};
    u64 forgotten{};
    std::atomic<u64> serial{};
};

} // namespace VideoCommon::Coherence
