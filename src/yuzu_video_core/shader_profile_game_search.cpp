// SPDX-License-Identifier: GPL-3.0-or-later
// Every shader program of a game, from its files alone (HarvestPrograms): its executables, then each
// file of its RomFS, opened as its engine does. The readers of each format are in their own files.
#include "yuzu_video_core/shader_profile_archives.h"
#include "yuzu_video_core/shader_profile_bytes.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_contents.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_identity.h"
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include "yuzu_video_core/shader_profile_unity.h"
#include "yuzu_video_core/shader_profile_unreal.h"
#include <algorithm>
#include <array>
#include <deque>
#include <list>
#include <mutex>
#include <optional>
#include <tuple>

namespace VideoCommon::ShaderProfile
{
using namespace Contents;
namespace
{
using Leaf = std::function<void(std::string_view, const std::string &)>;

// Stops the search from anywhere: no reader takes it for damaged data, as it is no std::exception.
struct Cancelled
{
};

bool IsMediaName(std::string_view name)
{
    const std::string lower = LowerCase(name.substr(name.size() - std::min<size_t>(name.size(), 16)));
    for (const std::string_view ext : {".bntx", ".bntx.zs", ".bwav", ".bwav.zs", ".bfwav", ".bfstm", ".bfstm.zs",
                                       ".bnvib", ".bphsh", ".bphsh.zs", ".bphsc", ".bphsc.zs", ".webm", ".mp4",
                                       ".bik", ".bk2", ".usm", ".dds", ".dds.zs", ".png", ".jpg", ".jpeg",
                                       ".ogg", ".opus", ".wav", ".wem", ".bnk", ".awb", ".snd", ".streamdb", ".lightdb"})
        if (lower.ends_with(ext)) return true;
    return false;
}

// The files are searched by several threads. What is reported does not depend on their order.
class GameSearch
{
public:
    // contents: the NCAs a profile can name, in Discover's order; empty when none can.
    // only: when set, the names of the files to search, for the bytes of their programs alone.
    GameSearch(const ExportOptions & options_, Leaf leaf_, std::vector<std::string> contents_ = {}, const std::set<std::string> * only_ = nullptr) :
        options(options_), leaf(std::move(leaf_)), contents(std::move(contents_)), only(only_)
    {
    }
    void AddExecutables(Store storage, std::vector<File> files, std::string label)
    {
        executables.push_back({std::move(storage), Chosen(std::move(files)), std::move(label)});
    }
    void AddRomfs(Store storage, std::vector<File> files, std::string label, bool logical) { romfs.push_back({std::move(storage), Chosen(std::move(files)), std::move(label), logical}); }
    void Note(const std::string & error)
    {
        const std::scoped_lock lock{report_mutex};
        if (report.errors.size() < 1000) report.errors.push_back(error);
    }
    HarvestReport Run()
    {
        try
        {
            for (const Layer & layer : romfs)
                for (const File & file : layer.files)
                    if (!IsMediaName(file.name)) total_bytes += file.size;
            for (const Layer & layer : executables) SearchExecutables(layer);
            for (Layer & layer : romfs)
            {
                current = &layer;
                layer.dictionaries = LoadDictionaries(layer.storage, layer.files, layer.logical);
                SearchRomfs();
            }
            if (!only)
            {
                SetLocators();
                PairStored();
            }
        }
        catch (const Cancelled &)
        {
            throw std::runtime_error("Shader profile operation cancelled");
        }
        std::ranges::sort(report.errors);
        return std::move(report);
    }

private:
    // The files to search, with those that say how to read them.
    std::vector<File> Chosen(std::vector<File> files) const
    {
        if (!only) return files;
        const auto stem = [](const std::string & name) { return name.substr(0, name.rfind('.')); };
        std::set<std::string> stems;
        bool unreal{};
        for (const std::string & name : *only)
        {
            const std::string lower = LowerCase(name);
            stems.insert(stem(name));
            unreal |= lower.ends_with(".utoc") || lower.ends_with(".ucas") || lower.ends_with(".pak");
        }
        std::erase_if(files, [&](const File & file) {
            return !only->contains(file.name) && !stems.contains(stem(file.name)) && !file.name.ends_with("ZsDic.pack.zs") && !(unreal && LowerCase(file.name).ends_with(".utoc"));
        });
        return files;
    }
    struct Layer
    {
        Store storage;
        std::vector<File> files;
        std::string label;
        bool logical{};
        Dictionaries dictionaries;

        // A # starts what is in the file: those of its name are written %23, for OriginFile.
        std::string Origin(const File & file) const
        {
            std::string name;
            for (const char c : file.name)
                if (c == '#' || c == '%') name += c == '#' ? "%23" : "%25";
                else name += c;
            return label + ":" + name;
        }
        ReadBytes Reader(const File & file) const
        {
            return [this, &file](uint64_t offset, uint64_t size) {
                Bounds(offset, size, file.size);
                return storage->Read(file.offset + offset, size);
            };
        }
    };
    // Where the bytes being searched are stored, as long as a locator can say it: in the file as it
    // is, or under one compression.
    struct Resource
    {
        enum Kind : uint8_t { Raw, Yaz0, Zstd, Executable } kind{};
        bool logical{};
        Store storage;
        uint64_t offset{}, size{}, decoded_size{};
        const Dictionary * dictionary{};
        std::array<uint64_t, 2> order{}; // of its file, in Discover's order
    };
    struct Place
    {
        std::shared_ptr<const Resource> resource; // null: no locator
        const char * begin{};                     // of the resource's bytes, decoded
    };
    // The copy of a program to name: the first one Discover would meet. Bytes stored as they are come
    // first (nothing to decode), then the executables, then the other files.
    struct Copy
    {
        std::array<uint64_t, 5> order{};
        std::shared_ptr<const Resource> resource; // null: bytes stored as they are, at order's end
        uint64_t offset{};
    };
    // How the programs of some bytes are paired.
    enum class Stored
    {
        Together, // by their place in the bytes
        Library,  // by the materials given later
    };

