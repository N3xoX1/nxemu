// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>

namespace Core
{
class System;
}

namespace Service::VI
{
class Container;
}

namespace SaveState
{

// While it exists, nothing of the emulated console runs: the threads of the game are at a stop point, the
// services have no request, the GPU has nothing left to do, and the time stands still.
class QuietScope
{
public:
    // Throws StateError when the game does not come to rest.
    explicit QuietScope(Core::System & system);
    ~QuietScope();
    QuietScope(const QuietScope &) = delete;
    QuietScope & operator=(const QuietScope &) = delete;

    // Lets the services work, then waits until all is at rest again. The time stands still meanwhile.
    void Settle();

private:
    // What still works, for the user, or null
    const char * WhatIsBusy() const;
    // The same once the time stands still. The GPU and the screen can wake the game, so they go first.
    const char * WhatIsBusyAtRest() const;
    // Notes in the log what keeps the game busy.
    void LogBusy() const;

    // What goes on without the threads of the game: the time, and the requests that a service put off
    void Stop(bool is_stopped);
    void PauseAgain();

    Core::System & m_system;
    std::shared_ptr<Service::VI::Container> m_display;
    const bool m_was_paused;
};

} // namespace SaveState
