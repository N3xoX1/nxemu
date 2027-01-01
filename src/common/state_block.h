// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <vector>

#include "common/state_archive.h"

// A part of a save state that another module keeps. Containers and exceptions stay inside a module, so
// the part crosses its interface as one block of bytes, and an error as a text.
namespace Common
{

using StateBlockWriter = void (*)(const std::uint8_t * data, std::uint64_t size, void * user_data);

// Returns false and writes the reason when the work throws.
template <typename Work>
bool ReportStateError(char * error, std::uint32_t error_size, Work && work)
{
    try
    {
        work();
        return true;
    }
    catch (const std::exception & exception)
    {
        std::snprintf(error, error_size, "%s", exception.what());
        return false;
    }
}

// For the module that keeps the part: serialize(ar) saves it to a block, or loads it from one.
template <typename Serialize>
bool SaveStateBlock(StateBlockWriter write, void * user_data, char * error, std::uint32_t error_size, Serialize && serialize)
{
    return ReportStateError(error, error_size, [&] {
        StateArchive ar;
        serialize(ar);
        const std::vector<std::uint8_t> block = ar.TakeData();
        write(block.data(), block.size(), user_data);
    });
}

template <typename Serialize>
bool LoadStateBlock(const std::uint8_t * data, std::uint64_t size, char * error, std::uint32_t error_size, Serialize && serialize)
{
    return ReportStateError(error, error_size, [&] {
        StateArchive ar{std::span<const std::uint8_t>{data, static_cast<std::size_t>(size)}};
        serialize(ar);
    });
}

// For the module that makes the state: puts the block in the archive, or gives it back. The two functions
// are those of the interface: save(write, user_data, error, error_size) and load(data, size, error, error_size).
template <typename SaveBlock, typename LoadBlock>
void SerializeStateBlock(StateArchive & ar, SaveBlock && save, LoadBlock && load)
{
    std::vector<std::uint8_t> block;
    std::array<char, 256> error{};
    const std::uint32_t error_size = static_cast<std::uint32_t>(error.size());
    if (ar.IsSaving())
    {
        const StateBlockWriter write = [](const std::uint8_t * data, std::uint64_t size, void * user_data) {
            static_cast<std::vector<std::uint8_t> *>(user_data)->assign(data, data + size);
        };
        if (!save(write, &block, error.data(), error_size))
        {
            throw StateError(error.data());
        }
    }
    ar(block);
    if (ar.IsLoading() && !load(block.data(), block.size(), error.data(), error_size))
    {
        throw StateError(error.data());
    }
}

} // namespace Common
