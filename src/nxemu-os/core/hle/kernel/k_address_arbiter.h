// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/asserts.h"
#include <cstdint>
#include "core/hle/kernel/k_condition_variable.h"
#include "core/hle/kernel/svc_types.h"

union Result;

namespace Core {
class System;
}

namespace Kernel {

class KernelCore;

class KAddressArbiter {
public:
    using ThreadTree = KConditionVariable::ThreadTree;

    explicit KAddressArbiter(Core::System& system);
    ~KAddressArbiter();

    Result SignalToAddress(uint64_t addr, Svc::SignalType type, int32_t value, int32_t count) {
        switch (type) {
        case Svc::SignalType::Signal:
            R_RETURN(this->Signal(addr, count));
        case Svc::SignalType::SignalAndIncrementIfEqual:
            R_RETURN(this->SignalAndIncrementIfEqual(addr, value, count));
        case Svc::SignalType::SignalAndModifyByWaitingCountIfEqual:
            R_RETURN(this->SignalAndModifyByWaitingCountIfEqual(addr, value, count));
        default:
            UNREACHABLE();
        }
    }

    Result WaitForAddress(uint64_t addr, Svc::ArbitrationType type, int64_t value, int64_t timeout) {
        switch (type) {
        case Svc::ArbitrationType::WaitIfLessThan:
            R_RETURN(WaitIfLessThan(addr, static_cast<int32_t>(value), false, timeout));
        case Svc::ArbitrationType::DecrementAndWaitIfLessThan:
            R_RETURN(WaitIfLessThan(addr, static_cast<int32_t>(value), true, timeout));
        case Svc::ArbitrationType::WaitIfEqual:
            R_RETURN(WaitIfEqual<int32_t>(addr, static_cast<int32_t>(value), timeout));
        case Svc::ArbitrationType::WaitIfEqual64:
            R_RETURN(WaitIfEqual<int64_t>(addr, value, timeout));
        default:
            UNREACHABLE();
        }
    }

private:
    Result Signal(uint64_t addr, int32_t count);
    Result SignalAndIncrementIfEqual(uint64_t addr, int32_t value, int32_t count);
    Result SignalAndModifyByWaitingCountIfEqual(uint64_t addr, int32_t value, int32_t count);
    Result WaitIfLessThan(uint64_t addr, int32_t value, bool decrement, int64_t timeout);
    template <typename T>
    Result WaitIfEqual(uint64_t addr, T value, int64_t timeout);

private:
    ThreadTree m_tree;
    Core::System& m_system;
    KernelCore& m_kernel;
};

} // namespace Kernel