    // Counts bytes read of the game's files; stops the search when asked to.
    void Step(uint64_t bytes)
    {
        const std::scoped_lock lock{progress_mutex};
        report.read_bytes += bytes;
        done_bytes += bytes;
        ShowProgress();
    }
    // Counts bytes that need no reading.
    void Skip(uint64_t bytes)
    {
        const std::scoped_lock lock{progress_mutex};
        done_bytes += bytes;
        ShowProgress();
    }
    void ShowProgress() const
    {
        if (options.progress && !options.progress("harvest", std::min(done_bytes, total_bytes), total_bytes)) throw Cancelled{};
    }
    void CountDecoded(uint64_t bytes)
    {
        const std::scoped_lock lock{report_mutex};
        report.decoded_bytes += bytes;
    }

    std::optional<Copy> CopyAt(const Place & place, std::string_view data, std::string_view code) const
    {
        if (contents.empty() || !place.resource || code.empty() || std::less<>{}(code.data(), data.data()) ||
            std::less<>{}(data.data() + data.size(), code.data() + code.size())) return std::nullopt;
        const Resource & resource = *place.resource;
        const uint64_t offset = static_cast<uint64_t>(code.data() - place.begin);
        if (resource.storage->Spans(resource.offset, std::min<uint64_t>(resource.size, 1)).empty()) return std::nullopt; // a compressed section
        if (resource.kind == Resource::Raw)
        {
            const JsonValue spans = resource.storage->Spans(resource.offset + offset, code.size());
            if (spans.size() == 1)
            {
                const uint64_t content = static_cast<uint64_t>(std::ranges::find(contents, spans[0]["file"].asString()) - contents.begin());
                return Copy{{0, content, Num(spans[0]["offset"])}, nullptr, Num(spans[0]["offset"])};
            }
        }
        return Copy{{resource.kind == Resource::Executable ? 1U : 2U, resource.order[0], resource.order[1], resource.offset, offset}, place.resource, offset};
    }
    // Once everything is read: the copies of a program count.
    void PairStored()
    {
        Parallel(stored_programs.size(), [&](size_t i) {
            Step(0);
            auto & [order, programs] = stored_programs[i];
            for (PairProgram & program : programs) program.copies = report.programs.at(std::string(program.key)).copies;
            std::vector<std::tuple<std::string_view, std::string_view, size_t>> pairs;
            PairPrograms(programs, order, [&](std::string_view fragment, std::string_view vertex, size_t rank) { pairs.emplace_back(fragment, vertex, rank); });
            programs = {};
            const std::scoped_lock lock{report_mutex};
            for (const auto & [fragment, vertex, rank] : pairs)
            {
                size_t & best = report.neighbours[std::string(fragment)].try_emplace(std::string(vertex), rank).first->second;
                best = std::min(best, rank);
            }
        });
    }
    void PairLater(PairOrder order, std::vector<PairProgram> programs)
    {
        const auto is_vertex = [](const PairProgram & program) { return program.io->vertex; };
        if (std::ranges::any_of(programs, is_vertex) && !std::ranges::all_of(programs, is_vertex)) stored_programs.emplace_back(order, std::move(programs));
    }
    // Reports the programs these bytes hold as they are, and gives their keys and places.
    Unreal::Output::Found Add(std::string_view data, const std::string & origin) { return Add(data, origin, Place{}, Stored::Together); }
    Unreal::Output::Found Add(std::string_view data, const std::string & origin, const Place & place, Stored stored = Stored::Together)
    {
        if (leaf)
        {
            const std::scoped_lock lock{leaf_mutex};
            leaf(data, origin);
        }
        Harvest::Scan scan;
        Harvest::ScanBytes(data, scan);
        for (const std::string & error : scan.errors) Note(origin + ": " + error);
        Unreal::Output::Found found;
        std::vector<HarvestedProgram> programs;
        std::vector<std::optional<Copy>> places;
        for (const Harvest::Program & program : scan.programs)
        {
            const std::string code(program.code), control(program.control);
            found.emplace_back(program.offset, program.platform == Harvest::Switch1 ? ProgramKey(code) : "nx2:" + ResourceSha256(control + code));
            programs.push_back({code, control, origin, std::string(program.constants), Harvest::ReferenceKey(program),
                                program.platform, program.stage});
            places.push_back(CopyAt(place, data, program.code));
        }
        // In a file that names its programs, those in containers of one stage are stored one by one too.
        const std::vector<NamedMember> members = NamedMembers(data);
        std::vector<uint32_t> indices = scan.alone;
        if (!members.empty())
            for (const std::vector<uint32_t> & group : scan.groups)
                if (group.size() == 1) indices.push_back(group[0]);
        struct Alone
        {
            size_t index;
            ProgramInterface io;
            std::string_view name;
        };
        std::vector<Alone> alone;
        for (const uint32_t index : indices)
        {
            const Harvest::Program & program = scan.programs[index];
            std::optional<ProgramInterface> io = ReadInterface(program.platform, program.stage, program.code, program.names);
            if (!io) continue;
            const std::vector<NamedMember>::const_iterator member = std::ranges::find_if(members, [&](const NamedMember & one) { return program.offset >= one.offset && program.offset - one.offset < one.size; });
            alone.push_back({index, *std::move(io), member == members.end() ? std::string_view{} : member->name});
        }
        const std::scoped_lock lock{report_mutex};
        report.containers += scan.containers;
        report.occurrences += scan.programs.size();
        report.by_content += scan.by_content;
        report.debug_groups += scan.debug_groups;
        for (const auto & [format, count] : scan.formats) report.formats[format] += count;
        for (size_t i = 0; i < programs.size(); ++i)
        {
            const std::string & key = found[i].second;
            if (!programs[i].reference.empty()) report.references.try_emplace(programs[i].reference, key);
            if (places[i])
            {
                const auto [copy, first] = copies.try_emplace(key, *places[i]);
                if (!first && places[i]->order < copy->second.order) copy->second = *std::move(places[i]);
            }
            const auto [known, added] = report.programs.try_emplace(key, programs[i]);
            // Same program in two files: the copy with a control section, then the first by name.
            HarvestedProgram & kept = known->second;
            if (!added && std::tuple(programs[i].control.empty(), std::string_view(origin), std::string_view(programs[i].reference)) <
                              std::tuple(kept.control.empty(), std::string_view(kept.origin), std::string_view(kept.reference)))
            {
                programs[i].copies = kept.copies;
                kept = std::move(programs[i]);
            }
            ++kept.copies;
        }
        for (const std::vector<uint32_t> & group : scan.groups)
        {
            std::vector<std::string> members;
            for (const uint32_t index : group) members.push_back(found[index].second);
            report.groups.insert(std::move(members));
        }
        for (const uint32_t index : scan.alone) report.alone.insert(found[index].second);
        std::vector<PairProgram> pairs;
        for (Alone & one : alone)
        {
            const std::string & key = report.programs.find(found[one.index].second)->first;
            if (stored == Stored::Library)
            {
                // One program can have several records: the smallest, whatever the order they come in.
                const auto [program, added] = library_programs.try_emplace(key, one.io);
                if (!added && one.io.names < program->second.names) program->second = std::move(one.io);
                continue;
            }
            std::list<ProgramInterface> & known = interfaces[key];
            std::list<ProgramInterface>::iterator io = std::ranges::find(known, one.io);
            if (io == known.end()) io = known.insert(known.end(), std::move(one.io));
            pairs.push_back({key, &*io, *shader_names.emplace(one.name).first});
        }
        PairLater(members.empty() ? PairOrder::Stored : PairOrder::None, std::move(pairs));
        return found;
    }
    // The programs compiled for one material of a library.
    void AddMaterial(const std::vector<std::string> & keys)
    {
        const std::scoped_lock lock{report_mutex};
        std::vector<PairProgram> programs;
        for (const std::string & key : keys)
            if (const std::map<std::string, ProgramInterface>::const_iterator program = library_programs.find(key); program != library_programs.end())
            {
                programs.push_back({program->first, &program->second});
                ++report.programs.at(key).copies;
            }
        PairLater(PairOrder::None, std::move(programs));
    }

