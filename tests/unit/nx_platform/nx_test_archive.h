// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "nxformat/nx_reader.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <ostream>
#include <string>
#include <vector>

namespace NxTest
{
struct File
{
    std::string path;
    std::vector<uint8_t> bytes;
    std::filesystem::path source;
};

struct Application
{
    uint64_t id = 0;
    uint8_t platform = 0;
    uint64_t program_id = 0;
    std::string title;
    std::array<uint8_t, 32> build_id{};
    std::vector<File> files;
    std::vector<uint8_t> nacp;
};

namespace Detail
{
constexpr uint64_t HeaderArea = 8192;
constexpr uint64_t ChunkSize = 64 * 1024;
constexpr uint8_t ChunkLog2 = 16;
constexpr uint32_t NoIndex = 0xffffffffu;
constexpr uint8_t DirectoryKind = 1;
constexpr uint8_t FileKind = 2;

struct Node
{
    std::map<std::string, Node> directories;
    std::map<std::string, uint32_t> files;
    uint32_t index = 0;
};

struct StoredFile
{
    uint64_t size = 0;
    uint32_t first_block = 0;
    uint32_t block_count = 0;
    std::array<uint8_t, 32> digest{};
};

struct Block
{
    uint64_t offset = 0;
    uint32_t size = 0;
    uint32_t first_check = 0;
};

struct IdentityNode
{
    std::string path;
    uint8_t kind = 0;
    uint32_t file = 0;
};

inline void Put(std::vector<uint8_t> & out, size_t at, uint64_t value, size_t width)
{
    for (size_t i = 0; i < width; ++i)
    {
        out[at + i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

inline uint64_t AlignUp(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

inline void WriteZeros(std::ostream & out, uint64_t count)
{
    const std::vector<char> zeros(static_cast<size_t>(std::min<uint64_t>(count, 4096)), 0);
    while (count != 0)
    {
        const uint64_t amount = std::min<uint64_t>(count, zeros.size());
        out.write(zeros.data(), static_cast<std::streamsize>(amount));
        count -= amount;
    }
}

inline void PadTo(std::ostream & out, uint64_t & position, uint64_t target)
{
    WriteZeros(out, target - position);
    position = target;
}

inline void WriteBytes(std::ostream & out, uint64_t & position, const std::vector<uint8_t> & bytes)
{
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    position += bytes.size();
}

inline Node & DirectoryOf(Node & root, const std::string & path, std::string & name)
{
    Node * node = &root;
    size_t start = 0;
    for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', start))
    {
        node = &node->directories[path.substr(start, slash - start)];
        start = slash + 1;
    }
    name = path.substr(start);
    return *node;
}

inline void NumberDirectories(Node & node, std::vector<Node *> & order)
{
    node.index = static_cast<uint32_t>(order.size());
    order.push_back(&node);
    for (std::pair<const std::string, Node> & child : node.directories)
    {
        NumberDirectories(child.second, order);
    }
}

inline void CollectIdentityNodes(const Node & node, const std::string & prefix, std::vector<IdentityNode> & out)
{
    for (const std::pair<const std::string, Node> & child : node.directories)
    {
        const std::string path = prefix.empty() ? child.first : prefix + "/" + child.first;
        out.push_back({path, DirectoryKind, 0});
        CollectIdentityNodes(child.second, path, out);
    }
    for (const std::pair<const std::string, uint32_t> & child : node.files)
    {
        out.push_back({prefix.empty() ? child.first : prefix + "/" + child.first, FileKind, child.second});
    }
}

inline bool IdentityBefore(const IdentityNode & a, const IdentityNode & b)
{
    return a.path < b.path;
}

inline bool ApplicationBefore(const Application * a, const Application * b)
{
    return a->platform != b->platform ? a->platform < b->platform : a->id < b->id;
}

class Hasher
{
public:
    void U8(uint8_t value)
    {
        hash.update(&value, 1);
    }
    void Uint(uint64_t value, size_t width)
    {
        std::array<uint8_t, 8> bytes{};
        for (size_t i = 0; i < width; ++i)
        {
            bytes[i] = static_cast<uint8_t>(value >> (8 * i));
        }
        hash.update(bytes.data(), width);
    }
    void Bytes(const uint8_t * data, size_t size)
    {
        hash.update(data, size);
    }
    nx::Sha256 hash;
};

inline std::array<uint8_t, 32> SnapshotIdentity(const Application & application, const Node & root, const std::vector<StoredFile> & files)
{
    std::vector<IdentityNode> nodes;
    CollectIdentityNodes(root, "", nodes);
    std::sort(nodes.begin(), nodes.end(), IdentityBefore);
    static constexpr uint8_t Tag[] = {'N', 'X', '-', 'S', 'N', 'A', 'P', 'S', 'H', 'O', 'T', '-', 'I', 'D', 0};
    static constexpr uint16_t IdentityVersion = 3;
    static constexpr uint8_t BaseSnapshot = 0;
    static constexpr std::array<uint8_t, 16> NoContentId{};
    Hasher hasher;
    hasher.Bytes(Tag, sizeof(Tag));
    hasher.Uint(IdentityVersion, 2);
    hasher.U8(application.platform);
    hasher.Uint(application.id, 8);
    hasher.Uint(application.program_id, 8);
    hasher.U8(BaseSnapshot);
    hasher.Uint(0, 4);
    hasher.Bytes(NoContentId.data(), NoContentId.size());
    hasher.Uint(nodes.size() + 1, 4);
    hasher.U8(DirectoryKind);
    hasher.Uint(0, 4);
    for (const IdentityNode & node : nodes)
    {
        hasher.U8(node.kind);
        hasher.Uint(node.path.size(), 4);
        hasher.Bytes(reinterpret_cast<const uint8_t *>(node.path.data()), node.path.size());
        if (node.kind == FileKind)
        {
            hasher.Uint(files[node.file].size, 8);
            hasher.Bytes(files[node.file].digest.data(), files[node.file].digest.size());
        }
    }
    return hasher.hash.finish();
}

class DataWriter
{
public:
    explicit DataWriter(std::ostream & out) :
        m_out(out)
    {
    }

    bool Add(const File & file, StoredFile & stored)
    {
        stored.first_block = static_cast<uint32_t>(blocks.size());
        std::ifstream source;
        if (!file.source.empty())
        {
            source.open(file.source, std::ios::binary);
            if (!source)
            {
                return false;
            }
        }
        std::vector<uint8_t> chunk(ChunkSize);
        nx::Sha256 digest;
        for (uint64_t at = 0;; at += ChunkSize)
        {
            size_t size = 0;
            if (file.source.empty())
            {
                size = static_cast<size_t>(std::min<uint64_t>(ChunkSize, file.bytes.size() - std::min<uint64_t>(at, file.bytes.size())));
                std::copy_n(file.bytes.begin() + static_cast<ptrdiff_t>(std::min<uint64_t>(at, file.bytes.size())), size, chunk.begin());
            }
            else
            {
                source.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
                size = static_cast<size_t>(source.gcount());
            }
            if (size == 0)
            {
                break;
            }
            AddBlock(chunk.data(), size);
            digest.update(chunk.data(), size);
            stored.size += size;
        }
        stored.block_count = static_cast<uint32_t>(blocks.size()) - stored.first_block;
        stored.digest = digest.finish();
        return true;
    }

    uint64_t position = HeaderArea;
    std::vector<Block> blocks;
    std::vector<uint8_t> checks;

private:
    void AddBlock(const uint8_t * data, size_t size)
    {
        PadTo(m_out, position, AlignUp(position, 16));
        blocks.push_back({position, static_cast<uint32_t>(size), static_cast<uint32_t>(checks.size() / 4)});
        for (size_t at = 0; at < size; at += nx::check_size)
        {
            const uint32_t crc = nx::detail::crc32c(data + at, std::min(nx::check_size, size - at));
            checks.resize(checks.size() + 4);
            Put(checks, checks.size() - 4, crc, 4);
        }
        m_out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
        position += size;
    }

    std::ostream & m_out;
};

inline std::vector<uint8_t> Media(const std::vector<const Application *> & applications, std::vector<uint32_t> & nacp_indices)
{
    constexpr uint64_t HeaderSize = 32;
    constexpr uint64_t RecordSize = 64;
    constexpr uint16_t NacpType = 4;
    std::vector<const std::vector<uint8_t> *> payloads;
    for (const Application * application : applications)
    {
        nacp_indices.push_back(application->nacp.empty() ? NoIndex : static_cast<uint32_t>(payloads.size()));
        if (!application->nacp.empty())
        {
            payloads.push_back(&application->nacp);
        }
    }
    if (payloads.empty())
    {
        return {};
    }
    const uint64_t first_payload = AlignUp(HeaderSize + payloads.size() * RecordSize, 16);
    std::vector<uint64_t> offsets;
    uint64_t size = first_payload;
    for (const std::vector<uint8_t> * payload : payloads)
    {
        offsets.push_back(AlignUp(size, 16));
        size = offsets.back() + payload->size();
    }
    std::vector<uint8_t> out(static_cast<size_t>(size));
    std::copy_n("NXMD", 4, out.begin());
    Put(out, 4, 1, 2);
    Put(out, 6, HeaderSize, 2);
    Put(out, 8, size, 8);
    Put(out, 16, payloads.size(), 4);
    Put(out, 20, RecordSize, 2);
    Put(out, 24, HeaderSize, 4);
    Put(out, 28, first_payload, 4);
    for (size_t i = 0; i < payloads.size(); ++i)
    {
        const size_t record = static_cast<size_t>(HeaderSize + i * RecordSize);
        const std::array<uint8_t, 32> digest = nx::Sha256::digest(payloads[i]->data(), payloads[i]->size());
        Put(out, record, NacpType, 2);
        Put(out, record + 4, payloads[i]->size(), 8);
        Put(out, record + 12, payloads[i]->size(), 8);
        Put(out, record + 20, offsets[i], 8);
        std::copy(digest.begin(), digest.end(), out.begin() + static_cast<ptrdiff_t>(record + 28));
        std::copy(payloads[i]->begin(), payloads[i]->end(), out.begin() + static_cast<ptrdiff_t>(offsets[i]));
    }
    return out;
}

inline std::vector<uint8_t> Catalog(const std::vector<const Application *> & applications, const std::vector<uint32_t> & nacp_indices, const std::vector<uint32_t> & roots, const std::vector<uint64_t> & logical_sizes, const std::vector<std::array<uint8_t, 32>> & identities)
{
    constexpr uint64_t HeaderSize = 128;
    constexpr uint64_t ApplicationSize = 80;
    constexpr uint64_t ProgramSize = 64;
    constexpr uint64_t SnapshotSize = 120;
    constexpr uint8_t HasBase = 1;
    constexpr uint8_t HasBuildId = 1;
    const uint64_t count = applications.size();
    const uint64_t programs = HeaderSize + count * ApplicationSize;
    const uint64_t snapshots = programs + count * ProgramSize;
    const uint64_t strings = snapshots + count * SnapshotSize;
    std::string pool;
    for (const Application * application : applications)
    {
        pool += application->title;
    }
    std::vector<uint8_t> out(static_cast<size_t>(strings + pool.size()));
    std::copy(pool.begin(), pool.end(), out.begin() + static_cast<ptrdiff_t>(strings));
    std::copy_n("NXCT", 4, out.begin());
    Put(out, 4, 1, 2);
    Put(out, 6, HeaderSize, 2);
    Put(out, 8, out.size(), 8);
    Put(out, 20, count, 4);
    Put(out, 24, count, 4);
    Put(out, 28, count, 4);
    Put(out, 48, HeaderSize, 8);
    Put(out, 56, programs, 8);
    Put(out, 64, snapshots, 8);
    Put(out, 96, strings, 8);
    Put(out, 104, pool.size(), 8);
    uint64_t title = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const Application & application = *applications[i];
        const size_t a = static_cast<size_t>(HeaderSize + i * ApplicationSize);
        Put(out, a, application.id, 8);
        out[a + 8] = application.platform;
        out[a + 9] = HasBase;
        Put(out, a + 12, i, 4);
        Put(out, a + 16, 1, 4);
        Put(out, a + 20, i, 4);
        Put(out, a + 24, 1, 4);
        Put(out, a + 28, application.title.empty() ? NoIndex : title, 4);
        Put(out, a + 32, application.title.size(), 4);
        Put(out, a + 36, NoIndex, 4);
        Put(out, a + 44, NoIndex, 4);
        Put(out, a + 48, 0, 4);
        Put(out, a + 56, nacp_indices[i], 4);
        Put(out, a + 68, application.title.empty() && nacp_indices[i] == NoIndex ? NoIndex : i, 4);
        title += application.title.size();

        const size_t p = static_cast<size_t>(programs + i * ProgramSize);
        Put(out, p, application.program_id, 8);
        Put(out, p + 8, i, 4);
        Put(out, p + 32, i, 4);
        Put(out, p + 36, 1, 4);
        Put(out, p + 40, NoIndex, 4);

        const size_t s = static_cast<size_t>(snapshots + i * SnapshotSize);
        const bool has_build_id = application.build_id != std::array<uint8_t, 32>{};
        Put(out, s, i, 4);
        out[s + 5] = has_build_id ? HasBuildId : 0;
        Put(out, s + 12, roots[i], 4);
        Put(out, s + 16, logical_sizes[i], 8);
        Put(out, s + 24, NoIndex, 4);
        Put(out, s + 48, 0, 4);
        std::copy(identities[i].begin(), identities[i].end(), out.begin() + static_cast<ptrdiff_t>(s + 56));
        std::copy(application.build_id.begin(), application.build_id.end(), out.begin() + static_cast<ptrdiff_t>(s + 88));
    }
    return out;
}

inline std::vector<uint8_t> Manifest(const std::vector<Node *> & directories, const std::vector<StoredFile> & files)
{
    constexpr uint64_t HeaderSize = 96;
    struct Entry
    {
        uint64_t name = 0;
        uint32_t length = 0;
        uint32_t target = 0;
        uint8_t kind = 0;
    };
    std::vector<Entry> entries;
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    std::string names;
    for (const Node * directory : directories)
    {
        std::map<std::string, Entry> sorted;
        for (const std::pair<const std::string, Node> & child : directory->directories)
        {
            sorted[child.first] = {0, 0, child.second.index, DirectoryKind};
        }
        for (const std::pair<const std::string, uint32_t> & child : directory->files)
        {
            sorted[child.first] = {0, 0, child.second, FileKind};
        }
        ranges.emplace_back(static_cast<uint32_t>(entries.size()), static_cast<uint32_t>(sorted.size()));
        for (std::pair<const std::string, Entry> & entry : sorted)
        {
            entry.second.name = names.size();
            entry.second.length = static_cast<uint32_t>(entry.first.size());
            names += entry.first;
            entries.push_back(entry.second);
        }
    }
    uint64_t references = 0;
    for (const StoredFile & file : files)
    {
        references += file.block_count;
    }
    const uint64_t directory_table = HeaderSize;
    const uint64_t file_table = directory_table + directories.size() * 16;
    const uint64_t entry_table = file_table + files.size() * 64;
    const uint64_t reference_table = entry_table + entries.size() * 24;
    const uint64_t path_pool = AlignUp(reference_table + references * 4, 8);
    std::vector<uint8_t> out(static_cast<size_t>(path_pool + names.size()));
    std::copy(names.begin(), names.end(), out.begin() + static_cast<ptrdiff_t>(path_pool));
    std::copy_n("NXMF", 4, out.begin());
    Put(out, 4, 1, 2);
    Put(out, 6, HeaderSize, 2);
    Put(out, 8, out.size(), 8);
    Put(out, 16, directories.size(), 4);
    Put(out, 20, files.size(), 4);
    Put(out, 24, entries.size(), 4);
    Put(out, 28, references, 4);
    Put(out, 32, directory_table, 8);
    Put(out, 40, files.empty() ? 0 : file_table, 8);
    Put(out, 48, entries.empty() ? 0 : entry_table, 8);
    Put(out, 56, references == 0 ? 0 : reference_table, 8);
    Put(out, 64, path_pool, 8);
    Put(out, 72, names.size(), 8);
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        Put(out, static_cast<size_t>(directory_table + i * 16), ranges[i].first, 4);
        Put(out, static_cast<size_t>(directory_table + i * 16 + 4), ranges[i].second, 4);
    }
    for (size_t i = 0; i < files.size(); ++i)
    {
        const size_t at = static_cast<size_t>(file_table + i * 64);
        Put(out, at, files[i].size, 8);
        Put(out, at + 8, files[i].first_block, 4);
        Put(out, at + 12, files[i].block_count, 4);
        out[at + 16] = ChunkLog2;
        std::copy(files[i].digest.begin(), files[i].digest.end(), out.begin() + static_cast<ptrdiff_t>(at + 20));
    }
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const size_t at = static_cast<size_t>(entry_table + i * 24);
        Put(out, at, path_pool + entries[i].name, 8);
        Put(out, at + 8, entries[i].length, 4);
        Put(out, at + 12, entries[i].target, 4);
        out[at + 16] = entries[i].kind;
    }
    uint64_t reference = reference_table;
    for (const StoredFile & file : files)
    {
        for (uint32_t block = 0; block < file.block_count; ++block, reference += 4)
        {
            Put(out, static_cast<size_t>(reference), file.first_block + block, 4);
        }
    }
    return out;
}

inline std::vector<uint8_t> BlockIndex(const std::vector<Block> & blocks)
{
    std::vector<uint8_t> out(blocks.size() * 24);
    for (size_t i = 0; i < blocks.size(); ++i)
    {
        Put(out, i * 24, blocks[i].offset, 8);
        Put(out, i * 24 + 8, blocks[i].size, 4);
        Put(out, i * 24 + 12, blocks[i].size, 4);
        Put(out, i * 24 + 20, blocks[i].first_check, 4);
    }
    return out;
}
} // namespace Detail

// `out` must be seekable: the header is written last, over the zeros reserved for it.
inline bool Write(const std::vector<Application> & input, std::ostream & out)
{
    using namespace Detail;
    std::vector<const Application *> applications;
    for (const Application & application : input)
    {
        applications.push_back(&application);
    }
    std::sort(applications.begin(), applications.end(), ApplicationBefore);

    WriteZeros(out, HeaderArea);
    DataWriter data(out);
    std::vector<Node> roots(applications.size());
    std::vector<StoredFile> files;
    std::vector<uint64_t> logical_sizes;
    for (size_t i = 0; i < applications.size(); ++i)
    {
        uint64_t logical_size = 0;
        for (const File & file : applications[i]->files)
        {
            std::string name;
            DirectoryOf(roots[i], file.path, name).files[name] = static_cast<uint32_t>(files.size());
            if (!data.Add(file, files.emplace_back()))
            {
                return false;
            }
            logical_size += files.back().size;
        }
        logical_sizes.push_back(logical_size);
    }
    const uint64_t data_end = data.position;

    std::vector<Node *> directories;
    std::vector<uint32_t> root_indices;
    std::vector<std::array<uint8_t, 32>> identities;
    for (size_t i = 0; i < applications.size(); ++i)
    {
        NumberDirectories(roots[i], directories);
        root_indices.push_back(roots[i].index);
        identities.push_back(SnapshotIdentity(*applications[i], roots[i], files));
    }
    std::vector<uint32_t> nacp_indices;
    const std::vector<uint8_t> media = Media(applications, nacp_indices);
    const std::vector<uint8_t> catalog = Catalog(applications, nacp_indices, root_indices, logical_sizes, identities);
    const std::vector<uint8_t> manifest = Manifest(directories, files);
    const std::vector<uint8_t> index = BlockIndex(data.blocks);

    uint64_t position = data_end;
    const uint64_t media_offset = media.empty() ? 0 : AlignUp(position, 16);
    PadTo(out, position, media.empty() ? position : media_offset);
    WriteBytes(out, position, media);
    const uint64_t catalog_offset = AlignUp(position, 16);
    PadTo(out, position, catalog_offset);
    WriteBytes(out, position, catalog);
    const uint64_t manifest_offset = AlignUp(position, 16);
    PadTo(out, position, manifest_offset);
    WriteBytes(out, position, manifest);
    const uint64_t index_offset = AlignUp(position, 16);
    PadTo(out, position, index_offset);
    WriteBytes(out, position, index);
    const uint64_t integrity_offset = AlignUp(position, 16);
    PadTo(out, position, integrity_offset);
    WriteBytes(out, position, data.checks);

    constexpr uint16_t FormatMinor = 2;
    constexpr uint32_t HeaderSize = 256;
    constexpr uint16_t HeaderLayout = 1;
    nx::Sha256 index_digest;
    index_digest.update(index.data(), index.size());
    index_digest.update(data.checks.data(), data.checks.size());
    const std::array<uint8_t, 32> digests[3] = {nx::Sha256::digest(catalog.data(), catalog.size()), nx::Sha256::digest(manifest.data(), manifest.size()), index_digest.finish()};
    std::vector<uint8_t> header(4096);
    std::copy_n("NXAR", 4, header.begin());
    Put(header, 6, FormatMinor, 2);
    Put(header, 8, HeaderSize, 4);
    Put(header, 12, HeaderLayout, 2);
    Put(header, 16, position, 8);
    Put(header, 24, catalog_offset, 8);
    Put(header, 32, catalog.size(), 8);
    Put(header, 40, media_offset, 8);
    Put(header, 48, media.size(), 8);
    Put(header, 56, HeaderArea, 8);
    Put(header, 64, data_end - HeaderArea, 8);
    Put(header, 72, manifest_offset, 8);
    Put(header, 80, manifest.size(), 8);
    Put(header, 88, index_offset, 8);
    Put(header, 96, data.blocks.size(), 8);
    Put(header, 104, integrity_offset, 8);
    Put(header, 112, data.checks.size(), 8);
    for (size_t i = 0; i < 3; ++i)
    {
        std::copy(digests[i].begin(), digests[i].end(), header.begin() + static_cast<ptrdiff_t>(120 + i * 32));
    }
    Put(header, 224, nx::check_size, 4);
    Put(header, 252, nx::detail::crc32c(header.data(), 252), 4);
    out.seekp(0);
    out.write(reinterpret_cast<const char *>(header.data()), static_cast<std::streamsize>(header.size()));
    return static_cast<bool>(out);
}
} // namespace NxTest
