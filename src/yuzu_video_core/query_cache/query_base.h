// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <bit>

#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

enum class QueryFlagBits : uint32_t {
    HasTimestamp = 1 << 0,       ///< Indicates if this query has a timestamp.
    IsFinalValueSynced = 1 << 1, ///< Indicates if the query has been synced in the host
    IsGuestSynced = 1 << 3,      ///< Indicates if the query has been synced with the guest.
    IsHostManaged = 1 << 4,      ///< Indicates if this query points to a host query
    IsRewritten = 1 << 5,        ///< Indicates if this query was rewritten by another query
    IsInvalidated = 1 << 6,      ///< Indicates the value of th query has been nullified.
    IsOrphan = 1 << 7,           ///< Indicates the query has not been set by a guest query.
    IsFence = 1 << 8,            ///< Indicates the query is a fence.
    DeferredPayload = 1 << 9,    ///< A semaphore release waiting for a readback.
};
DECLARE_ENUM_FLAG_OPERATORS(QueryFlagBits)

class QueryBase {
public:
    static constexpr uint32_t AsyncSkipByteMaskBits = 0xFFFFU;
    static constexpr uint32_t AsyncInvalidatedBit = 1U << 16;
    static constexpr uint32_t AsyncPageProtectedBit = 1U << 17;
    static constexpr uint32_t AsyncFinalValueSyncedBit = 1U << 18;
    static constexpr uint32_t AsyncPublishedBit = 1U << 19;
    static constexpr uint32_t AsyncReadPublishedBit = 1U << 20;
    static constexpr uint32_t AsyncHostSyncedBit = 1U << 21;
    /// One bit for each 32-bit word of the value
    static constexpr uint32_t AsyncHostReplacedShift = 22;

    DAddr guest_address{};
    QueryFlagBits flags{};
    uint64_t value{};
    /// Cross-thread state shared between GPU producer, CPU invalidation/flush, and
    /// GPUFencingThread without mutating non-atomic `flags`.
    /// Low 16 bits store per-byte skip masks for bytes already overwritten by a newer
    /// published report; upper bits store invalidation, value-sync, publication, and the state
    /// of the copy the GPU reads in the host buffers.
    std::atomic<uint32_t> async_cancel_flags{};

