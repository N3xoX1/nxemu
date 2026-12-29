// SPDX-License-Identifier: GPL-2.0-or-later
// The archives of single engines: what they hold is found, and damaged ones are left out with a
// reason, without a crash, a large allocation or the loss of the other files.
#include "module_common/log.h"
#include "program_fixture.h"
#include "video_settings.h"
#include "yuzu_video_core/shader_profile_archives.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_lzma.h"
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include <array>
#include <atomic>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <ooz_decode.h>
#include <random>
#include <stdexcept>
#include <thread>
#include <zstd.h>

using namespace VideoCommon::ShaderProfile;
using ProgramFixture::Lzma;
using ProgramFixture::Program;
using ProgramFixture::Put;
VideoSettings videoSettings{};
namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char *, unsigned, const char *, const char *, const fmt::format_args &) {}
}
void assert_fail_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer assertion"); }
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer unreachable"); }
namespace {
using GameFiles = std::vector<std::pair<std::string, std::string>>;

void Require(bool ok, const char * what) { if (!ok) throw std::runtime_error(what); }
std::string Number(uint64_t value, size_t size) {
    std::string bytes(size, '\0');
    Put(bytes, 0, value, size);
    return bytes;
}
std::string Big(uint64_t value, size_t size) {
    std::string bytes = Number(value, size);
    return {bytes.rbegin(), bytes.rend()};
}
// An LZ4 block with literals only.
std::string Lz4(const std::string & bytes) {
    std::string block(1, static_cast<char>(std::min<size_t>(bytes.size(), 15) << 4));
    if (bytes.size() >= 15) {
        size_t left = bytes.size() - 15;
        for (; left >= 255; left -= 255) block += '\xff';
        block += static_cast<char>(left);
    }
    return block + bytes;
}
LooseFiles Loose(const GameFiles & files) {
    LooseFiles result;
    for (const auto & [name, bytes] : files)
        result.romfs.push_back({name, bytes.size(), [bytes](uint64_t offset, uint64_t size) { return bytes.substr(static_cast<size_t>(offset), static_cast<size_t>(size)); }});
    return result;
}
HarvestReport Search(const GameFiles & files) { return HarvestPrograms(Loose(files)); }
bool Holds(const HarvestReport & report, const std::string & shader) {
    for (const auto & [key, program] : report.programs) if (shader.find(program.code) != std::string::npos) return true;
    return false;
}
std::string KeyOf(const HarvestReport & report, const std::string & shader) {
    for (const auto & [key, program] : report.programs) if (shader.find(program.code) != std::string::npos) return key;
    throw std::runtime_error("shader not found");
}
// Changes a few bytes of each file many times: every search must end by itself.
void CheckDamaged(const GameFiles & files, size_t runs) {
    std::mt19937 random(7);
    for (size_t run = 0; run < runs; ++run) {
        GameFiles damaged = files;
        std::string & bytes = damaged[random() % damaged.size()].second;
        if (run % 8 == 0) bytes.resize(random() % bytes.size());
        else for (size_t n = 1 + random() % 4; n--;) bytes[random() % bytes.size()] = static_cast<char>(run % 3 ? random() : 0xff);
        Search(damaged);
    }
}

const std::string VertexA = Program(true, 0b0001, 0x1000), VertexB = Program(true, 0b0011, 0x2000), FragmentA = Program(false, 0b0001, 0x3000), FragmentB = Program(false, 0b0011, 0x4000);

// Checks the shaders of a library whose materials are {A of each} and {B of each}, stored so that
// their order suggests other pairs.
void CheckMaterials(const HarvestReport & report) {
    Require(report.programs.size() == 4 && report.errors.empty(), "library shaders");
    using Partners = std::map<std::string, size_t>;
    Require(report.neighbours.size() == 2, "library pairs");
    Require(report.neighbours.at(KeyOf(report, FragmentA)) == Partners{{KeyOf(report, VertexA), 0}}, "first material");
    Require(report.neighbours.at(KeyOf(report, FragmentB)) == Partners{{KeyOf(report, VertexB), 0}}, "second material");
}

GameFiles IoStore() {
    // Two groups: {vertex A, fragment B} compressed, {vertex B, fragment A} as they are.
    const std::string first = VertexA + FragmentB, second = VertexB + FragmentA;
    const auto chunk_id = [](uint64_t id, int type) { return Number(id, 11) + static_cast<char>(type); };
    const auto entry = [](uint64_t frequency, uint64_t group, uint64_t offset) { return Number(frequency | group << 4 | offset << 34, 8); };
    const std::string packed = Lz4(first).append(4, '\0').substr(0, Lz4(first).size());
    std::string library = Number(1, 4);
    library += Number(2, 4) + std::string(40, 'm');
    library += Number(4, 4) + std::string(80, 's');
    library += Number(2, 4) + chunk_id(1, 9) + chunk_id(2, 9);
    library += Number(2, 4) + Number(0, 4) + Number(2, 4) + Number(2, 4) + Number(2, 4);        // materials
    library += Number(4, 4) + entry(0, 0, 0) + entry(3, 0, VertexA.size()) + entry(0, 1, 0) + entry(3, 1, VertexB.size());
    library += Number(2, 4);
    // The compressed group must look smaller than what it decodes to: pad what it decodes to.
    const std::string padded = first + std::string(4096, '\0');
    std::string block = Lz4(first + '\0');
    block += Number(1, 2);                       // a match one byte back, 4095 long
    block[0] |= 15;
    for (size_t left = 4095 - 5 - 4 - 15; ; left -= 255) { block += static_cast<char>(std::min<size_t>(left, 255)); if (left < 255) break; }
    block += std::string("\x50") + std::string(5, '\0');
    library += Number(4, 4) + Number(2, 4) + Number(padded.size(), 4) + Number(block.size(), 4);
    library += Number(6, 4) + Number(2, 4) + Number(second.size(), 4) + Number(second.size(), 4);
    library += Number(8, 4);
    for (const uint64_t index : {0, 3, 2, 1, 0, 1, 2, 3}) library += Number(index, 4); // materials, then groups

    // Chunks in blocks of 1 KB, the first block of the library stored in its own place.
    constexpr size_t BlockSize = 1024;
    std::string ucas, ids, ranges, blocks;
    size_t block_count{};
    const auto add = [&](const std::string & id, const std::string & bytes) {
        ids += id;
        ranges += Big(block_count * BlockSize, 5) + Big(bytes.size(), 5);
        for (size_t at = 0; at < bytes.size(); at += BlockSize, ++block_count) {
            const std::string part = bytes.substr(at, BlockSize), stored = block_count % 2 ? Lz4(part) : part;
            ucas.resize((ucas.size() + 15) & ~size_t{15});
            blocks += Number(ucas.size(), 5) + Number(stored.size(), 3) + Number(part.size(), 3) + static_cast<char>(block_count % 2);
            ucas += stored;
        }
    };
    add(chunk_id(7, 8), library);
    add(chunk_id(1, 9), block);
    add(chunk_id(2, 9), second);
    std::string toc(144, '\0');
    toc.replace(0, 16, "-==--==--==--==-");
    toc[16] = 5;
    Put(toc, 20, 144, 4); Put(toc, 24, 3, 4); Put(toc, 28, block_count, 4); Put(toc, 32, 12, 4);
    Put(toc, 36, 1, 4); Put(toc, 40, 32, 4); Put(toc, 44, BlockSize, 4); Put(toc, 52, 1, 4);
    std::string method(32, '\0');
    method.replace(0, 3, "LZ4");
    toc += ids + ranges + blocks + method;
    return {{"/Paks/game.utoc", toc}, {"/Paks/game.ucas", ucas}};
}
void CheckIoStore() {
    const GameFiles files = IoStore();
    CheckMaterials(Search(files));
    // Counts no file of that size can hold: refused before anything is reserved for them.
    for (const size_t at : {24, 28, 36, 40, 44, 52, 84, 96}) {
        GameFiles damaged = files;
        Put(damaged[0].second, at, 0xfffffff0, 4);
        damaged.emplace_back("/other.bin", VertexA);
        const HarvestReport report = Search(damaged);
        Require(!report.errors.empty() && Holds(report, VertexA), "damaged .utoc counts");
    }
    GameFiles encrypted = files;
    encrypted[0].second[80] = 2;
    const HarvestReport report = Search(encrypted);
    Require(report.programs.empty() && report.errors.size() == 1 && report.errors[0].find("encrypted") != std::string::npos, "encrypted .utoc");
    CheckDamaged(files, 150);
}

// A .ushaderbytecode file, one of its shaders compressed.
std::string ShaderArchive() {
    std::string code, entries;
    for (const auto & [shader, compressed] : {std::pair(VertexA, false), std::pair(FragmentB, true), std::pair(VertexB, false), std::pair(FragmentA, false)}) {
        const std::string stored = compressed ? Lz4(shader) : shader;
        entries += Number(code.size(), 8) + Number(stored.size(), 4) + Number(shader.size(), 4) + '\0';
        code += stored;
    }
    std::string archive = Number(2, 4);
    archive += Number(2, 4) + std::string(40, 'm') + Number(4, 4) + std::string(80, 's');
    archive += Number(2, 4) + Number(0, 4) + Number(2, 4) + Number(0, 8) + Number(2, 4) + Number(2, 4) + Number(0, 8);
    archive += Number(4, 4) + entries + Number(0, 4);
    archive += Number(4, 4);
    for (const uint64_t index : {0, 3, 2, 1}) archive += Number(index, 4);
    return archive + code;
}

GameFiles Pak() {
    const auto text = [](const std::string & value) { return Number(value.size() + 1, 4) + value + '\0'; };
    std::string pak = "pak data", encoded;
    const auto add = [&](const std::string & bytes, bool compressed) {
        const size_t at = encoded.size();
        const std::string stored = compressed ? Lz4(bytes) : bytes;
        // 32-bit offset, size and stored size; one block of the file's own size.
        encoded += Number(0xe0000000u | (compressed ? 1u << 23 | 1u << 6 : 0u) | 0x3f, 4) + Number(bytes.size(), 4) + Number(pak.size(), 4) + Number(bytes.size(), 4);
        if (compressed) encoded += Number(stored.size(), 4);
        pak += std::string(53 + (compressed ? 20 : 0), 'h') + stored;
        return at;
    };
    std::string folders = Number(1, 4) + text("Game/Content/") + Number(2, 4);
    const size_t first = add(ShaderArchive(), true);
    folders += text("ShaderArchive-Game.ushaderbytecode") + Number(first, 4);
    folders += text("sound.bank") + Number(add("noise", false), 4);
    const size_t folders_at = pak.size();
    pak += folders;
    const size_t index_at = pak.size();
    pak += text("../../../") + Number(2, 4) + Number(0, 8) + Number(0, 4) + Number(1, 4) + Number(folders_at, 8) + Number(folders.size(), 8) + std::string(20, '\0') + Number(encoded.size(), 4) + encoded + Number(0, 4);
    const size_t index_size = pak.size() - index_at;
    std::string footer(221, '\0');
    Put(footer, 17, 0x5A6F12E1, 4); Put(footer, 21, 11, 4); Put(footer, 25, index_at, 8); Put(footer, 33, index_size, 8);
    footer.replace(61, 3, "LZ4");
    return {{"/Paks/game.pak", pak + footer}};
}
void CheckPak() {
    CheckMaterials(Search(Pak()));
    CheckDamaged(Pak(), 150);
}

// A pak that encrypts the list of its files: its archives are found by the entries before each file.
GameFiles PakWithoutIndex(const std::string & archive) {
    std::string pak;
    const auto add = [&](const std::string & stored, uint32_t blocks, bool encrypted, size_t alignment) {
        pak.resize((pak.size() + alignment - 1) / alignment * alignment, '\0');
        const size_t header = 53 + (blocks ? 4 + 16 * blocks : 0);
        std::string entry = Number(0, 8) + Number(stored.size(), 8) + Number(stored.size(), 8) + Number(blocks ? 1 : 0, 4) + std::string(20, 'h');
        if (blocks) entry += Number(blocks, 4);
        for (uint32_t i = 0; i < blocks; ++i) entry += Number(header, 8) + Number(header + stored.size(), 8);
        pak += entry + static_cast<char>(encrypted) + Number(blocks ? 65536 : 0, 4) + stored;
        if (encrypted) pak.resize(pak.size() + (16 - stored.size() % 16) % 16, 'e');
    };
    add("a sound", 0, false, 16);
    add("compressed", 2, false, 16);
    add(archive, 0, true, 16); // encrypted: not opened
    add("", 0, false, 16);
    pak.append(100, '\0');
    add("after a gap", 0, false, 16);
    add("right after", 0, false, 1);
    add(archive, 0, false, 16);
    const size_t index_at = pak.size();
    pak.append(200, 'e');
    std::string footer(221, '\0');
    footer[16] = 1;
    Put(footer, 17, 0x5A6F12E1, 4); Put(footer, 21, 11, 4); Put(footer, 25, index_at, 8); Put(footer, 33, 200, 8);
    return {{"/Paks/game.pak", pak + footer}};
}
void CheckPakWithoutIndex() {
    const GameFiles files = PakWithoutIndex(ShaderArchive());
    CheckMaterials(Search(files));
    CheckDamaged(files, 400);
    // Without an archive, or with bytes that are no entry, it is searched as any other file.
    GameFiles other = PakWithoutIndex(std::string(3, '\0') + VertexA); // at a multiple of 4
    HarvestReport report = Search(other);
    Require(report.errors.empty() && Holds(report, VertexA), "pak without an archive");
    other[0].second[53 + 7 + 4] = 'x';
    report = Search(other);
    Require(report.errors.size() == 1 && Holds(report, VertexA), "pak with bytes between its files");
}

void CheckVzip() {
    std::string shader(Harvest::ViperMagic);
    for (size_t i = 0; shader.size() < 100000; ++i) shader += Number(i * 0x9e3779b97f4a7c15ull, 8);
    // Two chunks; the second one starts with a match that reaches back into the first.
    const std::string first = shader.substr(0, 0x10000);
    std::string repeated = shader.substr(0, 0x10000) + shader.substr(0x10000 - 1000, 1000) + shader.substr(0x10000);
    std::string second = std::string(1, '\x0f') + Number(1000, 2);
    for (size_t left = 1000 - 19;; left -= 255) { second += static_cast<char>(std::min<size_t>(left, 255)); if (left < 255) break; }
    second += Lz4(shader.substr(0x10000));
    std::string packed;
    for (const std::string & chunk : {first, second}) packed += Number(chunk.size(), 4) + chunk;

    std::string zip = "VZIP", directory;
    const auto add = [&](const std::string & stored, size_t size, bool wide) {
        std::string local(30, '\0'), central(46, '\0');
        local.replace(0, 4, "PK\3\4"); Put(local, 26, 2, 2);
        central.replace(0, 4, "PK\1\2"); Put(central, 28, 2, 2);
        Put(central, 20, wide ? 0xffffffff : stored.size(), 4); Put(central, 24, wide ? 0xffffffff : size, 4); Put(central, 42, wide ? 0xffffffff : zip.size(), 4);
        std::string extra;
        if (wide) extra = Number(1, 2) + Number(24, 2) + Number(size, 8) + Number(stored.size(), 8) + Number(zip.size(), 8);
        Put(central, 30, extra.size(), 2);
        zip += local + "ab" + stored;
        directory += central + "ab" + extra;
    };
    add(packed, repeated.size(), false);
    add(shader, shader.size(), true);
    add(std::string(500, 'x'), 500, false); // no shader
    std::string tail(22, '\0');
    tail.replace(0, 4, "PK\5\6"); Put(tail, 10, 3, 2); Put(tail, 12, directory.size(), 4); Put(tail, 16, zip.size(), 4);
    zip += directory + tail;

    const auto scan = [](const std::string & file, std::vector<std::string> & found) {
        std::mutex mutex;
        SearchOutput out;
        size_t errors{};
        out.bytes = [&](std::string_view bytes, const std::string &) { const std::scoped_lock lock{mutex}; found.emplace_back(bytes); };
        out.read = out.decoded = [](uint64_t) {};
        out.error = [&](const std::string &) { const std::scoped_lock lock{mutex}; ++errors; };
        ScanVzip(file.size(), [&](uint64_t offset, uint64_t size) {
            if (offset > file.size() || size > file.size() - offset) throw std::runtime_error("read past the end");
            return file.substr(static_cast<size_t>(offset), static_cast<size_t>(size));
        }, "data.zip", out);
        return errors;
    };
    std::vector<std::string> found;
    Require(scan(zip, found) == 0 && found.size() == 2, "VZIP members");
    std::ranges::sort(found, {}, &std::string::size);
    Require(found[0] == shader && found[1] == repeated, "VZIP bytes");
    std::string truncated = zip;
    Put(truncated, truncated.size() - 6, zip.size(), 4);
    found.clear();
    Require(scan(truncated, found) == 1 && found.empty(), "VZIP directory out of range");
    std::mt19937 random(3);
    for (int run = 0; run < 300; ++run) {
        std::string damaged = zip;
        for (int n = 0; n < 3; ++n) damaged[damaged.size() - 1 - random() % (run % 2 ? 300 : damaged.size() - 1)] = static_cast<char>(random());
        scan(damaged, found);
        found.clear();
    }
}

void CheckPacx() {
    // The root names a shader type and lists one block, both in chunks: one as it is, one LZ4.
    const auto chunked = [](const std::string & bytes, std::string & table) {
        const std::string head = bytes.substr(0, 40), rest = bytes.substr(40), packed = Lz4(rest);
        table = Number(head.size(), 4) + Number(head.size(), 4) + Number(packed.size(), 4) + Number(rest.size(), 4);
        return head + packed;
    };
    const std::string block = VertexA + FragmentA;
    std::string block_table;
    const std::string stored_block = chunked(block, block_table);
    std::string root(0x30, '\0');
    root.replace(0, 8, "PACx402L");
    Put(root, 0x14, 0x30, 4);
    root += Number(1, 8) + Number(0x40, 8);                                   // block count and list
    root += std::string(8, '\0') + Number(stored_block.size(), 4) + Number(block.size(), 4) + Number(0x38 + 64, 4) + Number(2, 4) + Number(0x60, 8);
    root += block_table + "ShaderProgram";
    std::string root_table;
    const std::string stored_root = chunked(root, root_table);
    std::string file(0x30, '\0');
    file.replace(0, 9, "PACx403L\1");
    file[8] = '\0';
    Put(file, 0x10, 0x38 + 64 + stored_block.size(), 4); Put(file, 0x14, stored_root.size(), 4); Put(file, 0x18, root.size(), 4); Put(file, 0x24, 4 + 16, 4);
    file += Number(2, 4) + root_table;
    file.resize(0x38 + 64);
    file += stored_block + stored_root;
    const HarvestReport report = Search({{"/w01.pac", file}});
    Require(report.errors.empty() && report.programs.size() == 2, "PACx programs");
    CheckDamaged({{"/w01.pac", file}}, 150);
}

// RE Engine paks: an entry past the end loses that entry only.
void CheckRePak() {
    std::string pak(16, '\0');
    pak.replace(0, 4, "KPKA"); pak[4] = 4; Put(pak, 8, 2, 4);
    for (const uint64_t offset : {uint64_t{1} << 40, uint64_t{16 + 2 * Harvest::PakEntrySize}}) {
        std::string entry(Harvest::PakEntrySize, '\0');
        Put(entry, 0, offset & 0xffff, 4); Put(entry, 8, offset, 8); Put(entry, 16, 64, 8); Put(entry, 24, 64, 8);
        pak += entry;
    }
    pak += std::string(64, 'x');
    const HarvestReport report = Search({{"/re_chunk_000.pak", pak}, {"/other.bin", VertexA}});
    Require(Holds(report, VertexA) && report.errors.size() == 1 && report.errors[0].find("1 pak entries past the end") != std::string::npos, "RE pak with a bad entry");
}

// Stored blocks decode, and any bytes at all are refused or decoded without harm.
void CheckOodle() {
    std::string text;
    for (size_t i = 0; text.size() < 5000; ++i) text += Number(i * 0x9e3779b9, 4);
    const std::string stream = "\xcc\x06" + text;
    const auto decode = [](const std::string & bytes, size_t size, std::string & out) {
        out.assign(size, '\0');
        return Ooz::Decompress(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), reinterpret_cast<uint8_t *>(out.data()), size);
    };
    std::string out;
    Require(decode(stream, text.size(), out) && out == text, "Oodle stored block");
    Require(!decode(stream.substr(0, 3000), text.size(), out) && !decode("", 10, out), "truncated Oodle");
    std::mt19937 random(11);
    for (int run = 0; run < 4000; ++run) {
        std::string bytes(2 + random() % 600, '\0');
        for (char & c : bytes) c = static_cast<char>(random());
        bytes[0] = '\x8c';
        bytes[1] = run % 2 ? '\x06' : '\x0a';
        if (run % 4 < 2 && bytes.size() > 8) Put(bytes, 2, (bytes.size() - 6) << 8 & 0xffffff, 3); // a plausible size
        decode(bytes, 1 + random() % 70000, out);
    }
}

