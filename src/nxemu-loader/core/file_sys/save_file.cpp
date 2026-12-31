// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/save_file.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

#include <zstd.h>

#include "common/cityhash.h"
#include "yuzu_common/fs/fs_util.h"

namespace FileSys
{

namespace
{

namespace fs = std::filesystem;
using Common::FS::FileAccessMode;
using Common::FS::FileShareFlag;
using Common::FS::FileType;

constexpr uint64_t ChunkSize = 0x10000;
constexpr int CompressionLevel = 3;
// One of those that every Zstandard decoder skips.
constexpr uint32_t SkippableFrame = 0x184D2A5E;
constexpr std::array<char, 8> Signature{'N', 'X', 'S', 'A', 'V', 'E', 'Z', '1'};

// Before the frames: this, the size of each frame (uint32_t), and a hash of both (uint64_t).
struct Header
{
    uint32_t skippable_frame;
    uint32_t skippable_size; // of all that follows, up to the first frame
    std::array<char, 8> signature;
    uint64_t size;
    uint32_t chunk_size;
    uint32_t chunk_count;
};
static_assert(sizeof(Header) == 32);

[[noreturn]] void Fail(const char * operation, const fs::path & path)
{
    throw std::runtime_error(std::string(operation) + " " + Common::FS::PathToUTF8String(path));
}

uint64_t ChunkCount(uint64_t size)
{
    return size / ChunkSize + (size % ChunkSize != 0 ? 1 : 0);
}

uint64_t IndexSize(uint64_t chunk_count)
{
    return sizeof(Header) + chunk_count * sizeof(uint32_t) + sizeof(uint64_t);
}

uint64_t IndexHash(const Header & header, const std::vector<uint32_t> & frame_sizes)
{
    const uint64_t hash = Common::CityHash64(reinterpret_cast<const char *>(&header), sizeof(header));
    return Common::CityHash64WithSeed(reinterpret_cast<const char *>(frame_sizes.data()), frame_sizes.size() * sizeof(uint32_t), hash);
}

} // namespace

bool IsCompressedSave(std::string_view save)
{
    return save.starts_with("user/save/") && !save.starts_with("user/save/cache/");
}

SaveFileReader::SaveFileReader(const fs::path & path, bool may_be_compressed) :
    m_file(path, FileAccessMode::Read, FileType::BinaryFile, FileShareFlag::ShareReadWrite)
{
    if (!m_file.IsOpen() || !fs::is_regular_file(path))
    {
        Fail("Open", path);
    }
    m_size = m_file.GetSize();
    Header header{};
    if (!may_be_compressed || m_size < IndexSize(0))
    {
        return;
    }
    // Its bytes would be taken for those of the guest.
    if (!m_file.ReadObject(header))
    {
        Fail("Read", path);
    }
    if (header.skippable_frame != SkippableFrame || header.signature != Signature)
    {
        return;
    }
    // Checked before anything of that size is allocated.
    const uint64_t index_size = IndexSize(header.chunk_count);
    if (header.chunk_size != ChunkSize || header.chunk_count != ChunkCount(header.size) || index_size > m_size ||
        header.skippable_size != index_size - 2 * sizeof(uint32_t))
    {
        throw DamagedSaveFile("Damaged save file " + Common::FS::PathToUTF8String(path));
    }
    std::vector<uint32_t> frame_sizes(header.chunk_count);
    uint64_t hash = 0;
    if (m_file.ReadSpan(std::span{frame_sizes}) != frame_sizes.size() || !m_file.ReadObject(hash))
    {
        Fail("Read", path);
    }
    if (hash != IndexHash(header, frame_sizes))
    {
        throw DamagedSaveFile("Damaged save file " + Common::FS::PathToUTF8String(path));
    }
    m_frames.reserve(frame_sizes.size() + 1);
    m_frames.push_back(index_size);
    for (const uint32_t frame_size : frame_sizes)
    {
        m_frames.push_back(m_frames.back() + frame_size);
    }
    if (m_frames.back() != m_size)
    {
        throw DamagedSaveFile("Damaged save file " + Common::FS::PathToUTF8String(path));
    }
    m_size = header.size;
    m_compressed = true;
}

bool SaveFileReader::Read(std::span<uint8_t> data, uint64_t offset)
{
    if (data.empty())
    {
        return true;
    }
    if (offset > m_size || data.size() > m_size - offset)
    {
        return false;
    }
    if (!m_compressed)
    {
        return m_file.Seek(static_cast<int64_t>(offset)) && m_file.ReadSpan(data) == data.size();
    }
    while (!data.empty())
    {
        const uint64_t inside = offset % ChunkSize;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(data.size(), ChunkSize - inside));
        if (!LoadChunk(offset / ChunkSize))
        {
            return false;
        }
        std::memcpy(data.data(), m_chunk.data() + inside, count);
        data = data.subspan(count);
        offset += count;
    }
    return true;
}

