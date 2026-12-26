// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_validation.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_container.h"
#include "yuzu_video_core/shader_profile_nx.h"
#include "yuzu_video_core/shader_profile_context.h"
#include <utility>
#include <algorithm>
#include <cctype>
#include "yuzu_video_core/shader_profile_file_stamp.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_identity.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include "yuzu_video_core/shader_profile_search.h"
#include <chrono>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace VideoCommon::ShaderProfile
{
namespace
{
class IndexLock
{
public:
    explicit IndexLock(const std::filesystem::path & index)
    {
        if (index.empty()) return;
        std::filesystem::path path = index;
        path += ".lock";
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Discovery index is in use");
#else
        handle = open(path.c_str(), O_RDWR | O_CREAT, 0600);
        if (handle < 0) throw std::runtime_error("Cannot lock discovery index");
        if (flock(handle, LOCK_EX | LOCK_NB) != 0)
        {
            close(handle);
            handle = -1;
            throw std::runtime_error("Discovery index is in use");
        }
#endif
    }
    ~IndexLock()
    {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
        if (handle >= 0)
        {
            flock(handle, LOCK_UN);
            close(handle);
        }
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle{INVALID_HANDLE_VALUE};
#else
    int handle{-1};
#endif
};
void Check(bool b, const char * message)
{
    if (!b) throw std::runtime_error(message);
}
void Bounds(uint64_t offset, uint64_t size, uint64_t total)
{
    Check(offset <= total && size <= total - offset, "Discovery storage bounds");
}
uint64_t Get(std::string_view b, size_t pos, size_t n)
{
    Bounds(pos, n, b.size());
    uint64_t v{};
    for (size_t i = 0; i < n; ++i)
        v |= uint64_t{static_cast<unsigned char>(b[pos + i])} << (8 * i);
    return v;
}
uint64_t Num(const JsonValue & v)
{
    return v.isString() ? std::stoull(v.asString()) : v.asUInt64();
}
JsonValue Jnum(uint64_t n)
{
    return n > UINT32_MAX ? JsonValue(std::to_string(n)) : JsonValue(static_cast<uint32_t>(n));
}
JsonValue Array()
{
    return JsonValue(JsonValueType::Array);
}
std::filesystem::path Local(const std::filesystem::path & root, const std::string & name)
{
    return LocalResourcePath(root, name);
}
struct Storage
{
    uint64_t size{};
    virtual ~Storage() = default;
    virtual std::string Read(uint64_t off, uint64_t length) = 0;
    virtual JsonValue Spans(uint64_t off, uint64_t length) = 0;
};
using Store = std::shared_ptr<Storage>;
typedef std::map<unsigned, std::shared_ptr<const ZstdDictionary>> ZstdDictionaries;
struct Physical final : Storage
{
    std::string name;
    std::ifstream file;
    Physical(const std::filesystem::path & path, std::string name_) :
        name(std::move(name_)), file(path, std::ios::binary)
    {
        Check(bool(file), "Cannot open game");
        size = std::filesystem::file_size(path);
    }
    std::string Read(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        Check(length <= MaxDecodedResource, "Discovery read limit");
        std::string bytes(static_cast<size_t>(length), '\0');
        file.clear();
        file.seekg(static_cast<std::streamoff>(off));
        file.read(bytes.data(), static_cast<std::streamsize>(length));
        Check(bool(file), "Cannot read game resource");
        return bytes;
    }
    JsonValue Spans(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        JsonValue result = Array();
        if (length)
        {
            JsonValue s;
            s["file"] = name;
            s["offset"] = Jnum(off);
            s["size"] = Jnum(length);
            result.Append(std::move(s));
        }
        return result;
    }
};
// The NCAs an .nx starts the game with, shown as a plaintext PFS0 so the rest
// of discovery reads them as it reads an NSP. Their spans name the NCAs.
struct NxView final : Storage
{
    std::string name;
    std::shared_ptr<NxGame> game;
    std::string header;
    std::vector<NxGame::Nca> files;
    std::vector<uint64_t> starts;
    NxView(const std::filesystem::path & path, std::string name_, uint64_t title, uint32_t update_version) :
        name(std::move(name_)), game(std::make_shared<NxGame>(path)), files(game->PlayedContents(title, update_version))
    {
        Check(!files.empty(), "The NX file does not hold this game");
        std::string strings;
        for (const NxGame::Nca & file : files)
            strings += file.name + '\0';
        while (strings.size() % 16) strings += '\0';
        header = "PFS0";
        AppendHeader(files.size(), 4);
        AppendHeader(strings.size(), 4);
        AppendHeader(0, 4);
        uint64_t data{}, name_offset{};
        for (const NxGame::Nca & file : files)
        {
            starts.push_back(data);
            AppendHeader(data, 8);
            AppendHeader(file.size, 8);
            AppendHeader(name_offset, 4);
            AppendHeader(0, 4);
            data += file.size;
            name_offset += file.name.size() + 1;
        }
        header += strings;
        size = header.size() + data;
    }
    void AppendHeader(uint64_t value, size_t count)
    {
        for (size_t i = 0; i < count; ++i) header += static_cast<char>((value >> (8 * i)) & 0xff);
    }
    std::string Read(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        Check(length <= MaxDecodedResource, "Discovery read limit");
        std::string bytes(static_cast<size_t>(length), '\0');
        uint64_t done{};
        if (off < header.size())
        {
            done = std::min<uint64_t>(length, header.size() - off);
            std::copy_n(header.data() + off, done, bytes.data());
        }
        while (done < length)
        {
            const uint64_t at = off + done - header.size();
            const size_t index = static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), at) - starts.begin() - 1);
            const uint64_t within = at - starts[index];
            const uint64_t count = std::min<uint64_t>(length - done, files[index].size - within);
            game->Read(files[index].file, within, std::span(bytes).subspan(static_cast<size_t>(done), static_cast<size_t>(count)));
            done += count;
        }
        return bytes;
    }
    JsonValue Spans(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        JsonValue result = Array();
        if (length)
        {
            JsonValue s;
            s["file"] = name;
            s["offset"] = Jnum(off);
            s["size"] = Jnum(length);
            result.Append(std::move(s));
        }
        return result;
    }
};
Store OpenContainer(const std::filesystem::path & path, const std::string & name, uint64_t title, uint32_t nx_update_version = 0)
{
    if (IsNxName(name)) return std::make_shared<NxView>(path, name, title, nx_update_version);
    return std::make_shared<Physical>(path, name);
}
struct Slice final : Storage
{
    Store source;
    uint64_t base;
    Slice(Store src, uint64_t offset, uint64_t length) :
        source(std::move(src)), base(offset)
    {
        Bounds(offset, length, source->size);
        size = length;
    }
    std::string Read(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        return source->Read(base + off, length);
    }
    JsonValue Spans(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        return source->Spans(base + off, length);
    }
};
// One NCA inside a game container. Its spans name the NCA and count from its
// start, so a profile resolves with any dump holding that NCA, NSP or XCI.
struct Content final : Storage
{
    Store source;
    uint64_t base;
    std::string name;
    Content(Store src, uint64_t offset, uint64_t length, std::string name_) :
        source(std::move(src)), base(offset), name(std::move(name_))
    {
        Bounds(offset, length, source->size);
        size = length;
    }
    std::string Read(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        return source->Read(base + off, length);
    }
    JsonValue Spans(uint64_t off, uint64_t length) override
    {
        Bounds(off, length, size);
        JsonValue result = Array();
        if (length)
        {
            JsonValue s;
            s["file"] = name;
            s["offset"] = Jnum(off);
            s["size"] = Jnum(length);
            result.Append(std::move(s));
        }
        return result;
    }
};
struct Entry
{
    uint64_t virtual_offset, physical_offset;
    uint32_t index;
};
struct Indirect final : Storage
{
    std::array<Store, 2> sources;
    std::vector<Entry> entries;
    Indirect(Store a, Store b, std::vector<Entry> es, uint64_t end) :
        sources{std::move(a), std::move(b)}, entries(std::move(es))
    {
        size = end;
        Check(!entries.empty() && entries.front().virtual_offset == 0 && end > 0, "BKTR coverage");
        for (size_t i = 0; i < entries.size(); ++i)
        {
            const Entry & e = entries[i];
            const uint64_t stop = i + 1 < entries.size() ? entries[i + 1].virtual_offset : end;
            Check(e.index < 2 && stop > e.virtual_offset, "BKTR entry order");
            Bounds(e.physical_offset, stop - e.virtual_offset, sources[e.index]->size);
        }
    }
    template <class F>
    void Chunks(uint64_t off, uint64_t length, F fn)
    {
        Bounds(off, length, size);
        const uint64_t stop = off + length;
        while (off < stop)
        {
            std::vector<Entry>::iterator it = std::upper_bound(entries.begin(), entries.end(), off, [](uint64_t n, const Entry & e) { return n < e.virtual_offset; });
            Check(it != entries.begin(), "BKTR hole");
            --it;
            const uint64_t end = std::min(stop, it + 1 == entries.end() ? size : (it + 1)->virtual_offset);
            fn(sources[it->index], it->physical_offset + off - it->virtual_offset, end - off);
            off = end;
        }
    }
    std::string Read(uint64_t off, uint64_t length) override
    {
        Check(length <= MaxDecodedResource, "BKTR read limit");
        std::string result;
        result.reserve(static_cast<size_t>(length));
        Chunks(off, length, [&](Store s, uint64_t p, uint64_t n) { result += s->Read(p, n); });
        return result;
    }
    JsonValue Spans(uint64_t off, uint64_t length) override
    {
        JsonValue result = Array();
        Chunks(off, length, [&](Store s, uint64_t p, uint64_t n) {const JsonValue spans=s->Spans(p,n);for(const JsonValue& span:spans)result.Append(span); });
        Check(result.size() <= 65536, "BKTR span limit");
        return result;
    }
};
struct File
{
    std::string name;
    uint64_t offset, size;
};
std::vector<File> Files(const std::vector<ContainerEntry>& entries)
{
    std::vector<File> files;
    for (const ContainerEntry & entry : entries) files.push_back({entry.name, entry.offset, entry.size});
    return files;
}
std::vector<File> PartitionFiles(Store source)
{
    return Files(PartitionEntries(source->size, [&](uint64_t off, uint64_t length) { return source->Read(off, length); }));
}
std::vector<File> Pfs(Store source)
{
    return Files(ContainerEntries(source->size, [&](uint64_t off, uint64_t length) { return source->Read(off, length); }));
}
std::string ProgramPart(Store source, uint64_t title)
{
    std::string part;
    for (const File & nca : Pfs(source))
    {
        if (!nca.name.ends_with(".nca") || nca.size < 0xc00) continue;
        const std::string header = source->Read(nca.offset, 0xc00);
        const uint64_t program_title = Get(header, 0x210, 8);
        if (header.substr(0x200, 4) != "DNCA" || static_cast<unsigned char>(header[0x205]) != 0 ||
            (program_title & ~uint64_t{0x800}) != (title & ~uint64_t{0x800}) || Get(header, 0x218, 4) != 0) continue;
        // Patch NCAs can carry the base title ID. The indirect RomFS table,
        // rather than a filename/version or title bit alone, distinguishes them.
        bool patch = (program_title & 0x800) != 0;
        for (size_t i = 0; i < 4; ++i)
            if (Get(header, 0x240 + i * 16, 4) != Get(header, 0x244 + i * 16, 4))
                patch |= Get(header, 0x400 + i * 512 + 0x108, 8) != 0;
        if (patch != ((title & 0x800) != 0)) continue;
        Check(part.empty(), "Ambiguous source program content");
        part = ContentPart(nca.size, header);
    }
    return part;
}
struct Section
{
    std::string name, header;
    Store storage;
    uint64_t title;
    uint32_t content_index, index;
    unsigned type;
};
std::vector<Section> Sections(const std::string & name, Store nca)
{
    std::vector<Section> result;
    Bounds(0, 0xc00, nca->size);
    const std::string h = nca->Read(0x200, 0x200);
    Check(h.substr(0, 4) == "DNCA", "Offline export currently requires plaintext DNCA containers");
    for (uint32_t i = 0; i < 4; ++i)
    {
        const uint64_t first = Get(h, 0x40 + i * 16, 4), last = Get(h, 0x44 + i * 16, 4);
        if (first == last) continue;
        Check(last > first, "NCA section order");
        Bounds(first * 512, (last - first) * 512, nca->size);
        result.push_back({name, nca->Read(0x400 + i * 512, 512), std::make_shared<Slice>(nca, first * 512, (last - first) * 512), Get(h, 0x10, 8), static_cast<uint32_t>(Get(h, 0x18, 4)), i, static_cast<unsigned char>(h[5])});
    }
    return result;
}
Store DataLayer(const Section & s)
{
    const std::string & h = s.header;
    uint64_t offset{}, size{};
    if (h[3] == 3)
    {
        const uint64_t layers = Get(h, 20, 4);
        Check(layers >= 2 && layers <= 7, "IVFC levels");
        offset = Get(h, 24 + (layers - 2) * 24, 8);
        size = Get(h, 32 + (layers - 2) * 24, 8);
    }
    else if (h[3] == 2)
    {
        const uint64_t layers = Get(h, 44, 4);
        Check(layers >= 1 && layers <= 5, "Hash levels");
        offset = Get(h, 48 + (layers - 1) * 16, 8);
        size = Get(h, 56 + (layers - 1) * 16, 8);
    }
    else
        return {};
    return std::make_shared<Slice>(s.storage, offset, size);
}
Store Patched(const Section & base, const Section & patch)
{
    const std::string & h = patch.header;
    // Newer updates set a metadata hash (type 1) over the BKTR tables. The tables
    // and data are unchanged, and every program found is still verified.
    Check(h[2] == 0 && h[3] == 3 && h[5] <= 1 && Get(h, 0x150, 8) == 0 && Get(h, 0x180, 8) == 0, "Unsupported plaintext BKTR layer");
    const uint64_t off = Get(h, 0x100, 8), size = Get(h, 0x108, 8), count = Get(h, 0x118, 4);
    Check(h.substr(0x110, 4) == "BKTR" && Get(h, 0x114, 4) == 1 && count && count <= 10000000 && Get(h, 0x11c, 4) == 0, "BKTR header");
    constexpr uint64_t Node = 0x4000, Capacity = (Node - 16) / 20, PerNode = (Node - 16) / 8;
    const uint64_t sets = (count + Capacity - 1) / Capacity;
    uint64_t l2{};
    if (sets > PerNode)
    {
        const uint64_t upper = (sets + PerNode - 1) / PerNode;
        Check(upper <= PerNode, "BKTR depth");
        l2 = (sets - (PerNode - (upper - 1)) + PerNode - 1) / PerNode;
    }
    const uint64_t nodes = (1 + l2) * Node;
    Check(nodes + sets * Node <= size, "BKTR table size");
    const std::string table = patch.storage->Read(off, nodes + sets * Node);
    const uint64_t end = Get(table, 8, 8);
    Check(Get(table, 0, 4) == 0 && Get(table, 4, 4) > 0 && Get(table, 4, 4) <= PerNode && end > 0, "BKTR root");
    std::vector<Entry> entries;
    uint64_t previous_end{};
    for (uint64_t leaf = 0; leaf < sets; ++leaf)
    {
        const uint64_t pos = nodes + leaf * Node, n = Get(table, pos + 4, 4), leaf_end = Get(table, pos + 8, 8);
        Check(Get(table, pos, 4) == leaf && n > 0 && n <= Capacity && entries.size() + n <= count, "BKTR leaf");
        for (uint64_t j = 0; j < n; ++j)
        {
            const uint64_t at = pos + 16 + j * 20;
            Entry entry{Get(table, at, 8), Get(table, at + 8, 8), static_cast<uint32_t>(Get(table, at + 16, 4))};
            if (j == 0 && leaf) Check(entry.virtual_offset == previous_end, "BKTR leaf continuity");
            entries.push_back(entry);
        }
        Check(leaf_end > entries.back().virtual_offset, "BKTR leaf end");
        previous_end = leaf_end;
    }
    Check(entries.size() == count && previous_end == end, "BKTR count/end");
    std::shared_ptr<Indirect> logical = std::make_shared<Indirect>(base.storage, std::make_shared<Slice>(patch.storage, 0, off), std::move(entries), end);
    const uint64_t layers = Get(h, 20, 4);
    Check(layers >= 2 && layers <= 7, "BKTR IVFC levels");
    return std::make_shared<Slice>(logical, Get(h, 24 + (layers - 2) * 24, 8), Get(h, 32 + (layers - 2) * 24, 8));
}
std::vector<File> Romfs(Store storage)
{
    const std::string header = storage->Read(0, 80);
    std::array<uint64_t, 10> h;
    for (size_t i = 0; i < 10; ++i)
        h[i] = Get(header, i * 8, 8);
    Check(h[0] == 80, "RomFS header");
    for (size_t i : {1U, 3U, 5U, 7U})
        Bounds(h[i], h[i + 1], storage->size);
    Check(h[4] <= 128 * 1024 * 1024 && h[8] <= 128 * 1024 * 1024 && h[9] <= storage->size, "RomFS metadata limit");
    const std::string dirs = storage->Read(h[3], h[4]), files = storage->Read(h[7], h[8]);
    std::set<uint64_t> seen_dirs, seen_files;
    std::vector<std::pair<uint64_t, std::string>> pending{{0, ""}};
    std::vector<File> result;
    while (!pending.empty())
    {
        auto [offset, parent] = pending.back();
        pending.pop_back();
        if (offset == UINT32_MAX) continue;
        Check(seen_dirs.insert(offset).second, "RomFS directory cycle");
        Bounds(offset, 24, dirs.size());
        const uint64_t sibling = Get(dirs, offset + 4, 4), child = Get(dirs, offset + 8, 4), length = Get(dirs, offset + 20, 4);
        Bounds(offset + 24, length, dirs.size());
        const std::string name = dirs.substr(offset + 24, length);
        const std::string path = parent + (parent.empty() || name.empty() ? "" : "/") + name;
        pending.emplace_back(sibling, parent);
        pending.emplace_back(child, path);
        uint64_t file = Get(dirs, offset + 12, 4);
        while (file != UINT32_MAX)
        {
            Check(seen_files.insert(file).second, "RomFS file cycle");
            Bounds(file, 32, files.size());
            const uint64_t following = Get(files, file + 4, 4), data = Get(files, file + 8, 8), size = Get(files, file + 16, 8), n = Get(files, file + 28, 4);
            Bounds(file + 32, n, files.size());
            Check(data <= storage->size - h[9], "RomFS payload overflow");
            Bounds(h[9] + data, size, storage->size);
            result.push_back({path + "/" + files.substr(file + 32, n), h[9] + data, size});
            file = following;
            Check(result.size() <= 1000000, "RomFS file limit");
        }
    }
    return result;
}
uint64_t SarcNumber(std::string_view bytes, bool little, size_t pos, size_t n)
{
    uint64_t value = Get(bytes, pos, n);
    if (little) return value;
    uint64_t swapped{};
    for (size_t i = 0; i < n; ++i) swapped = (swapped << 8) | ((value >> (8 * i)) & 0xff);
    return swapped;
}
// Member ranges of a SARC held in memory; empty when the bytes are not one.
std::vector<std::pair<uint64_t, uint64_t>> SarcMembers(std::string_view data)
{
    std::vector<std::pair<uint64_t, uint64_t>> members;
    if (data.size() < 0x20 || !data.starts_with("SARC") || data.substr(0x14, 4) != "SFAT") return members;
    const bool little = static_cast<unsigned char>(data[6]) == 0xff;
    const uint64_t start = SarcNumber(data, little, 12, 4), count = SarcNumber(data, little, 0x1a, 2);
    if (start > data.size() || 0x20 + count * 16 > data.size()) return members;
    for (uint64_t i = 0; i < count; ++i)
    {
        const uint64_t begin = SarcNumber(data, little, 0x20 + i * 16 + 8, 4), end = SarcNumber(data, little, 0x20 + i * 16 + 12, 4);
        if (begin <= end && end <= data.size() - start) members.emplace_back(start + begin, end - begin);
    }
    return members;
}
// The index is saved as zstd-compressed JSON next to the path it is named by
// (export-index.json.zst). The list of searched resources is long for a large game:
// TotK's holds ~470k paths, 62 MiB of JSON, which compress to about 3 MiB.
// The plain JSON of older versions is still read, and removed once replaced.
constexpr size_t MaxDiscoveryIndexBytes = 64 * 1024 * 1024;
constexpr size_t MaxDiscoveryIndexJsonBytes = 256 * 1024 * 1024;