    const Dictionary * FindDictionary(unsigned id) const
    {
        if (!current) return nullptr;
        const Dictionaries::const_iterator found = current->dictionaries.find(id);
        return found == current->dictionaries.end() ? nullptr : &found->second;
    }
    // Shaders compressed one by one, as Unreal Engine does. Returns whether there are any.
    bool SearchUnrealShaders(std::string_view data, const std::string & origin)
    {
        const uint64_t size = Unreal::DecodeShaders(data, [&](std::string_view shaders) { Add(shaders, origin); });
        CountDecoded(size);
        return size != 0;
    }
    // Streams are undone where nothing was found as the bytes are: packs of engines no reader knows.
    // For pieces of a large pack file (`mixed`), uncompressed and compressed entries can share a piece.
    void Search(std::string_view data, const std::string & origin) { Search(data, origin, Place{}); }
    void Search(std::string_view data, const std::string & origin, const Place & place, bool mixed = false)
    {
        const bool found = !Add(data, origin, place).empty();
        const uint64_t unity = Unity::ShaderSegments(data, [&](std::string_view decoded) { Add(decoded, origin); });
        CountDecoded(unity);
        if ((!mixed && found) || unity || SearchUnrealShaders(data, origin)) return;
        const Harvest::DictionaryLookup dictionary = [&](unsigned id) -> const ZstdDictionary * {
            const Dictionary * const used = FindDictionary(id);
            return used ? used->value.get() : nullptr;
        };
        CountDecoded(Harvest::DecodeStreams(data, dictionary, [&](std::string_view decoded) {
            Add(decoded, origin);
            SearchUnrealShaders(decoded, origin);
        }).decoded_bytes);
    }
    void SearchBundle(uint64_t size, const Unity::Read & read, const std::string & origin)
    {
        try
        {
            Unity::BundleFiles(size, read, [&](std::string_view file) {
                CountDecoded(file.size());
                Search(file, origin);
            });
        }
        catch (const std::exception & error)
        {
            Note(origin + ": " + error.what());
        }
    }
    // Undoes the compression of a whole file; empty when it has none. Throws when it is damaged.
    std::string Decompress(std::string_view data, const Place & place, Place & decoded_place) const
    {
        const auto decoded = [&](std::string bytes, Resource::Kind kind, const Dictionary * dictionary) {
            if (!place.resource || place.resource->kind != Resource::Raw) return bytes;
            Resource resource = *place.resource;
            resource.kind = kind;
            resource.offset += static_cast<uint64_t>(data.data() - place.begin);
            resource.size = data.size();
            resource.decoded_size = bytes.size();
            resource.dictionary = dictionary;
            decoded_place.resource = std::make_shared<const Resource>(std::move(resource));
            return bytes;
        };
        if (data.starts_with("Yaz0")) return decoded(DecodeYaz0(data), Resource::Yaz0, nullptr);
        if (data.starts_with(std::string_view{"DCX\0", 4})) return Harvest::DecodeDcx(data);
        if (IsLz4Frame(data)) return DecodeLz4Frame(data);
        if (IsLz4Frame(data.substr(4))) return DecodeLz4Frame(data.substr(4)); // after the decoded size
        if (!IsZstd(data) || HasSeveralZstdFrames(data)) return {}; // Search joins the frames
        const unsigned id = ZstdFrameDictionary(data);
        const Dictionary * const dictionary = id ? FindDictionary(id) : nullptr;
        if (id && !dictionary) throw std::runtime_error("unknown zstd dictionary");
        return decoded(DecodeZstd(data, ZstdFrameSize(data, MaxDecodedResource), dictionary ? dictionary->value.get() : nullptr), Resource::Zstd, dictionary);
    }
    // Compressed data is undone and archives are opened, as the game does, before searching.
    void Walk(std::string_view data, const std::string & origin) { Walk(data, origin, Place{}); }
    void Walk(std::string_view data, const std::string & origin, const Place & place, int depth = 0)
    {
        if (data.size() < 8 || depth > 8 || Harvest::IsMedia(data)) return;
        Step(0);
        if (Unity::IsBundle(data))
        {
            SearchBundle(data.size(), [&](uint64_t at, uint64_t size) { return std::string(Sub(data, at, size)); }, origin);
            return;
        }
        std::string inner;
        Place inner_place;
        try
        {
            inner = Decompress(data, place, inner_place);
            inner_place.begin = inner.data();
        }
        catch (const std::exception & error)
        {
            Note(origin + ": " + error.what());
            return;
        }
        if (!inner.empty())
        {
            CountDecoded(inner.size());
            Walk(inner, origin, inner_place, depth + 1);
            return;
        }
        if (const std::vector<std::pair<uint64_t, uint64_t>> members = Harvest::ArchiveMembers(data); !members.empty())
        {
            for (size_t i = 0; i < members.size(); ++i)
                Walk(data.substr(members[i].first, members[i].second), origin + "#" + std::to_string(i), place, depth + 1);
            return;
        }
        if (const std::vector<Harvest::ZipMember> members = Harvest::ZipMembers(data); !members.empty())
        {
            for (size_t i = 0; i < members.size(); ++i)
            {
                const bool technique = Sub(data, members[i].offset, members[i].stored).starts_with(CryPackMagic);
                WalkZipMember(data, members[i], origin + "#" + (technique ? "/" + CryPackName(members[i].name) : std::to_string(i)), place, depth + 1);
            }
            return;
        }
        if (IsPacx(data))
        {
            try
            {
                size_t part{};
                PacxParts(data, [&](std::string_view bytes) {
                    CountDecoded(bytes.size());
                    Search(bytes, origin + "#" + std::to_string(part++));
                });
            }
            catch (const std::exception & error)
            {
                Note(origin + ": " + error.what());
            }
            return;
        }
        if (data.starts_with(CryPackMagic))
        {
            try
            {
                CryPackShaders(data, [&](std::string_view shader) {
                    CountDecoded(shader.size());
                    Add(shader, origin);
                });
            }
            catch (const std::exception & error)
            {
                Note(origin + ": " + error.what());
            }
            return;
        }
        Search(data, origin, place);
    }
    void WalkZipMember(std::string_view data, const Harvest::ZipMember & member, const std::string & origin, const Place & place, int depth)
    {
        if (!member.deflated)
        {
            Walk(data.substr(member.offset, member.stored), origin, place, depth);
            return;
        }
        std::string bytes;
        try
        {
            bytes = Harvest::DecodeZipMember(data, member);
        }
        catch (const std::exception & error)
        {
            Note(origin + ": " + error.what());
            return;
        }
        CountDecoded(bytes.size());
        Walk(bytes, origin, {}, depth);
    }

