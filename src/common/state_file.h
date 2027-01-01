// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/state_archive.h"

// The file of a save state: a few named streams, cut in blocks that several threads compress and
// decompress at once. A small stream can be read alone, for example to show a list of states.
namespace Common
{

struct StateFileStream
{
    struct Block
    {
        std::uint64_t offset = 0; // from the end of the directory
        std::uint32_t size = 0;   // compressed
        std::uint64_t hash = 0;   // of the compressed data

        void Serialize(StateArchive & ar)
        {
            ar(offset, size, hash);
        }
    };

    std::string name;
    std::uint64_t size = 0; // uncompressed
    std::vector<Block> blocks;

    void Serialize(StateArchive & ar)
    {
        ar(name, size, blocks);
    }
};

// A stream may be scattered in memory: it is the concatenation of its pieces.
class StateFileWriter
{
public:
    // Compresses now, so the memory may change as soon as this returns.
    void Add(std::string_view name, std::span<const std::span<const std::uint8_t>> pieces);
    void Add(std::string_view name, std::span<const std::uint8_t> data);

    std::uint64_t CompressedSize() const;

    // Replaces the file only once everything is on disk.
    void Write(const std::filesystem::path & path) const;

private:
    std::vector<StateFileStream> m_streams;
    std::vector<std::vector<std::uint8_t>> m_blocks;
    std::uint64_t m_size = 0;
};

// Throws StateError when the file is not a state or is damaged. The file stays open, and Windows lets
// nobody change it until then.
class StateFileReader
{
public:
    explicit StateFileReader(const std::filesystem::path & path);
    ~StateFileReader();

    // Reads the whole file, so that a damaged one is found before anything uses it.
    void Verify() const;

    std::vector<std::uint8_t> Read(std::string_view name) const;
    // The pieces must have the size of the stream together.
    void Read(std::string_view name, std::span<const std::span<std::uint8_t>> pieces) const;

private:
    class File;

    const StateFileStream & Find(std::string_view name) const;
    void ReadBlock(const StateFileStream::Block & block, std::vector<std::uint8_t> & compressed) const;

    std::unique_ptr<File> m_file;
    std::vector<StateFileStream> m_streams;
    std::uint64_t m_data_start = 0;
};

} // namespace Common
