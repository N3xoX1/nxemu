// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

namespace Core
{
class System;
}

namespace Kernel
{
class KAutoObject;
class KernelCore;
class KProcess;
class KSession;
} // namespace Kernel

namespace Service
{
class SessionRequestHandler;
}

namespace SaveState
{

class Archive;
class ObjectGraph;
struct Replay;

// How a kind of kernel object is saved and made again
struct ObjectKind
{
    // Is in the state files: do not change it.
    const char * name;
    bool (*matches)(ObjectGraph & graph, Kernel::KAutoObject & object);
    // What is needed to make the object
    void (*describe)(Archive & ar, Kernel::KAutoObject & object);
    Kernel::KAutoObject * (*make)(Archive & ar);
    // What changes during the life of the object, saved and loaded by the same function. May be null.
    void (*content)(Archive & ar, Kernel::KAutoObject & object);
    // Drops the references that make has got. May be null.
    void (*release)(Kernel::KAutoObject & object);
};

const ObjectKind * FindKind(ObjectGraph & graph, Kernel::KAutoObject & object);
const ObjectKind * KindNamed(const std::string & name);

// Both run on a thread of a service, which owns the session.
Kernel::KSession * CreateSession(Kernel::KernelCore & kernel);
// Sends a request again. The handlers that it returns are in the replay.
void SendRequest(Core::System & system, Kernel::KProcess & process, Service::SessionRequestHandler & target, Replay & replay);

} // namespace SaveState
