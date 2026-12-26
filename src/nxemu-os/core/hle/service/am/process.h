// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Kernel {
class KProcess;
}

namespace Core {
class System;
}

namespace Service::AM {

class Process {
public:
    explicit Process(Core::System& system);
    ~Process();

    bool Initialize(uint64_t program_id);
    void Finalize();

    bool Run();
    void Terminate();

    bool IsInitialized() const {
        return m_process != nullptr;
    }
    uint64_t GetProcessId() const;
    uint64_t GetProgramId() const {
        return m_program_id;
    }
    Kernel::KProcess* GetProcess() const {
        return m_process;
    }

private:
    Core::System& m_system;
    Kernel::KProcess* m_process{};
    int32_t m_main_thread_priority{};
    uint64_t m_main_thread_stack_size{};
    uint64_t m_program_id{};
    bool m_process_started{};
};

} // namespace Service::AM
