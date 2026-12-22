// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "yuzu_video_core/ir/buffer_access.h"

namespace VideoCommon::IR {

/// Compact, trivially copyable item for inline variable-length buffer transfer batching on
/// CommandPage::RecordVariableBatch. Single unmerged transfers pay only Header + 1 Item (~56 B).
template <typename BufferHandle>
struct BufferTransferItem {
    enum class Kind : std::uint8_t {
        Copy,
        Fill,
    };

    BufferHandle dst{};
    BufferHandle src{};
    std::uint64_t src_offset{};
    std::uint64_t dst_offset{};
    std::uint64_t size{};
    std::uint32_t fill_value{};
    Kind kind{};

    [[nodiscard]] static constexpr BufferTransferItem MakeCopy(BufferHandle dst_handle,
                                                               BufferHandle src_handle,
                                                               BufferCopy copy) noexcept {
        return BufferTransferItem{
            .dst = dst_handle,
            .src = src_handle,
            .src_offset = copy.src_offset,
            .dst_offset = copy.dst_offset,
            .size = copy.size,
            .fill_value = 0,
            .kind = Kind::Copy,
        };
    }

    [[nodiscard]] static constexpr BufferTransferItem MakeFill(BufferHandle dst_handle,
                                                               std::uint64_t offset,
                                                               std::uint64_t fill_size,
                                                               std::uint32_t value) noexcept {
        return BufferTransferItem{
            .dst = dst_handle,
            .src = BufferHandle{},
            .src_offset = 0,
            .dst_offset = offset,
            .size = fill_size,
            .fill_value = value,
            .kind = Kind::Fill,
        };
    }

    [[nodiscard]] constexpr BufferAccess Destination() const noexcept {
        return BufferAccess{dst_offset, size, BufferAccess::Mode::Write};
    }

    [[nodiscard]] constexpr BufferAccess Source() const noexcept {
        return BufferAccess{src_offset, size, BufferAccess::Mode::Read};
    }

    /// Returns true if @p incoming has a RAW, WAR, or WAW hazard with this transfer item.
    [[nodiscard]] constexpr bool ConflictsWith(const BufferTransferItem& incoming) const noexcept {
        const BufferAccess inc_dst = incoming.Destination();
        if (dst == incoming.dst && Destination().Conflicts(inc_dst)) {
            return true;
        }
        if (kind == Kind::Copy && src == incoming.dst && Source().Conflicts(inc_dst)) {
            return true;
        }
        if (incoming.kind == Kind::Copy && dst == incoming.src &&
            Destination().Conflicts(incoming.Source())) {
            return true;
        }
        return false;
    }
};

/// Returns true when @p incoming is independent of all @p count existing items in the batch.
template <typename BufferHandle>
[[nodiscard]] constexpr bool CanAppendBufferTransfer(
    const BufferTransferItem<BufferHandle>* existing, std::size_t count,
    const BufferTransferItem<BufferHandle>& incoming) noexcept {
    if (incoming.size == 0) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (existing[i].ConflictsWith(incoming)) {
            return false;
        }
    }
    return true;
}

} // namespace VideoCommon::IR
