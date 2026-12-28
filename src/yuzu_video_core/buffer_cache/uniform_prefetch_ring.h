// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>

#include "common/alignment.h"

namespace VideoCommon {

/// Ring of host visible memory where the decode thread copies uniforms ahead of their draws. The
/// decode thread allocates, the GPU thread releases what its commands have read.
template <uint64_t Size>
class UniformPrefetchRing {
public:
    static constexpr uint64_t SIZE = Size;

    /// @p memory holds SIZE bytes, or nothing when the ring can't be used.
    void Initialize(std::span<uint8_t> memory, uint64_t alignment_) noexcept {
        span = memory;
        alignment = alignment_;
    }

    /// @p timeline tells which submissions the host GPU has finished.
    template <typename Timeline>
    [[nodiscard]] bool Allocate(uint32_t size, uint32_t& offset, uint8_t*& pointer,
                                Timeline& timeline) {
        if (span.empty() || size == 0 || size > Size / 8) {
            return false;
        }
        uint64_t start = Common::AlignUp(head, alignment);
        if (start % Size + size > Size) {
            start = Common::AlignUp(start, Size);
        }
        if (start + size - tail > Size) {
            timeline.Refresh();
            std::scoped_lock lock{mutex};
            while (!releases.empty() && timeline.IsFree(releases.front().tick)) {
                tail = std::max(tail, releases.front().position);
                releases.pop_front();
            }
            if (start + size - tail > Size) {
                return false;
            }
        }
        head = start + size;
        offset = static_cast<uint32_t>(start % Size);
        pointer = span.data() + offset;
        return true;
    }

    /// Where the next allocation starts, for the Release of everything before it.
    [[nodiscard]] uint64_t Position() const noexcept {
        return head;
    }

    /// Frees what was allocated before @p position once the host GPU is done with @p tick.
    void Release(uint64_t position, uint64_t tick) {
        if (position <= released) {
            return;
        }
        released = position;
        std::scoped_lock lock{mutex};
        if (!releases.empty() && releases.back().tick == tick) {
            releases.back().position = position;
            return;
        }
        releases.push_back({position, tick});
    }

private:
    struct Pending {
        uint64_t position;
        uint64_t tick;
    };

    std::span<uint8_t> span;
    uint64_t alignment{1};
    // Decode thread
    uint64_t head{};
    uint64_t tail{};
    // GPU thread
    uint64_t released{};
    std::mutex mutex;
    std::deque<Pending> releases;
};

} // namespace VideoCommon
