/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "dynarmic/common/spin_lock.h"

namespace Dynarmic {

using VAddr = std::uint64_t;
using Vector = std::array<std::uint64_t, 2>;

class ExclusiveMonitor {
public:
    /// @param processor_count Maximum number of processors using this global
    ///                        exclusive monitor. Each processor must have a
    ///                        unique id.
    explicit ExclusiveMonitor(size_t processor_count);
    virtual ~ExclusiveMonitor();

    size_t GetProcessorCount() const;

    /// Marks a region containing [address, address+size) to be exclusive to
    /// processor processor_id.
    template<typename T, typename Function>
    T ReadAndMark(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        const VAddr masked_address = address & RESERVATION_GRANULE_MASK;

        T value;
        while (true) {
            const std::uint32_t sequence = BeginMark(processor_id, masked_address);
            value = op();
            if (EndMark(sequence)) {
                break;
            }
        }
        std::memcpy(reservations[processor_id].value.data(), &value, sizeof(T));
        return value;
    }

    /// Checks to see if processor processor_id has exclusive access to the
    /// specified region. If it does, executes the operation then clears
    /// the exclusive state for processors if their exclusive region(s)
    /// contain [address, address+size).
    template<typename T, typename Function>
    bool DoExclusiveOperation(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (!CheckAndClear(processor_id, address)) {
            return false;
        }

        T saved_value;
        std::memcpy(&saved_value, reservations[processor_id].value.data(), sizeof(T));
        const bool result = op(saved_value);

        EndExclusiveOperation();
        return result;
    }

    /// ReadAndMark and DoExclusiveOperation for Unsafe_IgnoreGlobalMonitor: only this
    /// processor's reservation is used, without the lock. op has to write with an atomic
    /// compare-and-swap against the value it gets.
    template<typename T, typename Function>
    T ReadAndMarkLocal(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        const T value = op();
        Reservation& reservation = reservations[processor_id];
        reservation.address = address & RESERVATION_GRANULE_MASK;
        std::memcpy(reservation.value.data(), &value, sizeof(T));
        return value;
    }

    template<typename T, typename Function>
    bool DoExclusiveOperationLocal(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        Reservation& reservation = reservations[processor_id];
        if (reservation.address != (address & RESERVATION_GRANULE_MASK)) {
            return false;
        }
        reservation.address = INVALID_EXCLUSIVE_ADDRESS;

        T saved_value;
        std::memcpy(&saved_value, reservation.value.data(), sizeof(T));
        return op(saved_value);
    }

    /// Unmark everything.
    void Clear();
    /// Unmark processor id
    void ClearProcessor(size_t processor_id);

private:
    bool CheckAndClear(size_t processor_id, VAddr address);
    void EndExclusiveOperation();

    /// Marks the address for processor_id before the value is read. EndMark returns false when
    /// the read may have overlapped an exclusive operation, in which case it has to be redone.
    std::uint32_t BeginMark(size_t processor_id, VAddr masked_address);
    bool EndMark(std::uint32_t sequence);

    void Lock();
    void Unlock();

    friend volatile int* GetExclusiveMonitorLockPointer(ExclusiveMonitor*);
    friend size_t GetExclusiveMonitorProcessorCount(ExclusiveMonitor*);
    friend VAddr* GetExclusiveMonitorAddressPointer(ExclusiveMonitor*, size_t index);
    friend Vector* GetExclusiveMonitorValuePointer(ExclusiveMonitor*, size_t index);

    static constexpr VAddr RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFFFull;
    static constexpr VAddr INVALID_EXCLUSIVE_ADDRESS = 0xDEAD'DEAD'DEAD'DEADull;
    /// What a processor writes on every exclusive read, away from what the others write. x64
    /// processors fetch lines in pairs, and some ARM ones have lines of 128 bytes.
    static constexpr std::size_t CACHE_LINES = 128;
    struct alignas(CACHE_LINES) Reservation {
        VAddr address = INVALID_EXCLUSIVE_ADDRESS;
        Vector value{};
    };

    alignas(CACHE_LINES) SpinLock lock;
    /// Odd while an exclusive operation is in progress.
    std::atomic<std::uint32_t> operation_sequence{0};
    alignas(CACHE_LINES) std::vector<Reservation> reservations;
};

}  // namespace Dynarmic
