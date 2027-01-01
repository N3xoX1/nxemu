// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/kernel/kernel.h"

namespace Kernel {

KAutoObject* KAutoObject::Create(KAutoObject* obj) {
    obj->m_ref_count = 1;
    obj->m_serial.store(0, std::memory_order_relaxed);
    return obj;
}

uint64_t KAutoObject::GetSerial() {
    static std::atomic<uint64_t> next_serial{1};
    uint64_t serial = m_serial.load(std::memory_order_relaxed);
    if (serial == 0) {
        const uint64_t new_serial = next_serial.fetch_add(1, std::memory_order_relaxed);
        if (m_serial.compare_exchange_strong(serial, new_serial, std::memory_order_relaxed)) {
            serial = new_serial;
        }
    }
    return serial;
}

void KAutoObject::RegisterWithKernel() {
    m_kernel.RegisterKernelObject(this);
}

void KAutoObject::UnregisterWithKernel(KernelCore& kernel, KAutoObject* self) {
    kernel.UnregisterKernelObject(self);
}

} // namespace Kernel
