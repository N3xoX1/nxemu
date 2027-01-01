// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>

namespace Kernel
{
class KernelCore;
class KProcess;
class KThread;
} // namespace Kernel

namespace SaveState
{

// Holds the threads of a process where a state can describe them: just before an instruction, or in a
// system call that can be made again. A thread that waits in the kernel is not touched. If its wait ends,
// it finishes the system call and is held after it.
class StopPoint
{
public:
    explicit StopPoint(Kernel::KProcess & process, Kernel::KernelCore & kernel) :
        m_process(process),
        m_kernel(kernel)
    {
    }

    bool IsClosed() const
    {
        return m_closed.load(std::memory_order_acquire);
    }

    // Called by a guest thread between two runs of guest code. Returns false when the thread has to run
    // a little more, since it was stopped in the middle of an instruction that native code replaces.
    bool Hold(Kernel::KThread & thread);

    // The other functions are for a host thread that is registered in the kernel.
    void Close();
    void Open();
    bool AllHeld();
    // Notes in the log what the threads do that are not held, to find why a game cannot be saved.
    void LogRunning();

private:
    Kernel::KProcess & m_process;
    Kernel::KernelCore & m_kernel;
    std::atomic<bool> m_closed{false};
    std::atomic<bool> m_has_to_retry{false};
};

} // namespace SaveState