void CheckLzma() {
    // Matches near and far, repeated ones and long runs, by the reference encoder with two sets of properties.
    std::string text;
    uint32_t x = 1;
    for (int i = 0; i < 60; ++i) {
        x = x * 1103515245 + 12345;
        if (x >> 16 & 1) text += std::array{"shader ", "program ", "vertex ", "fragment "}[x >> 17 & 3];
        else text += std::string(1 + (x >> 26), static_cast<char>(x >> 18));
    }
    text += text.substr(0, 300) + std::string(300, '\0');
    const std::string streams[]{
        std::string(
            "\x5d\x00\x00\x01\x00\x00\x38\xed\x8f\xfb\x89\xba\x65\xd2\xe1\xfe\x29\xc8\xc1\x8f\x49\x82\x7c\x2f\x28\xc6\xf1\xe2\x07\xd2\x1b\x5a\x23\x79\x78\x74\x54\xbe\xce\x7f"
            "\xd0\xb5\x67\x11\x84\x95\xc1\x7b\x4d\xe6\x49\x44\xed\x8d\x5f\x94\xb1\x26\x34\xfc\x22\xf8\xdf\x10\x4f\x2b\x16\x89\x06\x1f\x37\xb3\x1d\x9c\xae\xfc\x2d\x34\xa5\xcf"
            "\xc7\x0d\x22\xc0\x12\xa5\x15\xed\xad\xb2\x3b\x8c\x89\x8e\xbc\xa1\x3a\x16\xcb\x3f\x1a\x94\xd5\x41\xaf\x0e\xc6\xd9\x8c\x60\x9c\x2b\x0b\x57\x12\x2f\x9a\xb1\x79\x1a"
            "\x33\x94\xbc\x24\x12\x8b\x87\x6e\x14\x8b\x9e\x99\x9a\x88\xd3\xe7\xa0\xe2\x03\xe1\x32\x5a\x3e\x77\x1f\x9a\x94\x82\x32\x0c\x1c\x99\xd9\x86\x0f\x79\xe4\x86\xe1\xd2"
            "\x63\xde\x20\xff\xfa\xf2\x72\xe3", 168),
        std::string(
            "\x12\x00\x00\x01\x00\x00\x38\xee\x23\x5b\xad\x6d\x70\x9b\x66\x36\x1b\x47\x60\xa1\xa2\x18\x82\x73\x99\x5f\x12\x31\x20\xa1\x82\x7f\x0b\xe6\xab\xe5\xf1\x0a\x32\x15"
            "\x1e\xe4\x3c\x98\xe1\xed\x87\x93\x19\x02\x5d\x12\x5e\x81\x41\x5a\x77\x88\x0a\x23\x28\x70\xaf\x1d\x2c\xcf\x49\x5e\x05\x97\xb0\xc2\x84\x9a\xe6\x53\x60\x36\x14\x07"
            "\xfa\x79\xae\x2f\x32\xb8\x80\x50\x6a\xa8\xfd\x11\x71\xef\xfb\x20\xe7\xc2\x34\xe6\xdc\x1a\xc9\xbf\x87\xa5\x8a\x83\x76\xcd\x78\x6e\xd8\x39\xab\x83\x6e\x45\x19\x19"
            "\x76\x3b\xad\xa8\x94\x66\xa6\x06\x84\x4c\x33\x4a\xd5\x08\xa2\x68\x7d\x1f\x56\x4a\x7e\xbe\xbf\xde\xbe\xfa\xa6\x78\xb6\x93\x4f\x16\x71\xbd\xb2\x2f\xa8\x3c\xd2\x20"
            "\x3f\xdc\xa3\xff\xfe\x2a\x7e\x94", 168)};
    for (const std::string & stream : streams) {
        Require(DecodeLzma(stream, text.size()) == text && DecodeLzma(stream, 1000) == text.substr(0, 1000), "LZMA");
        for (const size_t size : {size_t{0}, size_t{4}, size_t{8}, stream.size() / 2}) {
            bool refused = false;
            try { DecodeLzma(stream.substr(0, size), text.size()); } catch (const std::runtime_error &) { refused = true; }
            Require(refused, "truncated LZMA");
        }
    }
    Require(DecodeLzma(Lzma(VertexA), VertexA.size()) == VertexA, "LZMA literals");
    std::mt19937 random(13);
    for (int run = 0; run < 3000; ++run) {
        std::string damaged = streams[run % 2];
        for (int n = 0; n < 3; ++n) damaged[random() % damaged.size()] = static_cast<char>(random());
        try { DecodeLzma(damaged, random() % 5000); } catch (const std::runtime_error &) {}
    }
}

