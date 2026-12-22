// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "yuzu_video_core/ir/buffer_access.h"

namespace VideoCommon::IR {

template <typename BufferHandle>
struct ComputeBufferSpan {
    BufferHandle buffer{};
    std::uint64_t offset{};
    std::uint64_t size{};
    std::uint64_t dev_addr{};
    std::uint64_t dev_size{};
    bool is_write{};
};

template <typename ImageHandle>
struct ComputeImageSpan {
    ImageHandle image{};
    std::uint32_t image_id{~0u};
    bool is_write{};
};

/// Bounded, zero-heap tracker for pending compute dispatches on a single queue.
/// Elides inter-dispatch barriers across independent compute bursts and allows
/// non-conflicting graphics passes and buffer transfers to overlap pending compute
/// until the first RAW/WAR/WAW consumer, explicit barrier, or submission boundary.
template <typename BufferHandle, typename ImageHandle, std::size_t MaxBuffers = 48,
          std::size_t MaxImages = 24>
class ComputeBatchTracker {
public:
    using BufferSpan = ComputeBufferSpan<BufferHandle>;
    using ImageSpan = ComputeImageSpan<ImageHandle>;

    [[nodiscard]] constexpr bool IsActive() const noexcept {
        return active;
    }

    [[nodiscard]] constexpr bool HasUntracked() const noexcept {
        return has_untracked;
    }

    [[nodiscard]] constexpr bool HasImageWrites() const noexcept {
        return has_image_writes;
    }

    [[nodiscard]] constexpr bool HasImages() const noexcept {
        return has_untracked || has_dynamic_image_reads || image_count != 0;
    }

    [[nodiscard]] constexpr bool HasBufferWrites() const noexcept {
        return has_untracked || write_buffer_count != 0;
    }

    /// Fast O(1) bounding-box filter for a read-only buffer consumer with known guest range.
    /// Returning false proves that no pending compute write can overlap `[dev_addr, +dev_size)`.
    [[nodiscard]] constexpr bool MayConflictWithReadDevRange(
        std::uint64_t dev_addr, std::uint64_t dev_size) const noexcept {
        if (!active) {
            return false;
        }
        if (has_untracked) {
            return true;
        }
        if (write_buffer_count == 0) {
            return false;
        }
        if (has_unmapped_buffer_write || dev_size == 0) {
            return true;
        }
        const std::uint64_t end = dev_addr + dev_size;
        const std::uint64_t clamped_end = end >= dev_addr ? end : ~std::uint64_t{0};
        return dev_addr < write_dev_max && write_dev_min < clamped_end;
    }

    [[nodiscard]] constexpr bool WasExecutionIdle() const noexcept {
        return was_execution_idle;
    }

    [[nodiscard]] constexpr std::uint32_t ExtraStages() const noexcept {
        return extra_stages;
    }

    constexpr void NoteOverlappedDraw() noexcept {
        was_execution_idle = false;
        ++overlapped_draws;
    }

    [[nodiscard]] constexpr std::uint32_t OverlappedDraws() const noexcept {
        return overlapped_draws;
    }

    constexpr void Reset() noexcept {
        active = false;
        has_untracked = false;
        has_image_writes = false;
        has_dynamic_image_reads = false;
        was_execution_idle = false;
        has_unmapped_buffer_write = false;
        extra_stages = 0;
        overlapped_draws = 0;
        write_buffer_count = 0;
        read_buffer_count = 0;
        image_count = 0;
        write_dev_min = ~std::uint64_t{0};
        write_dev_max = 0;
    }