    // What the readers of engine archives give.
    template <class T>
    T ReaderOutput(std::function<void(std::string_view, const std::string &)> bytes)
    {
        T out;
        out.bytes = std::move(bytes);
        out.read = [this](uint64_t size) { Step(size); };
        out.decoded = [this](uint64_t size) { CountDecoded(size); };
        out.error = [this](const std::string & error) { Note(error); };
        return out;
    }
    // Runs a reader that needs only parts of the files it returns: they count whole after it.
    void Read(const std::function<std::set<size_t>()> & reader)
    {
        const uint64_t before = done_bytes;
        uint64_t size{};
        for (const size_t index : reader())
            if (handled.insert(index).second && !IsMediaName(current->files[index].name)) size += current->files[index].size;
        if (before + size > done_bytes) Skip(before + size - done_bytes);
    }
    std::set<size_t> ReadUnreal()
    {
        std::vector<Unreal::ContainerFile> files;
        std::vector<size_t> indices;
        for (size_t i = 0; i < current->files.size(); ++i)
        {
            const File & file = current->files[i];
            const std::string name = LowerCase(file.name);
            if (handled.contains(i) || (!name.ends_with(".utoc") && !name.ends_with(".ucas") && !name.ends_with(".pak"))) continue;
            indices.push_back(i);
            files.push_back({current->Origin(file), file.size, current->Reader(file)});
        }
        if (files.empty()) return {};
        Unreal::Output out = ReaderOutput<Unreal::Output>([this](std::string_view bytes, const std::string & origin) {
            if (Add(bytes, origin).empty()) SearchUnrealShaders(bytes, origin);
        });
        out.library = [this](std::string_view bytes, const std::string & origin) { return Add(bytes, origin, {}, Stored::Library); };
        out.material = [this](const std::vector<std::string> & keys) { AddMaterial(keys); };
        std::set<size_t> read;
        for (const size_t index : Unreal::ScanIoStore(files, out)) read.insert(indices[index]);
        for (const size_t index : Unreal::ScanPaks(files, out)) read.insert(indices[index]);
        return read;
    }
    // The archives of single engines, known by how they start.
    std::set<size_t> ReadArchives()
    {
        const SearchOutput add = ReaderOutput<SearchOutput>([this](std::string_view bytes, const std::string & origin) { Add(bytes, origin); });
        const SearchOutput walk = ReaderOutput<SearchOutput>([this](std::string_view bytes, const std::string & origin) { Walk(bytes, origin); });
        // Whether the archive was read; one that was not is searched as any other file.
        using Reader = std::function<bool(const File &)>;
        const auto named = [&](void (*scan)(uint64_t, const ReadBytes &, const std::string &, const SearchOutput &)) -> Reader {
            return [this, scan, &walk](const File & file) { scan(file.size, current->Reader(file), current->Origin(file), walk); return true; };
        };
        std::vector<size_t> cpk_found, cpks;
        const std::pair<std::string_view, Reader> formats[]{
            {VzipMagic, [&](const File & file) { ScanVzip(file.size, current->Reader(file), current->Origin(file), add); return true; }},
            {PkzMagic, named(ScanPkz)},
            {IgaMagic, named(ScanIga)},
            {IdclMagic, named(ScanIdcl)},
            {VfsMagic, named(ScanVfs)},
            {HeapsMagic, [&](const File & file) { return ScanHeaps(file.size, current->Reader(file), current->Origin(file), add); }},
            {CpkMagic, [&](const File & file) {
                const bool found = ScanCpk(file.size, current->Reader(file), current->Origin(file), walk);
                (found ? cpk_found : cpks).push_back(static_cast<size_t>(&file - current->files.data()));
                return found;
            }},
            {TrpfsMagic, [&](const File & file) {
                // data.trpfd has the names of data.trpfs.
                const std::vector<File>::const_iterator names = std::ranges::find(current->files, file.name.substr(0, file.name.size() - 1) + "d", &File::name);
                Check(names != current->files.end() && names->size <= MaxDecodedResource, "no names for this archive");
                ScanTrpfs(file.size, current->Reader(file), current->Reader(*names)(0, names->size), current->Origin(file), walk);
                return true;
            }}};
        std::set<size_t> found;
        for (size_t i = 0; i < current->files.size(); ++i)
        {
            const File & file = current->files[i];
            if (handled.contains(i) || file.size < 64) continue;
            Step(0); // a game can have hundreds of thousands of files
            const std::string start = current->storage->Read(file.offset, 8);
            const std::pair<std::string_view, Reader> * const format = std::ranges::find_if(formats, [&](const auto & one) { return start.starts_with(one.first); });
            if (format == std::end(formats)) continue;
            try
            {
                if (format->second(file)) found.insert(i);
            }
            catch (const std::exception & error)
            {
                Note(current->Origin(file) + ": " + error.what());
            }
        }
        // A game that names its shaders in one CPK has none in the others.
        if (!cpk_found.empty()) found.insert(cpks.begin(), cpks.end());
        return found;
    }