// A game's named archive: the shaders in it are found, and nothing else is opened.
void CheckNamed(const GameFiles & files, size_t programs, const char * what) {
    const HarvestReport report = Search(files);
    Require(report.programs.size() == programs && report.errors.empty() && Holds(report, VertexA) && Holds(report, FragmentA) && !Holds(report, VertexB), what);
    CheckDamaged(files, 150);
}

GameFiles Pkz() {
    const std::string names = std::string("OodleKraken\0None\0vs_a.shader.dat\0ps_a.shader.dat\0sound.bin\0bad_shader.dat\0", 74);
    const auto name = [&](const char * text) { return Number(names.find(text), 4); };
    std::string entries, data;
    const auto add = [&](const char * file, const std::string & bytes, bool oodle, size_t size) {
        const std::string stored = oodle ? "\xcc\x06" + bytes : bytes;
        entries += name(file) + name(oodle ? "Oodle" : "None") + Number(size, 8) + Number(32 + 4 * 32 + names.size() + data.size(), 8) + Number(stored.size(), 8);
        data += stored;
    };
    add("vs_a", VertexA, true, VertexA.size());
    add("ps_a", FragmentA + FragmentB, false, FragmentA.size() + FragmentB.size());
    add("sound", VertexB, false, VertexB.size());
    add("bad_", "none", false, 4);
    return {{"/root.pkz", "pkzl" + Number(0x20000, 4) + Number(32 + entries.size() + names.size() + data.size(), 8) + Number(4, 4) + Number(32, 4) + Number(names.size(), 4) + Number(4096, 4) + entries + names + data}};
}
void CheckPkz() {
    CheckNamed(Pkz(), 3, "pkz");
    // vs_a and ps_a are one file cut in two.
    const HarvestReport report = Search(Pkz());
    const std::vector<MatchedSet> sets = MatchedSets(report);
    Require(sets.size() == 1 && sets[0].programs == std::vector{KeyOf(report, VertexA), KeyOf(report, FragmentA)} && !sets[0].unlikely, "pkz pair");
    GameFiles damaged = Pkz();
    Put(damaged[0].second, 32 + 24, 3, 8); // the first file ends early
    const HarvestReport partial = Search(damaged);
    Require(partial.errors.size() == 1 && Holds(partial, FragmentA), "pkz with a bad file");
}

