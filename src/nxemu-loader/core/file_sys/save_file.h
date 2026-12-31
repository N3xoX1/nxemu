// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "yuzu_common/fs/file.h"

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

namespace FileSys
{

// The files of a game's save, compressed one by one under their own names. Each is a Zstandard file
// that `zstd -d` can read, too: a skippable frame with our index, then one frame for each chunk, so a
// part can be read without the rest. A file without the index is one that is not compressed, from an
// older version or from another emulator.

// Where the next contents of a file are written before they take its place. The guest cannot use it.
constexpr std::string_view SaveStagingName = ".nxemu.tmp";

// Whether the files of the save at this path, relative to the NAND, are compressed. Those of the system
// are read without us, and cache storage is made to be streamed from.
bool IsCompressedSave(std::string_view save);

struct DamagedSaveFile : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// Reads a file as the guest wrote it. The constructor throws if it cannot be opened, DamagedSaveFile if its
// index is not whole.
class SaveFileReader
{
public:
    // may_be_compressed: false for a save that is not, whose files can hold anything.
    SaveFileReader(const std::filesystem::path & path, bool may_be_compressed);

    bool IsCompressed() const
    {
        return m_compressed;
    }

    uint64_t Size() const
    {
        return m_size;
    }

    // All of it, or false.
    bool Read(std::span<uint8_t> data, uint64_t offset);

    // Why Read failed: the bytes were read, but they are not those that were written.
    bool IsDamaged() const
    {
        return m_damaged;
    }

    void Close()
    {
        m_file.Close();
    }

private:
    friend class SaveFileWriter;

    uint64_t ChunkBytes(uint64_t chunk) const;
    // The frame as it is in the file.
    bool ReadFrame(uint64_t chunk, std::vector<uint8_t> & frame);
    bool LoadChunk(uint64_t chunk);

    Common::FS::IOFile m_file;
    uint64_t m_size = 0;
    bool m_compressed = false;
    bool m_damaged = false;
    // Where each frame begins, and the end of the last.
    std::vector<uint64_t> m_frames;
    std::vector<uint8_t> m_frame;
    std::vector<uint8_t> m_chunk;
    uint64_t m_chunk_index = UINT64_MAX;

    struct FreeContext
    {
        void operator()(ZSTD_DCtx_s * context) const;
    };
    // Made for the first chunk, and kept: it takes about 100 KiB.
    std::unique_ptr<ZSTD_DCtx_s, FreeContext> m_context;
};

// Writes the next contents of a file next to it, compressed: its first `keep` bytes as they are now, then
// zeros up to `size`, with the parts given to Write over them. Throws on every failure.
class SaveFileWriter
{
public:
    SaveFileWriter(const std::filesystem::path & target, uint64_t keep, uint64_t size);
    ~SaveFileWriter();

    SaveFileWriter(const SaveFileWriter &) = delete;
    SaveFileWriter & operator=(const SaveFileWriter &) = delete;

    // In the order of their offsets.
    void Write(uint64_t offset, std::span<const uint8_t> data);

    // Once it is on disk. It is for the caller to put it in the place of the target.
    const std::filesystem::path & Finish();

private:
    uint64_t ChunkBytes(uint64_t chunk) const;
    void LoadChunk();
    void NextChunk();
    void Compress(std::span<const uint8_t> chunk, std::vector<uint8_t> & frame);
    void Append(std::span<const uint8_t> frame);

    const std::filesystem::path m_target;
    const std::filesystem::path m_staging;
    const uint64_t m_keep;
    const uint64_t m_size;
    std::unique_ptr<SaveFileReader> m_old;
    Common::FS::IOFile m_file;
    std::vector<uint32_t> m_frame_sizes;
    // The chunk being made. Not loaded: nothing was written to it so far.
    std::vector<uint8_t> m_chunk;
    bool m_loaded = false;
    std::vector<uint8_t> m_frame;
    std::vector<uint8_t> m_zero_frame;

    struct FreeContext
    {
        void operator()(ZSTD_CCtx_s * context) const;
    };
    const std::unique_ptr<ZSTD_CCtx_s, FreeContext> m_context;
};

} // namespace FileSys