std::filesystem::path CompressedIndex(std::filesystem::path path)
{
    path += ".zst";
    return path;
}

JsonValue ReadIndexFile(const std::filesystem::path & path)
{
    // This is a disposable cache: a file that is oversized, damaged or not
    // readable is ignored, and the next scan rebuilds it.
    try
    {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        const std::streamoff size = in.tellg();
        if (size < 0 || size > static_cast<std::streamoff>(MaxDiscoveryIndexBytes)) return {};
        std::string bytes(static_cast<size_t>(size), '\0');
        if (!in.seekg(0).read(bytes.data(), size)) return {};
        if (IsZstd(bytes))
        {
            std::string json;
            if (!UnpackFrame(bytes, MaxDiscoveryIndexJsonBytes, json)) return {};
            bytes = std::move(json);
        }
        JsonValue index = ParseMetadata(bytes, MaxDiscoveryIndexJsonBytes);
        if (!index.isObject() || Num(index["version"]) != 1 || !index["references"].isObject()) return {};
        if (!index["checksum"].isNull())
        {
            const std::string checksum = index["checksum"].asString();
            index.removeMember("checksum");
            if (checksum != ResourceSha256(Canonical(index))) return {};
            index["checksum"] = checksum;
        }
        return index;
    }
    catch (const std::exception &)
    {
        return {};
    }
}

