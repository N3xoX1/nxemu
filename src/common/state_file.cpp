// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/state_file.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <system_error>

#include <zstd.h>

#include "common/cityhash.h"
#include "common/durable_file.h"
#include "common/parallel_for.h"

namespace Common
{
namespace
{

// Change it when the layout of the file itself changes. The streams have their own versions.
constexpr std::array<char, 8> Magic{'N', 'X', 'S', 'T', 'A', 'T', 'E', '1'};
constexpr std::size_t BlockSize = 1024 * 1024;
constexpr std::uint32_t MaxDirectorySize = 64 * 1024 * 1024;
// The memory of a game compresses well at the fastest level; a higher one mostly makes the pause longer.
constexpr int CompressionLevel = 1;

struct Header
{
    std::array<char, 8> magic;
    std::uint32_t directory_size; // compressed
    std::uint32_t directory_raw_size;
};

[[noreturn]] void ThrowDamaged()
{
    throw StateError("The state file is damaged");
}

std::uint64_t HashOf(std::span<const std::uint8_t> data)
{
    return CityHash64(reinterpret_cast<const char *>(data.data()), data.size());
}

struct FreeContext
{
    void operator()(ZSTD_CCtx * context) const
    {
        ZSTD_freeCCtx(context);
    }
    void operator()(ZSTD_DCtx * context) const
    {
        ZSTD_freeDCtx(context);
    }
};

class Compressor
{
public:
    Compressor() :
        m_context(ZSTD_createCCtx())
    {
        if (!m_context)
        {
            throw std::bad_alloc();
        }
        ZSTD_CCtx_setParameter(m_context.get(), ZSTD_c_compressionLevel, CompressionLevel);
        ZSTD_CCtx_setParameter(m_context.get(), ZSTD_c_checksumFlag, 1);
    }

    std::vector<std::uint8_t> Compress(std::span<const std::uint8_t> data)
    {
        m_buffer.resize(ZSTD_compressBound(data.size()));
        const std::size_t size = ZSTD_compress2(m_context.get(), m_buffer.data(), m_buffer.size(), data.data(), data.size());
        if (ZSTD_isError(size))
        {
            throw StateError(std::string("The state cannot be compressed: ") + ZSTD_getErrorName(size));
        }
        return {m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(size)};
    }

private:
    std::unique_ptr<ZSTD_CCtx, FreeContext> m_context;
    std::vector<std::uint8_t> m_buffer;
};

class Decompressor
{
public:
    Decompressor() :
        m_context(ZSTD_createDCtx())
    {
        if (!m_context)
        {
            throw std::bad_alloc();
        }
    }

    void Decompress(std::span<const std::uint8_t> compressed, std::span<std::uint8_t> data)
    {
        const std::size_t size =
            ZSTD_decompressDCtx(m_context.get(), data.data(), data.size(), compressed.data(), compressed.size());
        if (ZSTD_isError(size) || size != data.size())
        {
            ThrowDamaged();
        }
    }

private:
    std::unique_ptr<ZSTD_DCtx, FreeContext> m_context;
};

// Where each piece starts in the stream, then the size of the stream
template <typename Byte>
std::vector<std::uint64_t> PieceOffsets(std::span<const std::span<Byte>> pieces)
{
    std::vector<std::uint64_t> offsets;
    offsets.reserve(pieces.size() + 1);
    std::uint64_t size = 0;
    for (const std::span<Byte> piece : pieces)
    {
        offsets.push_back(size);
        size += piece.size();
    }
    offsets.push_back(size);
    return offsets;
}

// Calls use(part) for the parts of the pieces that hold [offset, offset + size) of the stream
template <typename Byte, typename Use>
void ForEachPart(std::span<const std::span<Byte>> pieces, const std::vector<std::uint64_t> & offsets, std::uint64_t offset,
                 std::size_t size, Use && use)
{
    std::size_t piece = static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), offset) - offsets.begin()) - 1;
    for (; size != 0; ++piece)
    {
        const std::size_t start = static_cast<std::size_t>(offset - offsets[piece]);
        const std::size_t part = std::min(size, pieces[piece].size() - start);
        if (part != 0)
        {
            use(pieces[piece].subspan(start, part));
        }
        offset += part;
        size -= part;
    }
}

std::size_t SizeOfBlock(std::uint64_t stream_size, std::size_t index)
{
    return static_cast<std::size_t>(std::min<std::uint64_t>(BlockSize, stream_size - std::uint64_t{index} * BlockSize));
}

} // namespace

