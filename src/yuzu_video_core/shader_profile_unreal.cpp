// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu_video_core/shader_profile_unreal.h"
#include "yuzu_video_core/shader_profile_bytes.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <ooz_decode.h>
#include <optional>
#include <zstd.h>

namespace VideoCommon::ShaderProfile::Unreal
{
namespace
{
constexpr uint64_t MaxChunk = 256 * 1024 * 1024;
constexpr uint32_t MaxShader = 4 * 1024 * 1024;
constexpr size_t Batch = 8 * 1024 * 1024; // of decoded shaders searched at once
constexpr size_t NoFile = SIZE_MAX;

bool IsOodle(std::string_view data)
{
    return !data.empty() && (static_cast<uint8_t>(data[0]) & 0x3f) == 0x0c;
}
// Whether `data` decodes to exactly `size` bytes.
bool Decompress(std::string_view method, std::string_view data, uint64_t size, std::string & out)
{
    if (size == 0 || size > MaxChunk) return false;
    const size_t raw = static_cast<size_t>(size);
    if (method.empty() || method == "None")
    {
        if (data.size() < raw) return false;
        out.assign(data.substr(0, raw));
        return true;
    }
    if (method == "Oodle")
    {
        out.resize(raw);
        return Ooz::Decompress(reinterpret_cast<const uint8_t *>(data.data()), data.size(), reinterpret_cast<uint8_t *>(out.data()), raw);
    }
    if (method == "Zlib" || method == "Gzip")
    {
        thread_local Inflater inflater;
        size_t used{};
        return (inflater.Run(data, out, used, Inflater::ZlibOrGzip) || inflater.Run(data, out, used, Inflater::Raw)) && out.size() == raw;
    }
    if (method == "Zstd")
    {
        out.resize(raw);
        const size_t got = ZSTD_decompress(out.data(), raw, data.data(), data.size());
        return !ZSTD_isError(got) && got == raw;
    }
    if (method == "LZ4")
    {
        try
        {
            out = DecodeLz4(data, raw);
            return true;
        }
        catch (const std::runtime_error &)
        {
        }
    }
    return false;
}
// Shader libraries do not name their compression.
bool DecompressShaders(std::string_view data, uint64_t size, std::string & out)
{
    if (data.size() == size) return Decompress("None", data, size, out);
    return (IsOodle(data) && Decompress("Oodle", data, size, out)) || Decompress("LZ4", data, size, out) || Decompress("Zlib", data, size, out);
}

// The shaders of a library and the materials (Unreal calls them shader maps) that use them. Both
// kinds of library list the shaders of each material the same way.
class Library
{
public:
    struct Range
    {
        uint32_t first, count;
    };
    struct Part
    {
        size_t offset; // in the bytes searched
        uint32_t shader;
    };
    void Shaders(size_t count) { keys.resize(count); }
    void Materials(std::vector<Range> ranges_, std::string_view indices_)
    {
        ranges = std::move(ranges_);
        indices = indices_;
    }
    std::string_view Indices(Range range) const { return Sub(indices, uint64_t{range.first} * 4, uint64_t{range.count} * 4); }
    size_t Count() const { return keys.size(); }
    // Parts are in the order of their offsets. Each shader is in one part, so threads never share one.
    void Search(std::string_view bytes, const std::string & origin, const std::vector<Part> & parts, const Output & out)
    {
        for (const auto & [offset, key] : out.library(bytes, origin))
        {
            const std::vector<Part>::const_iterator after = std::ranges::upper_bound(parts, offset, {}, &Part::offset);
            if (after != parts.begin()) keys[std::prev(after)->shader] = key;
        }
    }
    void GiveMaterials(const Output & out) const
    {
        std::vector<std::string> material;
        for (const Range & range : ranges)
        {
            if (uint64_t{range.first} + range.count > indices.size() / 4) continue; // damaged
            material.clear();
            const std::string_view shaders = Indices(range);
            for (size_t at = 0; at < shaders.size(); at += 4)
                if (const uint32_t shader = Load<uint32_t>(shaders, at); shader < keys.size() && !keys[shader].empty()) material.push_back(keys[shader]);
            if (material.size() > 1) out.material(material);
        }
    }

private:
    std::vector<std::string> keys; // empty: no program found in it
    std::vector<Range> ranges;
    std::string_view indices;
};
std::vector<Library::Range> Ranges(std::string_view table, size_t entry)
{
    std::vector<Library::Range> ranges;
    ranges.reserve(table.size() / entry);
    for (size_t at = 0; at < table.size(); at += entry) ranges.push_back({Load<uint32_t>(table, at), Load<uint32_t>(table, at + 4)});
    return ranges;
}

// A .ushaderbytecode file, version 2 (Unreal 4.26 and later), of which `read` gives parts. False when
// the bytes are not one.
bool SearchArchive(uint64_t file_size, const ReadBytes & read, const std::string & origin, const Output & out)
{
    constexpr size_t Hash = 20, Entry = 17, Preload = 16, Material = 16;
    struct Shader
    {
        uint64_t offset;
        uint32_t stored, size, index;
    };
    std::vector<Shader> shaders;
    std::string tables;
    Library library;
    try
    {
        if (file_size < 4 || Load<uint32_t>(read(0, 4), 0) != 2) return false;
        uint64_t end = 4;
        for (const size_t size : {Hash, Hash, Material, Entry, Preload, sizeof(uint32_t)})
        {
            if (end + 4 > file_size) return false;
            end += 4 + uint64_t{Load<uint32_t>(read(end, 4), 0)} * size;
        }
        if (end > file_size || end > MaxChunk) return false;
        out.read(end);
        tables = read(0, end);
        Cursor cursor{tables, 4};
        cursor.Array(Hash); // of the materials
        const size_t count = cursor.Array(Hash).size() / Hash;
        const std::string_view materials = cursor.Array(Material); // the indices' range, then the preloads'
        const std::string_view entries = cursor.Array(Entry);
        if (count == 0 || entries.size() / Entry != count) return false;
        cursor.Array(Preload);
        library.Shaders(count);
        library.Materials(Ranges(materials, Material), cursor.Array(4));
        for (size_t i = 0; i < count; ++i)
        {
            const Shader shader{Load<uint64_t>(entries, i * Entry), Load<uint32_t>(entries, i * Entry + 8), Load<uint32_t>(entries, i * Entry + 12), static_cast<uint32_t>(i)};
            if (shader.size <= MaxShader && shader.offset <= file_size - end && shader.stored <= file_size - end - shader.offset) shaders.push_back(shader);
        }
        for (Shader & shader : shaders) shader.offset += end;
    }
    catch (const BadData &)
    {
        return false;
    }
    // Read in the order they are stored, those near each other at once.
    std::ranges::stable_sort(shaders, {}, &Shader::offset);
    struct Part
    {
        size_t first, end;
        uint64_t from, to; // in the file
    };
    std::vector<Part> batches;
    uint64_t size{};
    for (size_t i = 0; i < shaders.size(); ++i)
    {
        const uint64_t from = shaders[i].offset, to = from + shaders[i].stored;
        if (batches.empty() || size >= Batch || to > batches.back().from + 2 * Batch)
        {
            batches.push_back({i, i, from, to});
            size = 0;
        }
        batches.back().end = i + 1;
        batches.back().to = std::max(batches.back().to, to);
        size += shaders[i].size;
    }
    Parallel(batches.size(), [&](size_t i) {
        const Part & batch = batches[i];
        out.read(batch.to - batch.from);
        const std::string stored = read(batch.from, batch.to - batch.from);
        std::string bytes, decoded;
        std::vector<Library::Part> parts;
        for (size_t s = batch.first; s < batch.end; ++s)
        {
            const Shader & shader = shaders[s];
            if (!DecompressShaders(Sub(stored, shader.offset - batch.from, shader.stored), shader.size, decoded)) continue;
            parts.push_back({bytes.size(), shader.index});
            bytes += decoded;
            bytes.resize((bytes.size() + 3) & ~size_t{3}, '\0');
        }
        out.decoded(bytes.size());
        if (!bytes.empty()) library.Search(bytes, origin, parts, out);
    });
    library.GiveMaterials(out);
    return true;
}

using ChunkId = std::array<uint8_t, 12>;
constexpr size_t ChunkType = 11; // the byte of an id that tells what a chunk holds

// A table of contents (.utoc): chunks, cut in compressed blocks of its .ucas files.
struct Toc
{
    struct Block
    {
        uint64_t offset;
        uint32_t stored, size;
        uint8_t method;
    };
    std::string name;
    uint8_t version{};
    uint64_t block_size{}, part_size{};
    std::vector<ChunkId> ids;
    std::vector<std::pair<uint64_t, uint64_t>> ranges; // of the chunks, in the decoded bytes: offset, size
    std::vector<Block> blocks;
    std::vector<std::string> methods; // the first one is number 1
    std::vector<size_t> parts;        // the .ucas files, or NoFile