GameFiles Iga() {
    constexpr size_t Sector = 0x800, Block = 0x8000;
    // A compressed block, then one as it is; the other files are not in blocks.
    const std::string first = VertexA + std::string(Block - VertexA.size(), 'x'), second = FragmentA;
    const std::string packed = Lzma(first), block = Number(packed.size() - 5, 4) + packed;
    std::string data = block;
    data.resize((data.size() + Sector - 1) / Sector * Sector);
    const size_t second_at = data.size() / Sector;
    data += second;
    data.resize((data.size() + Sector - 1) / Sector * Sector);
    const size_t sound_at = data.size();
    data += VertexB;
    const size_t start = 56 + 2 * 20 + 2;
    std::string table = Number(1, 4) + Number(2, 4);
    table += Number(start, 4) + Number(0, 4) + Number(first.size() + second.size(), 4) + Number(2u << 28, 4);
    table += Number(start + sound_at, 4) + Number(1 << 8, 4) + Number(VertexB.size(), 4) + Number(0xffffffff, 4);
    table += static_cast<char>(0x80);
    table += static_cast<char>(second_at);
    const std::string names = Number(8, 4) + Number(22, 4) + std::string("shaders/a.igz\0sound\0", 20);
    std::string header = std::string("IGA\x1a", 4) + Number(13, 4) + Number(table.size(), 4) + Number(2, 4) + Number(Sector, 4) + Number(0, 8) + Number(0, 4) + Number(0, 4) + Number(2, 4);
    header += Number(start + data.size(), 8) + Number(names.size(), 4) + Number(1, 4);
    return {{"/archives/shaders.pak", header + table + data + names}};
}

GameFiles Trinity() {
    // FlatBuffers: a layout, the table that points back to it, then what its fields point to.
    const auto table = [](const std::vector<std::string> & fields) {
        std::string layout = Number(4 + 2 * fields.size(), 2) + Number(4 + 4 * fields.size(), 2), body, after;
        for (size_t i = 0; i < fields.size(); ++i) {
            layout += Number(fields[i].empty() ? 0 : 4 + 4 * i, 2);
            body += Number(fields[i].empty() ? 0 : 4 * (fields.size() - i) + after.size(), 4);
            after += fields[i];
        }
        return std::pair(layout, Number(layout.size(), 4) + body + after);
    };
    const auto root = [&](const std::vector<std::string> & fields) {
        const auto [layout, body] = table(fields);
        return Number(4 + layout.size(), 4) + layout + body;
    };
    const auto file = [](uint8_t method, uint64_t size, const std::string & stored) {
        // Fields 1, 3 and 4: how it is stored, its size, its bytes.
        std::string layout = Number(14, 2) + Number(20, 2) + Number(0, 2) + Number(4, 2) + Number(0, 2) + Number(8, 2) + Number(16, 2);
        return std::pair(layout, Number(layout.size(), 4) + Number(method, 4) + Number(size, 8) + Number(4, 4) + Number(stored.size(), 4) + stored);
    };
    const auto pack = [&](const std::vector<std::pair<std::string, std::string>> & files) {
        std::string list = Number(files.size(), 4), after;
        for (size_t i = 0; i < files.size(); ++i) {
            list += Number(4 * (files.size() - i) + after.size() + files[i].first.size(), 4);
            after += files[i].first + files[i].second;
        }
        return root({Number(files.size(), 4) + std::string(8 * files.size(), 'h'), list + after});
    };
    const auto hash = [](const std::string & name) {
        uint64_t value = 0xcbf29ce484222645;
        for (const char c : name) value = (value ^ static_cast<uint8_t>(c)) * 0x100000001b3;
        return value;
    };
    const std::vector<std::pair<std::string, std::string>> packs{
        {"arc/sound.trpak", pack({file(0xff, VertexB.size(), VertexB)})},
        {"arc/shaderNX.trpak", pack({file(3, VertexA.size(), "\xcc\x06" + VertexA), file(0xff, FragmentA.size(), FragmentA)})}};
    std::string data = std::string("ONEPACK\0", 8) + Number(0, 8), hashes = Number(packs.size(), 4), offsets = hashes, list = hashes, texts;
    for (size_t i = 0; i < packs.size(); ++i) {
        const auto & [name, bytes] = packs[i];
        hashes += Number(hash(name), 8);
        offsets += Number(data.size(), 8);
        data += bytes;
        list += Number(4 * (packs.size() - i) + texts.size(), 4);
        texts += Number(name.size(), 4) + name + '\0';
    }
    Put(data, 8, data.size(), 8);
    return {{"/arc/data.trpfs", data + root({hashes, offsets})}, {"/arc/data.trpfd", root({"", list + texts})}};
}
void CheckTrinity() {
    CheckNamed(Trinity(), 2, "Trinity");
    // Without its names it is searched as any file: what is not compressed is found.
    GameFiles unnamed = Trinity();
    unnamed.pop_back();
    const HarvestReport report = Search(unnamed);
    Require(report.errors.size() == 1 && Holds(report, FragmentA), "Trinity without names");
}