JsonValue ReadDiscoveryIndex(const std::filesystem::path & path)
{
    if (path.empty()) return {};
    JsonValue index = ReadIndexFile(CompressedIndex(path));
    return index.isNull() ? ReadIndexFile(path) : index;
}

bool SaveDiscoveryIndex(const std::filesystem::path & path, JsonValue & index)
{
    index.removeMember("checksum");
    // One serialization: "checksum" is spliced in front of the payload's members,
    // which is the JSON a reader verifies after removing it.
    const std::string payload = Canonical(index);
    if (payload.size() > MaxDiscoveryIndexJsonBytes || payload.size() < 2 || payload.front() != '{') return false;
    const std::string checksum = ResourceSha256(payload);
    index["checksum"] = checksum;
    std::string json = "{\"checksum\":\"" + checksum + (payload.size() > 2 ? "\"," : "\"");
    json.append(payload, 1);
    std::string bytes = PackFrame(json, 3);
    if (bytes.empty()) bytes = std::move(json);
    // Keep the last usable checkpoint if this one cannot be read back.
    if (bytes.size() > MaxDiscoveryIndexBytes) return false;
    const std::filesystem::path target = CompressedIndex(path);
    std::filesystem::path temp = target;
    temp += ".tmp";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), bytes.size());
    out.flush();
    Check(bool(out), "Cannot save discovery index");
    out.close();
#ifdef _WIN32
    Check(MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0, "Cannot publish discovery index");
#else
    std::filesystem::rename(temp, target);
#endif
    // The plain JSON of an older version is replaced by the compressed index.
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return true;
}
// An .nx keeps several updates: the capture may have used an older one.
bool SelectRecordedUpdate(ExportOptions & options, const std::string & base_part, const std::string & name)
{
    const std::filesystem::path path = Local(options.game_root, name);
    std::vector<uint32_t> versions{0};
    if (IsNxName(name)) versions = NxGame(path).UpdateVersions(options.title_id);
    for (const uint32_t version : versions)
    {
        const std::string part = ProgramPart(OpenContainer(path, name, options.title_id, version), options.title_id | 0x800);
        if (!part.empty() && ContentContext(options.title_id, base_part, part) == options.context)
        {
            options.update = name;
            options.nx_update_version = version;
            return true;
        }
    }
    return false;
}
std::string ReadVirtualFile(IVirtualFile & file)
{
    const uint64_t size = file.GetSize();
    Check(size <= MaxDecodedResource, "Shader resource size limit");
    std::string bytes(static_cast<size_t>(size), '\0');
    Check(file.ReadBytes(reinterpret_cast<uint8_t *>(bytes.data()), size, 0) == size, "Cannot read shader resource");
    return bytes;
}
// Where a resource's stored bytes are: one range of an NCA, or the
// physical spans of a patched (logical) file with their digest.
JsonValue StoredLocator(Store storage, uint64_t offset, uint64_t size, const std::string & raw, bool logical, const char * encoding)
{
    JsonValue locator;
    const JsonValue spans = storage->Spans(offset, size);
    if (!logical)
    {
        Check(spans.size() == 1, "Physical resource span count");
        locator["encoding"] = encoding;
        locator["file"] = spans[0]["file"];
        locator["container_offset"] = spans[0]["offset"];
        locator["container_size"] = Jnum(size);
    }
    else
    {
        locator["encoding"] = std::string("bktr-") + encoding;
        locator["physical_spans"] = spans;
        locator["resource_size"] = Jnum(raw.size());
        locator["resource_sha256"] = ResourceSha256(raw);
    }
    return locator;
}
// Physical RomFS files searched as one resource: Yaz0 and zstd files.
bool IsCompressedFile(Store layer, const File & file)
{
    if (file.size < 4) return false;
    const std::string magic = layer->Read(file.offset, 4);
    return magic == "Yaz0" || IsZstd(magic);
}
std::string HexBytes(std::string_view bytes)
{
    constexpr char hex[] = "0123456789abcdef";
    std::string text;
    for (const unsigned char b : bytes)
    {
        text += hex[b >> 4];
        text += hex[b & 15];
    }
    return text;
}
} // namespace

