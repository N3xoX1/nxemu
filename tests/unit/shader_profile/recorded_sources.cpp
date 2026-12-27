// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_provenance.h"
#include "yuzu_video_core/shader_profile_publication.h"
#include "yuzu_video_core/shader_profile_versions.h"
#include "video_settings.h"
#include "yuzu_common/logging/log.h"
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>
#include <chrono>

using namespace VideoCommon::ShaderProfile;
VideoSettings videoSettings{};
namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char *, unsigned, const char *,
                      const char *, const fmt::format_args &) {}
}
void assert_fail_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer assertion"); }
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer unreachable"); }
namespace {
void Check(bool ok) { if (!ok) throw std::runtime_error("Recorded content selection regression"); }
void Put(std::string & bytes, size_t at, uint64_t value, size_t size) {
    for (size_t i=0;i<size;++i) bytes.at(at+i)=static_cast<char>(value>>(i*8));
}
std::string Nca(uint64_t title, char tag) {
    std::string bytes(0xc00, '\0');
    bytes.replace(0x200,4,"DNCA"); Put(bytes,0x210,title,8); bytes[0x300]=tag;
    return bytes;
}
std::string Partition(const std::vector<std::pair<std::string,std::string>> & files, bool hfs=false) {
    std::string names, payload;
    const size_t stride=hfs?64:24;
    std::string out(16+files.size()*stride,'\0'); out.replace(0,4,hfs?"HFS0":"PFS0");
    Put(out,4,files.size(),4);
    for(size_t i=0;i<files.size();++i) {
        Put(out,16+i*stride,payload.size(),8); Put(out,24+i*stride,files[i].second.size(),8);
        Put(out,32+i*stride,names.size(),4);
        names+=files[i].first; names+='\0'; payload+=files[i].second;
    }
    Put(out,8,names.size(),4); return out+names+payload;
}
void Save(const std::filesystem::path & path, std::string_view bytes) {
    std::ofstream out(path,std::ios::binary); out.write(bytes.data(),bytes.size()); Check(bool(out));
}
template<class F> void Reject(F f) { bool rejected=false; try {f();}catch(const std::exception&){rejected=true;} Check(rejected); }

void CheckDiscoveryIndexLimit(const std::filesystem::path & root) {
    constexpr auto limit = 64 * 1024 * 1024;
    const std::string shader = "synthetic shader bytes";
    const auto digest = ResourceSha256(shader);
    Save(root / "discovery.dnsp", Partition({{"shader.nca", shader}}));
    ExportOptions options;
    options.title_id = 0x1000;
    options.game_root = root;
    options.base = "discovery.dnsp";
    options.index = root / "export-index.json";
    const auto discover = [&](uint64_t reused) {
        JsonValue profile;
        profile["shaders"][digest]["references"] = JsonValue(JsonValueType::Array);
        ExportReport report;
        Discover(options, profile, {{digest, shader}}, report);
        const auto & references = profile["shaders"][digest]["references"];
        Check(references.size() == 1 && report.reused == reused);
        return references[0U];
    };

    // Checkpoints are saved compressed next to the index path; the plain JSON of
    // older versions is still read, then removed once replaced.
    const auto compressed = root / "export-index.json.zst";
    const auto compressed_checkpoint = [&] {
        std::ifstream in(compressed, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), {});
        return bytes.starts_with("\x28\xb5\x2f\xfd") &&!std::filesystem::exists(options.index);
    };

    // An oversized checkpoint on disk is replaced after rediscovery.
    Save(options.index, "");
    std::filesystem::resize_file(options.index, limit + 1);
    const auto locator = discover(0);
    Check(compressed_checkpoint() && std::filesystem::file_size(compressed) < limit);
    discover(1);

    // Import can also seed a fresh checkpoint over an oversized one.
    std::filesystem::resize_file(compressed, limit + 1);
    SeedDiscoveryIndex(options.index, {{digest, locator}});
    Check(compressed_checkpoint());
    discover(1);

    // A damaged checkpoint is ignored instead of failing the export.
    Save(compressed, R"({"version":1,"references":{"x":)");
    discover(0);
    discover(1);
    Save(compressed, "\x28\xb5\x2f\xfd damaged zstd frame");
    discover(0);

