/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/interface/exclusive_monitor.h"

#include <algorithm>

#include <mcl/assert.hpp>

namespace Dynarmic {

ExclusiveMonitor::ExclusiveMonitor(size_t processor_count) : 
    reservations(processor_count)
{
}

ExclusiveMonitor::~ExclusiveMonitor()
{
}

size_t ExclusiveMonitor::GetProcessorCount() const
{
    return reservations.size();
}

void ExclusiveMonitor::Lock()
{
    lock.Lock();
}

void ExclusiveMonitor::Unlock()
{
    lock.Unlock();
}

// Emitted code takes the lock directly, so marking stays under the lock on this backend.
std::uint32_t ExclusiveMonitor::BeginMark(size_t processor_id, VAddr masked_address)
{
    Lock();
    reservations[processor_id].address = masked_address;
    return 0;
}

bool ExclusiveMonitor::EndMark(std::uint32_t)
{
    Unlock();
    return true;
}

void ExclusiveMonitor::EndExclusiveOperation()
{
    Unlock();
}

bool ExclusiveMonitor::CheckAndClear(size_t processor_id, VAddr address)
{
    const VAddr masked_address = address & RESERVATION_GRANULE_MASK;

    Lock();
    if (reservations[processor_id].address != masked_address)
    {
        Unlock();
        return false;
    }

    for (Reservation& other : reservations)
    {
        if (other.address == masked_address)
        {
            other.address = INVALID_EXCLUSIVE_ADDRESS;
        }
    }
    return true;
}

void ExclusiveMonitor::Clear()
{
    Lock();
    for (Reservation& reservation : reservations)
    {
        reservation.address = INVALID_EXCLUSIVE_ADDRESS;
    }
    Unlock();
}

void ExclusiveMonitor::ClearProcessor(size_t processor_id)
{
    Lock();
    reservations[processor_id].address = INVALID_EXCLUSIVE_ADDRESS;
    Unlock();
}

}  // namespace Dynarmic
