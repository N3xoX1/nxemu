/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <bit>
#include <cstddef>
#include <cstring>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

#include "cpu_halt_reason.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/atomic_op.h"

namespace Dynarmic::Backend
{

// MemoryWriteExclusive is an atomic compare-and-swap on guest memory, so these loops stay atomic
// against every other access.

template <typename T>
T ReadMemoryViaCallbacks(A64::UserCallbacks & callbacks, u64 vaddr)
{
    if constexpr (sizeof(T) == 1)
    {
        return callbacks.MemoryRead8(vaddr);
    }
    else if constexpr (sizeof(T) == 2)
    {
        return callbacks.MemoryRead16(vaddr);
    }
    else if constexpr (sizeof(T) == 4)
    {
        return callbacks.MemoryRead32(vaddr);
    }
    else if constexpr (sizeof(T) == 8)
    {
        return callbacks.MemoryRead64(vaddr);
    }
    else
    {
        return callbacks.MemoryRead128(vaddr);
    }
}

template <typename T>
bool CompareAndWriteViaCallbacks(A64::UserCallbacks & callbacks, u64 vaddr, T value, T expected)
{
    if constexpr (sizeof(T) == 1)
    {
        return callbacks.MemoryWriteExclusive8(vaddr, value, expected);
    }
    else if constexpr (sizeof(T) == 2)
    {
        return callbacks.MemoryWriteExclusive16(vaddr, value, expected);
    }
    else if constexpr (sizeof(T) == 4)
    {
        return callbacks.MemoryWriteExclusive32(vaddr, value, expected);
    }
    else if constexpr (sizeof(T) == 8)
    {
        return callbacks.MemoryWriteExclusive64(vaddr, value, expected);
    }
    else
    {
        return callbacks.MemoryWriteExclusive128(vaddr, value, expected);
    }
}

// A write the callbacks refuse for an abort would otherwise be retried forever
inline bool DataAbortRaised(const volatile u32 * halt_reason)
{
    return (*halt_reason & static_cast<u32>(CpuHaltReason::DataAbort)) != 0;
}

inline void RaiseDataAbort(volatile u32 * halt_reason)
{
    Atomic::Or(halt_reason, static_cast<u32>(CpuHaltReason::DataAbort));
}

constexpr u64 single_copy_atomic_block = 16;

inline bool AtomicAccessIsAligned(A64::ArchFeature features, u64 vaddr, std::size_t bytes)
{
    if ((features & A64::ArchFeature::LSE2) == A64::ArchFeature::LSE2)
    {
        return (vaddr % single_copy_atomic_block) + bytes <= single_copy_atomic_block;
    }
    return vaddr % bytes == 0;
}

// Every failed attempt means another writer changed the memory in between. Callbacks that refuse
// every exclusive write would otherwise hang the guest.
constexpr int max_compare_and_write_attempts = 1 << 20;

inline void CountFailedCompareAndWrite(int & failed_attempts)
{
    ASSERT_MSG(++failed_attempts < max_compare_and_write_attempts,
               "MemoryWriteExclusive keeps failing; the callbacks must implement it");
}

static_assert(std::endian::native == std::endian::little,
              "byte k of a block in memory is byte k of its Vector");

template <typename T>
T ReadFromBlock(const A64::Vector & block, std::size_t offset)
{
    T value{};
    std::memcpy(&value, reinterpret_cast<const u8 *>(block.data()) + offset, sizeof(T));
    return value;
}

template <typename T>
A64::Vector WriteToBlock(A64::Vector block, std::size_t offset, T value)
{
    std::memcpy(reinterpret_cast<u8 *>(block.data()) + offset, &value, sizeof(T));
    return block;
}

// Host atomics need aligned addresses. An unaligned access that FEAT_LSE2 allows stays inside one
// aligned 16-byte block, so a compare-and-swap of the whole block keeps it atomic.
template <typename T>
T AtomicMemoryInBlock(A64::UserCallbacks & callbacks, volatile u32 * halt_reason, u64 vaddr,
                      T operand, IR::AtomicOp op)
{
    const u64 block_address = vaddr - vaddr % single_copy_atomic_block;
    const std::size_t offset = static_cast<std::size_t>(vaddr - block_address);
    int failed_attempts = 0;
    while (true)
    {
        const A64::Vector old_block = callbacks.MemoryRead128(block_address);
        const T old_value = ReadFromBlock<T>(old_block, offset);
        const A64::Vector new_block = WriteToBlock(old_block, offset, IR::ApplyAtomicOp(op, old_value, operand));
        if (callbacks.MemoryWriteExclusive128(block_address, new_block, old_block) || DataAbortRaised(halt_reason))
        {
            return old_value;
        }
        CountFailedCompareAndWrite(failed_attempts);
    }
}

template <typename T>
T CompareAndSwapInBlock(A64::UserCallbacks & callbacks, volatile u32 * halt_reason, u64 vaddr,
                        T expected, T desired)
{
    const u64 block_address = vaddr - vaddr % single_copy_atomic_block;
    const std::size_t offset = static_cast<std::size_t>(vaddr - block_address);
    int failed_attempts = 0;
    while (true)
    {
        const A64::Vector old_block = callbacks.MemoryRead128(block_address);
        const T current = ReadFromBlock<T>(old_block, offset);
        // On a failed compare the block is written over itself, which proves memory held current
        const A64::Vector new_block = current == expected ? WriteToBlock(old_block, offset, desired) : old_block;
        if (callbacks.MemoryWriteExclusive128(block_address, new_block, old_block) || DataAbortRaised(halt_reason))
        {
            return current;
        }
        CountFailedCompareAndWrite(failed_attempts);
    }
}

template <typename T>
T AtomicMemoryViaCallbacks(A64::UserCallbacks & callbacks, A64::ArchFeature features,
                           volatile u32 * halt_reason, u64 vaddr, T operand, IR::AtomicOp op)
{
    if (!AtomicAccessIsAligned(features, vaddr, sizeof(T)))
    {
        RaiseDataAbort(halt_reason);
        return T{};
    }
    if (vaddr % sizeof(T) != 0)
    {
        return AtomicMemoryInBlock<T>(callbacks, halt_reason, vaddr, operand, op);
    }
    T old_value = ReadMemoryViaCallbacks<T>(callbacks, vaddr);
    int failed_attempts = 0;
    while (true)
    {
        const T new_value = IR::ApplyAtomicOp(op, old_value, operand);
        if (CompareAndWriteViaCallbacks<T>(callbacks, vaddr, new_value, old_value) || DataAbortRaised(halt_reason))
        {
            break;
        }
        CountFailedCompareAndWrite(failed_attempts);
        old_value = ReadMemoryViaCallbacks<T>(callbacks, vaddr);
    }
    return old_value;
}

template <typename T>
T CompareAndSwapViaCallbacks(A64::UserCallbacks & callbacks, A64::ArchFeature features,
                             volatile u32 * halt_reason, u64 vaddr, T expected, T desired)
{
    if (!AtomicAccessIsAligned(features, vaddr, sizeof(T)))
    {
        RaiseDataAbort(halt_reason);
        return expected;
    }
    if constexpr (sizeof(T) < sizeof(A64::Vector))
    {
        if (vaddr % sizeof(T) != 0)
        {
            return CompareAndSwapInBlock<T>(callbacks, halt_reason, vaddr, expected, desired);
        }
    }
    int failed_attempts = 0;
    while (true)
    {
        // Callbacks may bring memory up to date only on a read, so the compare follows one
        const T current = ReadMemoryViaCallbacks<T>(callbacks, vaddr);
        if (current != expected)
        {
            // A 128-bit read can tear: writing the value over itself proves memory held it.
            if constexpr (sizeof(T) == 16)
            {
                if (!CompareAndWriteViaCallbacks<T>(callbacks, vaddr, current, current) && !DataAbortRaised(halt_reason))
                {
                    CountFailedCompareAndWrite(failed_attempts);
                    continue;
                }
            }
            return current;
        }
        if (CompareAndWriteViaCallbacks<T>(callbacks, vaddr, desired, expected) || DataAbortRaised(halt_reason))
        {
            return expected;
        }
        CountFailedCompareAndWrite(failed_attempts);
    }
}

} // namespace Dynarmic::Backend