void ResolveRecordedSources(ExportOptions & options)
{
    Check(ValidContext(options.context), "No identified shader capture. Play and stop this version before exporting.");
    Check(options.title_id && !options.base.empty(), "Missing game identity");
    const Store base = OpenContainer(Local(options.game_root, options.base), options.base, options.title_id);
    const std::string base_part = ProgramPart(base, options.title_id);
    Check(!base_part.empty(), "Recorded base game is unavailable");
    options.update.clear();
    options.nx_update_version = 0;
    if (ContentContext(options.title_id, base_part, {}) == options.context) return;
    if (SelectRecordedUpdate(options, base_part, options.base)) return;

    std::vector<std::string> candidates;
    size_t entries{};
    for (const std::filesystem::directory_entry & entry : std::filesystem::directory_iterator(options.game_root))
    {
        Check(++entries <= 65536, "Too many files in game resource directory");
        if (!entry.is_regular_file()) continue;
        std::string extension = entry.path().extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension != ".dnsp" && extension != ".nsp" && extension != ".dxci" && extension != ".xci" && extension != ".nx") continue;
        const std::u8string filename = entry.path().filename().u8string();
        candidates.emplace_back(filename.begin(), filename.end());
    }
    std::sort(candidates.begin(), candidates.end());
    for (size_t i = 0; i < candidates.size(); ++i)
    {
        if (options.progress) Check(options.progress("identify-content", i, candidates.size()), "Shader profile operation cancelled");
        try
        {
            if (SelectRecordedUpdate(options, base_part, candidates[i])) return;
        }
        catch (const std::exception &) { /* Unrelated/encrypted containers are not export sources. */ }
    }
    throw std::runtime_error("The update used for this capture was not found beside the game. Place that update there and export again.");
}

ProgramMap FindActiveRomfsPrograms(ISystemloader& loader, uint64_t title_id,
                                   const std::set<std::string>& missing,
                                   const ResourceProgress& progress)
{
    ActiveProgramContent content;
    const bool identified = loader.GetActiveProgramContent(title_id, content);
    InterfacePtr<IFileSysNCA> base(content.base_program), update(content.update_program);
    ProgramMap result;
    if (!identified || missing.empty()) return result;

    // Look in the game's own shader archives first, then in general resource
    // archives. Only the requested identities are retained.
    constexpr uint64_t MaxSearchBytes = 4ULL * 1024 * 1024 * 1024;
    constexpr size_t MaxDirectories = 65536;
    constexpr size_t MaxFiles = 262144;
    size_t matched_bytes{};
    uint64_t scanned_bytes{};
    const auto check_progress = [&](size_t done, size_t total) {
        Check(!progress || progress(done, total), "Shader profile operation cancelled");
    };
    for (IFileSysNCA* nca : {update.get(), base.get()}) {
        if (!nca || result.size() == missing.size() || scanned_bytes >= MaxSearchBytes) continue;
        InterfacePtr<IVirtualFile> image(nca->GetRomFS());
        const InterfacePtr<IVirtualDirectory> root(image && image->GetSize() ? image->ExtractRomFS() : nullptr);
        if (!root) continue;

        ZstdDictionaries dictionaries;
        InterfacePtr<IVirtualFile> dictionary_pack(root->GetFileRelative("Pack/ZsDic.pack.zs"));
        if (dictionary_pack) {
            try {
                const std::string raw = ReadVirtualFile(*dictionary_pack);
                const std::string decoded = DecodeZstd(raw, ZstdFrameSize(raw, MaxDecodedResource));
                for (const auto& [offset, size] : SarcMembers(decoded)) {
                    const std::string_view member = std::string_view(decoded).substr(offset, size);
                    if (member.size() < 4 || member.substr(0, 4) != std::string_view("\x37\xa4\x30\xec", 4))
                        continue;
                    std::shared_ptr<const ZstdDictionary> dictionary = std::make_shared<const ZstdDictionary>(member);
                    dictionaries.try_emplace(dictionary->Id(), std::move(dictionary));
                }
            } catch (const std::runtime_error&) { /* Some games use no dictionary pack. */ }
        }

        struct Directory {
            InterfacePtr<IVirtualDirectory> dir;
            bool shader{};
        };
        std::vector<Directory> dirs;
        dirs.push_back({InterfacePtr<IVirtualDirectory>(root->Duplicate())});
        std::vector<InterfacePtr<IVirtualFile>> shader_files, archives;
        size_t visited_files{};
        for (size_t index = 0; index < dirs.size() && visited_files < MaxFiles; ++index) {
            check_progress(0, 0);
            Directory& current = dirs[index];
            if (!current.dir) continue;
            const bool shader = current.shader;
            InterfacePtr<IVirtualFileList> files(current.dir->GetFiles());
            InterfacePtr<IVirtualDirectoryList> children(current.dir->GetSubdirectories());
            for (uint32_t j = 0; files && j < files->GetSize() && visited_files < MaxFiles; ++j, ++visited_files) {
                InterfacePtr<IVirtualFile> file(files->GetItem(j));
                if (!file || file->GetSize() < 8 || file->GetSize() > MaxDecodedResource) continue;
                std::string name(file->GetName());
                std::ranges::transform(name, name.begin(), [](unsigned char ch) {
                    return static_cast<char>(std::tolower(ch));
                });
                if (shader || name.find("shader") != std::string::npos ||
                    name.find(".bfsha") != std::string::npos || name.find(".bnsh") != std::string::npos) {
                    shader_files.push_back(std::move(file));
                } else if (name.find(".pack") != std::string::npos || name.find(".sarc") != std::string::npos ||
                           name.ends_with(".szs") || name.find(".bfres") != std::string::npos) {
                    archives.push_back(std::move(file));
                }
            }
            for (uint32_t j = 0; children && j < children->GetSize() && dirs.size() < MaxDirectories; ++j) {
                InterfacePtr<IVirtualDirectory> child(children->GetItem(j));
                if (!child) continue;
                std::string name(child->GetName());
                std::ranges::transform(name, name.begin(), [](unsigned char ch) {
                    return static_cast<char>(std::tolower(ch));
                });
                dirs.push_back({std::move(child), shader || name.find("shader") != std::string::npos});
            }
            dirs[index].dir.reset();
        }

        const auto add = [&](std::string_view data) {
            Harvest::Scan scan;
            Harvest::ScanBytes(data, scan);
            for (const Harvest::Program& program : scan.programs) {
                if (program.platform != Harvest::Switch1 || program.code.size() > ProfileLimits{}.code_bytes - matched_bytes)
                    continue;
                std::string id = ProgramIdentity(program.code);
                if (missing.contains(id) && !result.contains(id)) {
                    result.emplace(std::move(id), std::make_shared<const std::string>(program.code));
                    matched_bytes += program.code.size();
                }
            }
        };
        size_t expanded_bytes{};
        const auto scan = [&](auto&& recurse, std::string_view bytes, unsigned depth) -> void {
            if (depth > 4 || bytes.size() < 8) return;
            if (IsZstd(bytes) || bytes.starts_with("Yaz0")) {
                std::string decoded;
                if (IsZstd(bytes)) {
                    const unsigned id = ZstdFrameDictionary(bytes);
                    const ZstdDictionaries::iterator dictionary = dictionaries.find(id);
                    if (id && dictionary == dictionaries.end()) return;
                    const size_t size = ZstdFrameSize(bytes, MaxDecodedResource);
                    if (depth && size > MaxDecodedResource - expanded_bytes) return;
                    decoded = DecodeZstd(bytes, size, id ? dictionary->second.get() : nullptr);
                } else {
                    if (depth) return;
                    decoded = DecodeYaz0(bytes);
                }
                expanded_bytes += decoded.size();
                recurse(recurse, decoded, depth + 1);
                return;
            }
            add(bytes);
            // The raw pass sees BNSH files already stored verbatim in a SARC.
            // Recurse only into members whose bytes still need decoding.
            for (const auto& [offset, size] : SarcMembers(bytes)) {
                const std::string_view member = bytes.substr(offset, size);
                if (IsZstd(member)) recurse(recurse, member, depth + 1);
            }
        };
        size_t done{};
        const size_t total = shader_files.size() + archives.size();
        for (const std::vector<InterfacePtr<IVirtualFile>>* group : {&shader_files, &archives}) {
            for (const InterfacePtr<IVirtualFile>& file : *group) {
                if (result.size() == missing.size() || scanned_bytes >= MaxSearchBytes) break;
                check_progress(done++, total);
                scanned_bytes += file->GetSize();
                expanded_bytes = 0;
                try {
                    const std::string bytes = ReadVirtualFile(*file);
                    scan(scan, bytes, 0);
                } catch (const std::runtime_error&) { /* Skip unreadable or unsupported resources. */ }
            }
        }
        check_progress(done, total);
    }
    return result;
}