void StateFileWriter::Add(std::string_view name, std::span<const std::uint8_t> data)
{
    Add(name, std::span<const std::span<const std::uint8_t>>(&data, 1));
}

void StateFileWriter::Add(std::string_view name, std::span<const std::span<const std::uint8_t>> pieces)
{
    struct Context
    {
        Compressor compressor;
        std::vector<std::uint8_t> gathered;
    };

    const std::vector<std::uint64_t> offsets = PieceOffsets(pieces);
    StateFileStream stream{.name = std::string(name), .size = offsets.back(), .blocks = {}};
    const std::size_t count = static_cast<std::size_t>((stream.size + BlockSize - 1) / BlockSize);
    std::vector<std::vector<std::uint8_t>> blocks(count);
    ParallelFor<Context>(count, [&](std::size_t index, Context & context) {
        const std::size_t size = SizeOfBlock(stream.size, index);
        std::span<const std::uint8_t> whole;
        context.gathered.clear();
        ForEachPart(pieces, offsets, std::uint64_t{index} * BlockSize, size, [&](std::span<const std::uint8_t> part) {
            if (part.size() == size)
            {
                whole = part;
                return;
            }
            context.gathered.insert(context.gathered.end(), part.begin(), part.end());
        });
        blocks[index] = context.compressor.Compress(whole.empty() ? std::span<const std::uint8_t>(context.gathered) : whole);
    });

    for (std::vector<std::uint8_t> & block : blocks)
    {
        stream.blocks.push_back({m_size, static_cast<std::uint32_t>(block.size()), HashOf(block)});
        m_size += block.size();
        m_blocks.push_back(std::move(block));
    }
    m_streams.push_back(std::move(stream));
}

std::uint64_t StateFileWriter::CompressedSize() const
{
    return m_size;
}

void StateFileWriter::Write(const std::filesystem::path & path) const
{
    StateArchive ar;
    std::vector<StateFileStream> streams = m_streams;
    ar(streams);
    const std::vector<std::uint8_t> raw_directory = ar.TakeData();
    const std::vector<std::uint8_t> directory = Compressor().Compress(raw_directory);
    const Header header{Magic, static_cast<std::uint32_t>(directory.size()), static_cast<std::uint32_t>(raw_directory.size())};

    DurableFile::RemoveStaleStaging(path);
    std::filesystem::path staging;
    std::FILE * file = DurableFile::CreateStaging(path, staging);
    try
    {
        DurableFile::Write(file, &header, sizeof(header));
        DurableFile::Write(file, directory.data(), directory.size());
        for (const std::vector<std::uint8_t> & block : m_blocks)
        {
            DurableFile::Write(file, block.data(), block.size());
        }
        DurableFile::Commit(file);
        DurableFile::Close(std::exchange(file, nullptr));
        DurableFile::Replace(staging, path);
    }
    catch (...)
    {
        if (file)
        {
            std::fclose(file);
        }
        std::error_code ignored;
        std::filesystem::remove(staging, ignored);
        throw;
    }
}

// Several threads read it at once, each at its own place.
class StateFileReader::File
{
public:
    explicit File(const std::filesystem::path & path)
    {
#ifdef _WIN32
        m_file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool is_open = m_file != INVALID_HANDLE_VALUE;
#else
        m_file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        const bool is_open = m_file >= 0;
#endif
        if (!is_open)
        {
            throw StateError("The state file cannot be opened");
        }
    }

    ~File()
    {
#ifdef _WIN32
        CloseHandle(m_file);
#else
        ::close(m_file);
#endif
    }

    File(const File &) = delete;
    File & operator=(const File &) = delete;

    // False when the file ends before
    bool Read(std::uint64_t offset, std::span<std::uint8_t> data) const
    {
        while (!data.empty())
        {
            const std::size_t part = std::min<std::size_t>(data.size(), 1U << 30);
#ifdef _WIN32
            OVERLAPPED place{};
            place.Offset = static_cast<DWORD>(offset);
            place.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD count = 0;
            if (!ReadFile(m_file, data.data(), static_cast<DWORD>(part), &count, &place) && GetLastError() != ERROR_HANDLE_EOF)
            {
                throw StateError("The state file cannot be read");
            }
#else
            const ssize_t count = ::pread(m_file, data.data(), part, static_cast<off_t>(offset));
            if (count < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                throw StateError("The state file cannot be read");
            }
#endif
            if (count == 0)
            {
                return false;
            }
            offset += static_cast<std::uint64_t>(count);
            data = data.subspan(static_cast<std::size_t>(count));
        }
        return true;
    }

private:
#ifdef _WIN32
    HANDLE m_file;
#else
    int m_file;
#endif
};

