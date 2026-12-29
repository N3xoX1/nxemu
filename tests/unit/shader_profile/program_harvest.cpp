// SPDX-License-Identifier: GPL-2.0-or-later
#include "program_fixture.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <zlib.h>
#include <zstd.h>
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include "yuzu_video_core/shader_profile_unity.h"
#include <array>
#include <deque>
#include <vector>
using namespace VideoCommon::ShaderProfile::Harvest;
namespace {
void Require(bool value, const char* what) {
    if (!value) throw std::runtime_error(std::string("program harvest: ") + what);
}
void Put(std::string& bytes, size_t offset, uint64_t value, size_t size = 4) {
    for (size_t i = 0; i < size; ++i) bytes[offset + i] = static_cast<char>(value >> (8 * i));
}
constexpr uint64_t SelfBranch = 0xE2400FFFFF87000FULL;
constexpr size_t ProgramBytes = 0x50 + 0x10 + 8; // header, two instructions, the self branch

// A Switch 1 code area: NVN's code header, then the program header (stage 1 vertex .. 5 fragment)
// or, for compute (stage 0), the instructions straight away.
void Code(std::string& bytes, size_t at, uint32_t stage, uint64_t instruction) {
    size_t program = at;
    if (stage) {
        Put(bytes, at, 0x12345678, 4);
        program += 0x30;
        Put(bytes, program, (stage == 5 ? 2 : 1) | (3 << 5) | (stage << 10), 4);
        program += 0x50;
    }
    Put(bytes, program, instruction, 8);
    Put(bytes, program + 8, instruction + 1, 8);
    Put(bytes, program + 16, SelfBranch, 8);
}
// One BNSH: variation 0 draws a vertex and a fragment program, variation 1 is a compute program.
std::string Bnsh(uint32_t control_version, uint32_t vertex_header_stage = 1) {
    std::string b(0x1000, '\0');
    std::memcpy(b.data(), "BNSH\0\0\0\0", 8);
    Put(b, 8, 0x00020102, 4); // version 2.1.2.0, as Switch 1 games ship it
    Put(b, 0xc, 0xfeff, 2);
    Put(b, 0x1c, b.size(), 4);
    std::memcpy(b.data() + 0x60, "grsc", 4);
    Put(b, 0x7c, 2, 4);
    Put(b, 0x80, 0xc0, 8);
    Put(b, 0xc0 + 0x10, 0x200, 8);
    Put(b, 0x100 + 0x10, 0x280, 8);
    Put(b, 0x200 + 0x08, 0x300, 8); // vertex
    Put(b, 0x200 + 0x28, 0x340, 8); // fragment
    Put(b, 0x280 + 0x30, 0x380, 8); // compute
    const size_t records[]{0x300, 0x340, 0x380}, controls[]{0x400, 0x440, 0x480}, codes[]{0x800, 0x900, 0xa00};
    const uint32_t stages[]{vertex_header_stage, 5, 0};
    for (size_t i = 0; i < 3; ++i) {
        Put(b, records[i] + 0x08, controls[i], 8);
        Put(b, records[i] + 0x10, codes[i], 8);
        Put(b, records[i] + 0x18, 0x100, 4);
        Put(b, records[i] + 0x1c, 0x20, 4);
        Put(b, controls[i], 0x98761234, 4);
        Put(b, controls[i] + 4, control_version, 4);
        Code(b, codes[i], stages[i], 0x1000 * (i + 1));
    }
    return b;
}
// An FSHA of one model with two programs. Program 0 uses BNSH variation 0 for the given pass
// (0: material, 1: visualize); program 1 uses `second` as a material.
std::string Fsha(bool nine, uint32_t pass, uint32_t second) {
    constexpr size_t Model = 0x200, Option = 0x400, Choices = 0x440, Names = 0x500, Programs = 0x600, Keys = 0x700, At = 0x1000;
    std::string b(At, '\0');
    const std::string bnsh = Bnsh(1);
    std::memcpy(b.data(), "FSHA    ", 8);
    Put(b, 0x08, nine ? 0x00090000 : 0x00030001);
    Put(b, 0x1c, At + bnsh.size());
    Put(b, 0x48, Model, 8);
    Put(b, nine ? 0x78 : 0x70, 1, 2);
    Put(b, Model + 0x18, Option, 8);
    Put(b, Model + (nine ? 0x88 : 0x60), Programs, 8);
    Put(b, Model + (nine ? 0x90 : 0x68), Keys, 8);
    const size_t counts = Model + (nine ? 0xe4 : 0xa8);
    Put(b, counts + 2, 1, 2);
    Put(b, counts + 4, 2, 2);
    Put(b, counts + (nine ? 6 : 8), 2, 1); // two key words for the material, one for the draw
    Put(b, counts + (nine ? 7 : 9), 1, 1);
    size_t name = Names;
    const auto text = [&](size_t pointer, const std::string& value) {
        Put(b, pointer, name, 8);
        Put(b, name, value.size(), 2);
        std::memcpy(b.data() + name + 2, value.data(), value.size());
        name += value.size() + 3;
    };
    text(Option, "gsys_assign_type");
    Put(b, Option + 8, Choices, 8);
    Put(b, Option + (nine ? 0x24 : 0x1e), 2, 1);
    Put(b, Option + (nine ? 0x25 : 0x1f), 25, 1);
    Put(b, Option + 0x20, 0x0e000000);
    Put(b, Choices + 4, 2);
    text(Choices + 0x20, "gsys_assign_material");
    text(Choices + 0x30, "gsys_assign_visualize");
    uint64_t table;
    std::memcpy(&table, bnsh.data() + 0x80, 8);
    const size_t pointer = nine ? 0x20 : 0x10, stride = nine ? 0x40 : 0x30;
    Put(b, Programs + pointer, At + table, 8);
    Put(b, Programs + stride + pointer, At + table + second * 0x40, 8);
    Put(b, Keys + 8, 0x10000000 | pass << 25);
    Put(b, Keys + 20, 0x10000000);
    return b + bnsh;
}
// The BNSH inside other data, then a graphics program of no known container.
std::string Wrapped(const std::string& bnsh) {
    std::string data(0x40, '\x5a');
    data += bnsh;
    const size_t loose = data.size();
    data.resize(loose + 0x200, '\0');
    Code(data, loose, 1, 0x9000);
    return data;
}
// One AGL BAHS file as version 9 lays it out for the Switch 1, or version 11 for the Switch 2: two
// programs of a vertex and a fragment binary each, then a compute binary of a third program.
std::string Bahs(bool nvn2, uint32_t first_of_second = 2) {
    constexpr size_t Table = 0x140, Record = 0x30, Binaries = 5, Region = 0x3000, Area = 0x100;
    std::string b(Region + Binaries * Area, '\0');
    std::memcpy(b.data(), "BAHS", 4);
    Put(b, 4, nvn2 ? 11 : 9, 4);
    Put(b, 8, b.size(), 4);
    Put(b, 0x18, Binaries * Area, 4);
    Put(b, 0x1c, Region, 4);
    Put(b, Table, 8 + Binaries * Record, 4);
    Put(b, Table + 4, Binaries, 4);
    const uint32_t kinds[Binaries]{0, 1, 0, 1, 3}, types[Binaries]{1, 5, 1, 5, 0}, nvn2_stages[Binaries]{0, 1, 0, 1, 5};
    const size_t control_size = nvn2 ? 0xd8 : 0x848;
    for (size_t i = 0; i < Binaries; ++i) {
        const size_t record = Table + 8 + i * Record, entry = record + 0x10, control = 0x400 + i * control_size;
        const size_t code = Region + i * Area;
        Put(b, record, Record, 4);
        Put(b, record + 4, kinds[i], 4);
        Put(b, entry, i * Area, 8);
        Put(b, entry + 8, control_size, 4);
        Put(b, entry + 12, control - entry, 4);
        Put(b, control, 0x98761234, 4);
        Put(b, control + 4, nvn2 ? 0xc9 : 1, 4);
        if (nvn2) {
            Put(b, control + 0x30, control_size, 4);
            Put(b, control + 0x40, 0xc0, 4);
            Put(b, control + 0x44, Area, 4);
            Put(b, control + 0x56, nvn2_stages[i], 1);
            Put(b, code, types[i] << 10, 4);
        } else {
            Put(b, control + 0x20, control_size, 4);
            Put(b, control + 0x700, 0xe0, 4);
            Put(b, control + 0x704, Area, 4);
            Code(b, code, types[i], 0x1000 * (i + 1));
        }
    }
    const size_t programs = Table + 8 + Binaries * Record;
    Put(b, programs, 8 + 3 * 0x10, 4);
    Put(b, programs + 4, 3, 4);
    const uint32_t firsts[]{0, first_of_second, 4};
    for (size_t i = 0; i < 3; ++i) {
        Put(b, programs + 8 + i * 0x10, 0x10, 4);
        Put(b, programs + 8 + i * 0x10 + 12, firsts[i], 4);
    }
    return b;
}
std::string Zlib(const std::string& bytes) {
    std::string out(compressBound(static_cast<uLong>(bytes.size())), '\0');
    uLongf size = static_cast<uLongf>(out.size());
    Require(compress(reinterpret_cast<Bytef*>(out.data()), &size, reinterpret_cast<const Bytef*>(bytes.data()),
                     static_cast<uLong>(bytes.size())) == Z_OK, "zlib fixture");
    out.resize(size);
    return out;
}
// A zstd frame that does not say its size.
std::string ZstdStream(const std::string& bytes) {
    ZSTD_CCtx* context = ZSTD_createCCtx();
    std::string out(ZSTD_compressBound(bytes.size()) + 64, '\0');
    ZSTD_inBuffer in{bytes.data(), bytes.size() / 2, 0};
    ZSTD_outBuffer to{out.data(), out.size(), 0};
    ZSTD_compressStream2(context, &to, &in, ZSTD_e_flush);
    in.size = bytes.size();
    const size_t left = ZSTD_compressStream2(context, &to, &in, ZSTD_e_end);
    ZSTD_freeCCtx(context);
    Require(left == 0, "zstd fixture");
    out.resize(to.pos);
    return out;
}
// A control section and the code area it goes with, as engines store them for each stage.
std::string Control() {
    std::string control(0x60, '\0');
    Put(control, 0, 0x98761234, 4);
    Put(control, 4, 1, 4);
    return control;
}
std::string Area(uint32_t stage, uint64_t instruction) {
    std::string code(0x100, '\0');
    Code(code, 0, stage, instruction);
    return code;
}
std::string Word(uint32_t value) {
    std::string word(4, '\0');
    Put(word, 0, value, 4);
    return word;
}
std::string Big(uint64_t value, size_t size) {
    std::string bytes(size, '\0');
    for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<char>(value >> (8 * (size - 1 - i)));
    return bytes;
}
// Unity's program code: a vertex and a fragment program, or before 2019.3 one stage.
std::string UnityProgram(uint64_t instruction) {
    std::string code(0x60, '\xff');
    const std::string control = Control();
    const uint32_t stages[]{1, 5};
    for (size_t i = 0; i < 2; ++i) {
        Put(code, 0x18 + i * 4, code.size() - 0x60, 4);
        Put(code, 0x30 + i * 4, control.size(), 4);
        Put(code, 0x48 + i * 4, 0x100, 4);
        code += control + Area(stages[i], instruction + i * 0x100);
    }
    return Word(static_cast<uint32_t>(code.size())) + code;
}
std::string OldUnityProgram(uint32_t stage, uint64_t instruction) {
    const std::string code = Word(0) + Word(0) + Word(0x60) + Word(0x100) + Control() + Area(stage, instruction);
    return Word(static_cast<uint32_t>(code.size())) + code;
}
// One LZ4 block: bytes as they are, after `zeros` zeros made by a match that repeats itself.
std::string Lz4(const std::string& bytes, size_t zeros = 0) {
    std::string out;
    const auto length = [&](size_t n) {
        for (n -= 15; n >= 255; n -= 255) out += '\xff';
        out += static_cast<char>(n);
    };
    if (zeros) {
        Require(zeros > 20, "LZ4 fixture");
        out += '\x1f';
        out += '\0';
        out += std::string("\x01\0", 2);
        length(zeros - 1 - 4);
    }
    out += '\xf0';
    length(bytes.size());
    return out + bytes;
}
// The tables and the compressed bytes of a Shader object with one platform and two segments.
std::string UnityShader(const std::vector<std::string>& segments, bool lists) {
    std::string blob, offsets, stored, sizes;
    for (const std::string& segment : segments) {
        const std::string packed = Lz4(segment, 32);
        offsets += Word(static_cast<uint32_t>(blob.size()));
        stored += Word(static_cast<uint32_t>(packed.size()));
        sizes += Word(static_cast<uint32_t>(segment.size() + 32));
        blob += packed;
        blob.resize((blob.size() + 3) / 4 * 4);
    }
    const std::string count = lists ? Word(static_cast<uint32_t>(segments.size())) : "";
    std::string shader = Word(1) + Word(19);
    for (const std::string* table : {&offsets, &stored, &sizes}) shader += Word(1) + count + *table;
    return shader + Word(static_cast<uint32_t>(blob.size())) + blob;
}
std::string GlslcOutput(uint64_t instruction) {
    const std::string control = Control();
    const uint32_t stages[]{1, 5};
    std::string out(0x90 + 2 * 0x90, '\0');
    Put(out, 0, 0x19866891, 4);
    Put(out, 0x4c, 2, 4);
    for (size_t i = 0; i < 2; ++i) {
        const size_t header = 0x90 + i * 0x90;
        Put(out, header, control.size() + 0x100, 4);
        Put(out, header + 4, out.size(), 4);
        Put(out, header + 0x30, 0, 4);
        Put(out, header + 0x34, control.size(), 4);
        Put(out, header + 0x38, 0x100, 4);
        Put(out, header + 0x3c, control.size(), 4);
        out += control + Area(stages[i], instruction + i * 0x100);
    }
    Put(out, 0x44, out.size(), 4);
    return out;
}
// A deflate stream without a header.
std::string Deflate(const std::string& bytes) {
    const std::string stream = Zlib(bytes);
    return stream.substr(2, stream.size() - 6);
}
// A RE Engine definition of two programs: a vertex and a fragment one, then a compute one.
std::string Sdf(uint32_t first, uint32_t stride, uint32_t sizes, uint32_t control) {
    std::string out(first + 2 * stride, '\0');
    out.replace(0, 4, "SDF", 4);
    Put(out, 4, 1, 2);
    Put(out, 6, 2, 2);
    const uint32_t stages[]{1, 5, 0}, slots[]{0, 4, 5};
    for (uint32_t i = 0; i < 3; ++i) {
        const size_t record = out.size();
        Put(out, first + (i == 2 ? stride : 0) + 0x10 + slots[i] * 8, record, 8);
        out.resize(record + control);
        Put(out, record + sizes, Control().size(), 4);
        Put(out, record + sizes + 4, 0x100, 4);
        out += Control() + Area(stages[i], 0x1000 * (i + 1));
    }
    return out;
}
// An Unreal shader record, whose program is at an odd place.
std::string UnrealRecord(uint32_t stage, uint64_t instruction) {
    std::string control(0x800, '\0');
    Put(control, 0, 0x98761234, 4);
    Put(control, 4, 1, 4);
    Put(control, 0x20, control.size(), 4);
    Put(control, 0x700, 0xe0, 4);
    Put(control, 0x704, 0x100, 4);
    std::string area = Area(stage, instruction);
    area.replace(0xe0, 4, "abcd"); // its constants
    return std::string(stage == 5 ? "LSLGSP" : stage ? "LSLGSV" : "LSLGSC") + std::string(stage == 5 ? 7 : 13, 'n') + area + Word(static_cast<uint32_t>(control.size())) + control;
}
} // namespace
int main() try {
    {
        // Unity's programs: both stages of a recent one are drawn together; an old one has one stage.
        Scan scan;
        const std::string data = "head" + UnityProgram(0x1000) + UnityProgram(0x5000) + OldUnityProgram(5, 0x9000);
        ScanBytes(data, scan);
        Require(scan.programs.size() == 5 && scan.by_content == 0 && scan.formats["Unity program"] == 3, "Unity programs");
        Require(scan.groups == std::vector<std::vector<uint32_t>>{{0, 1}, {2, 3}}, "Unity pairs");
        Require(scan.programs[0].stage == VertexB && scan.programs[1].stage == Fragment && scan.programs[4].stage == Fragment, "Unity stages");
        Require(scan.alone == std::vector<uint32_t>{4}, "Unity program of one stage");
        for (const Program& p : scan.programs)
            Require(p.code.size() == ProgramBytes && data.substr(p.offset, p.code.size()) == p.code, "Unity offsets");
        Scan cut;
        ScanBytes(std::string_view(data).substr(0, 4 + 4 + 0x60 + 0x60 + 0x100 + 0x40), cut);
        Require(cut.groups.empty() && cut.programs.size() == 1, "truncated Unity program");
    }
    {
        Scan scan;
        const std::string output = GlslcOutput(0x1000), data = "head" + output + output.substr(0, 0x200);
        ScanBytes(data, scan);
        Require(scan.formats["GLSLC output"] == 1 && scan.programs.size() == 2 && scan.groups == std::vector<std::vector<uint32_t>>{{0, 1}}, "GLSLC output");
        Require(!scan.programs[0].control.empty() && scan.by_content == 0, "GLSLC control sections");
    }
    {
        // Shader objects, whose tables changed with Unity 2019.3, in a bundle of LZ4 and LZMA blocks.
        namespace Unity = VideoCommon::ShaderProfile::Unity;
        const std::vector<std::string> segments{UnityProgram(0x1000), UnityProgram(0x5000) + UnityProgram(0x9000)};
        const auto pairs = [](std::string_view data) {
            Scan scan;
            std::vector<std::string> kept;
            Unity::ShaderSegments(data, [&](std::string_view segment) { kept.emplace_back(segment); });
            for (const std::string& segment : kept) ScanBytes(segment, scan);
            return scan.groups.size();
        };
        Require(pairs(std::string(64, '\x01') + UnityShader(segments, true) + std::string(64, '\0')) == 3, "Unity shader");
        Require(pairs(UnityShader({segments[1]}, false)) == 2, "Unity shader before 2019.3");
        std::string broken = UnityShader(segments, true);
        Put(broken, 0x10, 0x7fffffff, 4);
        Require(pairs(broken) == 0, "Unity shader with bad tables");

        std::string file = std::string(48, '\0') + UnityShader(segments, true);
        file.replace(8, 4, Big(22, 4));
        file.replace(20, 4, Big(16, 4));
        file.replace(24, 8, Big(file.size(), 8));
        file.replace(32, 8, Big(48, 8));
        const std::string media(1000, 'm'), all = media + file, half = all.substr(0, 1500), rest = all.substr(1500);
        const auto entry = [](size_t size, size_t stored, uint32_t kind) { return Big(size, 4) + Big(stored, 4) + Big(kind, 2); };
        const auto node = [](size_t offset, size_t size, const char* name) { return Big(offset, 8) + Big(size, 8) + Big(0, 4) + name + '\0'; };
        const std::string directory = std::string(16, '\0') + Big(2, 4) + entry(half.size(), ProgramFixture::Lzma(half).size(), 1) + entry(rest.size(), rest.size(), 0) +
                                      Big(2, 4) + node(0, media.size(), "a.resS") + node(media.size(), file.size(), "b");
        std::string bundle = std::string("UnityFS\0", 8) + Big(7, 4) + std::string("5.x.x\0", 6) + std::string("2021.3\0", 7) + Big(0, 8) +
                             Big(Lz4(directory).size(), 4) + Big(directory.size(), 4) + Big(2, 4);
        bundle.resize((bundle.size() + 15) / 16 * 16);
        bundle += Lz4(directory) + ProgramFixture::Lzma(half) + rest;
        const auto read = [&](const std::string& bytes) {
            size_t files = 0, found = 0;
            Unity::BundleFiles(bytes.size(), [&](uint64_t at, uint64_t size) { return bytes.substr(at, size); }, [&](std::string_view one) {
                ++files;
                Require(one == file, "Unity file");
                found += pairs(one);
            });
            return std::pair{files, found};
        };
        Require(Unity::IsBundle(bundle) && read(bundle) == std::pair<size_t, size_t>{1, 3}, "Unity bundle");
        bool refused = false;
        try {
            read(bundle.substr(0, bundle.size() - 100));
        } catch (const std::exception&) {
            refused = true;
        }
        Require(refused, "truncated Unity bundle");

        // One block stored as it is, larger than what is read at once: only the parts of use are read.
        const uint64_t large = VideoCommon::ShaderProfile::MaxDecodedResource + 4096;
        const std::string one_block = std::string(16, '\0') + Big(1, 4) + entry(large + file.size(), large + file.size(), 0x40) + Big(2, 4) + node(0, large, "a.resS") + node(large, file.size(), "b");
        std::string head = std::string("UnityFS\0", 8) + Big(7, 4) + std::string("5.x.x\0", 6) + std::string("2021.3\0", 7) + Big(0, 8) + Big(one_block.size(), 4) + Big(one_block.size(), 4) + Big(0, 4);
        head.resize((head.size() + 15) / 16 * 16);
        head += one_block;
        size_t whole = 0;
        Unity::BundleFiles(head.size() + large + file.size(), [&](uint64_t at, uint64_t size) {
            Require(size <= 4096, "small reads of a large Unity block");
            std::string bytes = at < head.size() ? head.substr(at, size) : at < head.size() + large ? std::string() : file.substr(at - head.size() - large, size);
            bytes.resize(size);
            return bytes;
        }, [&](std::string_view one) { whole += one == file; });
        Require(whole == 1, "large Unity block");
    }
    for (const auto [first, stride, sizes, control] : {std::array{0x10u, 0x108u, 0u, 8u}, std::array{0x18u, 0x110u, 8u, 0x58u}, std::array{0x18u, 0x110u, 8u, 0x60u}}) {
        Scan scan;
        const std::string data = "head" + Sdf(first, stride, sizes, control) + "tail";
        ScanBytes(data, scan);
        Require(scan.formats["RE Engine program"] == 2 && scan.programs.size() == 3 && scan.by_content == 0, "RE Engine programs");
        Require(scan.groups == std::vector<std::vector<uint32_t>>{{0, 1}} && scan.programs[2].stage == Compute && scan.alone.empty(), "RE Engine sets");
    }
    {
        // The entries of a RE Engine pak: only the start of one tells whether it holds shaders.
        const std::string shader = Sdf(0x10, 0x108, 0, 8), other(5000, 'x');
        std::string header("KPKA\4\0\0\0\3\0\0\0\0\0\0\0", 16);
        Require(PakEntryCount(header) == 3 && PakEntryCount(header.substr(0, 12)) == 0, "pak header");
        header[6] = 8;
        Require(PakEntryCount(header) == 0, "pak with an encrypted table");
        std::string table(PakEntrySize, '\0');
        Put(table, 0, 0x1234567890, 8);
        Put(table, 8, 100, 8);
        Put(table, 16, 200, 8);
        Put(table, 24, 300, 8);
        Put(table, 32, 0x402, 8);
        const PakEntry read = ReadPakEntry(table);
        Require(read.path == 0x1234567890 && read.offset == 100 && read.stored == 200 && read.size == 300 && read.compression == 2, "pak entry");
        for (const auto& [kind, pack] : std::vector<std::pair<uint32_t, std::string (*)(const std::string&)>>{{0, [](const std::string& b) { return b; }}, {1, Deflate}, {2, ZstdStream}}) {
            const std::string packed = pack(shader), media = pack(other);
            const PakEntry entry{1, 0, packed.size(), shader.size(), kind};
            Require(IsPakShader(entry, packed) && !IsPakShader({1, 0, media.size(), other.size(), kind}, media) && !IsPakShader(entry, {}), "pak shader");
            Require(DecodePakEntry(entry, packed) == shader, "pak entry bytes");
            bool refused = false;
            try {
                DecodePakEntry({1, 0, packed.size(), shader.size() + 1, kind}, packed);
            } catch (const std::exception&) {
                refused = true;
            }
            Require(refused || kind == 0, "pak entry of another size");
        }
    }
    {
        // Unreal shaders in LZ4 blocks, zlib streams and as they are, with bytes that look like them.
        std::string data = "noise LSLG \x78\x9c";
        for (const std::string& shader : {UnrealRecord(1, 0x1000), UnrealRecord(5, 0x2000), UnrealRecord(0, 0x3000)}) {
            // The first bytes as they are, then the repeated ones as a match.
            const size_t repeated = shader.find_first_not_of('n', 7) - 7;
            const std::string block = std::string(1, static_cast<char>(0x70 | (repeated - 4))) + shader.substr(0, 7) + std::string("\x01\0", 2) + Lz4(shader.substr(7 + repeated));
            const std::string stream = Zlib(shader);
            data += Word(static_cast<uint32_t>(block.size())) + block + Word(static_cast<uint32_t>(shader.size())) + "?";
            data += Word(static_cast<uint32_t>(stream.size())) + stream + "??";
            data += Word(static_cast<uint32_t>(shader.size())) + shader;
        }
        Scan scan;
        std::deque<std::string> batches;
        const uint64_t size = DecodeUnrealShaders(data, [&](std::string_view shaders) { batches.emplace_back(shaders); });
        for (const std::string& batch : batches) ScanBytes(batch, scan);
        Require(size == 3 * (UnrealRecord(1, 0).size() + UnrealRecord(5, 0).size() + UnrealRecord(0, 0).size()) && scan.programs.size() == 9, "Unreal shaders");
        Require(scan.formats["Unreal shader"] == 9 && scan.by_content == 0 && scan.alone.size() == 6 && scan.groups.empty(), "Unreal records");
        for (const Program& p : scan.programs) Require(p.constants.starts_with("abcd") && p.constants.size() == 0x20 && ReferenceKey(p).size() == 16, "Unreal constants");
        Require(DecodeUnrealShaders(std::string_view(data).substr(0, 60), [](std::string_view) {}) == 0, "truncated Unreal shader");
    }
    {
        // A ZIP archive with a stored, a deflated and an encrypted member.
        const std::string file = Bnsh(1), packed = Deflate(file);
        std::string data, directory;
        const auto add = [&](const std::string& bytes, uint32_t method, uint32_t flags) {
            std::string local(30, '\0'), central(46, '\0');
            local.replace(0, 4, "PK\3\4");
            Put(local, 26, 3, 2);
            Put(local, 28, 5, 2);
            central.replace(0, 4, "PK\1\2");
            Put(central, 8, flags, 2);
            Put(central, 10, method, 2);
            Put(central, 20, bytes.size(), 4);
            Put(central, 24, file.size(), 4);
            Put(central, 28, 3, 2);
            Put(central, 42, data.size(), 4);
            data += local + "a.bextra" + bytes;
            directory += central + "a.b";
        };
        add(file, 0, 0);
        add(packed, 8, 0);
        add(packed, 8, 1);
        std::string tail(22, '\0');
        tail.replace(0, 4, "PK\5\6");
        Put(tail, 10, 3, 2);
        Put(tail, 12, directory.size(), 4);
        Put(tail, 16, data.size(), 4);
        data += directory + tail;
        const std::vector<ZipMember> members = ZipMembers(data);
        Require(members.size() == 2 && !members[0].deflated && members[1].deflated && data.substr(members[0].offset, members[0].stored) == file, "ZIP members");
        Require(DecodeZipMember(data, members[1]) == file, "ZIP deflate");
        Require(ZipMembers(data.substr(0, data.size() - 40)).empty() && ZipMembers(file).empty(), "not a ZIP");
    }
    {
        // An LZ4 frame whose second block reaches back into the first, and a stored block.
        using namespace VideoCommon::ShaderProfile;
        std::string text;
        for (int i = 0; i < 40; ++i) text += "shader " + std::to_string(i);
        const std::string first = Lz4(text, 100), second{"\x0f\x07\0\0\0", 5}; // 19 bytes from 7 back
        const std::string head = std::string("\x04\x22\x4d\x18\x40\x40\0", 7);
        const std::string frame = head + Word(static_cast<uint32_t>(first.size())) + first + Word(4) + second.substr(0, 4) + Word(0x80000003) + "end" + Word(0);
        std::string expected = std::string(100, '\0') + text;
        for (int i = 0; i < 19; ++i) expected += expected[expected.size() - 7];
        Require(IsLz4Frame(frame) && DecodeLz4Frame(frame) == expected + "end", "LZ4 frame");
        for (const std::string& bad : {frame.substr(0, frame.size() - 5), head + Word(4) + std::string("\x0f\x07\0\0", 4)}) {
            bool refused = false;
            try {
                DecodeLz4Frame(bad);
            } catch (const std::exception&) {
                refused = true;
            }
            Require(refused, "bad LZ4 frame");
        }
    }
    {
        Scan scan;
        ScanBytes(Wrapped(Bnsh(1)), scan);
        Require(scan.errors.empty() && scan.containers == 1 && scan.by_content == 1 && scan.programs.size() == 4, "Switch 1 scan");
        const auto& v = scan.programs[0];
        const auto& f = scan.programs[1];
        const auto& c = scan.programs[2];
        const auto& loose = scan.programs[3];
        Require(v.platform == Switch1 && v.stage == VertexB && f.stage == Fragment && c.stage == Compute && loose.stage == VertexB,
                "stages");
        Require(v.code.size() == ProgramBytes && f.code.size() == ProgramBytes && c.code.size() == 0x18 && loose.code.size() == ProgramBytes,
                "programs run from their header through the self branch");
        Require(v.offset == 0x40 + 0x800 + 0x30 && c.offset == 0x40 + 0xa00 && loose.offset == 0x40 + 0x1000 + 0x30, "offsets");
        Require(!v.control.empty() && loose.control.empty(), "control sections");
        Require(scan.groups.size() == 2 && scan.groups[0] == std::vector<uint32_t>{0, 1} && scan.groups[1] == std::vector<uint32_t>{2},
                "variations give the programs drawn together");
    }
    // The debug view is known by its key, wherever the FSHA is; a variation another pass uses stays.
    for (const bool nine : {false, true}) {
        const auto groups = [&](const std::string& file) {
            Scan scan;
            ScanBytes(std::string(0x80, '\x5a') + file, scan);
            Require(scan.errors.empty() && scan.containers == 1 && scan.programs.size() == 3, "FSHA scan");
            return std::pair(scan.groups.size(), scan.debug_groups);
        };
        Require(groups(Fsha(nine, 0, 1)) == std::pair<size_t, uint64_t>{2, 0}, "no debug view");
        Require(groups(Fsha(nine, 1, 1)) == std::pair<size_t, uint64_t>{1, 1}, "debug view left out");
        Require(groups(Fsha(nine, 1, 0)) == std::pair<size_t, uint64_t>{2, 0}, "debug view shared with a pass");
        std::string unknown = Fsha(nine, 1, 1);
        Put(unknown, 0x08, 0x00050000);
        Require(groups(unknown) == std::pair<size_t, uint64_t>{2, 0}, "unknown FSHA layout");
        std::string bad = Fsha(nine, 1, 1);
        Put(bad, 0x48, 0xfffffff0, 8);
        Scan scan;
        ScanBytes(bad, scan);
        Require(scan.errors.size() == 1 && scan.groups.size() == 2, "unreadable FSHA keeps every group");
    }
    {
        // Switch 2: the control version names the platform; the code area is kept whole.
        Scan scan;
        ScanBytes(Bnsh(0xc9), scan);
        Require(scan.errors.empty() && scan.programs.size() == 3 && scan.programs[0].platform == Switch2 &&
                    scan.programs[0].code.size() == 0x100 && scan.by_content == 0,
                "Switch 2 BNSH");
    }
    {
        // A BNSH that does not read back is reported, gives no variation, and its graphics programs
        // are still found by content.
        for (const auto& bad : {Bnsh(7), Bnsh(1, 5)}) {
            Scan scan;
            ScanBytes(bad, scan);
            Require(scan.errors.size() == 1 && scan.containers == 0 && scan.groups.empty() && scan.by_content == 2 &&
                        scan.programs.size() == 2,
                    "unreadable BNSH");
        }
        auto truncated = Bnsh(1);
        truncated.resize(0x900);
        Scan scan;
        ScanBytes(truncated, scan);
        Require(scan.containers == 0 && scan.by_content == 1, "BNSH larger than the data");
    }
    {
        std::string none(0x200, '\0');
        Require(ProgramSize(none) == 0, "no self branch");
        Put(none, 0x48, SelfBranch, 8);
        Require(ProgramSize(none) == 0x50, "self branch ends the program");
        Require(HeaderStage(none.substr(0, 0x50)) == 0xff, "zero header is no program");
    }
    for (const bool nvn2 : {false, true}) {
        Scan scan;
        const std::string bahs = Bahs(nvn2); // the programs point into it
        ScanBytes(bahs, scan);
        Require(scan.errors.empty() && scan.formats["BAHS"] == 1 && scan.programs.size() == 5, "BAHS");
        const uint8_t stages[]{VertexB, Fragment, VertexB, Fragment, Compute};
        for (size_t i = 0; i < 5; ++i) {
            const Program& p = scan.programs[i];
            Require(p.platform == (nvn2 ? Switch2 : Switch1) && p.stage == stages[i] && p.area.size() == 0x100 &&
                        p.code.size() == (nvn2 ? 0xc0 : i == 4 ? 0x18 : ProgramBytes) && ReferenceKey(p).size() == 16,
                    "BAHS program");
            if (!nvn2) Require(p.constants.size() == 0x20, "BAHS constants");
        }
        Require(scan.groups == std::vector<std::vector<uint32_t>>{{0, 1}, {2, 3}}, "BAHS programs give the binaries drawn together");
        // A program array that does not read back gives no pair, and the programs stay.
        Scan unpaired;
        ScanBytes(Bahs(nvn2, 6), unpaired);
        Require(unpaired.programs.size() == 5 && unpaired.groups.empty(), "BAHS with a bad program array");
    }
    {
        Scan scan;
        std::string reflection = Bahs(false);
        for (size_t at = 0; (at = reflection.find("\x34\x12\x76\x98", at)) != std::string::npos;) reflection[at] = 0;
        ScanBytes(reflection, scan);
        Require(scan.errors.empty() && scan.formats.empty(), "BAHS reflection data");
        std::string bad = Bahs(false);
        Put(bad, 0x140, 0x90, 4);
        Scan broken;
        ScanBytes(bad, broken);
        Require(broken.errors.size() == 1 && broken.formats.empty() && broken.by_content == 4, "BAHS with a bad binary array");
    }
    {
        // Streams of unknown packs: each kind is undone, neighbours are joined, noise is ignored.
        const std::string file = Bnsh(1);
        const std::string first = file.substr(0, 0x700), second = file.substr(0x700);
        const auto found = [&](const std::string& data) {
            Scan scan;
            const StreamReport report = DecodeStreams(data, {}, [&](std::string_view bytes) { ScanBytes(bytes, scan); });
            return std::pair{scan.programs.size(), report};
        };
        const std::string noise = std::string("xx\x78\x9c\x78\x01\x28\xb5\x2f\xfd", 10) + std::string(64, '\x78');
        for (std::string (*const pack)(const std::string&) : {Zlib, ZstdStream}) {
            const auto [programs, report] = found(noise + pack(first) + pack(second) + noise);
            Require(programs == 3 && report.zlib + report.zstd == 2 && report.decoded_bytes == file.size(), "streams");
        }
        Require(found(Zlib(file).substr(0, 100)).first == 0, "truncated stream");
        Require(VideoCommon::ShaderProfile::DecodeZstdStream(ZstdStream(file), nullptr, 0x1000) == file, "zstd stream at its limit");
        bool refused = false;
        try {
            VideoCommon::ShaderProfile::DecodeZstdStream(ZstdStream(file), nullptr, 0xfff);
        } catch (const std::exception&) {
            refused = true;
        }
        Require(refused, "zstd stream past its limit");
    }
    std::cout << "BNSH variations, Unity and GLSLC programs, Switch 1 and 2 programs, content scan and bad containers checked\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
