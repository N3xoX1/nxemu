// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Common
{
class StateArchive;
class StateFileReader;
class StateFileWriter;
} // namespace Common

namespace Core
{
class DeviceMemory;
class System;
} // namespace Core

namespace SaveState
{

// The content of the physical pages that the game uses. Pages full of zeros are only noted. When loading,
// the kernel must already know which pages the loaded game uses.
class MemoryImage
{
public:
    explicit MemoryImage(Core::System & system);

    void Save(Common::StateArchive & ar, Common::StateFileWriter & file);
    void Load(Common::StateArchive & ar, const Common::StateFileReader & file);

private:
    struct Piece
    {
        std::size_t offset; // in the memory of the console
        std::size_t size;
    };

    void AddUsed(std::size_t begin, std::size_t end);
    std::span<std::uint8_t> Data(const Piece & piece) const;

    Core::DeviceMemory & m_memory;
    std::vector<Piece> m_pieces; // sorted
};

} // namespace SaveState