StateFileReader::~StateFileReader() = default;

StateFileReader::StateFileReader(const std::filesystem::path & path) :
    m_file(std::make_unique<File>(path))
{
    Header header{};
    if (!m_file->Read(0, {reinterpret_cast<std::uint8_t *>(&header), sizeof(header)}) || header.magic != Magic)
    {
        throw StateError("This file is not a save state of this version of NXEmu");
    }
    if (header.directory_size > MaxDirectorySize || header.directory_raw_size > MaxDirectorySize)
    {
        ThrowDamaged();
    }
    std::vector<std::uint8_t> directory(header.directory_size);
    if (!m_file->Read(sizeof(header), directory))
    {
        ThrowDamaged();
    }
    std::vector<std::uint8_t> raw_directory(header.directory_raw_size);
    Decompressor().Decompress(directory, raw_directory);
    StateArchive ar(raw_directory);
    ar(m_streams);
    m_data_start = sizeof(header) + directory.size();
}

void StateFileReader::ReadBlock(const StateFileStream::Block & block, std::vector<std::uint8_t> & compressed) const
{
    if (block.size > ZSTD_COMPRESSBOUND(BlockSize))
    {
        ThrowDamaged();
    }
    compressed.resize(block.size);
    if (!m_file->Read(m_data_start + block.offset, compressed))
    {
        ThrowDamaged();
    }
}

void StateFileReader::Verify() const
{
    std::vector<const StateFileStream::Block *> blocks;
    for (const StateFileStream & stream : m_streams)
    {
        for (const StateFileStream::Block & block : stream.blocks)
        {
            blocks.push_back(&block);
        }
    }
    ParallelFor<std::vector<std::uint8_t>>(blocks.size(), [&](std::size_t index, std::vector<std::uint8_t> & compressed) {
        ReadBlock(*blocks[index], compressed);
        if (HashOf(compressed) != blocks[index]->hash)
        {
            ThrowDamaged();
        }
    });
}

const StateFileStream & StateFileReader::Find(std::string_view name) const
{
    const std::vector<StateFileStream>::const_iterator stream = std::find_if(m_streams.begin(), m_streams.end(), [&](const StateFileStream & entry) { return entry.name == name; });
    if (stream == m_streams.end() || stream->blocks.size() != stream->size / BlockSize + (stream->size % BlockSize != 0))
    {
        ThrowDamaged();
    }
    return *stream;
}

std::vector<std::uint8_t> StateFileReader::Read(std::string_view name) const
{
    std::vector<std::uint8_t> data(static_cast<std::size_t>(Find(name).size));
    const std::span<std::uint8_t> piece = data;
    Read(name, std::span<const std::span<std::uint8_t>>(&piece, 1));
    return data;
}

void StateFileReader::Read(std::string_view name, std::span<const std::span<std::uint8_t>> pieces) const
{
    struct Context
    {
        Decompressor decompressor;
        std::vector<std::uint8_t> compressed;
        std::vector<std::uint8_t> gathered;
    };

    const StateFileStream & stream = Find(name);
    const std::vector<std::uint64_t> offsets = PieceOffsets(pieces);
    if (offsets.back() != stream.size)
    {
        ThrowDamaged();
    }
    ParallelFor<Context>(stream.blocks.size(), [&](std::size_t index, Context & context) {
        ReadBlock(stream.blocks[index], context.compressed);

        const std::size_t size = SizeOfBlock(stream.size, index);
        const std::uint64_t start = std::uint64_t{index} * BlockSize;
        std::span<std::uint8_t> whole;
        ForEachPart(pieces, offsets, start, size, [&](std::span<std::uint8_t> part) {
            if (part.size() == size)
            {
                whole = part;
            }
        });
        if (!whole.empty())
        {
            context.decompressor.Decompress(context.compressed, whole);
            return;
        }
        context.gathered.resize(size);
        context.decompressor.Decompress(context.compressed, context.gathered);
        const std::uint8_t * source = context.gathered.data();
        ForEachPart(pieces, offsets, start, size, [&](std::span<std::uint8_t> part) {
            std::memcpy(part.data(), source, part.size());
            source += part.size();
        });
    });
}

} // namespace Common
