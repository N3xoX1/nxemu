// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu_video_core/shader_profile_archives.h"
#include "yuzu_video_core/shader_profile_bytes.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_lzma.h"
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <ooz_decode.h>
#include <optional>

namespace VideoCommon::ShaderProfile
{
std::vector<ZipEntry> ZipDirectory(uint64_t size, const ReadBytes & read)
{
    constexpr uint32_t In64 = 0xffffffff; // the value is in the ZIP64 field
    const std::string tail = read(size - std::min<uint64_t>(size, 0x10000 + 22), std::min<uint64_t>(size, 0x10000 + 22));
    const size_t end = tail.rfind(std::string_view{"PK\5\6", 4});
    if (end == std::string::npos) return {};
    uint64_t count = Load<uint16_t>(tail, end + 10), bytes = Load<uint32_t>(tail, end + 12), offset = Load<uint32_t>(tail, end + 16);
    if (end >= 20 && std::string_view(tail).substr(end - 20).starts_with(std::string_view{"PK\6\7", 4}))
    {
        const uint64_t at = Load<uint64_t>(tail, end - 12);
        if (at > size || size - at < 56) throw BadData("ZIP64 directory out of range");
        const std::string record = read(at, 56);
        if (!record.starts_with(std::string_view{"PK\6\6", 4})) throw BadData("bad ZIP64 directory");
        count = Load<uint64_t>(record, 32);
        bytes = Load<uint64_t>(record, 40);
        offset = Load<uint64_t>(record, 48);
    }
    if (offset > size || bytes > size - offset || bytes > MaxDecodedResource) throw BadData("ZIP directory out of range");
    const std::string directory = read(offset, bytes);
    std::vector<ZipEntry> entries;
    Cursor cursor{directory};
    for (; count; --count)
    {
        const std::string_view fixed = cursor.Bytes(46);
        if (!fixed.starts_with(std::string_view{"PK\1\2", 4})) throw BadData("bad ZIP directory");
        ZipEntry entry{Load<uint32_t>(fixed, 42), Load<uint32_t>(fixed, 20), Load<uint32_t>(fixed, 24), Load<uint16_t>(fixed, 10), (Load<uint16_t>(fixed, 8) & 1) != 0, {}};
        entry.name = cursor.Bytes(Load<uint16_t>(fixed, 28));
        Cursor extra{cursor.Bytes(Load<uint16_t>(fixed, 30))};
        cursor.Bytes(Load<uint16_t>(fixed, 32)); // comment
        while (extra.at + 4 <= extra.data.size())
        {
            const uint16_t id = extra.Next<uint16_t>();
            Cursor field{extra.Bytes(extra.Next<uint16_t>())};
            if (id != 1) continue;
            for (uint64_t * value : {&entry.size, &entry.stored, &entry.header})
                if (*value == In64) *value = field.Next<uint64_t>();
        }
        entries.push_back(entry);
    }
    return entries;
}

uint64_t ZipDataOffset(const ZipEntry & entry, uint64_t size, const ReadBytes & read)
{
    if (entry.header > size || size - entry.header < 30) throw BadData("ZIP member out of range");
    const std::string header = read(entry.header, 30);
    if (!header.starts_with(std::string_view{"PK\3\4", 4})) throw BadData("bad ZIP member");
    const uint64_t offset = entry.header + 30 + Load<uint16_t>(header, 26) + Load<uint16_t>(header, 28);
    if (offset > size || entry.stored > size - offset) throw BadData("ZIP member out of range");
    return offset;
}

namespace
{
// A PACx block: chunks one after the other, each with its stored and decoded size in `table`.
std::string PacxBlock(std::string_view data, uint64_t offset, std::string_view table, uint64_t stored, uint64_t size)
{
    if (size > MaxDecodedResource) throw BadData("PACx block size");
    Cursor chunks{Sub(data, offset, stored)}, sizes{table};
    std::string out;
    while (sizes.at < table.size())
    {
        const std::string_view chunk = chunks.Bytes(sizes.Next<uint32_t>());
        const uint32_t decoded = sizes.Next<uint32_t>();
        if (decoded > size - out.size()) throw BadData("PACx chunk size");
        if (chunk.size() == decoded)
            out += chunk;
        else
            out += DecodeLz4(chunk, decoded);
    }
    if (chunks.at != stored || out.size() != size) throw BadData("PACx sizes do not add up");
    return out;
}
} // namespace

bool IsPacx(std::string_view data)
{
    return data.starts_with("PACx403L");
}

void PacxParts(std::string_view data, const std::function<void(std::string_view)> & part)
{
    const uint64_t chunks = uint64_t{0x30} + Load<uint32_t>(data, 0x20);
    const std::string root = PacxBlock(data, Load<uint32_t>(data, 0x10), Sub(data, chunks + 4, uint64_t{Load<uint32_t>(data, chunks)} * 8), Load<uint32_t>(data, 0x14), Load<uint32_t>(data, 0x18));
    // The root names what the archive holds.
    if (!root.starts_with("PACx402L") || root.find("Shader") == std::string::npos) return;
    part(root);
    if (Load<uint32_t>(root, 0x14) < 16) return; // no blocks
    const uint64_t trees = uint64_t{0x30} + Load<uint32_t>(root, 0x10);
    const std::string_view blocks = Sub(root, Load<uint64_t>(root, trees + 8), std::min<uint64_t>(Load<uint64_t>(root, trees), root.size()) * 0x20);
    for (size_t at = 0; at < blocks.size(); at += 0x20)
        part(PacxBlock(data, Load<uint32_t>(blocks, at + 16), Sub(root, Load<uint64_t>(blocks, at + 24), uint64_t{Load<uint32_t>(blocks, at + 20)} * 8), Load<uint32_t>(blocks, at + 8), Load<uint32_t>(blocks, at + 12)));
}

void ScanVzip(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    constexpr uint64_t MaxShader = 4 * 1024 * 1024, MinShader = 0x70;
    constexpr size_t Chunk = 0x10000;
    std::vector<ZipEntry> entries;
    try
    {
        entries = ZipDirectory(size, read);
    }
    catch (const std::exception & error)
    {
        out.error(origin + ": " + error.what());
        return;
    }
    std::erase_if(entries, [&](const ZipEntry & entry) { return entry.method != 0 || entry.encrypted || entry.stored == 0 || entry.stored > MaxShader || entry.size < MinShader || entry.size > MaxShader; });
    Parallel(entries.size(), [&](size_t i) {
        const ZipEntry & entry = entries[i];
        out.read(0);
        std::string decoded;
        try
        {
            const uint64_t offset = ZipDataOffset(entry, size, read);
            // Only shaders are unpacked: their first bytes are as they are, after an LZ4 token.
            const std::string head = read(offset, std::min<uint64_t>(entry.stored, 32));
            if (head.find(Harvest::ViperMagic) == std::string::npos && head.find(Harvest::Nvn2ControlMagic) == std::string::npos) return;
            const std::string stored = read(offset, entry.stored);
            if (entry.stored == entry.size)
                decoded = stored;
            else
            {
                // LZ4 chunks of 64 KB, whose matches reach back into the ones before.
                decoded.resize(static_cast<size_t>(entry.size));
                Cursor cursor{stored};
                for (size_t done = 0; done < decoded.size();)
                {
                    const std::string_view chunk = cursor.Bytes(cursor.Next<uint32_t>());
                    if (chunk.empty()) throw BadData("empty VZIP chunk");
                    if (chunk.size() == std::min(Chunk, decoded.size() - done))
                    {
                        std::memcpy(decoded.data() + done, chunk.data(), chunk.size());
                        done += chunk.size();
                    }
                    else
                        done = DecodeLz4Block(chunk, decoded, done);
                }
            }
        }
        catch (const std::exception & error)
        {
            out.error(origin + "#" + std::to_string(i) + ": " + error.what());
            return;
        }
        out.read(entry.stored);
        out.decoded(decoded.size());
        out.bytes(decoded, origin + "#" + std::to_string(i));
    });
}

namespace
{
bool IsShaderName(std::string_view name)
{
    return LowerCase(name).find("shader") != std::string::npos;
}
std::string_view Text(std::string_view data, uint64_t offset)
{
    const std::string_view text = Sub(data, offset, data.size() - std::min<uint64_t>(offset, data.size()));
    const size_t end = text.find('\0');
    if (end == std::string_view::npos) throw BadData("name without an end");
    return text.substr(0, end);
}
std::string DecodeOodle(std::string_view data, uint64_t size)
{
    if (size > MaxDecodedResource) throw BadData("file too large");
    std::string out(static_cast<size_t>(size), '\0');
    if (!Ooz::Decompress(reinterpret_cast<const uint8_t *>(data.data()), data.size(), reinterpret_cast<uint8_t *>(out.data()), out.size())) throw BadData("Oodle data does not decompress");
    return out;
}
std::string Stored(std::string_view data, uint64_t size)
{
    if (data.size() != size) throw BadData("stored size");
    return std::string(data);
}
// Decodes and gives the files of an archive, several at a time.
struct NamedFile
{
    std::string name;
    std::function<std::string()> decode;
};
void GiveFiles(const std::vector<NamedFile> & files, const std::string & origin, const SearchOutput & out)
{
    Parallel(files.size(), [&](size_t i) {
        const std::string name = origin + "#" + files[i].name;
        out.read(0);
        std::string bytes;
        try
        {
            bytes = files[i].decode();
        }
        catch (const std::exception & error)
        {
            out.error(name + ": " + error.what());
            return;
        }
        out.decoded(bytes.size());
        out.bytes(bytes, name);
    });
}

// A FlatBuffers table.
struct FlatTable
{
    std::string_view data;
    uint64_t at;
    static FlatTable Root(std::string_view data) { return {data, Load<uint32_t>(data, 0)}; }
    // Where a field is; 0 when the table does not have it.
    uint64_t Field(size_t index) const
    {
        const int64_t layout = static_cast<int64_t>(at) - Load<int32_t>(data, at);
        if (layout < 0) throw BadData("range past the end");
        const uint64_t entry = 4 + 2 * index;
        if (entry + 2 > Load<uint16_t>(data, static_cast<uint64_t>(layout))) return 0;
        const uint16_t offset = Load<uint16_t>(data, static_cast<uint64_t>(layout) + entry);
        return offset ? at + offset : 0;
    }
    template <typename T>
    T Number(size_t index) const
    {
        const uint64_t field = Field(index);
        return field ? Load<T>(data, field) : T{};
    }
    // The bytes of a list, of `size` bytes an entry.
    std::string_view List(size_t index, size_t size) const
    {
        const uint64_t field = Field(index);
        return field ? ListAt(field, size) : std::string_view{};
    }
    // Of a list of tables or texts: where each is.
    std::vector<uint64_t> References(size_t index) const
    {
        const std::string_view list = List(index, 4);
        std::vector<uint64_t> references;
        for (size_t i = 0; i < list.size(); i += 4) references.push_back(static_cast<uint64_t>(list.data() - data.data()) + i + Load<uint32_t>(list, i));
        return references;
    }
    std::string_view ListAt(uint64_t field, size_t size) const
    {
        const uint64_t list = field + Load<uint32_t>(data, field);
        return Sub(data, list + 4, uint64_t{Load<uint32_t>(data, list)} * size);
    }
    std::string_view TextAt(uint64_t text) const { return Sub(data, text + 4, Load<uint32_t>(data, text)); }
};
// How Trinity names a pack in its table: FNV-1a.
uint64_t NameHash(std::string_view name)
{
    uint64_t hash = 0xcbf29ce484222645;
    for (const char c : name) hash = (hash ^ static_cast<uint8_t>(c)) * 0x100000001b3;
    return hash;
}
} // namespace

void ScanPkz(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    constexpr size_t EntrySize = 32;
    const std::string header = read(0, std::min<uint64_t>(size, 32));
    const uint64_t count = Load<uint32_t>(header, 16), entries_at = Load<uint32_t>(header, 20), names_size = Load<uint32_t>(header, 24);
    const uint64_t table_size = count * EntrySize + names_size;
    if (entries_at > size || table_size > size - entries_at || table_size > MaxDecodedResource) throw BadData("pkz table out of range");
    out.read(table_size);
    const std::string table = read(entries_at, table_size);
    const std::string_view names = std::string_view(table).substr(static_cast<size_t>(count * EntrySize));
    std::vector<NamedFile> files;
    for (Cursor cursor{std::string_view(table).substr(0, table.size() - names.size())}; cursor.at < cursor.data.size();)
    {
        const std::string name(Text(names, cursor.Next<uint32_t>())), method(Text(names, cursor.Next<uint32_t>()));
        const uint64_t decoded = cursor.Next<uint64_t>(), offset = cursor.Next<uint64_t>(), stored = cursor.Next<uint64_t>();
        if (!IsShaderName(name)) continue;
        files.push_back({name, [=, &read, &out] {
            if (offset > size || stored > size - offset || stored > MaxDecodedResource) throw BadData("range past the end");
            out.read(stored);
            const std::string bytes = read(offset, stored);
            if (method == "OodleKraken") return DecodeOodle(bytes, decoded);
            if (method == "ZStandard") return DecodeZstd(bytes, ZstdFrameSize(bytes, MaxDecodedResource));
            if (method != "None") throw BadData("unknown pkz compression");
            return Stored(bytes, decoded);
        }});
    }
    GiveFiles(files, origin, out);
}

void ScanIga(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    constexpr uint64_t HeaderSize = 56, EntrySize = 16, BlockSize = 0x8000;
    constexpr uint32_t AsItIs = 0xffffffff, Lzma = 2;
    const std::string header = read(0, std::min<uint64_t>(size, HeaderSize));
    if (const uint32_t version = Load<uint32_t>(header, 4); version != 12 && version != 13) throw BadData("unknown IGA version");
    const uint64_t count = Load<uint32_t>(header, 12), sector = Load<uint32_t>(header, 16);
    const uint64_t large = Load<uint32_t>(header, 28), medium = Load<uint32_t>(header, 32), small = Load<uint32_t>(header, 36);
    const uint64_t names_at = Load<uint64_t>(header, 40), names_size = Load<uint32_t>(header, 48);
    const uint64_t entries_at = count * 4, large_at = entries_at + count * EntrySize, medium_at = large_at + large * 4, small_at = medium_at + medium * 2;
    const uint64_t table_size = small_at + small;
    if (table_size > size - HeaderSize || names_at > size || names_size > size - names_at || std::max(table_size, names_size) > MaxDecodedResource) throw BadData("IGA table out of range");
    out.read(table_size + names_size);
    const std::string table = read(HeaderSize, table_size), names = read(names_at, names_size);
    // Files are cut into blocks. Each has a sector where it starts and, in the top bit, whether it is
    // compressed, in a table of numbers wide enough for the file's size.
    const auto blocks = [&, table_view = std::string_view(table)](uint64_t file_size, uint64_t first, uint64_t number) {
        const auto [at, width, total] = file_size > 0x7fff * sector ? std::tuple(large_at, 4U, large) : file_size > 0x7f * sector ? std::tuple(medium_at, 2U, medium) : std::tuple(small_at, 1U, small);
        if (first > total || number > total - first) throw BadData("IGA blocks out of range");
        std::vector<std::pair<uint64_t, bool>> result;
        for (uint64_t i = first; i < first + number; ++i)
        {
            const uint64_t value = LoadLittle(table_view, at + i * width, width), top = uint64_t{1} << (width * 8 - 1);
            result.emplace_back((value & (top - 1)) * sector, (value & top) != 0);
        }
        return result;
    };
    std::vector<NamedFile> files;
    for (uint64_t i = 0; i < count; ++i)
    {
        const std::string name(Text(names, Load<uint32_t>(names, i * 4)));
        if (!IsShaderName(name)) continue;
        const std::string_view entry = Sub(table, entries_at + i * EntrySize, EntrySize);
        const uint64_t offset = LoadLittle(entry, 0, 5), decoded = Load<uint32_t>(entry, 8);
        const uint32_t storage = Load<uint32_t>(entry, 12);
        files.push_back({name, [=, &read, &out, &blocks] {
            if (offset > size || decoded > MaxDecodedResource) throw BadData("range past the end");
            const auto part = [&](uint64_t at, uint64_t length) {
                if (at > size - offset) throw BadData("range past the end");
                length = std::min(length, size - offset - at);
                out.read(length);
                return read(offset + at, length);
            };
            if (storage == AsItIs) return Stored(part(0, decoded), decoded);
            if (storage >> 28 != Lzma) throw BadData("unknown IGA compression");
            std::string bytes;
            for (const auto & [at, compressed] : blocks(decoded, storage & 0xfffffff, (decoded + BlockSize - 1) / BlockSize))
            {
                const uint64_t want = std::min(BlockSize, decoded - bytes.size());
                const std::string stored = part(at, compressed ? BlockSize + 9 : want);
                // The size before a block does not count the five bytes of LZMA properties.
                bytes += compressed ? DecodeLzma(Sub(stored, 4, uint64_t{Load<uint32_t>(stored, 0)} + 5), static_cast<size_t>(want)) : Stored(stored, want);
            }
            return bytes;
        }});
    }
    GiveFiles(files, origin, out);
}

void ScanTrpfs(uint64_t size, const ReadBytes & read, std::string_view names, const std::string & origin, const SearchOutput & out)
{
    constexpr uint8_t OodleKraken = 3, AsItIs = 0xff;
    std::map<uint64_t, std::string_view> packs; // the ones to open, by the hash of their name
    const FlatTable description = FlatTable::Root(names);
    for (const uint64_t text : description.References(1))
        if (const std::string_view name = description.TextAt(text); IsShaderName(name)) packs.emplace(NameHash(name), name);

    const uint64_t table_at = Load<uint64_t>(read(0, std::min<uint64_t>(size, 16)), 8);
    if (table_at > size || size - table_at > MaxDecodedResource) throw BadData("trpfs table out of range");
    out.read(size - table_at);
    const std::string table = read(table_at, size - table_at);
    const FlatTable root = FlatTable::Root(table);
    const std::string_view hashes = root.List(0, 8), offsets = root.List(1, 8);
    if (hashes.size() != offsets.size()) throw BadData("trpfs table sizes");
    std::vector<uint64_t> ends{table_at}; // a pack ends where the next one starts
    for (size_t at = 0; at < offsets.size(); at += 8) ends.push_back(Load<uint64_t>(offsets, at));
    std::ranges::sort(ends);

    std::vector<NamedFile> files;
    for (size_t at = 0; at < hashes.size(); at += 8)
    {
        const std::map<uint64_t, std::string_view>::const_iterator pack = packs.find(Load<uint64_t>(hashes, at));
        if (pack == packs.end()) continue;
        const std::string name(pack->second);
        try
        {
            const uint64_t start = Load<uint64_t>(offsets, at);
            const std::vector<uint64_t>::const_iterator end = std::ranges::upper_bound(ends, start);
            if (end == ends.end() || *end > size || *end - start > MaxDecodedResource) throw BadData("pack out of range");
            out.read(*end - start);
            const std::shared_ptr<const std::string> bytes = std::make_shared<const std::string>(read(start, *end - start));
            const FlatTable contents = FlatTable::Root(*bytes);
            const std::vector<uint64_t> members = contents.References(1);
            for (size_t i = 0; i < members.size(); ++i)
                files.push_back({name + "#" + std::to_string(i), [bytes, file = FlatTable{*bytes, members[i]}] {
                    const uint64_t decoded = file.Number<uint64_t>(3);
                    const std::string_view stored = file.List(4, 1);
                    switch (file.Number<uint8_t>(1))
                    {
                    case OodleKraken: return DecodeOodle(stored, decoded);
                    case AsItIs: return Stored(stored, decoded);
                    default: throw BadData("unknown trpak compression");
                    }
                }});
        }
        catch (const std::exception & error)
        {
            out.error(origin + "#" + name + ": " + error.what());
        }
    }
    GiveFiles(files, origin, out);
}

void ScanIdcl(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    constexpr uint64_t HeaderSize = 0x7c, EntrySize = 0x90;
    constexpr uint8_t AsItIs = 0, OodleKraken = 2;
    const std::string header = read(0, std::min(size, HeaderSize));
    if (Load<uint32_t>(header, 4) != 12) throw BadData("unknown IDCL version");
    const uint64_t count = Load<uint32_t>(header, 0x20), dependencies = Load<uint32_t>(header, 0x28), indices = Load<uint32_t>(header, 0x2c);
    const uint64_t names_at = Load<uint64_t>(header, 0x40), indices_at = Load<uint64_t>(header, 0x60);
    // The tables follow one another: entries, names, then the lists of dependencies and of indices.
    const uint64_t table_size = indices_at + dependencies * 4 + indices * 8;
    if (indices_at > size || table_size > size || table_size > MaxDecodedResource) throw BadData("IDCL table out of range");
    out.read(table_size);
    const std::string table = read(0, table_size);
    const std::string_view entries = Sub(table, HeaderSize, count * EntrySize), index = Sub(table, indices_at + dependencies * 4, indices * 8);
    const uint64_t name_count = Load<uint64_t>(table, names_at);
    if (name_count > table.size() / 8) throw BadData("IDCL names out of range");
    const uint64_t texts_at = names_at + 8 + name_count * 8;
    const auto name = [&](uint64_t at) {
        const uint64_t number = Load<uint64_t>(index, std::min<uint64_t>(at, indices) * 8);
        return Text(table, texts_at + Load<uint64_t>(table, names_at + 8 + std::min(number, name_count) * 8));
    };
    std::vector<NamedFile> files;
    for (uint64_t at = 0; at < entries.size(); at += EntrySize)
    {
        const std::string_view entry = entries.substr(static_cast<size_t>(at), EntrySize);
        const uint64_t names = Load<uint64_t>(entry, 0x20); // its type, then its name
        if (name(names) != "renderProgResource") continue;
        const uint64_t offset = Load<uint64_t>(entry, 0x38), stored = Load<uint64_t>(entry, 0x40), decoded = Load<uint64_t>(entry, 0x48);
        const uint8_t method = Load<uint8_t>(entry, 0x70);
        if (stored == 0) continue; // a .meta lists the entries of the .resources, without their bytes
        // Several have the same name: one for each set of options.
        files.push_back({std::string(name(names + 1)) + "#" + std::to_string(at / EntrySize), [=, &read, &out] {
            if (offset > size || stored > size - offset || stored > MaxDecodedResource) throw BadData("range past the end");
            out.read(stored);
            const std::string bytes = read(offset, stored);
            if (method == OodleKraken) return DecodeOodle(bytes, decoded);
            if (method != AsItIs) throw BadData("unknown IDCL compression");
            return Stored(bytes, decoded);
        }});
    }
    GiveFiles(files, origin, out);
}

namespace
{
// A table of CRI Middleware, all in big endian: columns with a value for each row or one for all.
class CriTable
{
public:
    explicit CriTable(std::string_view chunk)
    {
        if (!chunk.starts_with("@UTF")) throw BadData("not a CRI table, or a masked one");
        data = Sub(chunk, 8, LoadBig(chunk, 4, 4));
        rows_at = LoadBig(data, 2, 2);
        texts_at = LoadBig(data, 4, 4);
        row_size = LoadBig(data, 18, 2);
        rows = LoadBig(data, 20, 4);
        Sub(data, rows_at, rows * row_size);
        if (rows > data.size()) throw BadData("CRI row count"); // rows can have no size
        constexpr uint8_t Constant = 0x30, OtherConstant = 0x70, InRow = 0x50;
        uint64_t at = 24, row_offset = 0;
        for (uint64_t count = LoadBig(data, 16, 2); count; --count)
        {
            const uint8_t flags = Load<uint8_t>(data, at), storage = flags & 0xf0;
            const std::string_view name = Text(data, texts_at + LoadBig(data, at + 1, 4));
            const size_t width = Width(flags & 0xf);
            at += 5;
            if (storage == InRow)
            {
                columns[name] = {row_offset, width, true};
                row_offset += width;
            }
            else if (storage == Constant || storage == OtherConstant)
            {
                columns[name] = {at, width, false};
                at += width;
            }
        }
        if (row_offset > row_size) throw BadData("CRI row size");
    }
    uint64_t Rows() const { return rows; }
    // 0 without such a column.
    uint64_t Number(uint64_t row, std::string_view name) const
    {
        const std::map<std::string_view, Column>::const_iterator column = columns.find(name);
        if (column == columns.end()) return 0;
        const auto & [offset, width, in_row] = column->second;
        return LoadBig(data, in_row ? rows_at + row * row_size + offset : offset, width);
    }
    std::string_view String(uint64_t row, std::string_view name) const { return columns.contains(name) ? Text(data, texts_at + Number(row, name)) : std::string_view{}; }

private:
    struct Column
    {
        uint64_t offset;
        size_t width;
        bool in_row;
    };
    static size_t Width(uint8_t type)
    {
        constexpr uint8_t Widths[]{1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 4, 8}; // numbers, then text and bytes
        if (type >= std::size(Widths)) throw BadData("unknown CRI column");
        return Widths[type];
    }
    std::string_view data;
    uint64_t rows_at{}, texts_at{}, row_size{}, rows{};
    std::map<std::string_view, Column> columns;
};
// CRI's compression: LZ77 read and written from the end, after which the first bytes are as they are.
std::string DecodeCrilayla(std::string_view data, uint64_t size)
{
    constexpr uint64_t HeaderSize = 16, Start = 0x100;
    const uint64_t packed = Load<uint32_t>(data, 12);
    if (!data.starts_with("CRILAYLA") || size > MaxDecodedResource || Load<uint32_t>(data, 8) + Start != size) throw BadData("bad CRILAYLA header");
    const std::string_view source = Sub(data, HeaderSize, packed);
    std::string out(Sub(data, HeaderSize + packed, Start));
    out.resize(static_cast<size_t>(size));
    size_t at = source.size();
    uint32_t held{}, held_bits{};
    const auto bits = [&](uint32_t count) {
        for (; held_bits < count; held_bits += 8)
        {
            if (at == 0) throw BadData("truncated CRILAYLA");
            held = held << 8 | static_cast<uint8_t>(source[--at]);
        }
        held_bits -= count;
        return (held >> held_bits) & ((1U << count) - 1);
    };
    for (size_t left = out.size(); left > Start;)
    {
        if (!bits(1))
        {
            out[--left] = static_cast<char>(bits(8));
            continue;
        }
        const size_t distance = bits(13) + 3;
        size_t length = 3;
        // The length goes on as long as a part of it is all ones.
        for (uint32_t part = 0;; ++part)
        {
            constexpr uint8_t Parts[]{2, 3, 5, 8};
            const uint32_t width = Parts[std::min<size_t>(part, std::size(Parts) - 1)], value = bits(width);
            length += value;
            if (value != (1U << width) - 1) break;
        }
        if (distance > out.size() - left || length > left - Start) throw BadData("bad CRILAYLA match");
        for (; length; --length, --left) out[left - 1] = out[left - 1 + distance];
    }
    return out;
}
} // namespace

bool ScanCpk(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    constexpr uint64_t ChunkHeader = 16, Sector = 0x800;
    const auto chunk = [&](uint64_t at) {
        if (at > size || size - at < ChunkHeader) throw BadData("CPK chunk out of range");
        const uint64_t bytes = Load<uint64_t>(read(at, ChunkHeader), 8);
        if (bytes > size - at - ChunkHeader || bytes > MaxDecodedResource) throw BadData("CPK chunk out of range");
        out.read(bytes);
        return read(at + ChunkHeader, bytes);
    };
    const std::string header_bytes = chunk(0);
    const CriTable header(header_bytes);
    if (header.Rows() == 0) throw BadData("empty CPK header");
    const uint64_t table_at = header.Number(0, "TocOffset"), content = header.Number(0, "ContentOffset");
    if (table_at == 0) return false; // files without names
    const std::string table_bytes = chunk(table_at);
    const CriTable table(table_bytes);
    const uint64_t base = std::min({table_at, content ? content : table_at, Sector}); // of the offsets
    std::vector<NamedFile> files;
    for (uint64_t row = 0; row < table.Rows(); ++row)
    {
        const std::string_view name = table.String(row, "FileName");
        if (!IsShaderName(name)) continue;
        const uint64_t offset = base + table.Number(row, "FileOffset"), stored = table.Number(row, "FileSize"), decoded = table.Number(row, "ExtractSize");
        files.push_back({std::string(name), [=, &read, &out] {
            if (offset > size || stored > size - offset || stored > MaxDecodedResource) throw BadData("range past the end");
            out.read(stored);
            const std::string bytes = read(offset, stored);
            return stored == decoded ? bytes : DecodeCrilayla(bytes, decoded);
        }});
    }
    GiveFiles(files, origin, out);
    return !files.empty();
}

void ScanVfs(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    // The magic, the folders after their count, the files after their count, where the names are, the
    // data, then the names of the files and those of the folders, by number.
    constexpr uint64_t FoldersAt = 8, FolderSize = 20, FileSize = 24;
    constexpr uint32_t Zstd = 3;
    const auto number_at = [&](uint64_t at) {
        if (at > size || size - at < 4) throw BadData("VFS table out of range");
        return uint64_t{Load<uint32_t>(read(at, 4), 0)};
    };
    const uint64_t files_at = FoldersAt + 4 + number_at(FoldersAt) * FolderSize, count = number_at(files_at), base = files_at + 4 + count * FileSize + 4;
    if (base > size || base > MaxDecodedResource) throw BadData("VFS table out of range");
    out.read(base - files_at);
    const std::string table = read(files_at + 4, count * FileSize);
    const uint64_t names_at = number_at(base - 4);
    if (names_at > size || size - names_at > MaxDecodedResource) throw BadData("VFS names out of range");
    out.read(size - names_at);
    const std::string text = read(names_at, size - names_at);
    Cursor cursor{text};
    const auto names = [&] {
        const uint32_t number = cursor.Next<uint32_t>();
        if (number > text.size() / 4) throw BadData("VFS names out of range");
        std::vector<std::string_view> result(number);
        for (std::string_view & name : result) name = cursor.Array(1);
        return result;
    };
    const std::vector<std::string_view> file_names = names(), folder_names = names();
    std::vector<NamedFile> files;
    for (Cursor file{table}; file.at < table.size();)
    {
        file.Bytes(4); // hash of the name
        const uint32_t number = file.Next<uint32_t>(), method = file.Next<uint32_t>(), folder = file.Next<uint32_t>();
        const uint64_t offset = base + file.Next<uint32_t>(), stored = file.Next<uint32_t>();
        if (number >= file_names.size() || folder >= folder_names.size()) throw BadData("VFS file without a name");
        std::string name = std::string(folder_names[folder]) + "/" + std::string(file_names[number]);
        if (!IsShaderName(name)) continue;
        files.push_back({std::move(name), [=, &read, &out] {
            if (method != Zstd || offset > size || stored > size - offset) throw BadData("unknown VFS compression or range");
            out.read(stored);
            const std::string bytes = read(offset, stored);
            const uint32_t decoded = Load<uint32_t>(bytes, 0);
            if (decoded > MaxDecodedResource) throw BadData("file too large");
            return DecodeOldZstd(std::string_view(bytes).substr(4), decoded);
        }});
    }
    GiveFiles(files, origin, out);
}

namespace
{
// Where a file is in the tree of a Heaps archive; the cursor is left after the entry.
std::optional<std::pair<uint64_t, uint64_t>> FindHeapsFile(Cursor & cursor, std::string_view wanted, int depth = 0)
{
    constexpr uint8_t Folder = 1, LongPosition = 2;
    if (depth > 32) throw BadData("Heaps folders too deep");
    const std::string_view name = cursor.Bytes(cursor.Next<uint8_t>());
    const uint8_t flags = cursor.Next<uint8_t>();
    std::optional<std::pair<uint64_t, uint64_t>> found;
    if (flags & Folder)
    {
        for (uint32_t left = cursor.Next<uint32_t>(); left > 0; --left)
            if (const std::optional<std::pair<uint64_t, uint64_t>> file = FindHeapsFile(cursor, wanted, depth + 1)) found = file;
        return found;
    }
    uint64_t position{};
    if (flags & LongPosition)
    {
        const double value = cursor.Next<double>();
        if (!(value >= 0 && value < 1e15)) throw BadData("Heaps file out of range");
        position = static_cast<uint64_t>(value);
    }
    else position = cursor.Next<uint32_t>();
    const uint32_t size = cursor.Next<uint32_t>();
    cursor.Bytes(4); // checksum
    if (name == wanted) found.emplace(position, size);
    return found;
}
// Whole groups of 4 characters; false when they are no base64.
bool AppendBase64(std::string_view text, std::string & out)
{
    if (text.empty() || text.size() % 4) return false;
    const auto value = [](char c) {
        return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    };
    const size_t padding = text.ends_with("==") ? 2 : text.ends_with('=') ? 1 : 0, digits = text.size() - padding, start = out.size();
    uint32_t bits{};
    for (size_t i = 0; i < text.size(); ++i)
    {
        const int digit = i < digits ? value(text[i]) : 0;
        if (digit < 0)
        {
            out.resize(start);
            return false;
        }
        bits = bits << 6 | static_cast<uint32_t>(digit);
        if (i % 4 != 3) continue;
        for (const int shift : {16, 8, 0}) out += static_cast<char>(bits >> shift);
        bits = 0;
    }
    out.resize(out.size() - padding);
    return true;
}
} // namespace

bool ScanHeaps(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out)
{
    // The magic, uint8_t version, uint32_t header size, uint32_t data size, in version 1 a hash of 64
    // characters, the tree of files, then "DATA" and what the header size does not count: the files.
    constexpr uint64_t Start = 12, HashSize = 64;
    constexpr std::string_view Cache = "shaders.cache.nx", Binary = "//BIN=";
    const std::string start = read(0, std::min(size, Start));
    const uint8_t version = Load<uint8_t>(start, 3);
    const uint64_t header_size = Load<uint32_t>(start, 4);
    if (version > 1 || header_size <= Start || header_size > size || header_size > MaxDecodedResource) return false;
    const std::string header = read(0, header_size);
    std::optional<std::pair<uint64_t, uint64_t>> file;
    try
    {
        Cursor cursor{header, Start + (version ? HashSize : 0)};
        file = FindHeapsFile(cursor, Cache);
        if (cursor.Bytes(4) != "DATA") return false;
    }
    catch (const BadData &)
    {
        return false;
    }
    out.read(header_size);
    if (!file) return true;
    const auto [position, stored] = *file;
    if (position > size - header_size || stored > size - header_size - position || stored > MaxDecodedResource) throw BadData("range past the end");
    out.read(stored);
    const std::string text = read(header_size + position, stored);
    // The source of each program ends with what the game's compiler made of it: //BIN=<base64>#
    std::string programs;
    for (size_t at = text.find(Binary); at != std::string::npos; at = text.find(Binary, at))
    {
        at += Binary.size();
        const size_t end = text.find('#', at);
        if (end == std::string::npos) break;
        if (!AppendBase64(std::string_view(text).substr(at, end - at), programs)) out.error(origin + "#" + std::string(Cache) + ": damaged base64 at " + std::to_string(at));
        programs.resize((programs.size() + 3) & ~size_t{3}, '\0');
    }
    out.decoded(programs.size());
    out.bytes(programs, origin + "#" + std::string(Cache));
    return true;
}

namespace
{
// LZSS over a ring of 4 KB: a byte of flags, lowest bit first, then for each flag a byte as it is (1)
// or two bytes, a place in the ring and a length (0).
std::string DecodeLzss(std::string_view data, uint32_t size)
{
    constexpr size_t Ring = 0x1000, Start = 0xfee, Shortest = 3;
    if (size > MaxDecodedResource) throw BadData("LZSS size");
    std::array<char, Ring> ring{};
    std::string out;
    out.reserve(size);
    const auto put = [&](char byte) {
        ring[(Start + out.size()) % Ring] = byte;
        out += byte;
    };
    Cursor cursor{data};
    while (out.size() < size)
    {
        const uint8_t flags = cursor.Next<uint8_t>();
        for (int bit = 0; bit < 8 && out.size() < size; ++bit)
        {
            if (flags >> bit & 1)
            {
                put(cursor.Next<char>());
                continue;
            }
            const uint8_t low = cursor.Next<uint8_t>(), high = cursor.Next<uint8_t>();
            const size_t from = low | (high & 0xf0u) << 4;
            for (size_t i = 0; i < (high & 15u) + Shortest && out.size() < size; ++i) put(ring[(from + i) % Ring]);
        }
    }
    return out;
}
} // namespace

void CryPackShaders(std::string_view data, const std::function<void(std::string_view)> & shader)
{
    // The magic, uint32_t version, uint32_t count, uint64_t where the index is, the entries, then the
    // index: uint32_t hash, uint32_t stored size and flags (upper 8 bits), uint32_t offset. An entry is
    // its decoded size, then LZSS. Those without the flag are tables that name the others.
    constexpr uint32_t Packed = 0x0c000000, SizeMask = 0x00ffffff;
    constexpr uint64_t EntrySize = 12;
    if (Sub(data, 8, 4) == "Ver:") return; // the list of the files
    const uint64_t count = Load<uint32_t>(data, 8), index = Load<uint64_t>(data, 12);
    if (index > data.size() || data.size() - index != count * EntrySize) throw BadData("CPCK index");
    for (uint64_t at = index; at < data.size(); at += EntrySize)
    {
        const uint32_t stored = Load<uint32_t>(data, at + 4);
        if ((stored & Packed) != Packed) continue;
        const std::string_view entry = Sub(data, Load<uint32_t>(data, at + 8), stored & SizeMask);
        shader(DecodeLzss(entry.substr(std::min<size_t>(entry.size(), 4)), Load<uint32_t>(entry, 0)));
    }
}

std::string CryPackName(std::string_view file)
{
    std::string name = LowerCase(file.substr(file.find_last_of("/\\") + 1));
    name.resize(std::min(name.find('.'), name.size()));
    if (name.ends_with("vs") || name.ends_with("ps")) name.resize(name.size() - 2);
    return name;
}

std::vector<NamedMember> NamedMembers(std::string_view data)
{
    std::vector<NamedMember> members;
    const bool dat = data.starts_with(std::string_view{"DAT\0", 4});
    if (!dat && !data.starts_with(std::string_view{"PACK\x01\0", 6})) return members;
    try
    {
        if (!dat)
        {
            // After the count, a name and an offset each, in big endian. A member ends where the next starts.
            uint64_t at = 8;
            for (uint64_t left = LoadBig(data, 6, 2); left > 0; --left)
            {
                const std::string_view name = Text(data, at);
                const uint64_t offset = LoadBig(data, at + name.size() + 1, 4);
                if (offset > data.size() || (!members.empty() && offset < members.back().offset)) throw BadData("range past the end");
                if (!members.empty()) members.back().size = offset - members.back().offset;
                members.push_back({offset, data.size() - offset, LowerCase(name)});
                at += name.size() + 5;
            }
            return members;
        }
        const uint64_t count = Load<uint32_t>(data, 4), names_at = Load<uint32_t>(data, 16), name_size = Load<uint32_t>(data, names_at);
        const std::string_view offsets = Sub(data, Load<uint32_t>(data, 8), count * 4), sizes = Sub(data, Load<uint32_t>(data, 20), count * 4), names = Sub(data, names_at + 4, count * name_size);
        for (uint64_t i = 0; i < count; ++i)
        {
            const std::string_view name = names.substr(static_cast<size_t>(i * name_size), static_cast<size_t>(name_size));
            members.push_back({Load<uint32_t>(offsets, i * 4), Load<uint32_t>(sizes, i * 4), ShaderName(name.substr(0, name.find('\0')))});
        }
    }
    catch (const BadData &)
    {
        members.clear();
    }
    return members;
}
} // namespace VideoCommon::ShaderProfile
