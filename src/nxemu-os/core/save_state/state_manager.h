// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>

namespace Core
{
class System;
}

namespace Common
{
class StateArchive;
class StateFileReader;
} // namespace Common

namespace SaveState
{

class QuietScope;

// Saves and loads the state of the running game. Every function stops the game while it works, throws
// Common::StateError with a reason for the user, and is for a host thread that the game does not need.
class Manager
{
public:
    explicit Manager(Core::System & system);

    void Save(const std::filesystem::path & path);
    void Load(const std::filesystem::path & path);

private:
    void Reset(QuietScope & quiet);
    void Restore(QuietScope & quiet, const Common::StateFileReader & file);
    void SerializeHeader(Common::StateArchive & ar);
    void SerializeKernel(Common::StateArchive & ar);
    void SerializeTime(Common::StateArchive & ar);
    void SerializeInputMovie(Common::StateArchive & ar);
    void SerializeSaveData(Common::StateArchive & ar);

    Core::System & m_system;
};

} // namespace SaveState