// A resource file of id Tech 7: a pair of programs under each name.
GameFiles Idcl() {
    const std::vector<std::string> texts{"image", "art/a.tga", "renderProgResource", "water", "bad"};
    struct Entry { size_t type, name; std::string stored; size_t size; int method; };
    const std::string pair = VertexA + FragmentA;
    const std::vector<Entry> list{{0, 1, VertexB, VertexB.size(), 0}, {2, 3, "\xcc\x06" + pair, pair.size(), 2}, {2, 3, FragmentB, FragmentB.size(), 0}, {2, 3, "", FragmentB.size(), 2}}; // the last one has no bytes here
    std::string entries, names = Number(texts.size(), 8), chars, indices, data;
    for (const std::string & text : texts) { names += Number(chars.size(), 8); chars += text + '\0'; }
    const size_t names_at = 0x7c + list.size() * 0x90, indices_at = names_at + names.size() + chars.size(), data_at = indices_at + 4 + list.size() * 16;
    for (const Entry & entry : list) {
        std::string bytes(0x90, '\0');
        Put(bytes, 0x20, indices.size() / 8, 8); Put(bytes, 0x38, data_at + data.size(), 8); Put(bytes, 0x40, entry.stored.size(), 8); Put(bytes, 0x48, entry.size, 8); Put(bytes, 0x70, entry.method, 1);
        entries += bytes;
        indices += Number(entry.type, 8) + Number(entry.name, 8);
        data += entry.stored;
    }
    std::string header = "IDCL" + std::string(0x78, '\0');
    Put(header, 4, 12, 4); Put(header, 0x20, list.size(), 4); Put(header, 0x28, 1, 4); Put(header, 0x2c, indices.size() / 8, 4); Put(header, 0x40, names_at, 8); Put(header, 0x60, indices_at, 8);
    return {{"/base/gameresources.resources", header + entries + names + chars + Number(0, 4) + indices + data}};
}
void CheckIdcl() {
    CheckNamed(Idcl(), 3, "IDCL");
    const HarvestReport report = Search(Idcl());
    const std::vector<MatchedSet> sets = MatchedSets(report);
    Require(!sets.empty() && sets[0].programs == std::vector{KeyOf(report, VertexA), KeyOf(report, FragmentA)} && !sets[0].unlikely, "IDCL pair");
    GameFiles damaged = Idcl();
    Put(damaged[0].second, 0x7c + 0x90 + 0x70, 9, 1);
    const HarvestReport partial = Search(damaged);
    Require(partial.errors.size() == 1 && Holds(partial, FragmentB) && !Holds(partial, VertexA), "IDCL with an unknown compression");
}

// PlatinumGames' DAT: bytes under names.
std::string Dat(const std::vector<std::pair<std::string, std::string>> & files) {
    constexpr size_t NameSize = 24;
    const size_t count = files.size(), names_at = 32 + count * 4, sizes_at = names_at + 4 + count * NameSize;
    std::string offsets, names = Number(NameSize, 4), sizes, data;
    for (const auto & [name, bytes] : files) {
        offsets += Number(sizes_at + count * 4 + data.size(), 4);
        names += name + std::string(NameSize - name.size(), '\0');
        sizes += Number(bytes.size(), 4);
        data += bytes;
    }
    return std::string("DAT\0", 4) + Number(count, 4) + Number(32, 4) + Number(0, 4) + Number(names_at, 4) + Number(sizes_at, 4) + Number(0, 8) + offsets + names + sizes + data;
}
// CRI's compression, with the matches at small distances.
std::string Crilayla(const std::string & bytes) {
    std::vector<bool> bits;
    const auto put = [&](size_t value, int count) { while (count--) bits.push_back((value >> count) & 1); };
    for (size_t left = bytes.size(); left > 0x100;) {
        size_t best = 0, from = 0;
        for (size_t distance = 3; distance < 40 && distance <= bytes.size() - left; ++distance) {
            size_t length = 0;
            while (left - length > 0x100 && bytes[left - 1 - length] == bytes[left - 1 - length + distance]) ++length;
            if (length > best) { best = length; from = distance; }
        }
        if (best < 3) { put(0, 1); put(static_cast<uint8_t>(bytes[--left]), 8); continue; }
        put(1, 1); put(from - 3, 13);
        left -= best;
        size_t rest = best - 3;
        for (int part = 0;; ++part) {
            const int width = std::array{2, 3, 5, 8}[std::min(part, 3)];
            const size_t value = std::min<size_t>(rest, (size_t{1} << width) - 1);
            put(value, width);
            rest -= value;
            if (value != (size_t{1} << width) - 1) break;
        }
    }
    bits.resize((bits.size() + 7) / 8 * 8);
    std::string packed(bits.size() / 8, '\0');
    for (size_t i = 0; i < bits.size(); ++i) if (bits[i]) packed[packed.size() - 1 - i / 8] |= static_cast<char>(0x80 >> i % 8);
    return "CRILAYLA" + Number(bytes.size() - 0x100, 4) + Number(packed.size(), 4) + packed + bytes.substr(0, 0x100);
}
GameFiles Cpk() {
    const auto big = [](uint64_t value, size_t size) { std::string bytes = Number(value, size); std::ranges::reverse(bytes); return bytes; };
    struct Column { std::string name; int type; std::vector<uint64_t> values; std::vector<std::string> texts; };
    const auto chunk = [&](const char * magic, const std::vector<Column> & columns, size_t rows) {
        constexpr int Widths[]{1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 4, 8};
        std::string fields, texts(1, '\0'), cells;
        size_t row_size = 0;
        const auto text = [&](const std::string & value) { const size_t at = texts.size(); texts += value + '\0'; return big(at, 4); };
        for (const Column & column : columns) {
            const bool constant = column.values.size() == 1 && rows != 1;
            fields += static_cast<char>((constant ? 0x30 : 0x50) | column.type) + text(column.name);
            if (constant) fields += big(column.values[0], Widths[column.type]);
            else row_size += Widths[column.type];
        }
        fields += static_cast<char>(0x10 | 4) + text("Unused");
        for (size_t row = 0; row < rows; ++row)
            for (const Column & column : columns) {
                if (column.type == 10) cells += text(column.texts[row]);
                else if (column.values.size() != 1 || rows == 1) cells += big(column.values[row], Widths[column.type]);
            }
        const std::string body = big(1, 2) + big(24 + fields.size(), 2) + big(24 + fields.size() + cells.size(), 4) + big(0, 4) + big(0, 4) + big(columns.size() + 1, 2) + big(row_size, 2) + big(rows, 4) + fields + cells + texts;
        return magic + Number(0xff, 4) + Number(body.size() + 8, 8) + "@UTF" + big(body.size(), 4) + body;
    };
    const std::string shaders = Dat({{"water.pso", FragmentA}, {"water.vso", VertexA}, {"vs_all.vso", VertexA + std::string(3000, '\0') + std::string(700, 'x')}});
    const std::string packed = Crilayla(shaders);
    std::string file = chunk("CPK ", {{"TocOffset", 6, {0x800}, {}}, {"ContentOffset", 6, {0x1000}, {}}}, 1);
    file.resize(0x800);
    const std::vector<std::string> stored{packed, VertexB, FragmentB};
    std::vector<uint64_t> offsets, sizes, decoded{shaders.size(), VertexB.size(), FragmentB.size()};
    std::string data;
    for (const std::string & bytes : stored) { offsets.push_back(0x800 + data.size()); sizes.push_back(bytes.size()); data += bytes; data.resize((data.size() + 0x7ff) / 0x800 * 0x800); }
    file += chunk("TOC ", {{"DirName", 4, {0}, {}}, {"FileName", 10, {}, {"Shader.dat", "sound.bin", "shader_b.bin"}}, {"FileSize", 4, sizes, {}}, {"ExtractSize", 4, decoded, {}}, {"FileOffset", 6, offsets, {}}}, 3);
    file.resize(0x1000);
    return {{"/data00.cpk", file + data}};
}
void CheckCpk() {
    CheckNamed(Cpk(), 3, "CPK");
    const HarvestReport report = Search(Cpk());
    const std::vector<MatchedSet> sets = MatchedSets(report);
    Require(sets[0].programs == std::vector{KeyOf(report, VertexA), KeyOf(report, FragmentA)} && !sets[0].unlikely, "CPK pair");
    // Without a name of a shader it is searched as any file.
    GameFiles other = Cpk();
    for (const std::string_view name : {"Shader.dat", "shader_b.bin"}) other[0].second[other[0].second.find(name)] = 'x';
    Require(Holds(Search(other), VertexB) && Holds(Search(other), FragmentB), "CPK without shader names");
    other[0].second.replace(16, 4, "\x1f\x9e\xf3\xf5");
    Require(Search(other).errors.size() == 1 && Holds(Search(other), VertexB), "masked CPK");
    // A table of rows without a size, which would give billions of files.
    const std::string names("\0FileName\0shader\0", 17), body = std::string("\0\1\0\x21\0\0\0\x21\0\0\0\0\0\0\0\0\0\1\0\0\xff\xff\xff\xff\x3a\0\0\0\1\0\0\0\x0a", 33) + names;
    other = Cpk();
    const std::string table = "TOC " + Number(0xff, 4) + Number(body.size() + 8, 8) + "@UTF" + std::string("\0\0\0\x32", 4) + body;
    other[0].second.replace(0x800, table.size(), table);
    const std::vector<std::string> errors = Search(other).errors;
    Require(errors.size() == 1 && errors[0].find("CRI row count") != std::string::npos, "CPK with too many rows");
}
// The programs of a DAT file go by its names, not by their places.
void CheckDatNames() {
    for (const auto & [first, second] : {std::pair("vs_sea.vso", "sea_vs.vso"), std::pair("sea.vso", "vs_sea.vso")}) {
        const HarvestReport report = Search({{"/shader.dat", Dat({{first, VertexA}, {"glass_ps.pso", FragmentA}, {"empty.pso", ""}, {"glass_vs.vso", VertexB}, {second, VertexA}})}});
        const std::string vertex = KeyOf(report, VertexB);
        const std::map<std::string, std::map<std::string, size_t>>::const_iterator pair = report.neighbours.find(KeyOf(report, FragmentA));
        Require(pair != report.neighbours.end() && pair->second.contains(vertex) && pair->second.at(vertex) == 0, "pair by name");
    }
    const std::vector<NamedMember> members = NamedMembers(Dat({{"VS_Cns_X.vso", "1"}, {"filter_ps.pso", "23"}, {"vs.vso", ""}}));
    Require(members.size() == 3 && members[0].name == "cns_x" && members[1].name == "filter" && members[1].size == 2 && members[2].name.empty(), "DAT names");
    Require(NamedMembers("DAT").empty() && NamedMembers(std::string("DAT\0\xff\xff\xff\xff", 8) + std::string(24, '\xff')).empty(), "damaged DAT");
}