    struct PakJob
    {
        const File * file;
        Harvest::PakEntry entry;
    };
    // RE Engine paks: a file in a later patch replaces the one of the same path before it.
    std::vector<PakJob> ReadPakTables()
    {
        std::map<std::string, std::vector<size_t>> paks;
        for (size_t i = 0; i < current->files.size(); ++i)
            if (const File & file = current->files[i]; file.name.find(".pak") != std::string::npos && file.size >= Harvest::PakHeaderSize &&
                Harvest::PakEntryCount(current->storage->Read(file.offset, Harvest::PakHeaderSize)))
                paks[file.name].push_back(i);
        std::map<uint64_t, PakJob> files;
        uint64_t unread{};
        for (const auto & [name, indices] : paks)
            for (const size_t index : indices)
            {
                const File & file = current->files[index];
                const ReadBytes read = current->Reader(file);
                std::string table;
                try
                {
                    table = read(Harvest::PakHeaderSize, uint64_t{Harvest::PakEntryCount(read(0, Harvest::PakHeaderSize))} * Harvest::PakEntrySize);
                }
                catch (const std::exception & error)
                {
                    Note(current->Origin(file) + ": " + error.what());
                    continue; // searched as any other file
                }
                size_t bad{};
                for (size_t at = 0; at < table.size(); at += Harvest::PakEntrySize)
                {
                    const Harvest::PakEntry entry = Harvest::ReadPakEntry(std::string_view(table).substr(at, Harvest::PakEntrySize));
                    if (entry.offset > file.size || entry.stored > file.size - entry.offset)
                        ++bad;
                    else
                        files[entry.path] = {&file, entry};
                }
                if (bad) Note(current->Origin(file) + ": " + std::to_string(bad) + " pak entries past the end");
                handled.insert(index);
                unread += file.size;
            }
        std::vector<PakJob> jobs;
        for (const auto & [path, job] : files)
        {
            jobs.push_back(job);
            unread -= std::min(unread, job.entry.stored);
        }
        Skip(unread);
        std::ranges::sort(jobs, {}, [](const PakJob & job) { return std::pair(job.file, job.entry.offset); });
        return jobs;
    }
    void SearchPakEntry(const PakJob & job)
    {
        const auto & [file, entry] = job;
        const std::string origin = current->Origin(*file) + "#" + std::to_string(entry.path);
        const ReadBytes read = current->Reader(*file);
        // zstd gives nothing before the end of a block, of at most 128 KB.
        std::string bytes = read(entry.offset, std::min<uint64_t>(entry.stored, entry.compression == 2 ? 132 * 1024 : 256));
        if (entry.stored > MaxDecodedResource || entry.size > MaxDecodedResource || !Harvest::IsPakShader(entry, bytes))
        {
            Step(bytes.size());
            Skip(entry.stored - bytes.size());
            return;
        }
        const ByteBudget::Hold held(memory, entry.stored + entry.size);
        Step(entry.stored);
        try
        {
            bytes = Harvest::DecodePakEntry(entry, read(entry.offset, entry.stored));
        }
        catch (const std::exception & error)
        {
            Note(origin + ": " + error.what());
            return;
        }
        CountDecoded(bytes.size());
        Add(bytes, origin);
    }

