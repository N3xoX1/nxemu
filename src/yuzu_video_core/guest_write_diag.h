// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Checks of the delayed GPU writes to guest memory, see yuzu_common/guest_write_journal.h

#pragma once

#include <atomic>
#include <cstring>

#include "yuzu_common/common_types.h"
#include "yuzu_common/guest_write_journal.h"
#include "yuzu_common/logging/log.h"

namespace VideoCommon {

/// Records a GPU write through a host pointer taken earlier, and reports it when the device
/// address no longer maps to that pointer: the guest memory moved or was freed since the write was
/// queued. Returns false when the write must be dropped.
template <typename DeviceMemory>
inline bool DiagDelayedWrite(DeviceMemory& device_memory, DAddr address, const u8* queued,
                             const void* data, size_t size,
                             Common::GuestWriteJournal::Source source) {
    namespace J = Common::GuestWriteJournal;
    const u8* const live = device_memory.template GetPointer<u8>(address);
    const u64 guest_va = device_memory.DiagCpuAddress(address);
    J::Record(source, guest_va, reinterpret_cast<u64>(queued), data, size, address);
    if (live == queued) [[likely]] {
        return true;
    }
    static std::atomic<u64> count{0};
    const u64 n = count.fetch_add(1, std::memory_order_relaxed);
    u64 value = 0;
    std::memcpy(&value, data, size < 8 ? size : 8);
    if (n < 64 || n % 1000 == 0) {
        LOG_ERROR(HW_GPU,
                  "[diag] stale delayed GPU write #{} ({}): device {:#x} queued host {:#x}, now "
                  "host {:#x}, guest va {:#x}, size {}, value {:#x}{}",
                  n, J::SourceName(static_cast<u16>(source)), address,
                  reinterpret_cast<u64>(queued), reinterpret_cast<u64>(live), guest_va, size,
                  value, J::SkipStaleWrites() ? ", dropped" : "");
    }
    return !J::SkipStaleWrites();
}

} // namespace VideoCommon
