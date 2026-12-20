// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <limits>
#include <utility>

#include "common/alignment.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/buffer_cache/word_manager.h"

namespace VideoCommon {

enum class BufferFlagBits {
    Picked = 1 << 0,
    CachedWrites = 1 << 1,
    PreemtiveDownload = 1 << 2,
    /// Every page in [cpu_addr, cpu_addr + size_bytes) is clean and write-tracked in memory_tracker
    AllPagesClean = 1 << 3,
    /// HasCpuWork already ran for this buffer since the last upload/dirty; avoid repeating scans on
    /// partially-dirty arenas
    CpuCleanChecked = 1 << 4,
};
DECLARE_ENUM_FLAG_OPERATORS(BufferFlagBits)

/// Tag for creating null buffers with no storage or size
struct NullBufferParams {};

/**
 * Range tracking buffer container.
 *
 * It keeps track of the modified CPU and GPU ranges on a CPU page granularity, notifying the given
 * rasterizer about state changes in the tracking behavior of the buffer.
 *
 * The buffer size and address is forcefully aligned to CPU page boundaries.
 */
class BufferBase {
public:
    static constexpr u64 BASE_PAGE_BITS = 16;
    static constexpr u64 BASE_PAGE_SIZE = 1ULL << BASE_PAGE_BITS;

    /// Changes every time the host contents of the buffer change
    u64 content_version{};

    /// Changes on any CPU, engine, DMA or GPU write overlapping this buffer
    u32 write_version{1};

    /// Conservative for this buffer's lifetime: sparse part registration only sets this.
    bool has_sparse_references{};

    explicit BufferBase(VAddr cpu_addr_, u64 size_bytes_)
        : cpu_addr{cpu_addr_}, size_bytes{size_bytes_}, resource_uid{NextUid()} {}

    explicit BufferBase(NullBufferParams) {}

private:
    static u64 NextUid() noexcept {
        static std::atomic<u64> next_uid{1};
        return next_uid.fetch_add(1, std::memory_order_relaxed);
    }

public:

    BufferBase& operator=(const BufferBase&) = delete;
    BufferBase(const BufferBase&) = delete;

    BufferBase& operator=(BufferBase&&) = default;
    BufferBase(BufferBase&&) = default;

    /// Mark buffer as picked
    void Pick() noexcept {
        flags |= BufferFlagBits::Picked;
    }

    void MarkPreemtiveDownload() noexcept {
        flags |= BufferFlagBits::PreemtiveDownload;
    }

    /// Unmark buffer as picked
    void Unpick() noexcept {
        flags &= ~BufferFlagBits::Picked;
    }

    /// Increases the likeliness of this being a stream buffer
    void IncreaseStreamScore(int score) noexcept {
        stream_score += score;
    }

    /// Returns the likeliness of this being a stream buffer
    [[nodiscard]] int StreamScore() const noexcept {
        return stream_score;
    }

    /// Returns true when vaddr -> vaddr+size is fully contained in the buffer
    [[nodiscard]] bool IsInBounds(VAddr addr, u64 size) const noexcept {
        return addr >= cpu_addr && addr + size <= cpu_addr + SizeBytes();
    }

    /// Returns true if the buffer has been marked as picked
    [[nodiscard]] bool IsPicked() const noexcept {
        return True(flags & BufferFlagBits::Picked);
    }

    /// Returns true when the buffer has pending cached writes
    [[nodiscard]] bool HasCachedWrites() const noexcept {
        return True(flags & BufferFlagBits::CachedWrites);
    }

    bool IsPreemtiveDownload() const noexcept {
        return True(flags & BufferFlagBits::PreemtiveDownload);
    }

    [[nodiscard]] bool AllPagesClean() const noexcept {
        return True(flags & BufferFlagBits::AllPagesClean);
    }

    void SetAllPagesClean() noexcept {
        flags |= BufferFlagBits::AllPagesClean | BufferFlagBits::CpuCleanChecked;
    }

    void ClearAllPagesClean() noexcept {
        flags &= ~(BufferFlagBits::AllPagesClean | BufferFlagBits::CpuCleanChecked);
    }

    [[nodiscard]] bool CpuCleanChecked() const noexcept {
        return True(flags & BufferFlagBits::CpuCleanChecked);
    }

    void SetCpuCleanChecked() noexcept {
        flags |= BufferFlagBits::CpuCleanChecked;
    }

    void ClearCpuCleanChecked() noexcept {
        flags &= ~BufferFlagBits::CpuCleanChecked;
    }

    [[nodiscard]] u32 WriteVersion() const noexcept {
        return write_version;
    }

    void BumpWriteVersion() noexcept {
        ++write_version;
    }

    /// Returns the base CPU address of the buffer
    [[nodiscard]] VAddr CpuAddr() const noexcept {
        return cpu_addr;
    }

    /// Returns the offset relative to the given CPU address
    /// @pre IsInBounds returns true
    [[nodiscard]] u32 Offset(VAddr other_cpu_addr) const noexcept {
        return static_cast<u32>(other_cpu_addr - cpu_addr);
    }

    size_t getLRUID() const noexcept {
        return lru_id;
    }

    void setLRUID(size_t lru_id_) {
        lru_id = lru_id_;
    }

    u64 LRUTick() const noexcept {
        return lru_tick;
    }

    void SetLRUTick(u64 tick) noexcept {
        lru_tick = tick;
    }

    [[nodiscard]] u64 ResourceUid() const noexcept {
        return resource_uid;
    }

    size_t SizeBytes() const {
        return size_bytes;
    }

private:
    VAddr cpu_addr = 0;
    BufferFlagBits flags{};
    int stream_score = 0;
    size_t lru_id = SIZE_MAX;
    u64 lru_tick = 0;
    size_t size_bytes = 0;
    /// Globally unique, never-recycled buffer identity for coherence tracking (cold)
    u64 resource_uid = 0;
};

} // namespace VideoCommon