    // Files too large to hold are searched in place, in overlapping pieces, several at a time.
    static constexpr uint64_t Piece = 64 * 1024 * 1024, Overlap = 2 * 1024 * 1024;
    // What a compressed file takes once decoded, as its start says; 0 when it is not compressed.
    static uint64_t DecodedSize(std::string_view head)
    {
        if (head.size() < 32) return 0;
        if (head.starts_with("Yaz0")) return std::min<uint64_t>(Get(head, 4, 1) << 24 | Get(head, 5, 1) << 16 | Get(head, 6, 1) << 8 | Get(head, 7, 1), MaxDecodedResource);
        try
        {
            return IsZstd(head) ? ZstdFrameSize(head, MaxDecodedResource) : 0;
        }
        catch (const std::exception &)
        {
            return 0;
        }
    }
    void SearchFile(size_t index, uint64_t from)
    {
        const File & file = current->files[index];
        const std::string origin = current->Origin(file);
        const ReadBytes read = current->Reader(file);
        const std::string head = read(0, std::min<uint64_t>(file.size, 32));
        if (Harvest::IsMedia(head))
        {
            Skip(file.size > MaxDecodedResource ? std::min(Piece, file.size - from) : file.size);
            return;
        }
        if (Unity::IsBundle(head))
        {
            uint64_t counted{};
            SearchBundle(file.size, [&](uint64_t at, uint64_t size) { Step(size); counted += size; return read(at, size); }, origin);
            if (counted < file.size) Skip(file.size - counted);
            return;
        }
        const bool whole = file.size <= MaxDecodedResource;
        const uint64_t size = whole ? file.size : std::min(Piece + Overlap, file.size - from);
        const ByteBudget::Hold held(memory, size + (whole ? DecodedSize(head) : 0));
        Step(whole ? size : std::min(Piece, file.size - from));
        const std::string bytes = read(from, size);
        const Resource resource{Resource::Raw, current->logical, current->storage, file.offset + from, size, size, nullptr, {static_cast<uint64_t>(current - &romfs.front()), index}};
        const Place place{std::make_shared<const Resource>(resource), bytes.data()};
        if (whole)
            Walk(bytes, origin, place);
        else
            Search(bytes, origin, place, true);
    }
    void SearchRomfs()
    {
        handled.clear();
        const std::vector<PakJob> paks = ReadPakTables();
        Read([&] { return ReadUnreal(); });
        Read([&] { return ReadArchives(); });
        std::vector<std::pair<size_t, uint64_t>> pieces; // file, offset
        for (size_t i = 0; i < current->files.size(); ++i)
        {
            const File & file = current->files[i];
            if (handled.contains(i) || IsMediaName(file.name)) continue;
            const bool whole = file.size <= MaxDecodedResource || Unity::IsBundle(current->storage->Read(file.offset, 16));
            for (uint64_t at = 0; at == 0 || (!whole && at < file.size); at += Piece) pieces.emplace_back(i, at);
            ++report.files;
        }
        Parallel(pieces.size() + paks.size(), [&](size_t i) {
            if (i < pieces.size())
                SearchFile(pieces[i].first, pieces[i].second);
            else
                SearchPakEntry(paks[i - pieces.size()]);
        });
    }

    // NSO files: three segments, each its own LZ4 block or stored as it is.
    void SearchExecutables(const Layer & layer)
    {
        for (const File & file : layer.files)
        {
            if (file.size < 256) continue;
            const std::string header = layer.storage->Read(file.offset, 256);
            if (!header.starts_with("NSO0")) continue;
            const std::string origin = layer.Origin(file);
            for (unsigned segment = 0; segment < 3; ++segment)
            {
                Step(0);
                const uint64_t source = Get(header, 16 + segment * 16, 4), size = Get(header, 24 + segment * 16, 4);
                const bool compressed = ((Get(header, 12, 4) >> segment) & 1) != 0;
                const uint64_t stored = compressed ? Get(header, 96 + segment * 4, 4) : size;
                if (source > file.size || stored > file.size - source || size > MaxDecodedResource) continue;
                const std::string raw = layer.storage->Read(file.offset + source, stored);
                std::string decoded;
                try
                {
                    decoded = compressed ? DecodeLz4(raw, size) : raw;
                }
                catch (const std::exception & error)
                {
                    Note(origin + ": " + error.what());
                    continue;
                }
                const Resource resource{compressed ? Resource::Executable : Resource::Raw, false, layer.storage, file.offset + source, stored, size, nullptr, {executable_files, segment}};
                Add(decoded, origin, {std::make_shared<const Resource>(resource), decoded.data()});
            }
            ++executable_files;
        }
    }

    // The locators, each resource read once more for its digest.
    void SetLocators()
    {
        std::map<const Resource *, JsonValue> locators;
        for (const auto & [key, copy] : copies)
            if (copy.resource) locators.try_emplace(copy.resource.get());
        std::vector<std::pair<const Resource * const, JsonValue> *> pending;
        for (std::pair<const Resource * const, JsonValue> & entry : locators) pending.push_back(&entry);
        Parallel(pending.size(), [&](size_t i) {
            Step(0);
            const Resource & resource = *pending[i]->first;
            const std::string raw = resource.storage->Read(resource.offset, resource.size);
            JsonValue & locator = pending[i]->second;
            if (resource.kind == Resource::Executable)
            {
                const std::string decoded = DecodeLz4(raw, resource.decoded_size);
                locator = ExecutableLocator(resource.storage, resource.offset, raw, decoded, ResourceSha256(decoded));
                return;
            }
            constexpr const char * Encodings[]{"raw", "yaz0", "zstd"};
            locator = StoredLocator(resource.storage, resource.offset, resource.size, raw, resource.logical, Encodings[resource.kind]);
            if (resource.kind == Resource::Zstd) locator["decoded_size"] = Jnum(resource.decoded_size);
            if (resource.dictionary) locator["dictionary"] = resource.dictionary->locator;
        });
        for (const auto & [key, copy] : copies)
        {
            HarvestedProgram & program = report.programs.at(key);
            if (copy.resource)
                program.locator = locators.at(copy.resource.get());
            else
            {
                program.locator["encoding"] = "raw";
                program.locator["file"] = contents[copy.order[1]];
            }
            program.locator["offset"] = Jnum(copy.offset);
            program.locator["size"] = Jnum(program.code.size());
        }
    }

