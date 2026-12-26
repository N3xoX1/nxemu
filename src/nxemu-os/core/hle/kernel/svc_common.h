// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include "common/literals.h"

namespace Kernel {
using Handle = uint32_t;
}

namespace Kernel::Svc {

using namespace Common::Literals;

constexpr inline int32_t ArgumentHandleCountMax = 0x40;

constexpr inline uint32_t HandleWaitMask = 1u << 30;

constexpr inline int64_t WaitInfinite = -1;

constexpr inline std::size_t HeapSizeAlignment = 2_MiB;

constexpr inline Handle InvalidHandle = Handle(0);

enum PseudoHandle : Handle {
    CurrentThread = 0xFFFF8000,
    CurrentProcess = 0xFFFF8001,
};

constexpr bool IsPseudoHandle(Handle handle) {
    return handle == PseudoHandle::CurrentProcess || handle == PseudoHandle::CurrentThread;
}

} // namespace Kernel::Svc
