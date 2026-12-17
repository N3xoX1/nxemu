// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"

namespace VideoCommon {

enum class QueryFlagBits : u32 {
    HasTimestamp = 1 << 0,       ///< Indicates if this query has a timestamp.
    IsFinalValueSynced = 1 << 1, ///< Indicates if the query has been synced in the host
    IsHostSynced = 1 << 2,       ///< Indicates if the query has been synced in the host
    IsGuestSynced = 1 << 3,      ///< Indicates if the query has been synced with the guest.
    IsHostManaged = 1 << 4,      ///< Indicates if this query points to a host query
    IsRewritten = 1 << 5,        ///< Indicates if this query was rewritten by another query
    IsInvalidated = 1 << 6,      ///< Indicates the value of th query has been nullified.
    IsOrphan = 1 << 7,           ///< Indicates the query has not been set by a guest query.
    IsFence = 1 << 8,            ///< Indicates the query is a fence.
};
DECLARE_ENUM_FLAG_OPERATORS(QueryFlagBits)

class QueryBase {
public:
    static constexpr u32 AsyncSkipByteMaskBits = 0xFFFFU;
    static constexpr u32 AsyncInvalidatedBit = 1U << 16;
    static constexpr u32 AsyncRewrittenBit = 1U << 17;
    static constexpr u32 AsyncFinalValueSyncedBit = 1U << 18;
    static constexpr u32 AsyncPublishedBit = 1U << 19;

    DAddr guest_address{};
    QueryFlagBits flags{};
    u64 value{};
    /// Cross-thread state shared between GPU producer, CPU invalidation/flush, and
    /// GPUFencingThread without mutating non-atomic `flags`.
    /// Low 16 bits store per-byte skip masks for bytes already overwritten by a newer
    /// published report; upper bits store invalidation, rewrite, value-sync, and publication.
    std::atomic<u32> async_cancel_flags{};

    [[nodiscard]] u64 ReportSize() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 16ULL : 4ULL;
    }

    [[nodiscard]] u16 FullByteMask() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 0xFFFFU : 0x000FU;
    }

    /// Size of the value at the start of the report (the timestamp follows it).
    [[nodiscard]] u64 ValueSize() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 8ULL : 4ULL;
    }

    /// Marks bytes overlapping `[write_addr, write_addr + write_size)` as already published by a
    /// newer report. Returns true if every byte of this report is now masked.
    bool MaskOverlappingBytes(VAddr write_addr, u64 write_size) noexcept {
        const u64 report_size = ReportSize();
        const u64 q_begin = guest_address;
        const u64 q_end = q_begin + report_size;
        const u64 w_end = write_addr + write_size;
        if (q_begin >= w_end || write_addr >= q_end) {
            return false;
        }
        const u64 ov_begin = (write_addr > q_begin ? write_addr : q_begin) - q_begin;
        const u64 ov_end = (w_end < q_end ? w_end : q_end) - q_begin;
        const u32 count = static_cast<u32>(ov_end - ov_begin);
        const u32 mask = ((count >= 16U ? 0xFFFFU : ((1U << count) - 1U)) << ov_begin) &
                         AsyncSkipByteMaskBits;
        const u32 after = async_cancel_flags.fetch_or(mask, std::memory_order_release) | mask;
        const u32 full = FullByteMask();
        return (after & full) == full;
    }

    void MarkAsyncInvalidated() noexcept {
        async_cancel_flags.fetch_or(AsyncInvalidatedBit, std::memory_order_release);
    }

    void MarkAsyncRewritten() noexcept {
        async_cancel_flags.fetch_or(AsyncRewrittenBit, std::memory_order_release);
    }

    void MarkFinalValueSynced() noexcept {
        async_cancel_flags.fetch_or(AsyncFinalValueSyncedBit, std::memory_order_release);
    }

    void MarkAsyncPublished() noexcept {
        async_cancel_flags.fetch_or(AsyncPublishedBit, std::memory_order_release);
    }

    [[nodiscard]] u16 SkipByteMask() const noexcept {
        return static_cast<u16>(async_cancel_flags.load(std::memory_order_acquire) &
                                AsyncSkipByteMaskBits);
    }

    /// Every byte of the report was overwritten by newer data: its writeback stores nothing.
    [[nodiscard]] bool IsFullyMasked() const noexcept {
        const u16 full = FullByteMask();
        return (SkipByteMask() & full) == full;
    }

    [[nodiscard]] bool IsAsyncInvalidated() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncInvalidatedBit) != 0;
    }

    [[nodiscard]] bool IsAsyncRewritten() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncRewrittenBit) != 0;
    }

    [[nodiscard]] bool IsFinalValueSynced() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncFinalValueSyncedBit) !=
                   0 ||
               True(flags & QueryFlagBits::IsFinalValueSynced);
    }

    [[nodiscard]] bool IsAsyncPublished() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncPublishedBit) != 0;
    }

    /// The value of this report is known before its fence retires, and a read of
    /// `[read_addr, read_addr + read_size)` needs nothing else. A host counter only has its final
    /// value once its fence retires.
    [[nodiscard]] bool HoldsKnownValue(VAddr read_addr, u64 read_size) const noexcept {
        return False(flags & QueryFlagBits::IsHostManaged) && IsFinalValueSynced() &&
               SkipByteMask() == 0 && read_addr >= guest_address &&
               read_addr + read_size <= guest_address + ValueSize();
    }

    /// This report, written after `older`, leaves nothing of its value.
    [[nodiscard]] bool ReplacesValueOf(const QueryBase& older) const noexcept {
        return older.guest_address == guest_address && older.ValueSize() <= ValueSize();
    }

protected:
    // Default constructor
    QueryBase() = default;

    // Parameterized constructor
    QueryBase(DAddr address, QueryFlagBits flags_, u64 value_)
        : guest_address(address), flags(flags_), value{value_},
          async_cancel_flags{True(flags_ & QueryFlagBits::IsFinalValueSynced)
                                 ? AsyncFinalValueSyncedBit
                                 : 0U} {}
};

class GuestQuery : public QueryBase {
public:
    // Parameterized constructor
    GuestQuery(bool isLong, VAddr address, u64 queryValue)
        : QueryBase(address, QueryFlagBits::IsFinalValueSynced, queryValue) {
        if (isLong) {
            flags |= QueryFlagBits::HasTimestamp;
        }
    }
};

class HostQueryBase : public QueryBase {
public:
    // Default constructor
    HostQueryBase() : QueryBase(0, QueryFlagBits::IsHostManaged | QueryFlagBits::IsOrphan, 0) {}

    // Parameterized constructor
    HostQueryBase(bool has_timestamp, VAddr address)
        : QueryBase(address, QueryFlagBits::IsHostManaged, 0), start_bank_id{}, size_banks{},
          start_slot{}, size_slots{} {
        if (has_timestamp) {
            flags |= QueryFlagBits::HasTimestamp;
        }
    }

    u32 start_bank_id{};
    u32 size_banks{};
    size_t start_slot{};
    size_t size_slots{};
};

} // namespace VideoCommon