    const ExportOptions & options;
    const Leaf leaf;
    const std::vector<std::string> contents;
    const std::set<std::string> * const only;
    std::vector<Layer> executables, romfs;
    const Layer * current{}; // the RomFS being searched
    std::set<size_t> handled; // its files that a reader took
    uint64_t executable_files{};

    // What the files being searched take, with a few large ones at a time: a phone that runs out of
    // memory ends the emulator.
#ifdef ANDROID
    ByteBudget memory{384 * 1024 * 1024};
#else
    ByteBudget memory{1024 * 1024 * 1024};
#endif

    std::mutex progress_mutex, leaf_mutex, report_mutex;
    uint64_t done_bytes{}, total_bytes{};
    HarvestReport report;
    std::map<std::string, Copy> copies;
    std::map<std::string, ProgramInterface> library_programs;
    std::map<std::string, std::list<ProgramInterface>> interfaces; // of the other programs stored one by one
    std::set<std::string, std::less<>> shader_names;
    std::vector<std::pair<PairOrder, std::vector<PairProgram>>> stored_programs; // they view the maps above
};

bool IsPatch(const Section & section)
{
    return Get(section.header, 0x108, 8) != 0;
}
bool IsRomfs(const Section & section) // of the program content, not icons or manuals
{
    return section.type == 0 && section.header[2] == 0;
}
bool IsExecutables(const Section & section)
{
    return section.header[2] == 1 && !IsPatch(section);
}
HarvestReport SearchContents(const ExportOptions & options, const std::vector<std::pair<std::string, Store>> & base, const std::vector<std::pair<std::string, Store>> & update, bool locate, const Leaf & leaf,
                            const std::set<std::string> * only = nullptr)
{
    std::vector<std::string> contents;
    std::vector<Section> base_sections, update_sections;
    const auto open = [&](const std::vector<std::pair<std::string, Store>> & ncas, std::vector<Section> & sections) {
        for (const auto & [name, nca] : ncas)
        {
            if (locate && std::ranges::find(contents, name) == contents.end()) contents.push_back(name);
            std::ranges::move(Sections(name, nca), std::back_inserter(sections));
        }
    };
    open(base, base_sections);
    open(update, update_sections);
    GameSearch search(options, leaf, std::move(contents), only);
    // The game as it runs: the update's executables when it has some, else the base's.
    for (const Section & section : std::ranges::any_of(update_sections, IsExecutables) ? update_sections : base_sections)
        if (IsExecutables(section))
            if (const Store layer = DataLayer(section)) search.AddExecutables(layer, Pfs(layer), section.name);
    const auto add = [&](Store storage, const Section & section, bool logical) {
        if (storage) search.AddRomfs(storage, Romfs(storage), section.name, logical);
    };
    // Its RomFS: each base RomFS through the update's BKTR patch of it, as it is when the update does
    // not patch it, and any full RomFS the update brings.
    std::set<const Section *> patched;
    for (const Section & section : base_sections)
    {
        if (!IsRomfs(section) || IsPatch(section)) continue;
        const auto same_place = [&](const Section & other) { return IsRomfs(other) && other.index == section.index && other.content_index == section.content_index; };
        const std::vector<Section>::const_iterator patch = std::ranges::find_if(update_sections, [&](const Section & other) { return same_place(other) && IsPatch(other) && section.title == (other.title & ~uint64_t{0x800}); });
        if (patch != update_sections.end())
        {
            patched.insert(&*patch);
            add(Patched(section, *patch, true), *patch, true);
        }
        else if (std::ranges::none_of(update_sections, [&](const Section & other) { return same_place(other) && !IsPatch(other); }))
            add(DataLayer(section, true), section, false);
    }
    for (const Section & section : update_sections)
    {
        if (!IsRomfs(section)) continue;
        if (!IsPatch(section))
            add(DataLayer(section, true), section, false);
        else if (!patched.contains(&section))
            search.Note(section.name + ": BKTR base content missing");
    }
    return search.Run();
}
void SetProgress(ExportOptions & options, const ResourceProgress & progress)
{
    if (progress) options.progress = [progress](const char *, uint64_t done, uint64_t total) { return progress(done, total); };
}

// Loose files one after the other, as one storage.
struct LooseStorage final : Storage
{
    const std::vector<LooseFile> & sources;
    std::vector<File> files;
    explicit LooseStorage(const std::vector<LooseFile> & sources_) :
        sources(sources_)
    {
        for (const LooseFile & source : sources)
        {
            files.push_back({source.name, size, source.size});
            size += source.size;
        }
    }
    // Each read is in one file.
    std::string Read(uint64_t offset, uint64_t length) override
    {
        if (length == 0) return {};
        Bounds(offset, length, size);
        const std::vector<File>::const_iterator after = std::ranges::upper_bound(files, offset, {}, &File::offset);
        const size_t index = static_cast<size_t>(after - files.begin()) - 1;
        Bounds(offset - files[index].offset, length, files[index].size);
        return sources[index].read(offset - files[index].offset, length);
    }
    JsonValue Spans(uint64_t, uint64_t) override { return Array(); }
};
} // namespace

namespace
{
struct Sides
{
    std::vector<std::pair<std::string, Store>> base, update;
};
Sides OpenSides(const ExportOptions & options)
{
    const auto open = [&](const std::string & name) {
        std::vector<std::pair<std::string, Store>> contents = name.empty() ? std::vector<std::pair<std::string, Store>>{} : OpenContents(options.game_root, name, options.title_id, options.nx_update_version);
        if (options.program_only)
            std::erase_if(contents, [&](const std::pair<std::string, Store> & nca) {
                const std::string header = nca.second->Read(0x200, 0x20);
                return header[5] != 0 || (Get(header, 0x10, 8) & ~uint64_t{0x800}) != options.title_id;
            });
        return contents;
    };
    Sides sides{open(options.base), open(options.update)};
    if (options.base == options.update || (options.program_only && options.update.empty()))
    {
        // One file holds both, such as a full .xci: each content on its side.
        const auto patches = [](const std::pair<std::string, Store> & nca) {
            return std::ranges::any_of(Sections(nca.first, nca.second), [](const Section & section) { return IsPatch(section) || (section.title & 0x800) != 0; });
        };
        std::erase_if(sides.base, patches);
        std::erase_if(sides.update, [&](const std::pair<std::string, Store> & nca) { return !patches(nca); });
    }
    return sides;
}
HarvestReport SearchContainers(const ExportOptions & options, const Leaf & leaf, const std::set<std::string> * only)
{
    const Sides sides = OpenSides(options);
    return SearchContents(options, sides.base, sides.update, !only, leaf, only);
}
HarvestReport SearchActive(const ActiveGameFiles & files, uint64_t title_id, const ResourceProgress & progress, const std::atomic<bool> * playing, const std::set<std::string> * only)
{
    Check(bool(files.base), "The files of the running game are not identified");
    ExportOptions options;
    options.title_id = title_id;
    SetProgress(options, progress);
    const auto open = [&](const InterfacePtr<IFileSysNCA> & nca, const std::string & name) {
        std::vector<std::pair<std::string, Store>> contents;
        if (nca) contents.emplace_back(name, OpenLoaded(InterfacePtr<IVirtualFile>(nca->GetBaseFile()), name, playing));
        return contents;
    };
    return SearchContents(options, open(files.base, "base.nca"), open(files.update, "update.nca"), false, {}, only);
}
ProgramMap ByIdentity(HarvestReport report)
{
    ProgramMap programs;
    for (auto & [key, program] : report.programs)
    {
        std::string identity = ProgramIdentity(program.code);
        programs.emplace(std::move(identity), std::make_shared<const std::string>(std::move(program.code)));
    }
    return programs;
}
} // namespace

std::string OriginFile(const std::string & origin)
{
    // GameSearch::Layer::Origin, then #part of the file. The name of a content has no colon.
    const size_t start = origin.find(':');
    if (start == std::string::npos) return origin;
    std::string name;
    for (size_t i = start + 1; i < origin.size() && origin[i] != '#'; ++i)
        if (origin[i] == '%' && i + 2 < origin.size())
        {
            name += origin[i + 2] == '3' ? '#' : '%';
            i += 2;
        }
        else
            name += origin[i];
    return name;
}
HarvestReport HarvestPrograms(const ExportOptions & options, const Leaf & leaf)
{
    return SearchContainers(options, leaf, nullptr);
}
HarvestReport HarvestPrograms(const ActiveGameFiles & files, uint64_t title_id, const ResourceProgress & progress, const std::atomic<bool> * playing)
{
    return SearchActive(files, title_id, progress, playing, nullptr);
}
namespace
{
GameContents::Open Opened(const Store & store)
{
    return {store->size, [store](uint64_t offset, std::span<char> bytes) {
                const std::string read = store->Read(offset, bytes.size());
                std::ranges::copy(read, bytes.begin());
            }};
}
} // namespace
GameContents OpenGameContents(const ExportOptions & options)
{
    GameContents game;
    const Sides sides = OpenSides(options);
    for (const std::vector<std::pair<std::string, Store>> * side : {&sides.base, &sides.update})
        for (const auto & [name, store] : *side) game.open.push_back(Opened(store));
    game.search = [options](const std::set<std::string> & files, const ResourceProgress &) { return ByIdentity(SearchContainers(options, {}, &files)); };
    return game;
}
GameContents OpenGameContents(const ActiveGameFiles & files, uint64_t title_id, const std::atomic<bool> * playing)
{
    GameContents game;
    for (const InterfacePtr<IFileSysNCA> * nca : {&files.base, &files.update})
        if (*nca) game.open.push_back(Opened(OpenLoaded(InterfacePtr<IVirtualFile>((*nca)->GetBaseFile()), "content", playing)));
    game.search = [&files, title_id, playing](const std::set<std::string> & names, const ResourceProgress & progress) {
        // The loading screen counts in 32 bits.
        const ResourceProgress show = [&progress](size_t bytes, size_t all) { return !progress || progress(bytes / 1024, all / 1024); };
        return ByIdentity(SearchActive(files, title_id, show, playing, &names));
    };
    return game;
}
HarvestReport HarvestPrograms(const LooseFiles & files, const ResourceProgress & progress)
{
    ExportOptions options;
    SetProgress(options, progress);
    GameSearch search(options, {});
    const std::shared_ptr<LooseStorage> executables = std::make_shared<LooseStorage>(files.executables), romfs = std::make_shared<LooseStorage>(files.romfs);
    search.AddExecutables(executables, executables->files, "exefs");
    search.AddRomfs(romfs, romfs->files, "romfs", false);
    return search.Run();
}
ActiveGameFiles OpenActiveGameFiles(ISystemloader & loader, uint64_t title_id)
{
    ActiveProgramContent content;
    const bool identified = loader.GetActiveProgramContent(title_id, content);
    ActiveGameFiles files{InterfacePtr<IFileSysNCA>(content.base_program), InterfacePtr<IFileSysNCA>(content.update_program)};
    if (!identified) return {};
    return files;
}
} // namespace VideoCommon::ShaderProfile