    [[nodiscard]] uint64_t ReportSize() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 16ULL : 4ULL;
    }

    [[nodiscard]] uint16_t FullByteMask() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 0xFFFFU : 0x000FU;
    }

    /// Size of the value at the start of the report (the timestamp follows it).
    [[nodiscard]] uint64_t ValueSize() const noexcept {
        return True(flags & QueryFlagBits::HasTimestamp) ? 8ULL : 4ULL;
    }

    /// Marks bytes overlapping `[write_addr, write_addr + write_size)` as already published by a
    /// newer report. Returns true if every byte of this report is now masked.
    bool MaskOverlappingBytes(DAddr write_addr, uint64_t write_size) noexcept {
        const uint64_t report_size = ReportSize();
        const uint64_t q_begin = guest_address;
        const uint64_t q_end = q_begin + report_size;
        const uint64_t w_end = write_addr + write_size;
        if (q_begin >= w_end || write_addr >= q_end) {
            return false;
        }
        const uint64_t ov_begin = (write_addr > q_begin ? write_addr : q_begin) - q_begin;
        const uint64_t ov_end = (w_end < q_end ? w_end : q_end) - q_begin;
        const uint32_t count = static_cast<uint32_t>(ov_end - ov_begin);
        const uint32_t mask = ((count >= 16U ? 0xFFFFU : ((1U << count) - 1U)) << ov_begin) &
                         AsyncSkipByteMaskBits;
        const uint32_t replaced = ValueWords(mask) << AsyncHostReplacedShift;
        const uint32_t after =
            async_cancel_flags.fetch_or(mask | replaced, std::memory_order_release) | mask;
        const uint32_t full = FullByteMask();
        return (after & full) == full;
    }

    void MarkAsyncInvalidated() noexcept {
        async_cancel_flags.fetch_or(AsyncInvalidatedBit, std::memory_order_release);
    }

    /// The value is, or is about to be, in the host buffers.
    void MarkHostSynced() noexcept {
        async_cancel_flags.fetch_or(AsyncHostSyncedBit, std::memory_order_release);
    }

    /// A newer report over `[write_addr, write_addr + write_size)` is copied to the host buffers
    /// instead of these bytes. Guest memory still gets both values, one after the other.
    void MarkHostReplaced(DAddr write_addr, uint64_t write_size) noexcept {
        uint32_t words = 0;
        for (uint64_t offset = 0; offset < ValueSize(); offset += sizeof(uint32_t)) {
            const DAddr word = guest_address + offset;
            if (word < write_addr + write_size && write_addr < word + sizeof(uint32_t)) {
                words |= 1U << (offset / sizeof(uint32_t));
            }
        }
        async_cancel_flags.fetch_or(words << AsyncHostReplacedShift, std::memory_order_release);
    }

    struct ValueRange {
        uint32_t offset;
        uint32_t size;
    };

    /// Part of the value the host buffers take from this report, empty once it was replaced
    [[nodiscard]] ValueRange HostRange() const noexcept {
        const uint32_t replaced =
            async_cancel_flags.load(std::memory_order_acquire) >> AsyncHostReplacedShift;
        const uint32_t words = ValueWords(FullByteMask()) & ~replaced;
        return ValueRange{
            .offset = words == 2U ? 4U : 0U,
            .size = static_cast<uint32_t>(std::popcount(words)) * 4U,
        };
    }

    void MarkFinalValueSynced() noexcept {
        async_cancel_flags.fetch_or(AsyncFinalValueSyncedBit, std::memory_order_release);
    }

    void MarkAsyncPublished() noexcept {
        async_cancel_flags.fetch_or(AsyncPublishedBit, std::memory_order_release);
    }

    /// The pages of this report count it: whoever writes it can now release them.
    void MarkPageProtected() noexcept {
        async_cancel_flags.fetch_or(AsyncPageProtectedBit, std::memory_order_release);
    }

    [[nodiscard]] bool IsPageProtected() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncPageProtectedBit) != 0;
    }

    /// A CPU read wrote this report before its fence retired.
    void MarkReadPublished() noexcept {
        async_cancel_flags.fetch_or(AsyncReadPublishedBit | FullByteMask(), std::memory_order_release);
    }

    [[nodiscard]] bool IsReadPublished() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncReadPublishedBit) != 0;
    }

    [[nodiscard]] uint16_t SkipByteMask() const noexcept {
        return static_cast<uint16_t>(async_cancel_flags.load(std::memory_order_acquire) &
                                AsyncSkipByteMaskBits);
    }

    /// Every byte of the report was overwritten by newer data: its writeback stores nothing.
    [[nodiscard]] bool IsFullyMasked() const noexcept {
        const uint16_t full = FullByteMask();
        return (SkipByteMask() & full) == full;
    }

    [[nodiscard]] bool IsAsyncInvalidated() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncInvalidatedBit) != 0;
    }

    [[nodiscard]] bool IsHostSynced() const noexcept {
        return (async_cancel_flags.load(std::memory_order_acquire) & AsyncHostSyncedBit) != 0;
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
    [[nodiscard]] bool HoldsKnownValue(DAddr read_addr, uint64_t read_size) const noexcept {
        return False(flags & QueryFlagBits::IsHostManaged) && IsFinalValueSynced() &&
               SkipByteMask() == 0 && read_addr >= guest_address &&
               read_addr + read_size <= guest_address + ValueSize();
    }

    /// This report, written after `older`, leaves nothing of its value.
    [[nodiscard]] bool ReplacesValueOf(const QueryBase& older) const noexcept {
        return older.guest_address == guest_address && older.ValueSize() <= ValueSize();
    }

private:
    /// Words of the value the byte mask touches
    [[nodiscard]] static constexpr uint32_t ValueWords(uint32_t byte_mask) noexcept {
        return ((byte_mask & 0x0FU) != 0 ? 1U : 0U) | ((byte_mask & 0xF0U) != 0 ? 2U : 0U);
    }

protected:
    // Default constructor
    QueryBase() = default;

    // Parameterized constructor
    QueryBase(DAddr address, QueryFlagBits flags_, uint64_t value_)
        : guest_address(address), flags(flags_), value{value_},
          async_cancel_flags{True(flags_ & QueryFlagBits::IsFinalValueSynced)
                                 ? AsyncFinalValueSyncedBit
                                 : 0U} {}
};

class GuestQuery : public QueryBase {
public:
    // Parameterized constructor
    GuestQuery(bool isLong, DAddr address, uint64_t queryValue)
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
    HostQueryBase(bool has_timestamp, DAddr address)
        : QueryBase(address, QueryFlagBits::IsHostManaged, 0), start_bank_id{}, size_banks{},
          start_slot{}, size_slots{} {
        if (has_timestamp) {
            flags |= QueryFlagBits::HasTimestamp;
        }
    }

    uint32_t start_bank_id{};
    uint32_t size_banks{};
    size_t start_slot{};
    size_t size_slots{};
};

} // namespace VideoCommon
