// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include "core/hle/kernel/k_thread.h"

namespace Kernel {

class KernelCore;
class KLightLock;

class KLightConditionVariable {
public:
    explicit KLightConditionVariable(KernelCore& kernel) : m_kernel{kernel} {}

    void Wait(KLightLock* lock, int64_t timeout = -1, bool allow_terminating_thread = true);
    void Broadcast();

private:
    KernelCore& m_kernel;
    KThread::WaiterList m_wait_list{};
};
} // namespace Kernel