    // A plain JSON index of an older version, near the 64 MiB file limit: its
    // locator is reused and the index is saved compressed in its place.
    std::filesystem::remove(compressed);
    {
        JsonValue references(JsonValueType::Object);
        references[digest] = locator;
        auto text = Canonical(references);
        text.pop_back();
        std::ofstream out(options.index, std::ios::binary | std::ios::trunc);
        out << R"({"version":1,"references":)" << text << R"(,"padding":")"
            << std::string(limit - 1024, 'x') << R"("}})";
        Check(bool(out));
    }
    discover(1);
    Check(compressed_checkpoint() && std::filesystem::file_size(compressed) < 1024 * 1024);
    discover(1);
    Check(!std::filesystem::exists(root / "export-index.json.zst.tmp"));
}
// A vertex program NVN's way, at 0x100 in otherwise empty bytes.
std::string Program(uint64_t instruction) {
    std::string bytes(0x200, '\0');
    Put(bytes, 0x100, 0x12345678, 4);
    Put(bytes, 0x130, 1 | (3 << 5) | (1 << 10), 4);
    Put(bytes, 0x180, instruction, 8);
    Put(bytes, 0x188, instruction + 1, 8);
    Put(bytes, 0x190, 0xE2400FFFFF87000FULL, 8); // branch to itself
    return bytes;
}
// Yaz0 with literals only.
std::string Yaz0(const std::string & bytes) {
    std::string out("Yaz0");
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>(bytes.size() >> shift);
    out.append(8, '\0');
    for (size_t i = 0; i < bytes.size(); i += 8) out += '\xff' + bytes.substr(i, 8);
    return out;
}
std::string Sarc(const std::string & member) {
    std::string out(0x40, '\0');
    out.replace(0, 4, "SARC"); Put(out, 4, 0x14, 2); Put(out, 6, 0xfeff, 2);
    Put(out, 8, out.size() + member.size(), 4); Put(out, 12, out.size(), 4);
    out.replace(0x14, 4, "SFAT"); Put(out, 0x18, 0xc, 2); Put(out, 0x1a, 1, 2);
    Put(out, 0x2c, member.size(), 4);
    return out + member;
}
// Bytes as a compressed section stores them: LZ4, plain and zero blocks, then their table.
std::string CompressedLayer(const std::string & bytes, uint64_t & table_offset, uint64_t & count) {
    constexpr size_t BlockSize = 0x90, Node = 0x4000;
    std::string data, entries;
    count = 0;
    for (size_t at = 0; at < bytes.size(); at += BlockSize, ++count) {
        const std::string block = bytes.substr(at, BlockSize);
        const bool zeros = block.find_first_not_of('\0') == std::string::npos;
        std::string stored;
        if (zeros) stored.clear();
        else if (count % 3 == 0 || block.size() < 16) stored = block;
        else {
            stored = "\xf0"; // literals only
            stored += static_cast<char>(block.size() - 15);
            stored += block;
        }
        std::string entry(24, '\0');
        Put(entry, 0, at, 8); Put(entry, 8, data.size(), 8); Put(entry, 16, zeros ? 1 : stored.size() == block.size() ? 0 : 3, 1); Put(entry, 20, stored.size(), 4);
        entries += entry; data += stored;
        data.resize((data.size() + 15) & ~size_t{15});
    }
    Check(entries.size() <= Node - 16);
    std::string table(2 * Node, '\0');
    Put(table, 4, 1, 4); Put(table, 8, bytes.size(), 8);
    Put(table, Node + 4, count, 4); Put(table, Node + 8, bytes.size(), 8);
    table.replace(Node + 16, entries.size(), entries);
    table_offset = data.size();
    return data + table;
}
// A program content whose RomFS holds these files.
std::string RomfsNca(const std::vector<std::pair<std::string, std::string>> & files, bool compressed = false) {
    std::string dirs(24, '\0'), entries, data;
    Put(dirs, 4, UINT32_MAX, 4); Put(dirs, 8, UINT32_MAX, 4);
    for (size_t i = 0; i < files.size(); ++i) {
        std::string entry(48, '\0'); // names of up to 16 bytes
        Put(entry, 4, i + 1 < files.size() ? entries.size() + entry.size() : UINT32_MAX, 4);
        Put(entry, 8, data.size(), 8); Put(entry, 16, files[i].second.size(), 8);
        Put(entry, 28, files[i].first.size(), 4);
        entry.replace(32, files[i].first.size(), files[i].first);
        entries += entry; data += files[i].second;
        data.resize((data.size() + 15) & ~size_t{15});
    }
    std::string romfs(80, '\0');
    const uint64_t header[]{80, 80, 0, 80, dirs.size(), 80, 0, 80 + dirs.size(), entries.size(), 80 + dirs.size() + entries.size()};
    for (size_t i = 0; i < 10; ++i) Put(romfs, i * 8, header[i], 8);
    romfs += dirs + entries + data;
    std::string nca = Nca(0x1000, 'r');
    if (compressed) {
        uint64_t table{}, count{};
        romfs = CompressedLayer(romfs, table, count);
        Put(nca, 0x400 + 0x178, table, 8); Put(nca, 0x400 + 0x180, romfs.size() - table, 8);
        nca.replace(0x400 + 0x188, 4, "BKTR"); Put(nca, 0x400 + 0x18c, 1, 4); Put(nca, 0x400 + 0x190, count, 4);
    }
    Put(nca, 0x400 + 3, 3, 1); Put(nca, 0x400 + 20, 2, 4); Put(nca, 0x400 + 32, romfs.size(), 8);
    nca += romfs;
    nca.resize((nca.size() + 511) & ~size_t{511});
    Put(nca, 0x240, 6, 4); Put(nca, 0x244, nca.size() / 512, 4);
    return nca;
}
// The harvest names where each program is exactly as the search for it does.
void CheckHarvestedLocators(const std::filesystem::path & root) {
    Save(root / "romfs.dnsp", Partition({{"game.nca", RomfsNca({
        {"raw.bin", Program(0x1000)}, {"yaz0.szs", Yaz0(Program(0x2000))},
        {"member.sarc", Sarc(Yaz0(Program(0x3000)))}, {"twice.szs", Yaz0(Yaz0(Program(0x4000)))},
        {"copy.szs", Yaz0(Program(0x1000))}})}}));
    ExportOptions options;
    options.title_id = 0x1000;
    options.game_root = root;
    options.base = "romfs.dnsp";
    const HarvestReport harvest = HarvestPrograms(options);
    Check(harvest.programs.size() == 4 && harvest.errors.empty());
    JsonValue searched, known;
    std::map<std::string, std::string> codes;
    for (const auto & [key, program] : harvest.programs) {
        codes.emplace(key, program.code);
        for (JsonValue * profile : {&searched, &known}) (*profile)["shaders"][key]["references"] = JsonValue(JsonValueType::Array);
        if (!program.locator.isNull()) known["shaders"][key]["references"].Append(program.locator);
    }
    ExportReport search_report, known_report;
    Discover(options, searched, codes, search_report);
    Discover(options, known, codes, known_report);
    // Only the program under two compressions has no locator.
    Check(search_report.missing == 1 && known_report.missing == 1);
    std::map<std::string, size_t> encodings;
    for (const auto & [key, code] : codes) {
        Check(Canonical(searched["shaders"][key]) == Canonical(known["shaders"][key]));
        const JsonValue & references = known["shaders"][key]["references"];
        if (!references.empty()) ++encodings[references[0U]["encoding"].asString()];
    }
    Check(encodings == std::map<std::string, size_t>{{"raw", 1}, {"yaz0", 2}});
}
// Files as the loader has them open.
struct OpenFile final : IVirtualFile {
    explicit OpenFile(std::string bytes_) : bytes(std::move(bytes_)) {}
    uint64_t GetSize() const override { return bytes.size(); }
    const char * GetName() const override { return "open"; }
    const char * GetFullPath() const override { return "open"; }
    bool Resize(uint64_t) override { return false; }
    uint64_t ReadBytes(uint8_t * data, uint64_t length, uint64_t offset) override {
        if (offset > bytes.size()) return 0;
        length = std::min<uint64_t>(length, bytes.size() - offset);
        std::memcpy(data, bytes.data() + offset, static_cast<size_t>(length));
        return length;
    }
    uint64_t WriteBytes(const uint8_t *, uint64_t, uint64_t) override { return 0; }
    bool Flush() override { return true; }
    IVirtualDirectory * ExtractRomFS() override { return nullptr; }
    IVirtualDirectory * GetContainingDirectory() const override { return nullptr; }
    IVirtualFile * Duplicate() override { return new OpenFile(bytes); }
    bool Rename(const char *) override { return false; }
    void Release() override { delete this; }
    std::string bytes;
};
struct OpenNca final : IFileSysNCA {
    explicit OpenNca(std::string bytes_) : bytes(std::move(bytes_)) {}
    LoaderResultStatus GetStatus() const override { return LoaderResultStatus::Success; }
    IVirtualFile * GetBaseFile() override { return new OpenFile(bytes); }
    IVirtualFile * GetRomFS() override { return nullptr; }
    void Release() override { delete this; }
    std::string bytes;
};
// The game being started gives the same programs as its files on disk, with no locator.
void CheckHarvestOfOpenFiles(const std::filesystem::path & root) {
    const std::string base = RomfsNca({{"old.bin", Program(0x1000)}, {"same.szs", Yaz0(Program(0x2000))}});
    std::string update = RomfsNca({{"new.bin", Program(0x3000)}, {"other.szs", Yaz0(Program(0x4000))}});
    Save(root / "open.dnsp", Partition({{"base.nca", base}}));
    Save(root / "open-update.dnsp", Partition({{"update.nca", update}}));
    ExportOptions options;
    options.title_id = 0x1000;
    options.game_root = root;
    options.base = "open.dnsp";
    for (const bool with_update : {false, true}) {
        if (with_update) options.update = "open-update.dnsp";
        ActiveGameFiles files;
        files.base.reset(new OpenNca(base));
        if (with_update) files.update.reset(new OpenNca(update));
        size_t last{}, count{};
        const HarvestReport open = HarvestPrograms(files, 0x1000, [&](size_t done, size_t total) { last = done; count = total; return true; });
        const HarvestReport disk = HarvestPrograms(options);
        Check(open.programs.size() == 2 && open.errors.empty() && last == count && count >= 0x400);
        Check(open.programs.size() == disk.programs.size() && open.groups == disk.groups);
        for (const auto & [key, program] : open.programs) {
            Check(program.code == disk.programs.at(key).code && program.locator.isNull());
            Check(!disk.programs.at(key).locator.isNull());
        }
        Reject([&] { HarvestPrograms(files, 0x1000, [](size_t, size_t) { return false; }); });
    }
    Reject([] { HarvestPrograms(ActiveGameFiles{}, 0x1000, {}); });
}
// Programs stored one by one: each fragment program gets a vertex program that writes what it reads,
// of its own file and with the least left over when it can, and no vertex program is forgotten.
void CheckMatchedSets() {
    HarvestReport report;
    const auto add = [&](const std::string & key, uint8_t stage, uint32_t vectors, const char * origin, bool alone = true) {
        HarvestedProgram program;
        program.code.assign(0x60, '\0');
        // Four bits a vector written, two bits a component read.
        for (uint32_t i = 0; i < 8; ++i)
            if ((vectors >> i) & 1) {
                if (stage == 1) program.code[0x36 + i / 2] |= static_cast<char>(i % 2 ? 0xf0 : 0x0f);
                else program.code[0x18 + i] = '\xaa';
            }
        program.origin = origin; program.platform = 1; program.stage = stage;
        report.programs[key] = std::move(program);
        if (alone) report.alone.insert(key);
    };
    add("v-exact", 1, 0b0011, "a"); add("v-more", 1, 0b0111, "a"); add("v-elsewhere", 1, 0b0001, "b"); add("v-lonely", 1, 0b1000, "b");
    add("v-known", 1, 0b0001, "a", false); add("f-known", 5, 0b0001, "a");
    add("f-two", 5, 0b0011, "a"); add("f-one", 5, 0b0001, "a"); add("f-none", 5, 0b10000, "a"); add("f-single", 5, 0b0100, "a", false);
    report.groups = {{"v-known", "f-known"}, {"f-single"}};
    // The programs of the sets, without the unlikely ones when asked.
    const auto matched = [&](bool all) {
        std::vector<std::vector<std::string>> sets;
        for (MatchedSet& set : MatchedSets(report)) if (all || !set.unlikely) sets.push_back(std::move(set.programs));
        std::ranges::sort(sets);
        return sets;
    };
    std::vector<std::vector<std::string>> sets = matched(false);
    Check(sets == std::vector<std::vector<std::string>>{{"v-exact", "f-one"}, {"v-exact", "f-two"}, {"v-more", "f-single"}});
    // A game this small gets every other set its programs can form; nothing suits the last one.
    sets = matched(true);
    Check(sets == std::vector<std::vector<std::string>>{{"v-elsewhere", "f-one"}, {"v-exact", "f-one"}, {"v-exact", "f-two"}, {"v-lonely"}, {"v-more", "f-one"}, {"v-more", "f-single"}, {"v-more", "f-two"}});
    // Those stored near a fragment program come before the best fit; the second nearest is unlikely.
    report.neighbours["f-two"] = {{"v-more", 0}, {"v-exact", 1}};
    Check(matched(false) == std::vector<std::vector<std::string>>{{"v-exact", "f-one"}, {"v-more", "f-single"}, {"v-more", "f-two"}});
    Check(matched(true).size() == 7);
    // A partner only guessed, from another file, is unlikely; but not when each program has its own file.
    const auto far_from = [&](const char * origin) {
        add("f-far", 5, 0b1000, origin);
        for (const MatchedSet & set : MatchedSets(report)) if (set.programs == std::vector<std::string>{"v-lonely", "f-far"}) return set.unlikely ? 1 : 0;
        return -1;
    };
    Check(far_from("a") == 1 && far_from("own") == 0);
}
// Games that keep each program in its own file: the names tell the partners, then the number of files
// that hold a program.
void CheckOwnFiles() {
    HarvestReport report;
    const auto add = [&](const std::string & key, uint8_t stage, const std::string & origin, uint64_t copies = 1) {
        HarvestedProgram program;
        program.code.assign(0x60, '\0');
        program.origin = origin; program.platform = 1; program.stage = stage; program.copies = copies;
        report.programs[key] = std::move(program);
        report.alone.insert(key);
    };
    add("v-map-rare", 1, "/shader/map#110bd0d8.nvn"); add("v-map", 1, "/shader/map#4cb9b3d7.nvn", 35); add("v-ui", 1, "/shader/ui_basic_v.nvn", 99); add("v-other", 1, "/other/map#22ab2cc6.nvn", 500);
    add("f-map", 5, "/shader/map#22ab2cc6.nvn"); add("f-ui", 5, "/shader/ui_basic_p.nvn");
    std::vector<std::vector<std::string>> likely;
    for (const MatchedSet & set : MatchedSets(report)) if (!set.unlikely) likely.push_back(set.programs);
    std::ranges::sort(likely);
    Check(likely == std::vector<std::vector<std::string>>{{"v-map", "f-map"}, {"v-ui", "f-ui"}});
    bool stopped = false;
    try { MatchedSets(report, [] { throw std::runtime_error("stop"); }); }
    catch (const std::runtime_error &) { stopped = true; }
    Check(stopped);
    // Two guesses a program; two more only while the game stays quick to compile.
    const auto sets_of = [&](size_t fragments) {
        for (size_t i = 0; i < fragments; ++i) add("f" + std::to_string(i), 5, "/shader/map#22ab2cc6.nvn");
        return MatchedSets(report).size() / fragments;
    };
    Check(sets_of(4000) == 4 && sets_of(6000) == 2);
    Check(ShaderName("/a/VS_Map_12bntex.nvn#3") == "map_12bntex" && ShaderName("fp_hmskin00") == "hmskin00" && ShaderName("vs").empty() && ShaderName("map#110bd0d8") == "map#");
}
// Programs found one by one get the partners stored close to them that give what they read and little more.
void CheckNearPrograms() {
    // vectors: the first ones a vertex program writes or a fragment program reads
    const auto program = [](bool vertex, uint32_t vectors, uint64_t instruction) {
        std::string bytes = Program(instruction);
        Put(bytes, 0x130, vertex ? 1 | (3 << 5) | (1 << 10) : 2 | (3 << 5) | (5 << 10), 4);
        for (uint32_t i = 0; i < vectors; ++i)
            if (vertex) bytes[0x130 + 0x36 + i / 2] |= static_cast<char>(i % 2 ? 0xf0 : 0x0f);
            else bytes[0x130 + 0x18 + i] = '\xaa';
        return bytes;
    };
    const std::string distant = program(true, 2, 0x1000), first = program(true, 1, 0x2000), poor = program(true, 0, 0x3000), fragment = program(false, 1, 0x4000), second = program(true, 3, 0x5000);
    const std::string nca = RomfsNca({{"programs.bin", distant + first + poor + fragment + std::string(0x200, '\0') + second}});
    ActiveGameFiles active;
    active.base.reset(new OpenNca(nca));
    const HarvestReport report = HarvestPrograms(active, 0x1000, {});
    const auto key = [&](uint64_t instruction) {
        for (const auto & [name, found] : report.programs) if (found.code.find(std::string(reinterpret_cast<const char *>(&instruction), 8)) != std::string::npos) return name;
        throw std::runtime_error("near program not found");
    };
    Check(report.programs.size() == 5 && report.neighbours.size() == 1);
    // The exact one first, though another is closer; the one that writes nothing it reads never.
    Check(report.neighbours.at(key(0x4000)) == std::map<std::string, size_t>{{key(0x2000), 0}, {key(0x1000), 1}, {key(0x5000), 2}});
    // Of two that fit as well, the one the game has many copies of, though it is a little further.
    const std::string rare = program(true, 1, 0x6000);
    std::vector<std::pair<std::string, std::string>> files{{"programs.bin", first + rare + fragment}};
    for (int i = 0; i < 20; ++i) files.emplace_back("copy" + std::to_string(i) + ".bin", first);
    const std::string copied = RomfsNca(files);
    active.base.reset(new OpenNca(copied));
    const HarvestReport counted = HarvestPrograms(active, 0x1000, {});
    const std::map<std::string, size_t> & partners = counted.neighbours.begin()->second;
    Check(counted.neighbours.size() == 1 && partners.at(key(0x2000)) == 0 && partners.size() == 2 && counted.programs.at(key(0x2000)).copies == 21);
    // The copies of one program in a file are one guess.
    const std::string repeated = RomfsNca({{"programs.bin", distant + first + first + first + first + first + fragment}});
    active.base.reset(new OpenNca(repeated));
    Check(HarvestPrograms(active, 0x1000, {}).neighbours.begin()->second == std::map<std::string, size_t>{{key(0x2000), 0}, {key(0x1000), 1}});
}
// A compressed section gives the programs of a plain one, with no locator: a file does not hold
// their bytes as such.
void CheckHarvestOfCompressedSection(const std::filesystem::path & root) {
    const std::vector<std::pair<std::string, std::string>> files{{"raw.bin", Program(0x1000)}, {"yaz0.szs", Yaz0(Program(0x2000))}, {"last.bin", Program(0x3000)}};
    const std::string plain = RomfsNca(files), packed = RomfsNca(files, true);
    Save(root / "packed.dnsp", Partition({{"game.nca", packed}}));
    ExportOptions options;
    options.title_id = 0x1000;
    options.game_root = root;
    options.base = "packed.dnsp";
    const auto open = [](const std::string & nca) {
        ActiveGameFiles active;
        active.base.reset(new OpenNca(nca));
        return HarvestPrograms(active, 0x1000, {});
    };
    const HarvestReport expected = open(plain), running = open(packed), disk = HarvestPrograms(options);
    Check(expected.programs.size() == 3 && expected.errors.empty());
    for (const HarvestReport * report : {&running, &disk}) {
        Check(report->programs.size() == 3 && report->errors.empty());
        for (const auto & [key, program] : report->programs) Check(program.code == expected.programs.at(key).code && program.locator.isNull());
    }
    std::string bad = packed;
    Put(bad, 0x400 + 0x190, 1000, 4);
    Reject([&] { open(bad); });
}
}
int main(int argc,char** argv) try {
    Check(argc==2); const auto root=std::filesystem::u8path(argv[1]) /
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root);
    CheckDiscoveryIndexLimit(root);
    CheckHarvestedLocators(root);
    CheckHarvestOfOpenFiles(root);
    CheckHarvestOfCompressedSection(root);
    CheckMatchedSets();
    CheckOwnFiles();
    CheckNearPrograms();
    const auto base=Nca(0x1000,'b'), update=Nca(0x1800,'u'), other=Nca(0x1800,'x');
    const auto base_part=ContentPart(base.size(),base), update_part=ContentPart(update.size(),update);
    Save(root/"base.dnsp",Partition({{"base.nca",base}}));
    Save(root/"newer.dnsp",Partition({{"update.nca",other}}));
    Save(root/"old-update.dnsp",Partition({{"update.nca",update}}));
    ExportOptions options; options.title_id=0x1000; options.game_root=root; options.base="base.dnsp";
    options.context=ContentContext(options.title_id,base_part,{});
    options.update="newer.dnsp"; ResolveRecordedSources(options); Check(options.update.empty());
    options.context=ContentContext(options.title_id,base_part,update_part);
    ResolveRecordedSources(options); Check(options.update=="old-update.dnsp");
    options.context=ContentContext(options.title_id,base_part,"missing");
    Reject([&]{ResolveRecordedSources(options);});
    options.context=ContentContext(options.title_id,base_part,update_part);
    options.progress=[](const char*,uint64_t,uint64_t){return false;};
    Reject([&]{ResolveRecordedSources(options);}); options.progress={};
    std::string card(0xf000,'\0'); card.replace(0x100,4,"DXCI"); Put(card,0x130,card.size(),8);
    card+=Partition({{"secure",Partition({{"base.nca",base},{"update.nca",update}},true)}},true);
    Save(root/"embedded.dxci",card); options.base="embedded.dxci";
    ResolveRecordedSources(options); Check(options.update==options.base);
    auto same_title_update=update;
    Put(same_title_update,0x210,0x1000,8);
    Put(same_title_update,0x240,6,4); Put(same_title_update,0x244,7,4);
    Put(same_title_update,0x508,16,8);
    Save(root/"same-title.dnsp",Partition({{"base.nca",base},{"update.nca",same_title_update}}));
    options.base="same-title.dnsp";
    options.context=ContentContext(options.title_id,base_part,ContentPart(same_title_update.size(),same_title_update));
    ResolveRecordedSources(options); Check(options.update==options.base);
    options.context=ContentContext(options.title_id,base_part,{});
    ResolveRecordedSources(options); Check(options.update.empty());
    options.context.clear(); Reject([&]{ResolveRecordedSources(options);});
    options.context=ContentContext(options.title_id,base_part,update_part);
    Put(card,0x130,UINT64_MAX,8); Save(root/"invalid.dxci",card); options.base="invalid.dxci";
    Reject([&]{ResolveRecordedSources(options);});
    options.base="../base.dnsp"; Reject([&]{ResolveRecordedSources(options);});
    const auto disabled=ContentProvenance(0x1000,base_part,{},"1.0.0","9.9.9",true,false);
    const auto enabled=ContentProvenance(0x1000,base_part,update_part,"1.0.0","1.3.0",true,true);
    Check(disabled["context"].asString()!=enabled["context"].asString());
    Check(disabled["update_version"].asString().empty());
    SaveProvenance(root,disabled); SaveProvenance(root,enabled);
    Save(RecordingPath(root,disabled["context"].asString()),"recording");
    Save(RecordingPath(root,enabled["context"].asString()),"recording");
    auto versions=ListRecordedVersions(root,0x1000,"Game: English");
    Check(versions.entries.size()==2 && versions.unavailable==0);
    Check(ReadableProfileFilename("Game: English",enabled,0x1000)==
        "Game- English - Update 1.3.0 [0000000000001000].nxshader");
    // One folder per version, named after it.
    Check(versions.entries[0].short_label=="Base 1.0.0" && versions.entries[1].short_label=="Update 1.3.0");
    Check(versions.entries[1].directory.filename().string()=="Update 1.3.0 ("+enabled["context"].asString().substr(0,12)+")");
    Check(RecordingContext(versions.entries[1].recording)==enabled["context"].asString());
    Check(CombinedProfileFilename("Game",{&versions.entries[0],&versions.entries[1]},0x1000)==
        "Game - Base 1.0.0 + Update 1.3.0 [0000000000001000].nxshader");
    Check(VersionLess("Update 1.9.0","Update 1.10.0") && !VersionLess("Update 1.10.0","Update 1.9.0"));
    Check(ListRecordedVersions(root,0x2000,"Game").entries.empty());
    const auto saved=RecordedProvenance(root,disabled["context"].asString(),0x1000);
    Check(!saved["update_enabled"].asBool());
    Check(RecordedVersionLabel(saved)=="Base 1.0.0; update disabled");
    Check(RecordedVersionLabel(RecordedProvenance(root,enabled["context"].asString(),0x1000))=="Base 1.0.0; update 1.3.0 enabled");
    Check(RecordedVersionLabel(RecordedProvenance(root,ContentContext(0x1000,base_part,"uncaptured"),0x1000))=="Recorded version metadata unavailable");
    Reject([&]{RecordedProvenance(root,enabled["context"].asString(),0x2000);});
    auto tampered=enabled;tampered["update_program"]="different"; SaveProvenance(root,tampered);
    versions=ListRecordedVersions(root,0x1000,"Game");
    Check(versions.entries.size()==1 && versions.unavailable==1);
    Reject([&]{RecordedProvenance(root,enabled["context"].asString(),0x1000);});
    // A version known only from an import exports under the numbers the file gave.
    const auto foreign=ContentContext(0x1000,base_part,"imported update");
    Save(ImportedRecordingPath(VersionDirectory(root,foreign)),"imported");
    Check(ListRecordedVersions(root,0x1000,"Game").unavailable==2);
    Check(ImportedVersion(0x1000,foreign,"","").isNull() && ImportedVersion(0x1000,foreign,"1.0.0","1\n").isNull());
    SaveImportedVersion(root,ImportedVersion(0x1000,foreign,"1.0.0","1.1.0"));
    versions=ListRecordedVersions(root,0x1000,"Game");
    Check(versions.entries.size()==2 && versions.unavailable==1);
    Check(versions.entries[1].short_label=="Update 1.1.0" && versions.entries[1].context==foreign);
    Check(versions.entries[1].directory.filename().string()=="Update 1.1.0 ("+foreign.substr(0,12)+")");
    Check(RecordedVersionLabel(VersionProvenance(root,foreign,0x1000))=="Base 1.0.0; update 1.1.0 enabled");
    Reject([&]{VersionProvenance(root,foreign,0x2000);});
    // Recorded provenance describes a played version better; an import never replaces it.
    SaveImportedVersion(root,ImportedVersion(0x1000,disabled["context"].asString(),"2.0.0",""));
    Check(!std::filesystem::exists(ImportedVersionPath(FindVersionDirectory(root,disabled["context"].asString()))));
    Check(VersionProvenance(root,disabled["context"].asString(),0x1000)["base_version"].asString()=="1.0.0");
    Reject([&]{ContentProvenance(0x1000,base_part,update_part,"1.0.0","1.3.0",true,false);});
    Reject([&]{ContentProvenance(0x1000,base_part,update_part,"1.0.0","1.3.0",false,true);});
    Save(root/"published.nxshader","previous complete profile");
    Reject([&]{ReplaceCompletedExport(root/"missing.partial",root/"published.nxshader");});
    { std::ifstream file(root/"published.nxshader",std::ios::binary); Check(std::string((std::istreambuf_iterator<char>(file)),{})=="previous complete profile"); }
    Save(root/"complete.partial","new complete profile");
    ReplaceCompletedExport(root/"complete.partial",root/"published.nxshader");
    Check(!std::filesystem::exists(root/"complete.partial"));
    { std::ifstream file(root/"published.nxshader",std::ios::binary); Check(std::string((std::istreambuf_iterator<char>(file)),{})=="new complete profile"); }
    std::cout<<"PASS: recorded source selection, harvested locators, discovery index limits, cancellation and invalid inputs\n";
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