uint64_t SaveFileReader::ChunkBytes(uint64_t chunk) const
{
    return std::min(ChunkSize, m_size - chunk * ChunkSize);
}

bool SaveFileReader::ReadFrame(uint64_t chunk, std::vector<uint8_t> & frame)
{
    frame.resize(static_cast<size_t>(m_frames[chunk + 1] - m_frames[chunk]));
    return m_file.Seek(static_cast<int64_t>(m_frames[chunk])) && m_file.ReadSpan(std::span{frame}) == frame.size();
}

bool SaveFileReader::LoadChunk(uint64_t chunk)
{
    if (chunk == m_chunk_index)
    {
        return true;
    }
    m_chunk_index = UINT64_MAX;
    m_chunk.resize(static_cast<size_t>(ChunkBytes(chunk)));
    if (!ReadFrame(chunk, m_frame))
    {
        return false;
    }
    if (!m_context)
    {
        m_context.reset(ZSTD_createDCtx());
    }
    if (ZSTD_decompressDCtx(m_context.get(), m_chunk.data(), m_chunk.size(), m_frame.data(), m_frame.size()) != m_chunk.size())
    {
        m_damaged = true;
        return false;
    }
    m_chunk_index = chunk;
    return true;
}

void SaveFileReader::FreeContext::operator()(ZSTD_DCtx_s * context) const
{
    ZSTD_freeDCtx(context);
}

SaveFileWriter::SaveFileWriter(const fs::path & target, uint64_t keep, uint64_t size) :
    m_target(target),
    m_staging(target.parent_path() / SaveStagingName),
    m_keep(keep),
    m_size(size),
    m_context(ZSTD_createCCtx())
{
    // The size of the index is a uint32_t. No save comes near.
    if (ChunkCount(size) > 0x10000000)
    {
        Fail("File too large", target);
    }
    // Its owner may have deleted it since the commit.
    if (keep != 0 && fs::exists(target))
    {
        m_old = std::make_unique<SaveFileReader>(target, true);
    }
    m_file.Open(m_staging, FileAccessMode::Write, FileType::BinaryFile, FileShareFlag::ShareReadWrite);
    // An empty file has no index: there is nothing to compress.
    if (!m_file.IsOpen() || (size != 0 && !m_file.Seek(static_cast<int64_t>(IndexSize(ChunkCount(size))))))
    {
        Fail("Create", m_staging);
    }
}

SaveFileWriter::~SaveFileWriter()
{
    m_file.Close();
    std::error_code ignored;
    fs::remove(m_staging, ignored);
}

uint64_t SaveFileWriter::ChunkBytes(uint64_t chunk) const
{
    return std::min(ChunkSize, m_size - chunk * ChunkSize);
}

void SaveFileWriter::LoadChunk()
{
    if (m_loaded)
    {
        return;
    }
    const uint64_t begin = m_frame_sizes.size() * ChunkSize;
    m_chunk.assign(static_cast<size_t>(ChunkBytes(m_frame_sizes.size())), 0);
    // The file may be shorter than what is kept of it, when this commit is applied again.
    const uint64_t available = m_old ? std::min(m_keep, m_old->Size()) : 0;
    const uint64_t kept = available > begin ? std::min<uint64_t>(available - begin, m_chunk.size()) : 0;
    if (kept != 0 && !m_old->Read(std::span{m_chunk}.first(static_cast<size_t>(kept)), begin))
    {
        Fail("Read", m_target);
    }
    m_loaded = true;
}