    [[nodiscard]] constexpr bool ConflictsWithBuffer(BufferHandle buf, std::uint64_t offset,
                                                     std::uint64_t size, std::uint64_t dev_addr,
                                                     std::uint64_t dev_size,
                                                     bool incoming_write) const noexcept {
        if (!active) {
            return false;
        }
        if (has_untracked) {
            return true;
        }
        if (!incoming_write && write_buffer_count == 0) {
            return false;
        }
        if (!incoming_write && buf == BufferHandle{} &&
            !MayConflictWithReadDevRange(dev_addr, dev_size)) {
            return false;
        }
        const auto span_overlaps = [&](const BufferSpan& s) constexpr noexcept -> bool {
            if (buf != BufferHandle{} && s.buffer == buf && size != 0 && s.size != 0) {
                if (RangesOverlap(s.offset, s.size, offset, size)) {
                    return true;
                }
            }
            if (dev_size != 0 && s.dev_size != 0) {
                if (RangesOverlap(s.dev_addr, s.dev_size, dev_addr, dev_size)) {
                    return true;
                }
            }
            return false;
        };
        for (std::size_t i = 0; i < write_buffer_count; ++i) {
            if (span_overlaps(write_buffers[i])) {
                return true;
            }
        }
        if (incoming_write) {
            for (std::size_t i = 0; i < read_buffer_count; ++i) {
                if (span_overlaps(read_buffers[i])) {
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool ConflictsWithImage(ImageHandle img, std::uint32_t img_id,
                                                    bool incoming_write) const noexcept {
        if (!active) {
            return false;
        }
        // Images read through a runtime table are not listed: any of them may be the written one
        if (has_untracked || (incoming_write && has_dynamic_image_reads)) {
            return true;
        }
        for (std::size_t i = 0; i < image_count; ++i) {
            const ImageSpan& s = images[i];
            if (!s.is_write && !incoming_write) {
                continue;
            }
            if ((img != ImageHandle{} && s.image == img) ||
                (img_id != ~0u && s.image_id != ~0u && s.image_id == img_id)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool ConflictsWithDispatch(std::span<const BufferSpan> inc_buffers,
                                                       std::span<const ImageSpan> inc_images,
                                                       bool inc_untracked,
                                                       bool inc_dynamic_image_reads) const noexcept {
        if (!active) {
            return false;
        }
        if (has_untracked || inc_untracked) {
            return true;
        }
        if (inc_dynamic_image_reads && has_image_writes) {
            return true;
        }
        for (const BufferSpan& b : inc_buffers) {
            if (ConflictsWithBuffer(b.buffer, b.offset, b.size, b.dev_addr, b.dev_size,
                                    b.is_write)) {
                return true;
            }
        }
        for (const ImageSpan& im : inc_images) {
            if (ConflictsWithImage(im.image, im.image_id, im.is_write)) {
                return true;
            }
        }
        return false;
    }

    constexpr void AppendDispatch(bool idle_before_burst, std::uint32_t stage_flags,
                                  std::span<const BufferSpan> inc_buffers,
                                  std::span<const ImageSpan> inc_images, bool inc_untracked,
                                  bool inc_image_writes, bool inc_dynamic_image_reads) noexcept {
        if (!active) {
            active = true;
            was_execution_idle = idle_before_burst;
        }
        extra_stages |= stage_flags;
        has_untracked |= inc_untracked;
        has_image_writes |= inc_image_writes || inc_untracked;
        has_dynamic_image_reads |= inc_dynamic_image_reads;
        if (has_untracked) {
            return;
        }
        for (const BufferSpan& b : inc_buffers) {
            if (!TryMergeOrPushBuffer(b)) {
                has_untracked = true;
                has_image_writes = true;
                return;
            }
        }
        for (const ImageSpan& im : inc_images) {
            if (!TryMergeOrPushImage(im)) {
                has_untracked = true;
                has_image_writes = true;
                return;
            }
        }
    }

private:
    [[nodiscard]] static constexpr bool RangesOverlap(std::uint64_t a_off, std::uint64_t a_sz,
                                                      std::uint64_t b_off,
                                                      std::uint64_t b_sz) noexcept {
        const std::uint64_t a_end = a_off + a_sz;
        const std::uint64_t b_end = b_off + b_sz;
        const std::uint64_t a_clamped = a_end >= a_off ? a_end : ~std::uint64_t{0};
        const std::uint64_t b_clamped = b_end >= b_off ? b_end : ~std::uint64_t{0};
        return a_off < b_clamped && b_off < a_clamped;
    }

    constexpr void RecordWriteDevBounds(const BufferSpan& inc) noexcept {
        if (inc.dev_size == 0) {
            has_unmapped_buffer_write = true;
            return;
        }
        if (inc.dev_addr < write_dev_min) {
            write_dev_min = inc.dev_addr;
        }
        const std::uint64_t end = inc.dev_addr + inc.dev_size;
        const std::uint64_t clamped_end = end >= inc.dev_addr ? end : ~std::uint64_t{0};
        if (clamped_end > write_dev_max) {
            write_dev_max = clamped_end;
        }
    }

    [[nodiscard]] constexpr bool TryMergeOrPushBuffer(const BufferSpan& inc) noexcept {
        if (inc.is_write) {
            for (std::size_t i = 0; i < write_buffer_count; ++i) {
                const BufferSpan& cur = write_buffers[i];
                if (cur.buffer == inc.buffer && cur.offset == inc.offset && cur.size == inc.size &&
                    cur.dev_addr == inc.dev_addr && cur.dev_size == inc.dev_size) {
                    return true;
                }
            }
            if (write_buffer_count >= MaxBuffers) {
                return false;
            }
            write_buffers[write_buffer_count++] = inc;
            RecordWriteDevBounds(inc);
            return true;
        }
        for (std::size_t i = 0; i < write_buffer_count; ++i) {
            const BufferSpan& cur = write_buffers[i];
            if (cur.buffer == inc.buffer && cur.offset == inc.offset && cur.size == inc.size &&
                cur.dev_addr == inc.dev_addr && cur.dev_size == inc.dev_size) {
                return true;
            }
        }
        for (std::size_t i = 0; i < read_buffer_count; ++i) {
            const BufferSpan& cur = read_buffers[i];
            if (cur.buffer == inc.buffer && cur.offset == inc.offset && cur.size == inc.size &&
                cur.dev_addr == inc.dev_addr && cur.dev_size == inc.dev_size) {
                return true;
            }
        }
        if (read_buffer_count >= MaxBuffers) {
            return false;
        }
        read_buffers[read_buffer_count++] = inc;
        return true;
    }

    [[nodiscard]] constexpr bool TryMergeOrPushImage(const ImageSpan& inc) noexcept {
        for (std::size_t i = 0; i < image_count; ++i) {
            ImageSpan& cur = images[i];
            if ((inc.image != ImageHandle{} && cur.image == inc.image) ||
                (inc.image_id != ~0u && cur.image_id == inc.image_id)) {
                cur.is_write |= inc.is_write;
                return true;
            }
        }
        if (image_count >= MaxImages) {
            return false;
        }
        images[image_count++] = inc;
        return true;
    }

    std::array<BufferSpan, MaxBuffers> write_buffers{};
    std::array<BufferSpan, MaxBuffers> read_buffers{};
    std::array<ImageSpan, MaxImages> images{};
    std::size_t write_buffer_count{};
    std::size_t read_buffer_count{};
    std::size_t image_count{};
    std::uint64_t write_dev_min{~std::uint64_t{0}};
    std::uint64_t write_dev_max{};
    std::uint32_t extra_stages{};
    std::uint32_t overlapped_draws{};
    bool active{};
    bool has_untracked{};
    bool has_image_writes{};
    bool has_dynamic_image_reads{};
    bool was_execution_idle{};
    bool has_unmapped_buffer_write{};
};

} // namespace VideoCommon::IR
