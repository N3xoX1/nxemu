// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Finds the shader programs a game ships, from its files alone, for Switch 1 and Switch 2.
// Three ways, used together:
// - Containers: BNSH files (alone, in BFSHA archives or inside any other data) list each
//   program with its stage and the programs drawn together (a variation). One reader serves
//   every NVN version: the layout is the same, the control section's version tells the platform.
//   CGSB, SHN (SHDROUNC) and AGL BAHS files list their programs the same way.
// - Bare programs: engines that keep no container store an NVN2 control section followed by its
//   code (Kirby Air Riders' asset packs, RE Engine and Koei Tecmo archives), or a Switch 1 one
//   (Bayonetta 3); Next Level Games keep all the sections and all the codes apart.
// - Content: a Switch 1 graphics program starts with NVN's code header (0x12345678, then its
//   program header 0x30 bytes later), so programs of containers we do not know are found too.
// Compressed streams inside data no reader knows (zstd frames, zlib streams) can be undone
// first with DecodeStreams.
namespace VideoCommon::ShaderProfile
{
class ZstdDictionary;
}
namespace VideoCommon::ShaderProfile::Harvest
{
// Portable stages (docs/nxshader-format.md).
enum Stage : uint8_t
{
    VertexA, VertexB, TessControl, TessEval, Geometry, Fragment, Compute, Task, Mesh
};
inline constexpr uint8_t Switch1 = 1, Switch2 = 2;
// How a Switch 2 control section starts.
inline constexpr std::string_view Nvn2ControlMagic{"\x34\x12\x76\x98\xc9\0\0\0", 8};
// How a shader file of Star Fox on Switch 2 starts.
inline constexpr std::string_view ViperMagic{"\x91\x68\x86\x19", 4};
struct Program
{
    uint8_t platform{};
    uint8_t stage{};
    // Switch 1: the bytes the GPU runs from the program's start address, as the emulator reads
    // them (program header included for graphics) through the self branch that ends them.
    // Switch 2: the code area the control section sizes (its instruction allocation).
    std::string_view code;
    std::string_view control; // NVN control section; empty when found by content
    // The whole code area the control section sizes; empty when found by content.
    std::string_view area;
    // Switch 1 from a BNSH: the program's own constants (constant bank 1), which the NVN control
    // section places after the code (offset at +0x700, code area size at +0x704).
    std::string_view constants;
    size_t offset{};          // of code in the scanned bytes, or in the decoded bytes it comes from
    // Unreal Engine: what precedes the code area, which names the program's inputs or outputs.
    std::string_view names;
};
struct Scan
{
    std::vector<Program> programs;
    // Programs drawn together: one variation, as indices into programs.
    std::vector<std::vector<uint32_t>> groups;
    // Graphics programs stored one by one, where nothing tells which ones are drawn together.
    std::vector<uint32_t> alone;
    // Variations of a debug view, which no retail game shows: their programs are there, not their groups.
    uint64_t debug_groups{};
    uint64_t containers{}, by_content{}, bare{};
    std::map<std::string, uint64_t> formats; // containers read, by kind
    std::vector<std::string> errors;
    // Decoded bytes some programs point into (SHN blocks); they live as long as the scan.
    std::deque<std::string> storage;
};
// Adds the programs found in these bytes to `out`: a CGSB, SHN or BAHS file when the bytes start
// with one, BNSH files and bare NVN2 programs anywhere, and Switch 1 graphics programs by content.
void ScanBytes(std::string_view data, Scan & out);
// The name public shader lists (nxnative and the projects built on it) give a program: 16 hex
// digits over its control section and code area. Empty for a program found by content.
std::string ReferenceKey(const Program & program);
// Bytes from a program's start through its self branch, as the emulator sizes it; 0 when
// there is none in the first MiB.
size_t ProgramSize(std::string_view code);
// Whether these 80 bytes read as a Maxwell program header; its stage, else 0xff.
uint8_t HeaderStage(std::string_view header);

// Whether these bytes start like audio, video or a picture: no program hides in them.
bool IsMedia(std::string_view data);
struct StreamReport
{
    uint64_t zstd{}, zlib{}, decoded_bytes{}, failed{};
};
using DictionaryLookup = std::function<const ZstdDictionary *(unsigned id)>;
// Undoes the compressed streams found anywhere in `data`: zstd frames (with the game's
// dictionaries) and zlib streams (Monolith xbc1 blocks, Unreal pak blocks, FromSoftware DCX...).
// A stream counts only when it decodes to its end. Streams that follow each other are joined, so
// a program split over fixed-size blocks reads whole; `decoded` sees each run, at most about
// 64 MiB at a time.
StreamReport DecodeStreams(std::string_view data, const DictionaryLookup & dictionary,
                           const std::function<void(std::string_view)> & decoded);
// Unreal Engine keeps each shader of its packages compressed on its own, as a byte array with its
// length before it: a zlib stream, or since 4.26 an LZ4 block with the decoded size after it.
// `decoded` sees the shaders found in `data`, many at a time. Returns the decoded size.
uint64_t DecodeUnrealShaders(std::string_view data, const std::function<void(std::string_view)> & decoded);
// The members of an archive known by its magic, as (offset, size) in `data`: SARC (either byte
// order) and BND4. Empty when the bytes are neither.
std::vector<std::pair<uint64_t, uint64_t>> ArchiveMembers(std::string_view data);
// The members of a ZIP archive, which some engines name .pak: stored or deflated ones only.
struct ZipMember
{
    uint64_t offset, stored, size;
    bool deflated;
    std::string name;
};
std::vector<ZipMember> ZipMembers(std::string_view data);
std::string DecodeZipMember(std::string_view data, const ZipMember & member);
// Unpacks a FromSoftware DCX file (zstd or deflate). Throws when the bytes are not one.
std::string DecodeDcx(std::string_view data);
// The files of a RE Engine pak (KPKA), whose names are only known as hashes. `path` is the same
// in a pak and in the patches that replace the file.
struct PakEntry
{
    uint64_t path, offset, stored, size;
    uint32_t compression; // 0 none, 1 deflate, 2 zstd
};
constexpr size_t PakHeaderSize = 16, PakEntrySize = 0x30;
// The entry count from the pak's first bytes; 0 when it is not a pak that can be read.
uint32_t PakEntryCount(std::string_view header);
PakEntry ReadPakEntry(std::string_view entry);
// Whether an entry that starts with `head` is a shader definition; only its start is decoded.
bool IsPakShader(const PakEntry & entry, std::string_view head);
std::string DecodePakEntry(const PakEntry & entry, std::string_view data);
} // namespace VideoCommon::ShaderProfile::Harvest