void SaveFileWriter::NextChunk()
{
    const uint64_t chunk = m_frame_sizes.size();
    const uint64_t begin = chunk * ChunkSize;
    const uint64_t bytes = ChunkBytes(chunk);
    const uint64_t available = m_old ? std::min(m_keep, m_old->Size()) : 0;
    if (!m_loaded && available <= begin && bytes == ChunkSize)
    {
        if (m_zero_frame.empty())
        {
            Compress(std::vector<uint8_t>(ChunkSize), m_zero_frame);
        }
        Append(m_zero_frame);
        return;
    }
    if (!m_loaded && available >= begin + bytes && m_old->IsCompressed() && m_old->ChunkBytes(chunk) == bytes)
    {
        if (!m_old->ReadFrame(chunk, m_frame))
        {
            Fail("Read", m_target);
        }
        Append(m_frame);
        return;
    }
    LoadChunk();
    Compress(m_chunk, m_frame);
    Append(m_frame);
    m_loaded = false;
}

void SaveFileWriter::FreeContext::operator()(ZSTD_CCtx_s * context) const
{
    ZSTD_freeCCtx(context);
}

void SaveFileWriter::Compress(std::span<const uint8_t> chunk, std::vector<uint8_t> & frame)
{
    frame.resize(ZSTD_compressBound(chunk.size()));
    ZSTD_CCtx_setParameter(m_context.get(), ZSTD_c_compressionLevel, CompressionLevel);
    ZSTD_CCtx_setParameter(m_context.get(), ZSTD_c_checksumFlag, 1);
    const size_t size = ZSTD_compress2(m_context.get(), frame.data(), frame.size(), chunk.data(), chunk.size());
    if (ZSTD_isError(size))
    {
        throw std::runtime_error(std::string("Compress save data: ") + ZSTD_getErrorName(size));
    }
    frame.resize(size);
}

void SaveFileWriter::Append(std::span<const uint8_t> frame)
{
    if (m_file.WriteSpan(frame) != frame.size())
    {
        Fail("Write", m_staging);
    }
    m_frame_sizes.push_back(static_cast<uint32_t>(frame.size()));
}

void SaveFileWriter::Write(uint64_t offset, std::span<const uint8_t> data)
{
    if (offset / ChunkSize < m_frame_sizes.size() || offset > m_size || data.size() > m_size - offset)
    {
        Fail("Write out of order", m_target);
    }
    while (!data.empty())
    {
        while (m_frame_sizes.size() < offset / ChunkSize)
        {
            NextChunk();
        }
        LoadChunk();
        const uint64_t inside = offset % ChunkSize;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(data.size(), ChunkSize - inside));
        std::memcpy(m_chunk.data() + inside, data.data(), count);
        data = data.subspan(count);
        offset += count;
    }
}

const fs::path & SaveFileWriter::Finish()
{
    if (m_size != 0)
    {
        const uint64_t count = ChunkCount(m_size);
        while (m_frame_sizes.size() < count)
        {
            NextChunk();
        }
        const Header header{SkippableFrame,
                            static_cast<uint32_t>(IndexSize(count) - 2 * sizeof(uint32_t)),
                            Signature,
                            m_size,
                            static_cast<uint32_t>(ChunkSize),
                            static_cast<uint32_t>(count)};
        const uint64_t hash = IndexHash(header, m_frame_sizes);
        if (!m_file.Seek(0) || !m_file.WriteObject(header) || m_file.WriteSpan(std::span<const uint32_t>{m_frame_sizes}) != m_frame_sizes.size() ||
            !m_file.WriteObject(hash))
        {
            Fail("Write", m_staging);
        }
    }
    const bool written = m_file.Commit();
    m_file.Close();
    m_old.reset();
    if (!written)
    {
        Fail("Flush", m_staging);
    }
    return m_staging;
}

} // namespace FileSys