// Files made of several zstd frames, with zero bytes between them.
void CheckZstdFrames() {
    const auto pack = [](const std::string & bytes) {
        std::string out(ZSTD_compressBound(bytes.size()), '\0');
        out.resize(ZSTD_compress(out.data(), out.size(), bytes.data(), bytes.size(), 3));
        return out;
    };
    const std::string first = pack(VertexA), second = pack(FragmentA), third = pack(VertexB);
    const std::string file = first + std::string(5, '\0') + second + third + std::string(7, '\0');
    Require(HasSeveralZstdFrames(file) && HasSeveralZstdFrames(second + third), "several zstd frames");
    Require(!HasSeveralZstdFrames(first) && !HasSeveralZstdFrames(first + "x" + second) && !HasSeveralZstdFrames(first + std::string(7, '\0')) && !HasSeveralZstdFrames(""), "not several zstd frames");
    const HarvestReport report = Search({{"/init.data", file}});
    Require(report.programs.size() == 3 && report.errors.empty(), "programs in zstd frames");
    CheckDamaged({{"/init.data", file}}, 150);
}

// Level-5's archive: a file of shaders in a frame of zstd 0.4, whose members have names.
GameFiles Vfs() {
    const std::string names = std::string("water\0", 6) + Big(28, 4) + std::string("sky\0", 4) + Big(28 + 1024, 4);
    std::string pack = std::string("PACK\1\0", 6) + Big(2, 2) + names;
    pack.resize(28, '\0');
    pack += VertexA + FragmentA + VertexB + FragmentB;
    // One block of bytes as they are, then the end.
    const std::string frame = "\x24\xb5\x2f\xfd\x0b" + Big(0x400000 | pack.size(), 3) + pack + std::string("\xc0\0\0", 3);
    const std::string stored = Number(pack.size(), 4) + frame;
    const auto entry = [](uint32_t number, uint32_t method, uint32_t folder, size_t offset, size_t size) {
        return Number(0x1234, 4) + Number(number, 4) + Number(method, 4) + Number(folder, 4) + Number(offset, 4) + Number(size, 4);
    };
    const auto text = [](const std::string & value) { return Number(value.size(), 4) + value; };
    std::string file(VfsMagic);
    file += Number(2, 4) + std::string(40, 'f') + Number(2, 4) + entry(1, 3, 1, 5, stored.size()) + entry(0, 0, 0, 0, 5);
    file += Number(file.size() + 4 + 5 + stored.size(), 4) + "sound" + stored + Number(2, 4) + text("a.bank") + text("pack.pac") + Number(2, 4) + text("") + text("shader");
    return {{"/data.vfs", file}};
}
void CheckVfs() {
    const HarvestReport report = Search(Vfs());
    Require(report.errors.empty() && report.programs.size() == 4, "VFS programs");
    const std::vector<NamedMember> members = NamedMembers(std::string("PACK\1\0\0\2one\0\0\0\0\x18two\0\0\0\0\x1a" "12345", 29));
    Require(members.size() == 2 && members[0].name == "one" && members[0].offset == 24 && members[0].size == 2 && members[1].offset == 26 && members[1].size == 3, "PACK members");
    Require(NamedMembers(std::string("PACK\1\0\xff\xff", 8) + std::string(40, '\xff')).empty(), "damaged PACK");
    CheckDamaged(Vfs(), 400);
}

std::string Base64(const std::string & bytes) {
    constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        uint32_t bits{};
        for (size_t n = 0; n < 3; ++n) bits = bits << 8 | (i + n < bytes.size() ? static_cast<uint8_t>(bytes[i + n]) : 0);
        for (size_t n = 0; n < 4; ++n) text += i + n > bytes.size() ? '=' : digits[bits >> (18 - 6 * n) & 63];
    }
    return text;
}
// A Heaps archive: the shader cache holds the programs in base64, after the source of each.
GameFiles Heaps(int version, const std::string & cache) {
    const auto name = [](const std::string & value) { return static_cast<char>(value.size()) + value; };
    std::string tree = name("") + '\1' + Number(2, 4);
    tree += name("sound.bank") + '\0' + Number(0, 4) + Number(5, 4) + Number(0, 4);
    tree += name("cache") + '\1' + Number(1, 4) + name("shaders.cache.nx");
    tree += version ? '\2' + Number(0x4014000000000000ull, 8) : '\0' + Number(5, 4); // 5, as a double or not
    tree += Number(cache.size(), 4) + Number(0, 4) + "DATA";
    const std::string hash(version ? 64 : 0, 'a');
    return {{"/res.pak", "PAK" + std::string(1, static_cast<char>(version)) + Number(12 + hash.size() + tree.size(), 4) + Number(5 + cache.size(), 4) + hash + tree + "sound" + cache}};
}
void CheckHeaps() {
    const std::string cache = "void main() {}\n//BIN=" + Base64(VertexA + "1") + "#\nvoid main() {}\n//BIN=" + Base64(FragmentA) + "#\n";
    for (const int version : {0, 1}) {
        const HarvestReport report = Search(Heaps(version, cache));
        Require(report.errors.empty() && report.programs.size() == 2 && Holds(report, VertexA) && Holds(report, FragmentA), "Heaps programs");
        CheckDamaged(Heaps(version, cache), 200);
    }
    const HarvestReport report = Search(Heaps(1, "//BIN=AAA*#" + cache + "//BIN=AAAA"));
    Require(report.errors.size() == 1 && report.programs.size() == 2, "Heaps cache with damaged base64");
    // Another engine's archive with the same start is searched as any other file.
    Require(Holds(Search({{"/other.pak", std::string("PAK\0", 4) + std::string(60, '\xff') + VertexA}}), VertexA), "another PAK");
}