    std::pair<uint64_t, uint64_t> Blocks(uint32_t chunk) const // first, end
    {
        const auto [offset, size] = ranges[chunk];
        if (size == 0 || size > MaxChunk) return {};
        const uint64_t first = offset / block_size, end = (offset + size - 1) / block_size + 1;
        if (end > blocks.size()) throw BadData("IoStore block out of range");
        return {first, end};
    }
    uint64_t StoredSize(uint32_t chunk) const
    {
        uint64_t stored{};
        for (auto [block, end] = Blocks(chunk); block < end; ++block) stored += blocks[static_cast<size_t>(block)].stored;
        return stored;
    }
    std::string Read(uint32_t chunk, const std::vector<ContainerFile> & files) const
    {
        constexpr uint64_t MaxGap = 64 * 1024, MaxRead = 8 * 1024 * 1024;
        const auto [first, end] = Blocks(chunk);
        std::string bytes, stored, decoded;
        const auto split = [&](const Block & block) { return part_size ? std::pair(block.offset / part_size, block.offset % part_size) : std::pair(uint64_t{}, block.offset); };
        uint64_t stored_part{}, stored_at{};
        for (uint64_t b = first; b < end; ++b)
        {
            const Block & block = blocks[static_cast<size_t>(b)];
            const auto [part, at] = split(block);
            if (part != stored_part || at < stored_at || at + block.stored > stored_at + stored.size())
            {
                // Blocks that follow each other are read at once.
                if (part >= parts.size() || parts[static_cast<size_t>(part)] == NoFile) throw BadData("IoStore .ucas file missing");
                const ContainerFile & file = files[parts[static_cast<size_t>(part)]];
                uint64_t last = at + block.stored;
                for (uint64_t next = b + 1; next < end; ++next)
                {
                    const Block & other = blocks[static_cast<size_t>(next)];
                    const auto [other_part, other_at] = split(other);
                    if (other_part != part || other_at < last || other_at - last > MaxGap || other_at + other.stored - at > MaxRead) break;
                    last = other_at + other.stored;
                }
                if (at > file.size || block.stored > file.size - at) throw BadData("IoStore block past the end of its .ucas file");
                stored = file.read(at, std::min(last, file.size) - at);
                stored_part = part;
                stored_at = at;
            }
            const std::string_view method = block.method == 0 ? std::string_view{} : block.method <= methods.size() ? std::string_view{methods[block.method - 1]} : "unknown";
            if (!Decompress(method, Sub(stored, at - stored_at, block.stored), block.size, decoded)) throw BadData("IoStore block does not decompress (" + std::string(method) + ")");
            bytes += decoded;
        }
        const auto [offset, size] = ranges[chunk];
        return std::string(Sub(bytes, offset - first * block_size, size));
    }
};
struct IoFiles
{
    std::map<std::string, size_t> names; // in lower case
    std::set<size_t> handled;
};
// Empty when the file is no table of contents, or when it cannot be used.
std::optional<Toc> ReadToc(size_t index, const std::vector<ContainerFile> & files, IoFiles & found)
{
    constexpr std::string_view Magic{"-==--==--==--==-", 16};
    constexpr uint64_t HeaderSize = 144, MaxBlock = 16 * 1024 * 1024;
    const ContainerFile & file = files[index];
    const std::string name = LowerCase(file.name);
    if (!name.ends_with(".utoc") || file.size < HeaderSize || file.size > MaxChunk) return {};
    const std::string bytes = file.read(0, file.size);
    if (!bytes.starts_with(Magic)) return {};
    const std::string stem = name.substr(0, name.size() - 5);
    const uint32_t part_count = std::max(Load<uint32_t>(bytes, 52), 1U);
    if (part_count > files.size()) throw BadData("IoStore .ucas file count");
    Toc toc;
    toc.name = file.name;
    toc.version = static_cast<uint8_t>(bytes[16]);
    toc.parts.assign(part_count, NoFile);
    std::set<size_t> own{index};
    for (uint32_t part = 0; part < part_count; ++part)
        if (const std::map<std::string, size_t>::const_iterator ucas = found.names.find(stem + (part ? "_s" + std::to_string(part) : "") + ".ucas"); ucas != found.names.end())
        {
            toc.parts[part] = ucas->second;
            own.insert(ucas->second);
        }
    if (own.size() == 1) return {};
    if ((static_cast<uint8_t>(bytes[80]) & 2) != 0)
    {
        found.handled.merge(own); // nothing to find in there
        throw BadData("IoStore container is encrypted");
    }
    const uint32_t chunks = Load<uint32_t>(bytes, 24), blocks = Load<uint32_t>(bytes, 28), methods = Load<uint32_t>(bytes, 36), method_size = Load<uint32_t>(bytes, 40);
    toc.block_size = Load<uint32_t>(bytes, 44);
    if (Load<uint32_t>(bytes, 32) != 12 || toc.block_size == 0 || toc.block_size > MaxBlock) throw BadData("IoStore block layout");
    if (toc.version >= 3 && part_count > 1) toc.part_size = Load<uint64_t>(bytes, 88);
    const uint64_t seeds = toc.version >= 4 ? Load<uint32_t>(bytes, 84) : 0, overflows = toc.version >= 5 ? Load<uint32_t>(bytes, 96) : 0;
    // Each table is known to be there before anything is reserved for it.
    Cursor cursor{bytes, Load<uint32_t>(bytes, 20)};
    const std::string_view ids = cursor.Bytes(uint64_t{chunks} * 12), ranges = cursor.Bytes(uint64_t{chunks} * 10);
    cursor.Bytes((seeds + overflows) * 4);
    const std::string_view block_table = cursor.Bytes(uint64_t{blocks} * 12);
    const std::string_view names = cursor.Bytes(uint64_t{methods} * method_size);
    toc.ids.resize(chunks);
    toc.ranges.resize(chunks);
    for (size_t i = 0; i < chunks; ++i)
    {
        std::memcpy(toc.ids[i].data(), ids.data() + i * 12, 12);
        toc.ranges[i] = {LoadBig(ranges, i * 10, 5), LoadBig(ranges, i * 10 + 5, 5)};
    }
    toc.blocks.resize(blocks);
    for (size_t i = 0; i < blocks; ++i)
        toc.blocks[i] = {LoadLittle(block_table, i * 12, 5), static_cast<uint32_t>(LoadLittle(block_table, i * 12 + 5, 3)), static_cast<uint32_t>(LoadLittle(block_table, i * 12 + 8, 3)), static_cast<uint8_t>(block_table[i * 12 + 11])};
    for (size_t i = 0; i < names.size(); i += method_size)
    {
        const std::string_view method = names.substr(i, method_size);
        toc.methods.emplace_back(method.substr(0, method.find('\0')));
    }
    found.handled.merge(own);
    return toc;
}

// A shader library chunk (Unreal 5): its shaders are in groups, each a chunk of its own.
struct IoLibrary
{
    struct Group
    {
        ChunkId id;
        Library::Range shaders; // in the indices
        uint32_t size, stored;
    };
    std::string origin, table; // `library` points into the table
    std::vector<Group> groups;
    std::vector<uint64_t> entries; // per shader: 4 bits of frequency, 30 of group, 30 of offset in the group
    Library library;
};
std::unique_ptr<IoLibrary> ParseIoLibrary(std::string bytes, std::string origin)
{
    constexpr size_t Material = 8, Entry = 8, Group = 16;
    for (const size_t hash : {size_t{20}, size_t{8}}) // the engine's versions differ
    {
        try
        {
            std::unique_ptr<IoLibrary> result = std::make_unique<IoLibrary>();
            result->table = bytes;
            result->origin = origin;
            Cursor cursor{result->table};
            if (cursor.Next<uint32_t>() != 1) return {};
            cursor.Array(hash); // of the materials
            const size_t count = cursor.Array(hash).size() / hash;
            const std::string_view ids = cursor.Array(12), materials = cursor.Array(Material), entries = cursor.Array(Entry), groups = cursor.Array(Group), indices = cursor.Array(4);
            if (cursor.at != bytes.size() || entries.size() / Entry != count || groups.size() / Group != ids.size() / 12) continue;
            result->library.Shaders(count);
            result->library.Materials(Ranges(materials, Material), indices);
            for (size_t i = 0; i < count; ++i) result->entries.push_back(Load<uint64_t>(entries, i * Entry));
            for (size_t i = 0; i < groups.size() / Group; ++i)
            {
                IoLibrary::Group & group = result->groups.emplace_back();
                std::memcpy(group.id.data(), ids.data() + i * 12, 12);
                group.shaders = {Load<uint32_t>(groups, i * Group), Load<uint32_t>(groups, i * Group + 4)};
                group.size = Load<uint32_t>(groups, i * Group + 8);
                group.stored = Load<uint32_t>(groups, i * Group + 12);
            }
            return result;
        }
        catch (const BadData &)
        {
        }
    }
    return {};
}
void SearchGroup(IoLibrary & from, size_t index, const std::string & chunk, const Output & out)
{
    const IoLibrary::Group & group = from.groups[index];
    std::string bytes;
    if (!(group.stored < group.size ? DecompressShaders(chunk, group.size, bytes) : Decompress("None", chunk, group.size, bytes))) throw BadData("shader group does not decompress");
    out.decoded(bytes.size());
    std::vector<Library::Part> parts;
    const std::string_view shaders = from.library.Indices(group.shaders);
    for (size_t at = 0; at < shaders.size(); at += 4)
    {
        const uint32_t shader = Load<uint32_t>(shaders, at);
        if (shader >= from.entries.size()) throw BadData("shader index out of range");
        const uint64_t entry = from.entries[shader];
        if (((entry >> 4) & 0x3fffffff) == index) parts.push_back({static_cast<size_t>(entry >> 34), shader});
    }
    std::ranges::sort(parts, {}, &Library::Part::offset);
    from.library.Search(bytes, from.origin + "#shaders" + std::to_string(index), parts, out);
}

constexpr uint64_t EntrySize = 53; // of what is written before a file of a pak, without its compressed blocks
struct PakFile
{
    std::string path;
    uint64_t offset{}, stored{}, size{};
    uint32_t method{}, block_size{};
    std::vector<uint32_t> blocks; // stored sizes
};
struct PakIndex
{
    std::vector<PakFile> files; // those that can hold shaders
    std::vector<std::string> methods;
    bool without_names{}; // `files` are shader archives, named after their offsets
};
std::string ReadText(Cursor & cursor)
{
    // A negative length counts UTF-16 characters.
    const int64_t length = cursor.Next<int32_t>();
    const std::string_view text = cursor.Bytes(static_cast<uint64_t>(length < 0 ? -length * 2 : length));
    if (length >= 0) return std::string(text.substr(0, text.empty() ? 0 : text.size() - 1));
    std::string result;
    for (size_t i = 0; i + 2 < text.size(); i += 2) result.push_back(text[i + 1] == 0 && static_cast<uint8_t>(text[i]) < 128 ? text[i] : '?');
    return result;
}
bool IsArchive(std::string_view path)
{
    return LowerCase(path).ends_with(".ushaderbytecode");
}
bool CanHoldShaders(std::string_view path)
{
    const std::string name = LowerCase(path);
    return IsArchive(name) || name.ends_with(".uexp") || name.ends_with(".uasset") || name.find("globalshadercache") != std::string::npos;
}
PakFile ReadPakFile(std::string path, std::string_view entries, uint64_t at)
{
    Cursor cursor{entries, at};
    PakFile file{std::move(path)};
    const uint32_t bits = cursor.Next<uint32_t>();
    const auto number = [&](unsigned small_bit) { return ((bits >> small_bit) & 1) != 0 ? uint64_t{cursor.Next<uint32_t>()} : cursor.Next<uint64_t>(); };
    const uint32_t block_code = bits & 0x3f, block_count = (bits >> 6) & 0xffff;
    const bool encrypted = ((bits >> 22) & 1) != 0;
    file.method = (bits >> 23) & 0x3f;
    file.block_size = block_code == 0x3f ? cursor.Next<uint32_t>() : block_code << 11;
    file.offset = number(31);
    file.size = number(30);
    file.stored = file.method ? number(29) : file.size;
    const bool in_place = file.method == 0 && IsArchive(file.path); // read in parts, whatever its size
    if (encrypted || (!in_place && (file.size > MaxChunk || file.stored > MaxChunk))) return {};
    if (block_count == 1) file.blocks.push_back(static_cast<uint32_t>(file.stored));
    else
        for (uint32_t i = 0; i < block_count; ++i) file.blocks.push_back(cursor.Next<uint32_t>());
    return file;
}
// The files of a pak whose list of files is encrypted: each is stored after its own entry, in the clear.
// Only the shader archives that are not encrypted are given: they tell what they are.
std::vector<PakFile> ArchivesWithoutIndex(const ContainerFile & pak, uint64_t end, const Output & out)
{
    constexpr uint64_t Alignment = 16, Window = 4096, MaxPadding = 1024 * 1024, MaxBlocks = 65536;
    std::string window;
    uint64_t window_at{};
    const auto bytes = [&](uint64_t at, uint64_t size) {
        if (at > end || size > end - at) throw BadData("pak entry past the end");
        if (at < window_at || at + size > window_at + window.size())
        {
            out.read(0);
            window_at = at;
            window = pak.read(at, std::min(std::max(Window, size), end - at));
        }
        return Sub(window, at - window_at, size);
    };
    struct Entry
    {
        uint64_t header, stored;
        bool as_is, encrypted;
    };
    // uint64_t 0, uint64_t stored, uint64_t size, uint32_t method, uint8_t sha1[20], the compressed
    // blocks after their count, uint8_t encrypted, uint32_t block_size.
    const auto entry_at = [&](uint64_t at) -> std::optional<Entry> {
        if (at > end || EntrySize > end - at) return {};
        const std::string head(bytes(at, EntrySize));
        const uint64_t stored = Load<uint64_t>(head, 8), size = Load<uint64_t>(head, 16);
        const uint32_t method = Load<uint32_t>(head, 24);
        uint64_t blocks{};
        if (method != 0)
        {
            const uint32_t count = Load<uint32_t>(head, 48);
            if (count == 0 || count > MaxBlocks) return {};
            blocks = 4 + 16 * uint64_t{count};
        }
        else if (stored != size || std::string_view(head).substr(28, 20).find_first_not_of('\0') == std::string_view::npos) return {};
        const uint64_t header = EntrySize + blocks;
        if (Load<uint64_t>(head, 0) != 0 || method > 5 || header > end - at || stored > end - at - header) return {};
        if (blocks && Load<uint64_t>(bytes(at, header), 52) != header) return {}; // where the first block is
        const uint8_t encrypted = static_cast<uint8_t>(bytes(at, header)[header - 5]);
        if (encrypted > 1 || (!blocks && Load<uint32_t>(head, 49) != 0)) return {};
        return Entry{header, stored, method == 0, encrypted != 0};
    };
    std::vector<PakFile> archives;
    for (uint64_t at = 0; at < end;)
    {
        // The next entry is right here, at a multiple of 16, or after more zero bytes: it starts with
        // 8 of them, so that where they end tells.
        const uint64_t aligned = (at + Alignment - 1) / Alignment * Alignment;
        std::optional<Entry> entry;
        uint64_t next = aligned;
        if (at == aligned || (aligned < end && bytes(at, aligned - at).find_first_not_of('\0') == std::string_view::npos)) entry = entry_at(next);
        if (!entry) entry = entry_at(next = at);
        if (!entry)
        {
            size_t zeros = std::string_view::npos;
            uint64_t from = at;
            for (; zeros == std::string_view::npos && from < end && from - at < MaxPadding; from += Window)
                zeros = bytes(from, std::min(Window, end - from)).find_first_not_of('\0');
            if (zeros == std::string_view::npos) break; // nothing but padding
            next = (from - Window + zeros) / Alignment * Alignment;
            if (next > at) entry = entry_at(next);
        }
        if (!entry) throw BadData("pak without a readable list of files");
        const uint64_t data = next + entry->header;
        if (entry->as_is && !entry->encrypted && entry->stored > 24 && Load<uint32_t>(bytes(data, 4), 0) == 2)
        {
            PakFile archive{std::to_string(next)};
            archive.offset = next;
            archive.size = archive.stored = entry->stored;
            archives.push_back(std::move(archive));
        }
        at = data + (entry->encrypted ? (entry->stored + Alignment - 1) / Alignment * Alignment : entry->stored);
    }
    return archives;
}
// Empty when the file is no such pak.
std::optional<PakIndex> ReadPakIndex(const ContainerFile & file, const Output & out)
{
    constexpr uint64_t FooterSize = 221;
    constexpr uint32_t Magic = 0x5A6F12E1;
    if (!LowerCase(file.name).ends_with(".pak") || file.size < FooterSize + 64) return {};
    const std::string footer = file.read(file.size - FooterSize, FooterSize);
    if (Load<uint32_t>(footer, 17) != Magic || Load<uint32_t>(footer, 21) != 11 || static_cast<uint8_t>(footer[16]) > 1) return {};
    const auto read = [&](uint64_t offset, uint64_t size) {
        if (offset > file.size || size > file.size - offset || size > MaxChunk) throw BadData("pak index out of range");
        return file.read(offset, size);
    };
    PakIndex result;
    if (footer[16] != 0)
    {
        result.without_names = true;
        result.files = ArchivesWithoutIndex(file, std::min(Load<uint64_t>(footer, 25), file.size - FooterSize), out);
        return result;
    }
    for (size_t i = 0; i < 5; ++i)
    {
        const std::string_view method = std::string_view(footer).substr(61 + i * 32, 32);
        result.methods.emplace_back(method.substr(0, method.find('\0')));
    }
    const std::string index = read(Load<uint64_t>(footer, 25), Load<uint64_t>(footer, 33));
    Cursor cursor{index};
    ReadText(cursor);                                  // mount point
    cursor.Bytes(4 + 8);                               // entry count, seed of the path hashes
    if (cursor.Next<int32_t>()) cursor.Bytes(8 + 8 + 20);  // index by path hash
    if (!cursor.Next<int32_t>()) return {};                // index by folder
    const uint64_t folders_offset = cursor.Next<uint64_t>(), folders_size = cursor.Next<uint64_t>();
    cursor.Bytes(20);
    const std::string_view entries = cursor.Array(1);
    const std::string folders = read(folders_offset, folders_size);
    Cursor names{folders};
    for (int32_t left = names.Next<int32_t>(); left > 0; --left)
    {
        const std::string folder = ReadText(names);
        for (int32_t count = names.Next<int32_t>(); count > 0; --count)
        {
            const std::string path = folder + ReadText(names);
            const int32_t at = names.Next<int32_t>();
            if (at < 0 || !CanHoldShaders(path)) continue;
            if (PakFile entry = ReadPakFile(path, entries, static_cast<uint64_t>(at)); entry.size) result.files.push_back(std::move(entry));
        }
    }
    return result;
}
std::string DecodePakFile(const ContainerFile & pak, const PakIndex & index, const PakFile & file)
{
    // The entry is written again before the data.
    const uint64_t header = EntrySize + (file.method ? 4 + 16 * uint64_t{file.blocks.size()} : 0);
    if (file.offset > pak.size || header + file.stored > pak.size - file.offset || file.stored > MaxChunk) throw BadData("pak file past the end");
    std::string stored = pak.read(file.offset + header, file.stored);
    if (file.method == 0) return stored;
    const std::string_view method = file.method <= index.methods.size() ? std::string_view{index.methods[file.method - 1]} : "unknown";
    std::string bytes, decoded;
    Cursor cursor{stored};
    for (const uint32_t block : file.blocks)
    {
        const uint64_t left = file.size - bytes.size();
        if (!Decompress(method, cursor.Bytes(block), file.block_size ? std::min<uint64_t>(left, file.block_size) : left, decoded)) throw BadData("pak block does not decompress (" + std::string(method) + ")");
        bytes += decoded;
    }
    return bytes;
}
} // namespace

std::set<size_t> ScanIoStore(const std::vector<ContainerFile> & files, const Output & out)
{
    IoFiles found;
    for (size_t i = 0; i < files.size(); ++i) found.names[LowerCase(files[i].name)] = i;
    std::vector<Toc> tocs;
    for (size_t i = 0; i < files.size(); ++i)
    {
        out.read(0);
        try
        {
            if (std::optional<Toc> toc = ReadToc(i, files, found)) tocs.push_back(*std::move(toc));
        }
        catch (const std::exception & error)
        {
            out.error(files[i].name + ": " + error.what());
        }
    }
    std::map<ChunkId, std::pair<size_t, uint32_t>> chunks; // the last container that has one, as the game mounts them
    for (size_t t = 0; t < tocs.size(); ++t)
        for (uint32_t c = 0; c < tocs[t].ids.size(); ++c) chunks[tocs[t].ids[c]] = {t, c};

    struct Job
    {
        size_t toc;
        uint32_t chunk;
        IoLibrary * library; // null: a package
        size_t group;
    };
    std::vector<Job> jobs;
    std::vector<std::unique_ptr<IoLibrary>> libraries;
    for (size_t t = 0; t < tocs.size(); ++t)
    {
        constexpr uint8_t PackageBefore4 = 2, Package = 1, ShaderLibrary = 8;
        const Toc & toc = tocs[t];
        const size_t before = libraries.size();
        for (uint32_t c = 0; c < toc.ids.size(); ++c)
        {
            if (toc.version < 4 || toc.ids[c][ChunkType] != ShaderLibrary) continue;
            out.read(0);
            try
            {
                if (std::unique_ptr<IoLibrary> library = ParseIoLibrary(toc.Read(c, files), toc.name)) libraries.push_back(std::move(library));
            }
            catch (const std::exception & error)
            {
                out.error(toc.name + ": " + error.what());
            }
        }
        for (size_t l = before; l < libraries.size(); ++l)
            for (size_t g = 0; g < libraries[l]->groups.size(); ++g)
                if (const std::map<ChunkId, std::pair<size_t, uint32_t>>::const_iterator chunk = chunks.find(libraries[l]->groups[g].id); chunk != chunks.end()) jobs.push_back({chunk->second.first, chunk->second.second, libraries[l].get(), g});
        // Without a library, each package holds the shaders of its own materials.
        if (before != libraries.size()) continue;
        for (uint32_t c = 0; c < toc.ids.size(); ++c)
            if (toc.ids[c][ChunkType] == (toc.version >= 4 ? Package : PackageBefore4) && toc.ranges[c].second >= 128) jobs.push_back({t, c, nullptr, 0});
    }
    Parallel(jobs.size(), [&](size_t i) {
        const Job & job = jobs[i];
        const Toc & toc = tocs[job.toc];
        const std::string origin = toc.name + "#" + std::to_string(job.chunk);
        uint64_t stored{};
        try
        {
            stored = toc.StoredSize(job.chunk);
        }
        catch (const std::exception & error)
        {
            out.error(origin + ": " + error.what());
            return;
        }
        out.read(stored);
        try
        {
            const std::string bytes = toc.Read(job.chunk, files);
            if (job.library)
            {
                SearchGroup(*job.library, job.group, bytes, out);
                return;
            }
            out.decoded(bytes.size());
            out.bytes(bytes, origin);
        }
        catch (const std::exception & error)
        {
            out.error(origin + ": " + error.what());
        }
    });
    for (const std::unique_ptr<IoLibrary> & library : libraries)
    {
        out.read(0);
        library->library.GiveMaterials(out);
    }
    return std::move(found.handled);
}

std::set<size_t> ScanPaks(const std::vector<ContainerFile> & files, const Output & out)
{
    std::set<size_t> handled, without_names;
    bool found_without_names{};
    for (size_t i = 0; i < files.size(); ++i)
    {
        const ContainerFile & pak = files[i];
        out.read(0);
        std::optional<PakIndex> index;
        try
        {
            index = ReadPakIndex(pak, out);
        }
        catch (const std::exception & error)
        {
            out.error(pak.name + ": " + error.what());
        }
        if (!index) continue;
        (index->without_names ? without_names : handled).insert(i);
        const auto search_archive = [&](const PakFile & file) {
            if (file.method != 0 || file.offset > pak.size || EntrySize + file.stored > pak.size - file.offset) return false;
            const uint64_t start = file.offset + EntrySize;
            return SearchArchive(file.stored, [&](uint64_t offset, uint64_t size) { return pak.read(start + offset, size); }, pak.name + "#" + file.path, out);
        };
        if (index->without_names)
        {
            for (const PakFile & file : index->files) found_without_names |= search_archive(file);
            continue;
        }
        const auto search = [&](const PakFile & file) {
            const std::string origin = pak.name + "#" + file.path;
            out.read(file.stored);
            std::string bytes;
            try
            {
                bytes = DecodePakFile(pak, *index, file);
            }
            catch (const std::exception & error)
            {
                out.error(origin + ": " + error.what());
                return;
            }
            out.decoded(bytes.size());
            const ReadBytes read = [&](uint64_t offset, uint64_t size) { return std::string(Sub(bytes, offset, size)); };
            if (!IsArchive(file.path) || !SearchArchive(bytes.size(), read, origin, out)) out.bytes(bytes, origin);
        };
        // An archive is searched by several threads itself.
        const std::ranges::subrange<std::vector<PakFile>::iterator> archives = std::ranges::stable_partition(index->files, [](const PakFile & file) { return !IsArchive(file.path); });
        Parallel(static_cast<size_t>(archives.begin() - index->files.begin()), [&](size_t f) { search(index->files[f]); });
        for (const PakFile & file : archives)
            if (!search_archive(file)) search(file);
    }
    // A game that keeps its shaders in archives has none in its other files.
    if (found_without_names) handled.merge(without_names);
    return handled;
}

uint64_t DecodeShaders(std::string_view data, const std::function<void(std::string_view)> & decoded)
{
    uint64_t total = Harvest::DecodeUnrealShaders(data, decoded);
    // Oodle: a table of 20-byte hashes, then for each shader its stored size, its bytes, its decoded
    // size and a byte that tells its stage.
    std::string batch, piece;
    const auto take = [&] {
        total += piece.size();
        batch += piece;
        batch.resize((batch.size() + 3) & ~size_t{3}, '\0');
        if (batch.size() < Batch) return;
        decoded(batch);
        batch.clear();
    };
    struct Row
    {
        std::string_view stored;
        uint32_t size;
    };
    std::vector<Row> rows;
    for (size_t at = 12; at + 8 < data.size(); ++at)
    {
        if (!IsOodle(data.substr(at, 1))) continue;
        const uint32_t count = Load<uint32_t>(data, at - 8);
        if (count == 0 || uint64_t{count} * 20 + 12 > at || Load<uint32_t>(data, at - 12 - uint64_t{count} * 20) != count) continue;
        rows.clear();
        Cursor cursor{data, at - 4};
        try
        {
            while (rows.size() < count)
            {
                Row & row = rows.emplace_back();
                const uint32_t stored = cursor.Next<uint32_t>();
                if (stored == 0 || stored > MaxShader) break;
                row.stored = cursor.Bytes(stored);
                row.size = cursor.Next<uint32_t>();
                if (cursor.Next<uint8_t>() > 15 || row.size < stored || row.size > MaxShader)
                {
                    row.size = 0;
                    break;
                }
            }
        }
        catch (const BadData &)
        {
            continue;
        }
        if (rows.size() != count || rows.back().size == 0) continue;
        // The first shader proves the table. One stored as it is can only be told by its own magic.
        const auto decode = [&](const Row & row) { return Decompress(row.stored.size() == row.size ? "None" : "Oodle", row.stored, row.size, piece); };
        if (rows[0].stored.size() == rows[0].size && !rows[0].stored.starts_with("LSLG") && rows[0].stored.find(Harvest::Nvn2ControlMagic) == std::string_view::npos) continue;
        if (!decode(rows[0])) continue;
        take();
        for (size_t i = 1; i < rows.size(); ++i)
            if (decode(rows[i])) take();
        at = static_cast<size_t>(cursor.at) - 1;
    }
    if (!batch.empty()) decoded(batch);
    return total;
}
} // namespace VideoCommon::ShaderProfile::Unreal
