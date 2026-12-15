// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nxemu-module-spec/cpu.h>

#if defined(__linux__) && !defined(__ANDROID__)

class ScopedJitExecution {
public:
    explicit ScopedJitExecution(IKernelProcess * process);
    ~ScopedJitExecution();
    static void RegisterHandler();
};

#else

class ScopedJitExecution {
public:
    explicit ScopedJitExecution(IKernelProcess * /*process*/)
    {
    }
    ~ScopedJitExecution() {}
    static void RegisterHandler() {}
};

#endif