// NVN control sections beside their code, or all of them apart in the same order.
// The LZSS of CryEngine: its ring starts filled with zeros, as the 18 bytes before the first one here.
std::string Lzss(const std::string & bytes) {
    constexpr size_t Before = 18, Longest = 18;
    const std::string text = std::string(Before, '\0') + bytes;
    std::string out;
    size_t flags{};
    for (size_t at = Before, bit = 8; at < text.size(); ++bit) {
        if (bit == 8) { flags = out.size(); out += '\0'; bit = 0; }
        size_t from{}, length{};
        for (size_t start = at - std::min<size_t>(at, 0xff0); start < at; ++start) {
            size_t same{};
            while (same < Longest && at + same < text.size() && text[start + same] == text[at + same]) ++same;
            if (same > length) { length = same; from = start; }
        }
        if (length < 3) {
            out[flags] = static_cast<char>(out[flags] | 1 << bit);
            out += text[at++];
            continue;
        }
        const size_t place = (0xfee - Before + from) & 0xfff;
        out += static_cast<char>(place);
        out += static_cast<char>((place >> 4 & 0xf0) | (length - 3));
        at += length;
    }
    return out;
}
void CheckCryPack() {
    const auto shader = [](const std::string & program, const std::string & constants) {
        const std::string code = program.substr(0x100) + constants;
        std::string head(0x6c, '\0'), control(0x880, '\0');
        Put(control, 0, 0x98761234, 4); Put(control, 4, 1, 4); Put(control, 0x20, 0x850, 4);
        Put(control, 0x700, code.size() - constants.size(), 4); Put(control, 0x704, code.size(), 4); Put(control, 0x708, 0x30, 4);
        return head + code + std::string((0x100 - code.size() % 0x100) % 0x100, '\0') + control;
    };
    const auto pack = [](const std::vector<std::string> & shaders) {
        std::string data = "CPCK" + Number(10, 4) + Number(shaders.size() + 1, 4) + Number(0, 8), index;
        const auto add = [&](const std::string & entry, uint32_t flags) {
            index += Number(index.size(), 4) + Number(entry.size() | flags, 4) + Number(data.size(), 4);
            data += entry;
        };
        add("a table", 0x20000000);
        for (const std::string & one : shaders) add(Number(one.size(), 4) + Lzss(one), 0x8c000000);
        Put(data, 12, data.size(), 8);
        return data + index;
    };
    std::string zip, directory;
    const std::vector<std::pair<std::string, std::string>> members{
        {"Shaders\\Cache\\NX\\CGVShaders\\Water@WaterVS.fxcb", pack({shader(VertexB, "")})},
        {"Shaders/Cache/NX/CGPShaders/Water@WaterPS.fxcb", pack({shader(FragmentA, "")})},
        {"Shaders/Cache/NX/CGVShaders/Ice@IceVS.fxcb", pack({shader(VertexA, "constants of A")})},
        {"Shaders/Cache/NX/CGPShaders/Ice@IcePS.fxcb", pack({shader(FragmentB, "and of B")})},
        {"Shaders/Cache/NX/lookupdata.bin", "CPCK" + Number(10, 4) + "Ver: 6.4" + std::string(20, '\0')}};
    for (const auto & [name, bytes] : members) {
        std::string local(30, '\0'), central(46, '\0');
        local.replace(0, 4, "PK\3\4"); Put(local, 26, name.size(), 2);
        central.replace(0, 4, "PK\1\2"); Put(central, 20, bytes.size(), 4); Put(central, 24, bytes.size(), 4); Put(central, 28, name.size(), 2); Put(central, 42, zip.size(), 4);
        zip += local + name + bytes;
        directory += central + name;
    }
    std::string tail(22, '\0');
    tail.replace(0, 4, "PK\5\6"); Put(tail, 10, members.size(), 2); Put(tail, 12, directory.size(), 4); Put(tail, 16, zip.size(), 4);
    zip += directory + tail;

    const GameFiles files{{"/engine/shadercache.pak", zip}};
    const HarvestReport report = Search(files);
    Require(report.programs.size() == 4 && report.by_content == 0 && report.errors.empty(), "CryEngine programs");
    Require(report.programs.at(KeyOf(report, VertexA)).constants == "constants of A" && report.programs.at(KeyOf(report, FragmentB)).constants == "and of B", "CryEngine constants");
    const std::string & origin = report.programs.at(KeyOf(report, FragmentA)).origin;
    Require(origin == report.programs.at(KeyOf(report, VertexB)).origin && origin.ends_with("#/water@water") && OriginFile(origin) == "/engine/shadercache.pak", "CryEngine technique");
    // The programs of one technique are the likely set, even when another vertex program fits better.
    std::vector<std::vector<std::string>> likely;
    for (const MatchedSet & set : MatchedSets(report)) if (!set.unlikely) likely.push_back(set.programs);
    Require(likely == std::vector<std::vector<std::string>>{{KeyOf(report, VertexB), KeyOf(report, FragmentA)}}, "CryEngine pairs");
    CheckDamaged(files, 200);
}

void CheckBareControls() {
    const auto code = [](const std::string & shader, const std::string & constants) {
        std::string bytes = shader.substr(0x100) + constants;
        return bytes.append((0x100 - bytes.size() % 0x100) % 0x100, '\0');
    };
    const auto control = [](size_t constants, size_t area, uint32_t start = 0x30) {
        std::string bytes(0x850, '\0');
        Put(bytes, 0, 0x98761234, 4); Put(bytes, 4, 1, 4); Put(bytes, 0x20, bytes.size(), 4);
        Put(bytes, 0x700, constants, 4); Put(bytes, 0x704, area, 4); Put(bytes, 0x708, start, 4);
        return bytes;
    };
    const auto constants = [](const HarvestReport & report, const std::string & shader) { return report.programs.at(KeyOf(report, shader)).constants; };
    const std::string first = code(VertexA, "constants of A"), second = code(FragmentB, "and of B"), third = code(FragmentA, "");
    const std::string one = control(0x100, 0x10e), two = control(0x100, 0x108), three = control(0x100, 0x100);
    const std::string space(0x40, '\0');
    for (const std::string & file : {space + one + first + two + second + three + third, space + first + second + third + one + two + three, space + one + two + three + space + first + second + third}) {
        const HarvestReport report = Search({{"/shaders.bin", file}});
        Require(report.programs.size() == 3 && report.by_content == 0, "programs with their controls");
        Require(constants(report, VertexA) == "constants of A" && constants(report, FragmentB) == "and of B" && constants(report, FragmentA).empty(), "constants of bare programs");
        CheckDamaged({{"/shaders.bin", file}}, 150);
    }
    // MonoGame's effects write the length before each part, which start anywhere.
    for (const size_t shift : {1, 2, 3, 4}) {
        std::string file = "MGFX" + std::string(shift, 'x');
        for (const auto & [section, bytes] : {std::pair(one, first.substr(0, 0x10e)), std::pair(two, second.substr(0, 0x108))}) file += Number(section.size(), 4) + section + Number(bytes.size(), 4) + bytes + "abc";
        const HarvestReport report = Search({{"/effect.xnb", file}});
        Require(report.programs.size() == 2 && report.by_content == 0 && constants(report, VertexA) == "constants of A" && constants(report, FragmentB) == "and of B", "programs with their lengths");
        CheckDamaged({{"/effect.xnb", file}}, 150);
    }
    // A compute program may have no header.
    std::string compute(0x80, '\0');
    Put(compute, 0x70, 0xE2400FFFFF87000FULL, 8);
    compute.append(0x80, '\0');
    compute += "constants of C";
    const std::string four = control(0x100, compute.size(), 0);
    compute.resize(0x200);
    for (const std::string & file : {space + four + compute + one + first, space + first + compute + third + one + four + three}) {
        const HarvestReport report = Search({{"/shaders.bin", file}});
        const auto found = std::ranges::find_if(report.programs, [](const auto & entry) { return entry.second.stage == Harvest::Compute; });
        Require(report.by_content == 0 && found != report.programs.end() && found->second.constants == "constants of C" && constants(report, VertexA) == "constants of A", "compute program without a header");
        CheckDamaged({{"/shaders.bin", file}}, 150);
    }
    // The area of a program can hold a second one.
    const HarvestReport both = Search({{"/shaders.bin", space + control(0x200, 0x210) + first.substr(0, 0x100) + third + "constants of A, 1"}});
    Require(both.programs.size() == 2 && both.by_content == 1 && constants(both, VertexA) == "constants of A, " && Holds(both, FragmentA), "second program in an area");
    // Bytes after a control that are not its code hide nothing.
    const HarvestReport other = Search({{"/shaders.bin", space + control(0x700, 0x700, 0) + std::string(0x100, 'x') + first + std::string(0x1000, 'x')}});
    Require(other.programs.size() == 1 && Holds(other, VertexA), "control without its code");
    // One control too few, or sizes that do not follow the codes: nothing is guessed.
    for (const std::string & file : {space + first + second + third + one + two, space + first + second + std::string(0x200, '\0') + third + control(0x100, 0x180) + control(0x100, 0x280) + three}) {
        const HarvestReport report = Search({{"/shaders.bin", file}});
        Require(report.programs.size() == 3 && report.by_content == 3, "controls that do not match");
    }
}