void SeedDiscoveryIndex(const std::filesystem::path & path, const std::map<std::string, JsonValue> & references)
{
    if (references.empty()) return;
    IndexLock index_lock(path);
    JsonValue index = ReadDiscoveryIndex(path);
    if (index.isNull())
    {
        index = JsonValue(JsonValueType::Object);
        index["version"] = 1U;
        index["references"] = JsonValue(JsonValueType::Object);
    }
    for (const auto & [digest, locator] : references)
        if (!index["references"].isMember(digest)) index["references"][digest] = locator;
    // Only locators were added: scans an earlier export completed still hold.
    SaveDiscoveryIndex(path, index);
}

void Discover(const ExportOptions & options, JsonValue & profile, const std::map<std::string, std::string> & codes, ExportReport & report)
{
    IndexLock index_lock(options.index);
    // Locators name the NCAs of the base and update, never their container files.
    std::map<std::string, Store> containers, physical;
    std::map<std::string, std::vector<std::string>> contents;
    JsonValue identity;
    identity["title"] = Jnum(options.title_id);
    identity["containers"] = Array();
    identity["files"] = Array();
    for (const std::string & name : {options.base, options.update})
        if (!name.empty() && !containers.contains(name))
        {
            const std::filesystem::path path = Local(options.game_root, name);
            const Store container = containers[name] = OpenContainer(path, name, options.title_id, options.nx_update_version);
            JsonValue c;
            c["name"] = name;
            c["size"] = Jnum(container->size);
            c["mtime"] = FileTimestamp(std::filesystem::last_write_time(path));
            identity["containers"].Append(std::move(c));
            for (const File & file : Pfs(container))
            {
                if (!file.name.ends_with(".nca") || !ValidResourceName(file.name)) continue;
                contents[name].push_back(file.name);
                if (physical.contains(file.name)) continue;
                const Store nca = physical[file.name] = std::make_shared<Content>(container, file.offset, file.size, file.name);
                JsonValue f;
                f["name"] = file.name;
                f["size"] = Jnum(nca->size);
                f["header"] = ResourceSha256(nca->Read(0, std::min<uint64_t>(nca->size, 4096)));
                identity["files"].Append(std::move(f));
            }
        }
    Check(identity["files"].size() <= 1024, "Too many game contents");
    profile["source_files"] = identity["files"];
    if (!options.context.empty()) {
        std::array<std::string,2> parts;
        const std::array<std::string,2> names{options.base,options.update};
        for (size_t role=0;role<2;++role) if (!names[role].empty()) {
            const Store storage=containers.at(names[role]);
            parts[role]=ProgramPart(storage,options.title_id | (role?0x800:0));
            Check(!parts[role].empty(),"Selected source program content missing");
        }
        Check(ContentContext(options.title_id,parts[0],parts[1])==options.context,
            "Selected base/update differs from the recorded game content");
    }
    JsonValue targets = Array();
    for (const auto & [digest, code] : codes)
        targets.Append(digest);
    // The suffix is the scan revision: changing it rescans resources an older scan
    // completed (zstd files were searched compressed before -2), keeping verified locators.
    const std::string target_hash = ResourceSha256(Canonical(targets) + ":exact-2");
    JsonValue index;
    index["version"] = 1U;
    index["identity"] = identity;
    index["target_hash"] = target_hash;
    index["references"] = JsonValue(JsonValueType::Object);
    index["completed"] = Array();
    std::set<std::string> completed;
    // A changed capture reuses verified locators but invalidates scan completion.
    if (const JsonValue saved = ReadDiscoveryIndex(options.index); !saved.isNull())
    {
        index["references"] = saved["references"];
        if (!saved["checksum"].isNull() && Canonical(saved["identity"]) == Canonical(identity) && saved["target_hash"].asString() == target_hash)
            for (const JsonValue & id : saved["completed"])
                completed.insert(id.asString());
    }
    const auto progress = [&](const char * phase, uint64_t done, uint64_t total) {if(options.progress && !options.progress(phase,done,total))throw std::runtime_error("Shader profile operation cancelled"); };
    bool save_checkpoints = !options.index.empty();
    std::chrono::steady_clock::time_point last_save = std::chrono::steady_clock::now();
    const auto save = [&] {
        if (!save_checkpoints) return;
        index["completed"] = Array();
        for (const std::string & id : completed) index["completed"].Append(id);
        // The scan keeps its progress in memory when a checkpoint exceeds the disk limit.
        save_checkpoints = SaveDiscoveryIndex(options.index, index);
        last_save = std::chrono::steady_clock::now();
    };
    // Progress checkpoints during the scan. Writing a large index takes a while, so
    // they are spaced in time; the end of the scan, a cancel and an error always save.
    const auto checkpoint = [&] {
        if (std::chrono::steady_clock::now() - last_save >= std::chrono::seconds(15)) save();
    };
    std::map<std::string, std::shared_ptr<const ZstdDictionary>> index_dictionaries;
    std::function<std::string(const JsonValue &, size_t)> read_reference;
    // A dictionary locator names bytes of a decoded zstd resource that has none of its own.
    const auto index_dictionary = [&](const JsonValue & d) -> const ZstdDictionary * {
        std::shared_ptr<const ZstdDictionary> & loaded = index_dictionaries[Canonical(d)];
        if (!loaded)
        {
            Check(d.isObject() && !d.isMember("dictionary") && d["encoding"].asString().ends_with("zstd"), "Index dictionary");
            const std::string source = read_reference(d, 0);
            const uint64_t offset = Num(d["offset"]), size = Num(d["size"]);
            Bounds(offset, size, source.size());
            const std::string_view bytes = std::string_view(source).substr(offset, size);
            Check(ResourceSha256(bytes) == d["sha256"].asString(), "Index dictionary changed");
            loaded = std::make_shared<const ZstdDictionary>(bytes);
        }
        return loaded.get();
    };
    read_reference = [&](const JsonValue & ref, size_t prefix) {
        const std::string kind = ref["encoding"].asString();
        std::string raw;
        if (kind == "raw") return physical.at(ref["file"].asString())->Read(Num(ref["offset"]), Num(ref["size"]));
        if (kind == "bktr-raw" || kind == "bktr-yaz0" || kind == "bktr-zstd")
        {
            const uint64_t expected = Num(ref["resource_size"]);
            Check(expected <= MaxDecodedResource && ref["physical_spans"].size() <= 65536, "Index resource bounds");
            for (const JsonValue & span : ref["physical_spans"])
            {
                Check(Num(span["size"]) <= expected - raw.size(), "Index span bounds");
                raw += physical.at(span["file"].asString())->Read(Num(span["offset"]), Num(span["size"]));
            }
            Check(raw.size() == expected && ResourceSha256(raw) == ref["resource_sha256"].asString(), "Index resource changed");
        }
        else
            raw = physical.at(ref["file"].asString())->Read(Num(ref["container_offset"]), Num(ref["container_size"]));
        if (kind == "yaz0" || kind == "bktr-yaz0") return DecodeYaz0(raw, prefix);
        if (kind == "zstd" || kind == "bktr-zstd")
            return DecodeZstd(raw, Num(ref["decoded_size"]), ref.isMember("dictionary") ? index_dictionary(ref["dictionary"]) : nullptr);
        if (kind == "nso-lz4")
        {
            Check(ResourceSha256(raw) == ref["container_sha256"].asString(), "Index NSO changed");
            std::string decoded = DecodeLz4(raw, Num(ref["decoded_size"]));
            Check(ResourceSha256(decoded) == ref["segment_sha256"].asString(), "Index NSO segment changed");
            return decoded;
        }
        Check(kind == "bktr-raw", "Unknown index encoding");
        return raw;
    };
    // Verify grouped locators once per resource; never trust timestamps as proof.
    std::map<std::string, std::vector<std::string>> groups;
    for (const auto & [h, code] : codes)
        if (index["references"].isMember(h.c_str()))
        {
            JsonValue descriptor = index["references"][h];
            const std::set<std::string> allowed{"encoding", "file", "offset", "size", "container_offset", "container_size", "decoded_size", "container_sha256", "segment_sha256", "physical_spans", "resource_size", "resource_sha256", "dictionary"};
            bool valid = descriptor.isObject();
            for (const std::string & field : descriptor.GetMemberNames())
                valid &= allowed.contains(field);
            if (!valid)
            {
                index["references"].removeMember(h.c_str());
                completed.clear();
                continue;
            }
            if (descriptor["encoding"].asString() != "raw")
            {
                descriptor.removeMember("offset");
                descriptor.removeMember("size");
            }
            groups[Canonical(descriptor)].push_back(h);
        }
    for (const auto & [group, hashes] : groups)
    {
        progress("verify-index", report.reused, codes.size());
        try
        {
            size_t prefix{};
            for (const std::string & h : hashes)
            {
                const JsonValue & r = index["references"][h];
                if (r["encoding"].asString() == "raw") continue;
                const uint64_t offset = Num(r["offset"]), size = Num(r["size"]);
                Bounds(offset, size, MaxDecodedResource);
                prefix = std::max(prefix, static_cast<size_t>(offset + size));
            }
            const JsonValue & first = index["references"][hashes.front()];
            const std::string decoded = read_reference(first, prefix);
            for (const std::string & h : hashes)
            {
                const JsonValue & ref = index["references"][h];
                const uint64_t offset = ref["encoding"].asString() == "raw" ? 0 : Num(ref["offset"]);
                const uint64_t size = Num(ref["size"]);
                Check(size == codes.at(h).size(), "Index shader size");
                Bounds(offset, size, decoded.size());
                if (std::string_view(decoded).substr(offset, size) == std::string_view(codes.at(h)).substr(0, size))
                {
                    profile["shaders"][h]["references"].Append(ref);
                    ++report.reused;
                }
                else
                {
                    index["references"].removeMember(h.c_str());
                    completed.clear();
                }
            }
        }
        catch (const std::exception &)
        {
            for (const std::string & h : hashes)
                index["references"].removeMember(h.c_str());
            completed.clear();
        }
    }
    uint64_t found_programs = report.reused;
    progress("programs", found_programs, codes.size());
    const auto done = [&] { return found_programs == codes.size(); };
    if (done())
    {
        save();
        return;
    }
    std::vector<PrefixSearch::Prefix> prefixes;
    std::map<std::string, std::vector<std::string>> by_prefix;
    std::vector<std::string> short_codes;
    for (const auto & [h, code] : codes)
        if (profile["shaders"][h]["references"].empty())
        {
            if (code.size() < 16)
                short_codes.push_back(h);
            else
                by_prefix[code.substr(0, 16)].push_back(h);
        }
    for (const auto & [prefix, entries] : by_prefix)
    {
        PrefixSearch::Prefix p;
        std::memcpy(p.data(), prefix.data(), 16);
        prefixes.push_back(p);
    }
    std::unique_ptr<PrefixSearch> search;
    if (!prefixes.empty()) search = std::make_unique<PrefixSearch>(prefixes);
    const auto bind = [&](const std::string & h, size_t pos, JsonValue locator, size_t size) {if(!profile["shaders"][h]["references"].empty())return;locator["offset"]=Jnum(pos);locator["size"]=Jnum(size);profile["shaders"][h]["references"].Append(locator);index["references"][h]=std::move(locator);progress("programs", ++found_programs, codes.size()); };
    const auto locate = [&](const std::string & data, const JsonValue & locator, uint64_t base = 0) {
        if (search)
        {
            size_t resume{};
            std::array<size_t, 1024> hits;
            while (resume < data.size())
            {
                const size_t count = search->Scan({reinterpret_cast<const unsigned char *>(data.data()), data.size()}, resume, hits);
                for (size_t i = 0; i < count; ++i)
                {
                    const size_t pos = hits[i];
                    for (const std::string & h : by_prefix.at(data.substr(pos, 16)))
                        if (profile["shaders"][h]["references"].empty())
                        {
                            const std::string & code = codes.at(h);
                            if (code.size() <= data.size() - pos && data.compare(pos, code.size(), code) == 0)
                                bind(h, pos + base, locator, code.size());
                        }
                }
            }
        }
        for (const std::string & h : short_codes)
            if (profile["shaders"][h]["references"].empty())
            {
                const size_t pos = data.find(codes.at(h));
                if (pos != std::string::npos) bind(h, pos + base, locator, codes.at(h).size());
            }
    };
    try
    {
        // Sequential raw scans use enough lookahead for the entire longest program.
        size_t overlap{};
        for (const auto & [h, code] : codes)
            overlap = std::max(overlap, code.size() - 1);
        std::vector<std::string> scanned;
        for (const std::string & container : {options.base, options.update})
            for (const std::string & name : contents[container])
            {
                if (std::find(scanned.begin(), scanned.end(), name) != scanned.end()) continue;
                scanned.push_back(name);
                Store storage = physical.at(name);
                std::string tail;
                constexpr uint64_t Chunk = 32 * 1024 * 1024;
                for (uint64_t off = 0; off < storage->size; off += Chunk)
                {
                    progress("raw", off, storage->size);
                    const uint64_t n = std::min(Chunk, storage->size - off);
                    const std::string id = "raw:" + name + ":" + std::to_string(off) + ":" + std::to_string(n);
                    if (completed.contains(id))
                    {
                        tail = storage->Read(off + n - std::min<uint64_t>(overlap, n), std::min<uint64_t>(overlap, n));
                        continue;
                    }
                    std::string data = tail + storage->Read(off, n);
                    JsonValue locator;
                    locator["encoding"] = "raw";
                    locator["file"] = name;
                    locate(data, locator, off - tail.size());
                    tail = data.substr(data.size() - std::min(overlap, data.size()));
                    completed.insert(id);
                    if (done())
                    {
                        save();
                        return;
                    }
                    if (off % (256 * 1024 * 1024) == 0) checkpoint();
                }
            }
        std::map<std::string, std::vector<Section>> sections;
        for (const auto & [container, names] : contents)
            for (const std::string & name : names)
                for (Section & section : Sections(name, physical.at(name)))
                    sections[container].push_back(std::move(section));
        // Zstd dictionaries of the RomFS being searched, by ID: the members of its
        // dictionary packs (TotK's Pack/ZsDic.pack.zs), with locators to them.
        struct Dictionary
        {
            JsonValue locator;
            std::shared_ptr<const ZstdDictionary> value;
        };
        std::map<unsigned, Dictionary> dictionaries;
        const auto load_dictionaries = [&](Store storage, const std::vector<File> & files, bool logical) {
            dictionaries.clear();
            for (const File & file : files)
            {
                if (!file.name.ends_with("ZsDic.pack.zs") || file.size > MaxDecodedResource) continue;
                try
                {
                    const std::string raw = storage->Read(file.offset, file.size);
                    if (!IsZstd(raw) || ZstdFrameDictionary(raw)) continue;
                    const size_t size = ZstdFrameSize(raw, MaxDecodedResource);
                    const std::string pack = DecodeZstd(raw, size);
                    JsonValue source = StoredLocator(storage, file.offset, file.size, raw, logical, "zstd");
                    source["decoded_size"] = Jnum(size);
                    for (const auto & [offset, length] : SarcMembers(pack))
                    {
                        const std::string_view bytes = std::string_view(pack).substr(offset, length);
                        std::shared_ptr<const ZstdDictionary> value;
                        try { value = std::make_shared<const ZstdDictionary>(bytes); }
                        catch (const std::exception &) { continue; }
                        JsonValue locator = source;
                        locator["offset"] = Jnum(offset);
                        locator["size"] = Jnum(length);
                        locator["sha256"] = ResourceSha256(bytes);
                        const unsigned id = value->Id();
                        dictionaries.try_emplace(id, Dictionary{std::move(locator), std::move(value)});
                    }
                }
                catch (const std::exception &) { /* Not a dictionary pack. */ }
            }
        };
        // One resource: a whole file, or a Yaz0 entry of an uncompressed archive.
        auto resource = [&](Store storage, uint64_t offset, uint64_t size, const std::string & id, bool logical) {
            if (completed.contains(id)) return;
            progress("resources", report.searched_resources, 0);
            Check(size <= MaxDecodedResource, "Resource decode limit");
            std::string raw = storage->Read(offset, size);
            const bool compressed = raw.starts_with("Yaz0");
            std::string decoded;
            JsonValue locator;
            if (IsZstd(raw))
            {
                // Not one frame, or a dictionary this RomFS lacks: the file cannot be located.
                try
                {
                    const unsigned dictionary = ZstdFrameDictionary(raw);
                    const std::map<unsigned, Dictionary>::iterator found = dictionaries.find(dictionary);
                    if (dictionary && found == dictionaries.end()) throw std::runtime_error("Unknown zstd dictionary");
                    const size_t decoded_size = ZstdFrameSize(raw, MaxDecodedResource);
                    decoded = DecodeZstd(raw, decoded_size, dictionary ? found->second.value.get() : nullptr);
                    locator = StoredLocator(storage, offset, size, raw, logical, "zstd");
                    locator["decoded_size"] = Jnum(decoded_size);
                    if (dictionary) locator["dictionary"] = found->second.locator;
                }
                catch (const std::runtime_error &)
                {
                    completed.insert(id);
                    return;
                }
            }
            else
            {
                // A physical raw file is searched in place, never as a resource.
                Check(compressed || logical, "Physical raw resource");
                decoded = compressed ? DecodeYaz0(raw) : raw;
                locator = StoredLocator(storage, offset, size, raw, logical, compressed ? "yaz0" : "raw");
            }
            report.decoded_bytes += decoded.size();
            ++report.searched_resources;
            locate(decoded, locator);
            completed.insert(id);
            checkpoint();
        };
        // Uncompressed SARC archives can hold Yaz0-compressed entries (menu.sarc and
        // race.sarc in Mario Kart 8 Deluxe). Each such entry is searched like a
        // compressed file; an archive that does not parse is skipped.
        auto archive = [&](Store storage, const File & file, const std::string & id, bool logical) {
            std::vector<std::pair<uint64_t, uint64_t>> entries;
            try
            {
                if (file.size < 0x20) return;
                const std::string header = storage->Read(file.offset, 0x20);
                if (!header.starts_with("SARC") || header.substr(0x14, 4) != "SFAT") return;
                const bool little = static_cast<unsigned char>(header[6]) == 0xff;
                const uint64_t data = SarcNumber(header, little, 12, 4), count = SarcNumber(header, little, 0x1a, 2);
                if (data > file.size || 0x20 + count * 16 > file.size) return;
                const std::string nodes = storage->Read(file.offset + 0x20, count * 16);
                for (uint64_t i = 0; i < count; ++i)
                {
                    const uint64_t start = SarcNumber(nodes, little, i * 16 + 8, 4), end = SarcNumber(nodes, little, i * 16 + 12, 4);
                    if (start > end || end > file.size - data || end - start < 16) continue;
                    if (storage->Read(file.offset + data + start, 4) == "Yaz0") entries.emplace_back(file.offset + data + start, end - start);
                }
            }
            catch (const std::exception &)
            {
                return;
            }
            for (size_t i = 0; i < entries.size() && !done(); ++i)
                resource(storage, entries[i].first, entries[i].second, id + ":" + std::to_string(i), logical);
        };
        for (const std::string & name : {options.base, options.update})
            if (!name.empty())
                for (const Section & section : sections[name])
                {
                    if (Get(section.header, 0x108, 8)) continue;
                    Store layer = DataLayer(section);
                    if (!layer) continue;
                    if (section.header[2] == 1)
                        for (const File & file : Pfs(layer))
                        {
                            if (file.size < 256) continue;
                            const std::string header = layer->Read(file.offset, 256);
                            if (!header.starts_with("NSO0")) continue;
                            const uint64_t flags = Get(header, 12, 4);
                            Check(!(flags & 128), "ZBIC NSO not supported");
                            for (unsigned segment = 0; segment < 3; ++segment)
                            {
                                const uint64_t source = Get(header, 16 + segment * 16, 4), size = Get(header, 24 + segment * 16, 4);
                                const bool compressed = (flags & (1 << segment)) != 0;
                                const uint64_t stored = compressed ? Get(header, 96 + segment * 4, 4) : size;
                                Bounds(source, stored, file.size);
                                Check(size <= MaxDecodedResource, "NSO segment size");
                                const std::string raw = layer->Read(file.offset + source, stored);
                                std::string decoded = compressed ? DecodeLz4(raw, size) : raw;
                                const std::string hash = ResourceSha256(decoded);
                                if (flags & (1 << (segment + 3))) Check(hash == HexBytes(std::string_view(header).substr(160 + segment * 32, 32)), "NSO segment hash");
                                if (compressed)
                                {
                                    const JsonValue spans = layer->Spans(file.offset + source, stored);
                                    Check(spans.size() == 1, "NSO physical span count");
                                    JsonValue locator;
                                    locator["encoding"] = "nso-lz4";
                                    locator["file"] = spans[0]["file"];
                                    locator["container_offset"] = spans[0]["offset"];
                                    locator["container_size"] = Jnum(stored);
                                    locator["decoded_size"] = Jnum(size);
                                    locator["container_sha256"] = ResourceSha256(raw);
                                    locator["segment_sha256"] = hash;
                                    locate(decoded, locator);
                                }
                                if (done())
                                {
                                    save();
                                    return;
                                }
                            }
                        }
                    else if (options.update.empty() && section.header[2] == 0)
                    {
                        const std::vector<File> files = Romfs(layer);
                        load_dictionaries(layer, files, false);
                        for (const File & file : files)
                        {
                            const std::string id = "physical:" + name + ":" + section.name + ":" + file.name;
                            if (IsCompressedFile(layer, file)) resource(layer, file.offset, file.size, id, false);
                            else archive(layer, file, id, false);
                            if (done())
                            {
                                save();
                                return;
                            }
                        }
                    }
                }
        if (!options.update.empty())
            for (const Section & patch : sections[options.update])
                if (patch.type == 0 && patch.header[2] == 0 && Get(patch.header, 0x108, 8))
                {
                    const Section * base = nullptr;
                    for (const Section & candidate : sections[options.base])
                        if (candidate.type == patch.type && candidate.index == patch.index && candidate.content_index == patch.content_index && candidate.title == (patch.title & ~uint64_t{0x800}) && !Get(candidate.header, 0x108, 8))
                        {
                            Check(!base, "Ambiguous BKTR base");
                            base = &candidate;
                        }
                    Check(base, "BKTR base content missing");
                    Store storage = Patched(*base, patch);
                    const std::vector<File> files = Romfs(storage);
                    load_dictionaries(storage, files, true);
                    for (const File & file : files)
                    {
                        const std::string id = "logical:" + patch.name + ":" + std::to_string(patch.index) + ":" + file.name;
                        resource(storage, file.offset, file.size, id, true);
                        if (!done()) archive(storage, file, id, true);
                        if (done())
                        {
                            save();
                            return;
                        }
                    }
                }
        // Exact-match fallback for obsolete physical resources retained in a capture.
        if (!options.update.empty())
            for (const std::string & name : {options.base, options.update})
                for (const Section & section : sections[name])
                    if (section.header[2] == 0 && !Get(section.header, 0x108, 8))
                        if (Store layer = DataLayer(section))
                        {
                            const std::vector<File> files = Romfs(layer);
                            load_dictionaries(layer, files, false);
                            for (const File & file : files)
                            {
                                const std::string id = "physical:" + name + ":" + section.name + ":" + file.name;
                                if (IsCompressedFile(layer, file)) resource(layer, file.offset, file.size, id, false);
                                else archive(layer, file, id, false);
                                if (done())
                                {
                                    save();
                                    return;
                                }
                            }
                        }
        save();
    }
    catch (...)
    {
        try
        {
            save();
        }
        catch (...)
        {
        }
        throw;
    }
    for (const std::string & h : profile["shaders"].GetMemberNames())
        report.missing += profile["shaders"][h]["references"].empty();
}
HarvestReport HarvestPrograms(const ExportOptions & options, const std::function<void(std::string_view, const std::string &)> & leaf)
{
    HarvestReport report;
    std::map<std::string, Store> containers, physical;
    std::map<std::string, std::vector<std::string>> contents;
    for (const std::string & name : {options.base, options.update})
        if (!name.empty() && !containers.contains(name))
        {
            const Store container = containers[name] = OpenContainer(Local(options.game_root, name), name, options.title_id, options.nx_update_version);
            for (const File & file : Pfs(container))
            {
                if (!file.name.ends_with(".nca") || !ValidResourceName(file.name)) continue;
                contents[name].push_back(file.name);
                if (!physical.contains(file.name)) physical[file.name] = std::make_shared<Content>(container, file.offset, file.size, file.name);
            }
        }
    std::map<std::string, std::vector<Section>> sections;
    for (const auto & [container, names] : contents)
        for (const std::string & name : names)
            for (Section & section : Sections(name, physical.at(name)))
                sections[container].push_back(std::move(section));

    const auto note = [&](const std::string & error) {
        if (report.errors.size() < 1000) report.errors.push_back(error);
    };
    const auto add = [&](std::string_view data, const std::string & origin) {
        if (leaf) leaf(data, origin);
        Harvest::Scan scan;
        Harvest::ScanBytes(data, scan);
        report.containers += scan.containers;
        report.occurrences += scan.programs.size();
        report.by_content += scan.by_content;
        for (const std::string & error : scan.errors) note(origin + ": " + error);
        std::vector<std::string> keys;
        for (const Harvest::Program & program : scan.programs)
        {
            const std::string code(program.code), control(program.control);
            std::string key = program.platform == Harvest::Switch1 ? ProgramKey(code) : "nx2:" + ResourceSha256(control + code);
            report.programs.try_emplace(key, HarvestedProgram{code, control, origin, std::string(program.constants), program.platform,
                                                              program.stage});
            keys.push_back(std::move(key));
        }
        for (const std::vector<uint32_t> & group : scan.groups)
        {
            std::vector<std::string> members;
            for (const uint32_t index : group) members.push_back(keys[index]);
            report.groups.insert(std::move(members));
        }
    };
    // The game's zstd dictionaries (Pack/ZsDic.pack.zs members), by ID.
    ZstdDictionaries dictionaries;
    const auto load_dictionaries = [&](Store storage, const std::vector<File> & files) {
        dictionaries.clear();
        for (const File & file : files)
        {
            if (!file.name.ends_with("ZsDic.pack.zs") || file.size > MaxDecodedResource) continue;
            try
            {
                const std::string raw = storage->Read(file.offset, file.size);
                const std::string pack = DecodeZstd(raw, ZstdFrameSize(raw, MaxDecodedResource));
                for (const auto & [offset, length] : SarcMembers(pack))
                    try
                    {
                        std::shared_ptr<const ZstdDictionary> value = std::make_shared<const ZstdDictionary>(std::string_view(pack).substr(offset, length));
                        const unsigned id = value->Id();
                        dictionaries.try_emplace(id, std::move(value));
                    }
                    catch (const std::exception &) {}
            }
            catch (const std::exception &) {}
        }
    };
    std::function<void(std::string_view, const std::string &, int)> walk;
    // Compressed data is undone and archives are opened, as the game does, before searching.
    walk = [&](std::string_view data, const std::string & origin, int depth) {
        if (data.size() < 8 || depth > 8) return;
        std::string inner;
        try
        {
            if (data.starts_with("Yaz0"))
                inner = DecodeYaz0(data);
            else if (IsZstd(data))
            {
                const unsigned id = ZstdFrameDictionary(data);
                const ZstdDictionaries::iterator found = dictionaries.find(id);
                if (id && found == dictionaries.end()) throw std::runtime_error("unknown zstd dictionary");
                inner = DecodeZstd(data, ZstdFrameSize(data, MaxDecodedResource), id ? found->second.get() : nullptr);
            }
        }
        catch (const std::exception & error)
        {
            note(origin + ": " + error.what());
            return;
        }
        if (!inner.empty())
        {
            report.decoded_bytes += inner.size();
            walk(inner, origin, depth + 1);
            return;
        }
        const std::vector<std::pair<uint64_t, uint64_t>> members = SarcMembers(data);
        if (!members.empty())
        {
            for (size_t i = 0; i < members.size(); ++i)
                walk(data.substr(members[i].first, members[i].second), origin + "#" + std::to_string(i), depth + 1);
            return;
        }
        add(data, origin);
    };
    const auto romfs = [&](Store storage, const std::string & label) {
        const std::vector<File> files = Romfs(storage);
        load_dictionaries(storage, files);
        for (size_t i = 0; i < files.size(); ++i)
        {
            const File & file = files[i];
            if (options.progress) options.progress("harvest", i, files.size());
            ++report.files;
            report.read_bytes += file.size;
            const std::string origin = label + ":" + file.name;
            if (file.size <= MaxDecodedResource)
            {
                walk(storage->Read(file.offset, file.size), origin, 0);
                continue;
            }
            // Larger files are searched in place, in overlapping pieces.
            constexpr uint64_t Piece = 256 * 1024 * 1024, Overlap = 2 * 1024 * 1024;
            for (uint64_t at = 0; at < file.size; at += Piece)
                add(storage->Read(file.offset + at, std::min(Piece + Overlap, file.size - at)), origin);
        }
    };
    const auto executables = [&](const Section & section) {
        Store layer = DataLayer(section);
        if (!layer) return;
        for (const File & file : Pfs(layer))
        {
            if (file.size < 256) continue;
            const std::string header = layer->Read(file.offset, 256);
            if (!header.starts_with("NSO0")) continue;
            const uint64_t flags = Get(header, 12, 4);
            for (unsigned segment = 0; segment < 3; ++segment)
            {
                const uint64_t source = Get(header, 16 + segment * 16, 4), size = Get(header, 24 + segment * 16, 4);
                const bool compressed = ((flags >> segment) & 1) != 0;
                const uint64_t stored = compressed ? Get(header, 96 + segment * 4, 4) : size;
                if (source > file.size || stored > file.size - source || size > MaxDecodedResource) continue;
                const std::string raw = layer->Read(file.offset + source, stored);
                add(compressed ? DecodeLz4(raw, size) : raw, section.name + ":" + file.name);
            }
        }
    };
    // The game as it runs: the update's executables when it has some, else the base's.
    const auto has_executables = [&](const std::string & name) {
        return std::ranges::any_of(sections[name], [](const Section & s) { return s.header[2] == 1 && !Get(s.header, 0x108, 8); });
    };
    const std::string & running = !options.update.empty() && has_executables(options.update) ? options.update : options.base;
    for (const Section & section : sections[running])
        if (section.header[2] == 1 && !Get(section.header, 0x108, 8)) executables(section);
    // Its RomFS (program content only, not icons or manuals): each base RomFS through the update's
    // BKTR patch of it, as it is when the update does not patch it, and any full RomFS the update brings.
    const auto patch_of = [&](const Section & base) -> const Section * {
        if (options.update.empty()) return nullptr;
        for (const Section & patch : sections[options.update])
            if (patch.type == 0 && patch.header[2] == 0 && Get(patch.header, 0x108, 8) && base.type == patch.type &&
                base.index == patch.index && base.content_index == patch.content_index && base.title == (patch.title & ~uint64_t{0x800}))
                return &patch;
        return nullptr;
    };
    const auto replaced = [&](const Section & base) {
        return !options.update.empty() && std::ranges::any_of(sections[options.update], [&](const Section & s) {
                   return s.type == 0 && s.header[2] == 0 && !Get(s.header, 0x108, 8) && s.index == base.index &&
                          s.content_index == base.content_index;
               });
    };
    std::set<const Section *> patched;
    for (const Section & section : sections[options.base])
        if (section.type == 0 && section.header[2] == 0 && !Get(section.header, 0x108, 8))
        {
            if (const Section * patch = patch_of(section))
            {
                patched.insert(patch);
                romfs(Patched(section, *patch), patch->name);
            }
            else if (!replaced(section))
                if (Store layer = DataLayer(section)) romfs(layer, section.name);
        }
    if (!options.update.empty())
        for (const Section & section : sections[options.update])
        {
            if (section.type != 0 || section.header[2] != 0) continue;
            if (!Get(section.header, 0x108, 8))
            {
                if (Store layer = DataLayer(section)) romfs(layer, section.name);
            }
            else if (!patched.contains(&section))
                note(section.name + ": BKTR base content missing");
        }
    return report;
}
} // namespace VideoCommon::ShaderProfile
