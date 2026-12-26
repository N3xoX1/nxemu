// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Kernel {

class KernelCore;

namespace KInterruptManager {
void HandleInterrupt(KernelCore& kernel, int32_t core_id);
void SendInterProcessorInterrupt(KernelCore& kernel, uint64_t core_mask);

} // namespace KInterruptManager

} // namespace Kernel