// The file a program comes from is found again in its origin, whatever its name.
void CheckOrigins() {
    for (const std::string name : {"/shader/map#0780fd2e.nvn", "asset/50%/a#b%23.bin", "/a:b/plain.bin", "/100%"}) {
        const HarvestReport report = Search({{name, std::string(64, 'x') + VertexA}});
        Require(report.programs.size() == 1 && OriginFile(report.programs.begin()->second.origin) == name, "file of a program");
    }
    const std::string archive = Pkz()[0].first;
    for (const auto & [key, program] : Search(Pkz()).programs) Require(OriginFile(program.origin) == archive, "file of a program in an archive");
}

// Asking to stop is obeyed inside a container too, and the progress ends at its total.
void CheckProgress() {
    GameFiles files = IoStore();
    files.emplace_back("/other.bin", std::string(5000, 'x') + VertexA);
    files.emplace_back("/film.mp4", std::string(9000, 'x'));
    files.push_back(Pkz()[0]);
    size_t calls{}, last{}, total{};
    HarvestPrograms(Loose(files), [&](size_t done, size_t all) {
        Require(done >= last && done <= all, "progress goes forward");
        ++calls; last = done; total = all;
        return true;
    });
    Require(last == total && total == files[0].second.size() + files[1].second.size() + files[2].second.size() + files[4].second.size(), "progress counts the files");
    for (size_t stop = 0; stop < calls; ++stop) {
        size_t seen{};
        bool stopped = false;
        try { HarvestPrograms(Loose(files), [&](size_t, size_t) { return seen++ < stop; }); }
        catch (const std::runtime_error & error) { stopped = std::string_view(error.what()).find("cancelled") != std::string_view::npos; }
        Require(stopped, "search cancelled");
    }
}
// Closing the game waits for the search: it must not look into every file first.
void CheckCancelledAmongManyFiles() {
    constexpr size_t Files = 1000, Stop = 10;
    std::atomic<size_t> reads{};
    LooseFiles files;
    for (size_t i = 0; i < Files; ++i)
        files.romfs.push_back({"file" + std::to_string(i) + ".bin", 64, [&](uint64_t, uint64_t size) { ++reads; return std::string(size, '\0'); }});
    bool stopped = false;
    try { HarvestPrograms(files, [&](size_t, size_t) { return reads < Stop; }); }
    catch (const std::runtime_error &) { stopped = true; }
    Require(stopped && reads <= Stop, "a search among many files stops at once");
}
// A frame that names a dictionary of the game is decoded with it, also where no locator can name either.
void CheckZstdDictionary() {
    const std::string_view hex =
        "37a430ec4443584e2310c84b9274ffffffffffffbfe4615be2b701d9e60dcccccc944cf1f8f8f8f8f8f8e80773010088"
            "e81c7108000000040000000b3568151d08030325c56a00106328670000c61803002300000000000000041b0080036038"
            "030000030000000000000000010000000400000008000000746578747572652074657874757265207368616465722073"
            "616d706c65722070";
    std::string dictionary;
    for (size_t i = 0; i < hex.size(); i += 2) dictionary += static_cast<char>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16));
    const auto compress = [](const std::string & bytes, const std::string & with) {
        std::string out(ZSTD_compressBound(bytes.size()), '\0');
        const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(ZSTD_createCCtx(), ZSTD_freeCCtx);
        out.resize(ZSTD_compress_usingDict(context.get(), out.data(), out.size(), bytes.data(), bytes.size(), with.data(), with.size(), 3));
        return out;
    };
    std::string pack(0x30, '\0');
    pack.replace(0, 4, "SARC"); pack[6] = '\xff'; Put(pack, 12, 0x30, 4); pack.replace(0x14, 4, "SFAT"); Put(pack, 0x1a, 1, 2);
    Put(pack, 0x2c, dictionary.size(), 4);
    const HarvestReport report = Search({{"/Pack/ZsDic.pack.zs", compress(pack + dictionary, {})}, {"/shader.zs", compress(VertexA, dictionary)}});
    Require(Holds(report, VertexA) && report.errors.empty(), "program compressed with a dictionary of the game");
}

// A CGSB file holds programs of one stage: they get their partners from the other files.
void CheckCgsb() {
    const auto file = [](uint16_t stage, const std::string & program) {
        std::string bytes(0x18 + 80, '\0');
        bytes.replace(0, 8, std::string_view{"CGSB\x33\x22\x11\0", 8});
        Put(bytes, 8, 1, 2); Put(bytes, 10, stage, 2); Put(bytes, 16, 0x18, 8);
        bytes.replace(0x18, 8, std::string_view{"NVN \1\0\0\0", 8});
        const std::string control = Number(0x98761234, 4) + Number(1, 4);
        const std::string code = program.substr(0x100);
        Put(bytes, 0x18 + 16, bytes.size() + control.size(), 8); Put(bytes, 0x18 + 24, code.size(), 8);
        Put(bytes, 0x18 + 32, bytes.size(), 8); Put(bytes, 0x18 + 40, control.size(), 8);
        return bytes + control + code;
    };
    const HarvestReport report = Search({{"/shader/water_v.cgsb", file(0, VertexB)}, {"/shader/water_p.cgsb", file(4, FragmentA)}});
    Require(report.formats.at("CGSB") == 2 && report.programs.size() == 2, "CGSB programs");
    Require(report.alone == std::set<std::string>{KeyOf(report, VertexB), KeyOf(report, FragmentA)}, "CGSB programs are paired later");
    const std::vector<MatchedSet> sets = MatchedSets(report);
    Require(std::ranges::any_of(sets, [&](const MatchedSet & set) { return set.programs == std::vector<std::string>{KeyOf(report, VertexB), KeyOf(report, FragmentA)}; }), "CGSB pair");
}

// The threads never hold more than the budget, and one that needs more than all of it still runs.
void CheckByteBudget() {
    constexpr uint64_t Limit = 100;
    ByteBudget budget(Limit);
    std::atomic<uint64_t> held{}, most{};
    std::atomic<size_t> done{};
    Parallel(400, [&](size_t i) {
        const uint64_t bytes = i % 50 == 0 ? 1000 : i % 60;
        const ByteBudget::Hold hold(budget, bytes);
        const uint64_t now = held += std::min(bytes, Limit);
        for (uint64_t seen = most; seen < now && !most.compare_exchange_weak(seen, now);) {}
        std::this_thread::yield();
        held -= std::min(bytes, Limit);
        ++done;
    });
    Require(done == 400 && most == Limit && held == 0, "memory shared by the threads");
}
} // namespace
int main() try {
    CheckZstdDictionary();
    CheckCgsb();
    CheckByteBudget();
    CheckIoStore();
    CheckPak();
    CheckPakWithoutIndex();
    CheckVzip();
    CheckPacx();
    CheckRePak();
    CheckOodle();
    CheckLzma();
    CheckPkz();
    CheckNamed(Iga(), 2, "IGA");
    CheckTrinity();
    CheckIdcl();
    CheckCpk();
    CheckVfs();
    CheckHeaps();
    CheckCryPack();
    CheckDatNames();
    CheckZstdFrames();
    CheckBareControls();
    CheckOrigins();
    CheckProgress();
    CheckCancelledAmongManyFiles();
    std::cout << "engine archives verified\n";
} catch (const std::exception & error) { std::cerr << error.what() << '\n'; return 1; }
