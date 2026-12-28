// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_archives.h"
#include "yuzu_video_core/shader_profile_bytes.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <zlib.h>
#include <zstd.h>

namespace VideoCommon::ShaderProfile::Harvest
{
namespace
{
constexpr uint64_t SelfBranchA = 0xE2400FFFFF87000FULL, SelfBranchB = 0xE2400FFFFF07000FULL;
constexpr size_t MaxProgram = 0x100000;
constexpr uint32_t CodeHeaderMagic = 0x12345678;   // NVN code header, before a Switch 1 graphics program
constexpr size_t CodeHeaderSize = 0x30;
constexpr uint32_t ComputeHeaderMagic = 0x12345679; // before some compute programs, which start 0x100 bytes later
constexpr size_t ComputeHeaderSize = 0x100;
constexpr uint32_t ControlMagic = 0x98761234;      // NVN control section
constexpr uint32_t Nvn1Control = 1, Nvn2Control = 0xc9;
constexpr size_t BnshMinimum = 0x98;
constexpr std::string_view BnshMagic{"BNSH\0\0\0\0", 8};
// NVN2 control section: +0x30 its own size, +0x40 the code's instruction allocation, +0x44 the
// whole code allocation, +0x56 the stage (NVN order: vertex, fragment, geometry, tessellation
// control and evaluation, compute, task, mesh).
constexpr size_t Nvn2OwnSize = 0x30, Nvn2CodeSize = 0x40, Nvn2Allocation = 0x44, Nvn2StageByte = 0x56;
constexpr size_t Nvn2MinimumControl = 0x58;
constexpr size_t Nvn1Allocation = 0x704;      // whole code allocation in a Switch 1 control section
constexpr size_t MaxRun = 64 * 1024 * 1024, MaxStream = Inflater::MaxStream;

using Bad = BadData;
using Ranges = std::vector<std::pair<size_t, size_t>>;

size_t Find(std::string_view data, std::string_view what, size_t from)
{
    while (from < data.size())
    {
        const void * hit = std::memchr(data.data() + from, what[0], data.size() - from);
        if (!hit) return std::string_view::npos;
        const size_t at = static_cast<size_t>(static_cast<const char *>(hit) - data.data());
        if (data.substr(at, what.size()) == what) return at;
        from = at + 1;
    }
    return std::string_view::npos;
}
// Whether `at` lies in one of the sorted ranges; `cursor` walks them forward.
bool Inside(const Ranges & ranges, size_t & cursor, size_t at)
{
    while (cursor < ranges.size() && ranges[cursor].second <= at) ++cursor;
    return cursor < ranges.size() && ranges[cursor].first <= at;
}

// A Switch 1 program cut from a code area, after its code header.
std::string_view Switch1Program(std::string_view code, bool graphics)
{
    if (graphics)
    {
        if (code.size() < CodeHeaderSize + 0x50 || Load<uint32_t>(code, 0) != CodeHeaderMagic) throw Bad("no NVN code header");
        code.remove_prefix(CodeHeaderSize);
    }
    else if (code.size() > ComputeHeaderSize && Load<uint32_t>(code, 0) == ComputeHeaderMagic)
        code.remove_prefix(ComputeHeaderSize);
    const size_t size = ProgramSize(code);
    if (size == 0 || (graphics && size <= 0x50)) throw Bad("no self branch");
    return code.substr(0, size);
}

// A program a container lists with its stage, its code area and its control section; the
// control's version tells the platform. `base` is where `data` (which holds code) starts.
Program Native(uint8_t stage, std::string_view data, std::string_view code, std::string_view control, size_t base)
{
    if (control.size() < 8 || Load<uint32_t>(control, 0) != ControlMagic) throw Bad("stage without an NVN control section");
    Program p{};
    p.stage = stage;
    p.control = control;
    const uint32_t control_version = Load<uint32_t>(control, 4);
    if (control_version == Nvn1Control)
    {
        if (stage >= Task) throw Bad("Switch 1 task or mesh stage");
        const bool graphics = stage != Compute;
        const std::string_view cut = Switch1Program(code, graphics);
        if (graphics && HeaderStage(cut.substr(0, 0x50)) != stage) throw Bad("stage disagrees with the program header");
        p.platform = Switch1;
        p.offset = base + static_cast<size_t>(cut.data() - data.data());
        p.code = cut;
        if (control.size() >= Nvn1Allocation + 4)
            if (const uint32_t at = Load<uint32_t>(control, 0x700), end = Load<uint32_t>(control, Nvn1Allocation); at <= end && end <= code.size())
            {
                p.constants = code.substr(at, end - at);
                p.area = code.substr(0, end);
            }
    }
    else if (control_version == Nvn2Control)
    {
        p.platform = Switch2;
        p.offset = base + static_cast<size_t>(code.data() - data.data());
        p.code = p.area = code;
    }
    else
        throw Bad("unknown NVN control version");
    return p;
}

// Switch 2 code checked against its stage: graphics, task and mesh programs start with a
// program header (task: vertex type, mesh: vertex or tessellation evaluation type).
bool Switch2CodeFits(uint8_t stage, std::string_view code)
{
    if (stage == Compute) return code.size() >= 16 && code.size() % 16 == 0;
    if (code.size() <= 0x80 || (code.size() - 0x80) % 16) return false;
    const uint32_t type = (Load<uint32_t>(code, 0) >> 10) & 15;
    switch (stage)
    {
    case VertexB: return type == 1;
    case TessControl: return type == 2;
    case TessEval: return type == 3;
    case Geometry: return type == 4;
    case Fragment: return type == 5;
    case Task: return type == 1;
    case Mesh: return type == 1 || type == 3;
    default: return false;
    }
}
uint8_t Nvn2Stage(uint8_t byte)
{
    constexpr std::array<uint8_t, 8> stages{VertexB, Fragment, Geometry, TessControl, TessEval, Compute, Task, Mesh};
    return byte < stages.size() ? stages[byte] : 0xff;
}

// The BNSH variations of an FSHA file that only its debug view uses, as offsets from its start.
// Nintendo's gsys gives every material a program per pass, with the pass in the program's key:
// material, depth, G-buffer, translucent depth, and "visualize", by far the largest of them.
// Two layouts are known: 3.1 (Mario Kart 8 Deluxe, Breath of the Wild) and 9.0 (Tears of the
// Kingdom). The models start at +0x48, their count is at the end of the archive header. An option
// is 0x28 bytes: its name, its choices, then where the choice is in the key of a program.
std::set<uint64_t> DebugVariations(std::string_view fsha)
{
    struct Layout
    {
        uint64_t count, model, programs, program, counts;
        uint64_t option_word, option_shift;
    };
    static constexpr Layout Old{0x70, 0xc0, 0x60, 0x30, 0xa8, 0x1e, 0x1f}, New{0x78, 0x100, 0x88, 0x40, 0xe4, 0x24, 0x25};
    const uint32_t version = Load<uint32_t>(fsha, 8);
    if (version != 0x00030001 && version != 0x00090000) return {};
    const Layout & layout = version == 0x00030001 ? Old : New;
    const auto text = [&](uint64_t at) { return Sub(fsha, at + 2, Load<uint16_t>(fsha, at)); };
    const auto byte = [&](uint64_t at) { return static_cast<uint8_t>(Sub(fsha, at, 1)[0]); };
    std::set<uint64_t> debug, used;
    const uint64_t models = Load<uint64_t>(fsha, 0x48);
    for (uint64_t index = 0; index < Load<uint16_t>(fsha, layout.count); ++index)
    {
        const uint64_t model = models + index * layout.model, options = Load<uint64_t>(fsha, model + 0x18);
        const uint64_t programs = Load<uint64_t>(fsha, model + layout.programs), keys = Load<uint64_t>(fsha, model + layout.programs + 8);
        const uint32_t option_count = Load<uint16_t>(fsha, model + layout.counts + 2);
        const uint32_t program_count = Load<uint16_t>(fsha, model + layout.counts + 4);
        const uint64_t widths = model + layout.counts + (version == 0x00030001 ? 8 : 6);
        const uint64_t words = uint64_t{byte(widths)} + byte(widths + 1);
        uint64_t word{};
        uint32_t mask{}, shift{}, value{};
        for (uint64_t option = options; option < options + uint64_t{option_count} * 0x28; option += 0x28)
        {
            if (text(Load<uint64_t>(fsha, option)) != "gsys_assign_type") continue;
            const uint64_t choices = Load<uint64_t>(fsha, option + 8);
            for (uint32_t choice = 0; choice < Load<uint32_t>(fsha, choices + 4); ++choice)
                if (text(Load<uint64_t>(fsha, choices + 0x20 + uint64_t{choice} * 0x10)) == "gsys_assign_visualize")
                {
                    word = byte(option + layout.option_word);
                    shift = byte(option + layout.option_shift);
                    mask = Load<uint32_t>(fsha, option + 0x20);
                    value = choice;
                }
        }
        if (mask != 0 && (word >= words || shift > 31)) throw Bad("unknown FSHA program key");
        for (uint64_t program = 0; program < program_count; ++program)
        {
            const uint64_t variation = Load<uint64_t>(fsha, programs + program * layout.program + (version == 0x00030001 ? 0x10 : 0x20));
            const bool view = mask != 0 && (Load<uint32_t>(fsha, keys + (program * words + word) * 4) & mask) >> shift == value;
            (view ? debug : used).insert(variation);
        }
    }
    std::erase_if(debug, [&](uint64_t variation) { return used.contains(variation); });
    return debug;
}

// One BNSH file. The layout is the same for every NVN version: +0x60 'grsc', +0x7c variation
// count, +0x80 the variation table (0x40 bytes each, the program at +0x10). A program has six
// stage records from +0x08 (vertex, tessellation control and evaluation, geometry, fragment,
// compute) and, in NVN2's 1.4.2 layout with program type 2, task and mesh at +0x40 and +0x48. A
// stage record has its control section at +0x08, its code at +0x10, then the code and control
// sizes as uint32_t at +0x18 and +0x1c. Offsets count from the BNSH start.
void Bnsh(std::string_view bnsh, size_t base, const std::set<uint64_t> & debug, Scan & out)
{
    if (Sub(bnsh, 0x60, 4) != "grsc" || Load<uint16_t>(bnsh, 0xc) != 0xfeff) throw Bad("not a little-endian BNSH");
    const std::array<uint8_t, 4> version{static_cast<uint8_t>(bnsh[8]), static_cast<uint8_t>(bnsh[9]), static_cast<uint8_t>(bnsh[10]), static_cast<uint8_t>(bnsh[11])};
    const bool task_mesh = version == std::array<uint8_t, 4>{1, 4, 2, 0};
    const uint32_t count = Load<uint32_t>(bnsh, 0x7c);
    const uint64_t table = Load<uint64_t>(bnsh, 0x80);
    Sub(bnsh, table, uint64_t{count} * 0x40);
    std::vector<Program> found;
    std::vector<std::vector<uint32_t>> groups;
    uint64_t debug_groups{};
    for (uint32_t variation = 0; variation < count; ++variation)
    {
        const uint64_t program = Load<uint64_t>(bnsh, table + uint64_t{variation} * 0x40 + 0x10);
        if (program == 0) continue;
        std::vector<std::pair<uint64_t, uint8_t>> slots{{0x08, VertexB}, {0x10, TessControl}, {0x18, TessEval},
                                              {0x20, Geometry}, {0x28, Fragment}, {0x30, Compute}};
        if (task_mesh && Load<uint64_t>(bnsh, program) == 2)
        {
            slots.emplace_back(0x40, Task);
            slots.emplace_back(0x48, Mesh);
        }
        std::vector<uint32_t> group;
        for (const auto & [slot, stage] : slots)
        {
            const uint64_t record = Load<uint64_t>(bnsh, program + slot);
            if (record == 0) continue;
            const uint64_t control_offset = Load<uint64_t>(bnsh, record + 0x08), code_offset = Load<uint64_t>(bnsh, record + 0x10);
            const uint32_t code_size = Load<uint32_t>(bnsh, record + 0x18), control_size = Load<uint32_t>(bnsh, record + 0x1c);
            group.push_back(static_cast<uint32_t>(out.programs.size() + found.size()));
            found.push_back(Native(stage, bnsh, Sub(bnsh, code_offset, code_size), Sub(bnsh, control_offset, control_size), base));
        }
        if (debug.contains(base + table + uint64_t{variation} * 0x40)) ++debug_groups;
        else if (!group.empty()) groups.push_back(std::move(group));
    }
    // A BNSH is kept whole or not at all.
    out.programs.insert(out.programs.end(), found.begin(), found.end());
    for (std::vector<uint32_t> & group : groups) out.groups.push_back(std::move(group));
    ++out.containers;
    out.debug_groups += debug_groups;
    ++out.formats["BNSH"];
}

// A CGSB file: programs of one stage (uint16_t at +0xa: vertex, tessellation control and evaluation,
// geometry, fragment, compute, task, mesh), up to 16, from a table at +0x10 of 80-byte records
// ("NVN " 1, then code offset and size at +0x10 and +0x18, control at +0x20 and +0x28, uint64_t).
void Cgsb(std::string_view data, Scan & out)
{
    if (Sub(data, 0, 8) != std::string_view{"CGSB\x33\x22\x11\0", 8}) throw Bad("unknown CGSB version");
    const uint16_t count = Load<uint16_t>(data, 8), stage_index = Load<uint16_t>(data, 10);
    const uint64_t table = Load<uint64_t>(data, 16);
    constexpr std::array<uint8_t, 8> stages{VertexB, TessControl, TessEval, Geometry, Fragment, Compute, Task, Mesh};
    if (count < 1 || count > 16 || stage_index >= stages.size()) throw Bad("bad CGSB count or stage");
    std::vector<Program> found;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint64_t record = table + uint64_t{i} * 80;
        if (Sub(data, record, 8) != std::string_view{"NVN \1\0\0\0", 8}) throw Bad("unknown CGSB platform");
        const std::string_view code = Sub(data, Load<uint64_t>(data, record + 16), Load<uint64_t>(data, record + 24));
        const std::string_view control = Sub(data, Load<uint64_t>(data, record + 32), Load<uint64_t>(data, record + 40));
        found.push_back(Native(stages[stage_index], data, code, control, 0));
    }
    // One stage a file: what a program is drawn with is found as for those stored one by one.
    if (stages[stage_index] != Compute)
        for (uint32_t i = 0; i < count; ++i) out.alone.push_back(static_cast<uint32_t>(out.programs.size()) + i);
    out.programs.insert(out.programs.end(), found.begin(), found.end());
    ++out.containers;
    ++out.formats["CGSB"];
}

// An SHN file: two LZ4 blocks (descriptors at +4 and +0x24: offset, compressed and decoded size),
// SHDROUNC metadata and a code pool. Each variation (table pointer at +0x30 + 80 * variation)
// has nine 80-byte stage records: code offset in the pool, control offset in the metadata, then
// code and control sizes at +0x40 and +0x44. Records 0, 1 and 2 are vertex, fragment and compute.
void Shn(std::string_view data, Scan & out)
{
    std::array<std::string_view, 2> blocks;
    for (size_t i = 0; i < 2; ++i)
    {
        const uint64_t descriptor = i == 0 ? 4 : 36;
        const uint32_t offset = Load<uint32_t>(data, descriptor), compressed = Load<uint32_t>(data, descriptor + 4), size = Load<uint32_t>(data, descriptor + 8);
        try
        {
            blocks[i] = out.storage.emplace_back(DecodeLz4(Sub(data, offset, compressed), size));
        }
        catch (const std::runtime_error & error)
        {
            throw Bad(error.what());
        }
    }
    const std::string_view meta = blocks[0], pool = blocks[1];
    if (meta.size() < 64 || meta.substr(0, 8) != "SHDROUNC") throw Bad("unknown SHN metadata");
    const uint32_t version = Load<uint32_t>(meta, 8), variations = Load<uint32_t>(meta, 12);
    if (version != 20241128 || variations < 1 || variations > 65536) throw Bad("unknown SHDROUNC version");
    constexpr std::array<uint8_t, 3> stages{VertexB, Fragment, Compute};
    std::vector<Program> found;
    std::vector<std::vector<uint32_t>> groups;
    for (uint32_t variation = 0; variation < variations; ++variation)
    {
        const uint64_t table = Load<uint64_t>(meta, 48 + uint64_t{variation} * 80);
        std::vector<uint32_t> group;
        for (uint32_t index = 0; index < stages.size(); ++index)
        {
            const uint64_t record = table + uint64_t{index} * 80;
            const uint32_t code_size = Load<uint32_t>(meta, record + 64), control_size = Load<uint32_t>(meta, record + 68);
            if (code_size == 0 && control_size == 0) continue;
            const std::string_view code = Sub(pool, Load<uint64_t>(meta, record), code_size);
            const std::string_view control = Sub(meta, Load<uint64_t>(meta, record + 8), control_size);
            group.push_back(static_cast<uint32_t>(out.programs.size() + found.size()));
            found.push_back(Native(stages[index], pool, code, control, 0));
        }
        if (!group.empty()) groups.push_back(std::move(group));
    }
    out.programs.insert(out.programs.end(), found.begin(), found.end());
    for (std::vector<uint32_t> & group : groups) out.groups.push_back(std::move(group));
    ++out.containers;
    ++out.formats["SHN"];
}

// An AGL BAHS file, for either platform: the code region's size and offset at +0x18 and +0x1c,
// and before it a binary array (size, count, then records: length, kind, two words and an entry)
// followed by a program array (size, count, then records: length, name length, stage mask, first
// binary, name and macros). An entry has the code offset in the region (uint64_t), then the control
// section's size and its distance from the entry (int32_t). The array's place depends on the version,
// so it is found from its first entry and kept only when both arrays read back.
struct BahsEntry
{
    std::string_view control, code;
};
std::optional<BahsEntry> ReadBahsEntry(std::string_view data, uint64_t at, uint64_t region, uint64_t region_size)
{
    const uint64_t code = Load<uint64_t>(data, at);
    const uint32_t size = Load<uint32_t>(data, at + 8);
    if (code >= region_size || code % 0x100 != 0 || size < Nvn2MinimumControl || size >= 0x10000) return {};
    const int64_t where = static_cast<int64_t>(at) + Load<int32_t>(data, at + 12);
    if (where < 0 || static_cast<uint64_t>(where) + size > region) return {};
    const std::string_view control = data.substr(static_cast<size_t>(where), size);
    if (Load<uint32_t>(control, 0) != ControlMagic) return {};
    const bool nvn2 = Load<uint32_t>(control, 4) == Nvn2Control;
    if (!nvn2 && size < Nvn1Allocation + 4) return {};
    const uint32_t area = Load<uint32_t>(control, nvn2 ? Nvn2Allocation : Nvn1Allocation);
    if (area == 0 || area > region_size - code) return {};
    return BahsEntry{control, data.substr(static_cast<size_t>(region + code), area)};
}
void Bahs(std::string_view data, Scan & out)
{
    const uint64_t region_size = Load<uint32_t>(data, 24), region = Load<uint32_t>(data, 28);
    if (region < 0x40 || region > data.size() || region_size > data.size() - region) throw Bad("bad BAHS code region");
    struct Record
    {
        uint64_t entry;
        uint32_t kind;
    };
    std::vector<Record> records;
    uint64_t end = 0;
    // The records of the array whose first entry is at `first`; none unless they fill it exactly.
    const auto read_array = [&](uint64_t first) {
        records.clear();
        const uint64_t array = first - 0x18, count = Load<uint32_t>(data, array + 4);
        end = array + Load<uint32_t>(data, array);
        if (end > region || count == 0 || count > (end - array) / 0x20) return false;
        uint64_t at = array + 8;
        for (uint64_t i = 0; i < count; ++i)
        {
            if (at + 0x20 > end) return false;
            const uint32_t length = Load<uint32_t>(data, at);
            if (length < 0x20) return false;
            records.push_back({at + 0x10, Load<uint32_t>(data, at + 4)});
            at += length;
        }
        return at == end;
    };
    bool found = false;
    for (uint64_t at = 0x38; !found && at + 16 <= region; at += 4)
        found = ReadBahsEntry(data, at, region, region_size) && read_array(at);
    if (!found)
    {
        // Files of reflection data share the magic and hold no program.
        if (Find(data.substr(0, region), std::string_view{"\x34\x12\x76\x98", 4}, 0) == std::string_view::npos) return;
        throw Bad("no BAHS binary array");
    }
    std::vector<Program> programs;
    std::vector<uint32_t> index(records.size(), ~uint32_t{});
    for (size_t i = 0; i < records.size(); ++i)
    {
        const std::optional<BahsEntry> entry = ReadBahsEntry(data, records[i].entry, region, region_size);
        if (!entry) continue;
        const bool nvn2 = Load<uint32_t>(entry->control, 4) == Nvn2Control;
        uint8_t stage = Compute;
        std::string_view code = entry->code;
        if (nvn2)
        {
            stage = Nvn2Stage(static_cast<uint8_t>(entry->control[Nvn2StageByte]));
            code = Sub(code, 0, Load<uint32_t>(entry->control, Nvn2CodeSize));
            if (stage == 0xff || !Switch2CodeFits(stage, code)) throw Bad("BAHS stage disagrees with its code");
        }
        else if (Load<uint32_t>(code, 0) == CodeHeaderMagic)
            stage = HeaderStage(Sub(code, CodeHeaderSize, 0x50));
        if (stage == 0xff) throw Bad("BAHS code without a program header");
        index[i] = static_cast<uint32_t>(out.programs.size() + programs.size());
        programs.push_back(Native(stage, data, code, entry->control, 0));
        programs.back().area = entry->code;
    }
    out.programs.insert(out.programs.end(), programs.begin(), programs.end());
    ++out.containers;
    ++out.formats["BAHS"];

    // A program's binaries run from its first to the next program's; its n-th vertex and n-th
    // fragment binaries are drawn together.
    if (end + 8 > region) return;
    const uint64_t stop = end + Load<uint32_t>(data, end), count = Load<uint32_t>(data, end + 4);
    if (stop > region || count == 0 || count > (stop - end) / 16) return;
    std::vector<uint32_t> firsts;
    uint64_t at = end + 8;
    for (uint64_t i = 0; i < count; ++i)
    {
        if (at + 16 > stop) return;
        const uint32_t length = Load<uint32_t>(data, at), first = Load<uint32_t>(data, at + 12);
        if (length < 16 || first > records.size() || (!firsts.empty() && first < firsts.back())) return;
        firsts.push_back(first);
        at += length;
    }
    if (at != stop) return;
    firsts.push_back(static_cast<uint32_t>(records.size()));
    for (size_t program = 0; program + 1 < firsts.size(); ++program)
    {
        std::array<std::vector<uint32_t>, 2> stages;
        for (uint32_t i = firsts[program]; i < firsts[program + 1]; ++i)
            if (records[i].kind < stages.size()) stages[records[i].kind].push_back(index[i]);
        for (size_t i = 0; i < std::min(stages[0].size(), stages[1].size()); ++i)
            if (stages[0][i] != ~uint32_t{} && stages[1][i] != ~uint32_t{}) out.groups.push_back({stages[0][i], stages[1][i]});
    }
}

// A Switch 1 program no container lists: its control section, which has its own size, with the code
// right after it, or all the controls and all the codes apart in the same order (Next Level Games).
// The control says where the program's constants are.
struct Switch1Control
{
    size_t at{};
    uint32_t own{}, constants{}, area{}, start{}; // start 0: a compute program without a header
    static std::optional<Switch1Control> Read(std::string_view data, size_t at)
    {
        constexpr size_t OwnSize = 0x20, Constants = 0x700, CodeStart = 0x708, Minimum = 0x70c, Maximum = 0x2000;
        if (data.size() - at < Minimum) return {};
        const Switch1Control control{at, Load<uint32_t>(data, at + OwnSize), Load<uint32_t>(data, at + Constants), Load<uint32_t>(data, at + Nvn1Allocation), Load<uint32_t>(data, at + CodeStart)};
        if (control.own < Minimum || control.own > Maximum || control.own > data.size() - at) return {};
        if ((control.start != 0 && control.start != CodeHeaderSize && control.start != ComputeHeaderSize) || control.area == 0 || control.area < control.start) return {};
        return control;
    }
    // Whether each part has its length before it (uint32_t), wherever it starts, as in MonoGame's effects.
    bool HasLengths(std::string_view data) const
    {
        return at >= 4 && data.size() - at - own >= 4 && Load<uint32_t>(data, at - 4) == own && Load<uint32_t>(data, at + own) == area;
    }
    bool Fits(std::string_view data, size_t code) const
    {
        if (code > data.size() || area > data.size() - code) return false;
        if (start != 0) return Load<uint32_t>(data, code) == (start == CodeHeaderSize ? CodeHeaderMagic : ComputeHeaderMagic);
        // Nothing marks its start: it has to end where its constants begin, on a multiple of 0x100.
        const size_t size = ProgramSize(data.substr(code, area));
        return size != 0 && size <= constants && constants - size < 0x100;
    }
};
void AddBareSwitch1(std::string_view data, const Switch1Control & control, size_t code_at, Ranges & found, Scan & out)
{
    try
    {
        const std::string_view code = data.substr(code_at, control.area);
        const uint8_t stage = control.start == CodeHeaderSize ? HeaderStage(Sub(code, CodeHeaderSize, 0x50)) : uint8_t{Compute};
        if (stage == 0xff) return;
        out.programs.push_back(Native(stage, data, code, data.substr(control.at, control.own), 0));
    }
    catch (const Bad &)
    {
        return;
    }
    out.alone.push_back(static_cast<uint32_t>(out.programs.size() - 1));
    ++out.bare;
    found.emplace_back(control.at, control.at + control.own);
    // Not the whole area: it can hold a second program.
    const Program & program = out.programs.back();
    found.emplace_back(code_at, program.offset + program.code.size());
}
// `controls` have no code beside them: pairs them with the codes no control was found for, when
// there are as many and the space each code takes is the one its control says. Codes without a header
// are where the code before them ends.
void PairApart(std::string_view data, const std::vector<Switch1Control> & controls, Ranges parsed, Ranges & found, Scan & out)
{
    if (controls.empty()) return;
    parsed.insert(parsed.end(), found.begin(), found.end());
    std::ranges::sort(parsed);
    std::vector<size_t> codes;
    size_t range = 0;
    constexpr std::string_view magic{"\x56\x34\x12", 3}; // after 0x78 or 0x79
    for (size_t at = Find(data, magic, 1); at != std::string_view::npos; at = Find(data, magic, at + 1))
        if (const size_t code = at - 1; code % 4 == 0 && (data[code] == 0x78 || data[code] == 0x79) && !Inside(parsed, range, code)) codes.push_back(code);
    constexpr size_t Alignment = 0x100;
    std::vector<size_t> places;
    size_t used = 0, exact = 0, end = 0;
    for (const Switch1Control & control : controls)
    {
        if (control.start != 0 && used == codes.size()) return;
        const size_t place = control.start != 0 ? codes[used++] : end;
        if ((places.empty() && control.start == 0) || (!places.empty() && place < places.back() + controls[places.size() - 1].area) || !control.Fits(data, place)) return;
        exact += places.empty() || place == end;
        places.push_back(place);
        end = place + (size_t{control.area} + Alignment - 1) / Alignment * Alignment;
    }
    if (used != codes.size() || exact < places.size() - places.size() / 10) return;
    for (size_t i = 0; i < places.size(); ++i) AddBareSwitch1(data, controls[i], places[i], found, out);
}

// NVN2 programs no container lists: a control section followed by its code, as engines without
// containers store them. A vertex program followed right away by a fragment program is a pair.
void BarePrograms(std::string_view data, Ranges & parsed, Scan & out)
{
    size_t range = 0, previous_end = std::string_view::npos;
    uint32_t previous = 0;
    bool previous_vertex = false;
    Ranges found;
    std::vector<Switch1Control> apart;
    constexpr std::string_view magic{"\x34\x12\x76\x98", 4};
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, at + 8))
    {
        if (Inside(parsed, range, at)) continue;
        if (data.size() - at < Nvn2MinimumControl) break;
        const uint32_t version = Load<uint32_t>(data, at + 4);
        if (version == Nvn1Control)
            if (const std::optional<Switch1Control> control = Switch1Control::Read(data, at))
            {
                const size_t after = at + control->own;
                if (control->HasLengths(data) && control->Fits(data, after + 4))
                    AddBareSwitch1(data, *control, after + 4, found, out);
                else if (at % 4)
                    continue;
                else if (control->Fits(data, after))
                    AddBareSwitch1(data, *control, after, found, out);
                else
                    apart.push_back(*control);
            }
        if (version != Nvn2Control) continue;
        const uint32_t own = Load<uint32_t>(data, at + Nvn2OwnSize), size = Load<uint32_t>(data, at + Nvn2CodeSize),
                  allocation = Load<uint32_t>(data, at + Nvn2Allocation);
        // Unreal Engine 5 Switch 2 (SP_GLSL_SAGE, BananaNative uepak.sage_record):
        // uint32_t allocation, code[allocation], uint32_t control_len, control[control_len].
        if (at >= 8 && size > 0 && size <= allocation && allocation <= at - 8)
        {
            const uint32_t nctl = Load<uint32_t>(data, at - 4);
            const size_t code_at = at - 4 - allocation;
            if (nctl >= Nvn2MinimumControl && nctl <= 0x10000 && nctl <= data.size() - at &&
                Load<uint32_t>(data, code_at - 4) == allocation)
            {
                const uint8_t stage = Nvn2Stage(static_cast<uint8_t>(data[at + Nvn2StageByte]));
                const std::string_view code = data.substr(code_at, size);
                if (stage != 0xff && Switch2CodeFits(stage, code))
                {
                    out.programs.push_back({Switch2, stage, code, data.substr(at, nctl), data.substr(code_at, allocation), {}, code_at});
                    ++out.bare;
                    previous_vertex = false;
                    at = at + nctl - 8;
                    continue;
                }
            }
        }
        if (own < Nvn2MinimumControl || own > 0x10000 || size == 0 || size > allocation || own > data.size() - at ||
            size > data.size() - at - own)
            continue;
        const uint8_t stage = Nvn2Stage(static_cast<uint8_t>(data[at + Nvn2StageByte]));
        const std::string_view code = data.substr(at + own, size);
        if (stage == 0xff || !Switch2CodeFits(stage, code)) continue;
        const uint32_t index = static_cast<uint32_t>(out.programs.size());
        const std::string_view area = data.substr(at + own, std::min<size_t>(allocation, data.size() - at - own));
        out.programs.push_back({Switch2, stage, code, data.substr(at, own), area, {}, at + own});
        ++out.bare;
        if (stage == Fragment && previous_vertex && at >= previous_end && at - previous_end <= 0x100) out.groups.push_back({previous, index});
        previous = index;
        previous_vertex = stage == VertexB;
        previous_end = at + own + area.size();
        at = previous_end - 8;
    }
    PairApart(data, apart, parsed, found, out);
    if (found.empty()) return;
    parsed.insert(parsed.end(), found.begin(), found.end());
    std::ranges::sort(parsed);
}

// zstd frame of unknown or known size, up to MaxStream bytes out; empty on failure.
bool InflateZstd(std::string_view frame, const ZstdDictionary * dictionary, std::string & out)
{
    try
    {
        out = DecodeZstdStream(frame, dictionary, MaxStream);
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}
bool ZlibHeader(std::string_view data, size_t at)
{
    if (data.size() - at < 2) return false;
    const uint8_t cmf = static_cast<uint8_t>(data[at]), flg = static_cast<uint8_t>(data[at + 1]);
    return cmf == 0x78 && (flg == 0x01 || flg == 0x5e || flg == 0x9c || flg == 0xda);
}
} // namespace

size_t ProgramSize(std::string_view code)
{
    const size_t limit = std::min(code.size(), MaxProgram) & ~size_t{7};
    for (size_t at = 0; at < limit; at += 8)
    {
        uint64_t word;
        std::memcpy(&word, code.data() + at, 8);
        if (word == SelfBranchA || word == SelfBranchB) return at + 8;
    }
    return 0;
}

uint8_t HeaderStage(std::string_view header)
{
    if (header.size() < 0x50) return 0xff;
    uint32_t word;
    std::memcpy(&word, header.data(), 4);
    const uint32_t type = word & 31, version = (word >> 5) & 31, stage = (word >> 10) & 15;
    if (version != 3 || stage < 1 || stage > 5 || type != (stage == 5 ? 2U : 1U)) return 0xff;
    constexpr std::array<uint8_t, 6> stages{0xff, VertexB, TessControl, TessEval, Geometry, Fragment};
    return stages[stage];
}

namespace
{
// A program one compiler output or engine record holds.
struct StageBytes
{
    uint8_t stage;
    std::string_view control, code;
};
bool AddTogether(std::string_view data, const std::vector<StageBytes> & stages, Scan & out)
{
    std::vector<Program> programs;
    try
    {
        for (const StageBytes & s : stages) programs.push_back(Native(s.stage, s.code, s.code, s.control, static_cast<size_t>(s.code.data() - data.data())));
    }
    catch (const Bad &)
    {
        return false;
    }
    std::vector<uint32_t> group;
    for (Program & program : programs)
    {
        group.push_back(static_cast<uint32_t>(out.programs.size()));
        out.programs.push_back(std::move(program));
    }
    if (group.size() == 1 && stages[0].stage != Compute) out.alone.push_back(group[0]);
    if (group.size() > 1) out.groups.push_back(std::move(group));
    return !programs.empty();
}

// Unity's Switch program code, as a byte array with its length before it: six stages' unused
// words, block offsets, control sizes and code sizes (NVN stage order), then a control section
// and its code area per stage. Before Unity 2019.3 one stage only, after four words.
// Layout from Peanuts Native's shader_split.py (GPL-3.0).
void UnityPrograms(std::string_view data, Ranges & parsed, Scan & out)
{
    constexpr std::string_view magic{"\x34\x12\x76\x98", 4};
    constexpr size_t Header = 0x60, OldHeader = 0x10;
    size_t end = 0;
    const size_t known = parsed.size();
    uint64_t found = 0;
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, std::max(at + 4, end)))
    {
        if (at >= Header + 4 && at - Header - 4 >= end)
        {
            const std::string_view code = data.substr(at - Header);
            const uint32_t size = Load<uint32_t>(data, at - Header - 4);
            uint64_t last = Header;
            std::vector<StageBytes> stages;
            bool valid = size > Header && size <= code.size(), first = false;
            for (uint8_t i = 0; valid && i < 6; ++i)
            {
                const uint32_t offset = Load<uint32_t>(code, 0x18 + i * 4), control = Load<uint32_t>(code, 0x30 + i * 4), length = Load<uint32_t>(code, 0x48 + i * 4);
                if (offset == ~uint32_t{}) continue;
                const uint64_t stop = Header + uint64_t{offset} + control + length;
                valid = control >= Nvn2MinimumControl && length != 0 && stop <= size;
                if (!valid) break;
                first |= offset == 0;
                last = std::max(last, stop);
                stages.push_back({Nvn2Stage(i), code.substr(Header + offset, control), code.substr(Header + offset + control, length)});
            }
            if (valid && first && last == size && AddTogether(data, stages, out))
            {
                end = at - Header + size;
                parsed.emplace_back(at - Header, end);
                ++found;
                continue;
            }
        }
        if (at >= OldHeader + 4 && at - OldHeader - 4 >= end)
        {
            const std::string_view code = data.substr(at - OldHeader);
            const uint32_t size = Load<uint32_t>(data, at - OldHeader - 4), control = Load<uint32_t>(code, 8), length = Load<uint32_t>(code, 12);
            if (size > OldHeader && size <= code.size() && control >= Nvn2MinimumControl && uint64_t{OldHeader} + control + length == size && length > CodeHeaderSize + 0x50)
            {
                const std::string_view area = code.substr(OldHeader + control, length);
                const uint8_t graphics = Load<uint32_t>(area, 0) == CodeHeaderMagic ? HeaderStage(area.substr(CodeHeaderSize, 0x50)) : 0xff;
                if (AddTogether(data, {{graphics == 0xff ? uint8_t{Compute} : graphics, code.substr(OldHeader, control), area}}, out))
                {
                    end = at - OldHeader + size;
                    parsed.emplace_back(at - OldHeader, end);
                    ++found;
                }
            }
        }
    }
    if (found) out.formats["Unity program"] += found;
    if (parsed.size() != known) std::ranges::sort(parsed);
}

// The outputs of NVN's offline shader compiler, which many engines keep whole: their section
// headers place the control section and the code area of each stage compiled together.
void GlslcOutputs(std::string_view data, Ranges & parsed, Scan & out)
{
    constexpr std::string_view magic{"\x91\x68\x86\x19", 4};
    size_t range = 0, end = 0;
    const Ranges before = parsed;
    uint64_t found = 0;
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, std::max(at + 4, end)))
    {
        if (Inside(before, range, at) || data.size() - at < 0x90) continue;
        const std::string_view rest = data.substr(at);
        const bool nvn2 = Load<uint32_t>(rest, 0x30) == Nvn2Control && Load<uint32_t>(rest, 0x44) == 0;
        const uint32_t size = Load<uint32_t>(rest, nvn2 ? 0x5c : 0x44), sections = Load<uint32_t>(rest, nvn2 ? 0x64 : 0x4c);
        const uint32_t first = nvn2 ? 0xa8 : 0x90, stride = nvn2 ? 0x98 : 0x90;
        if (size > rest.size() || sections == 0 || sections > 16 || first + uint64_t{stride} * sections > size) continue;
        const std::string_view output = rest.substr(0, size);
        std::vector<StageBytes> stages;
        uint32_t seen = 0;
        try
        {
            for (uint32_t i = 0; i < sections; ++i)
            {
                const uint32_t header = first + stride * i;
                if (Load<uint32_t>(output, header + 8) != 0) continue; // not GPU code
                const std::string_view section = Sub(output, Load<uint32_t>(output, header + 4), Load<uint32_t>(output, header));
                const std::string_view control = Sub(section, Load<uint32_t>(output, header + 0x30), Load<uint32_t>(output, header + 0x3c));
                const std::string_view code = Sub(section, Load<uint32_t>(output, header + 0x34), Load<uint32_t>(output, header + 0x38));
                uint8_t stage = Compute;
                if (nvn2) stage = Nvn2Stage(static_cast<uint8_t>(Sub(control, Nvn2StageByte, 1)[0]));
                else if (code.size() > CodeHeaderSize + 0x50 && Load<uint32_t>(code, 0) == CodeHeaderMagic) stage = HeaderStage(code.substr(CodeHeaderSize, 0x50));
                if (stage == 0xff || ((seen >> stage) & 1)) throw Bad("unknown stage");
                seen |= 1U << stage;
                stages.push_back({stage, control, code});
            }
        }
        catch (const Bad &)
        {
            continue;
        }
        if (stages.empty() || !AddTogether(data, stages, out)) continue;
        end = at + size;
        parsed.emplace_back(at, end);
        ++found;
    }
    if (found)
    {
        out.formats["GLSLC output"] += found;
        std::ranges::sort(parsed);
    }
}

// Unreal Engine's shader records, one stage each: the code area, then a control section with its
// length before it. The control section tells the size of the code area.
void UnrealPrograms(std::string_view data, Ranges & parsed, Scan & out)
{
    constexpr std::string_view magic{"\x34\x12\x76\x98\1\0\0\0", 8};
    constexpr size_t OwnSize = 0x20;
    const Ranges before = parsed;
    size_t range = 0;
    uint64_t found = 0;
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, at + 4))
    {
        if (Inside(before, range, at) || at < 4 || data.size() - at < Nvn1Allocation + 4) continue;
        const uint32_t control = Load<uint32_t>(data, at - 4), code = Load<uint32_t>(data, at + Nvn1Allocation);
        if (control < Nvn1Allocation + 4 || control != Load<uint32_t>(data, at + OwnSize) || control > data.size() - at || code < CodeHeaderSize || code > at - 4) continue;
        const size_t start = at - 4 - code;
        const std::string_view area = data.substr(start, code);
        const uint8_t stage = Load<uint32_t>(area, 0) == CodeHeaderMagic ? HeaderStage(area.substr(CodeHeaderSize, 0x50)) : uint8_t{Compute};
        const size_t known = out.programs.size();
        if (stage == 0xff || !AddTogether(data, {{stage, data.substr(at, control), area}}, out)) continue;
        constexpr size_t MaxNames = 0x1000;
        const size_t from = start - std::min(start, MaxNames), record = data.substr(from, start - from).rfind("LSLG");
        if (record != std::string_view::npos && out.programs.size() > known) out.programs.back().names = data.substr(from + record, start - from - record);
        parsed.emplace_back(start, at + control);
        ++found;
    }
    if (!found) return;
    out.formats["Unreal shader"] += found;
    std::ranges::sort(parsed);
}

// RE Engine shader definitions: every entry lists the stages of one program, each a control
// section and a code area after a small record. The record grew for Switch 2.
// Layouts from Peanuts Native's shader_split.py (GPL-3.0).
void ReEnginePrograms(std::string_view data, Ranges & parsed, Scan & out)
{
    struct Layout
    {
        uint32_t first, stride, sizes, control;
    };
    constexpr Layout Layouts[]{{0x10, 0x108, 0, 8}, {0x18, 0x110, 8, 0x58}, {0x18, 0x110, 8, 0x60}};
    constexpr uint8_t Stages[]{VertexB, TessControl, TessEval, Geometry, Fragment, Compute};
    constexpr std::string_view magic{"SDF\0\1\0", 6};
    const size_t known = parsed.size();
    size_t end = 0;
    uint64_t found = 0;
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, std::max(at + 4, end)))
    {
        const std::string_view file = data.substr(at);
        const uint32_t count = file.size() < 8 ? 0 : uint32_t{Load<uint16_t>(file, 6)};
        const auto fits = [&](const Layout & layout) {
            if (layout.first + uint64_t{layout.stride} * count > file.size()) return false;
            bool any = false;
            for (uint32_t i = 0; i < count; ++i)
                for (uint32_t stage = 0; stage < 6; ++stage)
                {
                    const uint64_t record = Load<uint64_t>(file, layout.first + uint64_t{layout.stride} * i + 0x10 + stage * 8);
                    if (!record) continue;
                    if (record > file.size() || layout.control + 4 > file.size() - record || Load<uint32_t>(file, record + layout.control) != ControlMagic) return false;
                    any = true;
                }
            return any;
        };
        const Layout * const layout = std::ranges::find_if(Layouts, fits);
        if (layout == std::end(Layouts)) continue;
        for (uint32_t i = 0; i < count; ++i)
        {
            std::vector<StageBytes> stages;
            try
            {
                for (uint32_t stage = 0; stage < 6; ++stage)
                {
                    const uint64_t record = Load<uint64_t>(file, layout->first + uint64_t{layout->stride} * i + 0x10 + stage * 8);
                    if (!record) continue;
                    const uint32_t control = Load<uint32_t>(file, record + layout->sizes), code = Load<uint32_t>(file, record + layout->sizes + 4);
                    const std::string_view control_bytes = Sub(file, record + layout->control, control);
                    // Mesh programs sit in the tessellation control slot.
                    uint8_t kind = Stages[stage];
                    if (control >= Nvn2MinimumControl && Load<uint32_t>(control_bytes, 4) == Nvn2Control) kind = Nvn2Stage(static_cast<uint8_t>(control_bytes[Nvn2StageByte]));
                    stages.push_back({kind, control_bytes, Sub(file, record + layout->control + control, code)});
                    end = std::max<size_t>(end, at + static_cast<size_t>(record) + layout->control + control + code);
                }
            }
            catch (const Bad &)
            {
                continue;
            }
            if (!stages.empty() && AddTogether(data, stages, out)) ++found;
        }
        if (end > at) parsed.emplace_back(at, end);
    }
    if (found) out.formats["RE Engine program"] += found;
    if (parsed.size() != known) std::ranges::sort(parsed);
}
} // namespace

void ScanBytes(std::string_view data, Scan & out)
{
    // Containers first; their ranges are not searched again.
    Ranges parsed;
    const std::pair<std::string_view, void (*)(std::string_view, Scan &)> whole[]{
        {std::string_view{"CGSB", 4}, Cgsb}, {std::string_view{"SHN!", 4}, Shn}, {std::string_view{"BAHS", 4}, Bahs}};
    for (const auto & [magic, read] : whole)
        if (data.starts_with(magic))
        {
            const size_t programs = out.programs.size(), groups = out.groups.size();
            try
            {
                read(data, out);
                return;
            }
            catch (const Bad & error)
            {
                out.programs.resize(programs);
                out.groups.resize(groups);
                out.errors.push_back(std::string(magic) + ": " + error.what());
            }
        }
    std::set<uint64_t> debug;
    constexpr std::string_view fsha{"FSHA    "};
    for (size_t at = Find(data, fsha, 0); at != std::string_view::npos; at = Find(data, fsha, at + fsha.size()))
    {
        try
        {
            for (const uint64_t variation : DebugVariations(Sub(data, at, Load<uint32_t>(data, at + 0x1c)))) debug.insert(at + variation);
        }
        catch (const Bad & error)
        {
            out.errors.push_back("FSHA at " + std::to_string(at) + ": " + error.what());
        }
    }
    for (size_t at = Find(data, BnshMagic, 0); at != std::string_view::npos; at = Find(data, BnshMagic, at))
    {
        const size_t size = at + 0x20 <= data.size() ? size_t{Load<uint32_t>(data, at + 0x1c)} : 0;
        if (size < BnshMinimum || size > data.size() - at)
        {
            at += 8;
            continue;
        }
        try
        {
            Bnsh(data.substr(at, size), at, debug, out);
            parsed.emplace_back(at, at + size);
            at += size;
        }
        catch (const Bad & error)
        {
            out.errors.push_back("BNSH at " + std::to_string(at) + ": " + error.what());
            at += 8;
        }
    }
    // Star Fox Switch 2 (_vrender_shader_binary_t, BananaNative shader_split.py viper_shader, GPLv3):
    // magic 0x19866891, uint32_t ncode, uint32_t nctl, uint32_t 0, uint64_t hash, code[ncode], NVN2 control[nctl].
    if (data.size() >= 0x18 + Nvn2MinimumControl && data.starts_with(ViperMagic))
    {
        const uint32_t ncode = Load<uint32_t>(data, 4), nctl = Load<uint32_t>(data, 8);
        if (ncode > 0 && nctl >= Nvn2MinimumControl && uint64_t{0x18} + ncode + nctl == data.size())
        {
            const std::string_view area = data.substr(0x18, ncode), ctl = data.substr(0x18 + ncode, nctl);
            if (ctl.starts_with(Nvn2ControlMagic))
            {
                const uint32_t size = Load<uint32_t>(ctl, Nvn2CodeSize);
                const uint8_t stage = Nvn2Stage(static_cast<uint8_t>(ctl[Nvn2StageByte]));
                if (size > 0 && size <= ncode && stage != 0xff && Switch2CodeFits(stage, area.substr(0, size)))
                {
                    out.programs.push_back({Switch2, stage, area.substr(0, size), ctl, area, {}, 0x18});
                    ++out.formats["VIPER shader"];
                    return;
                }
            }
        }
    }
    UnityPrograms(data, parsed, out);
    ReEnginePrograms(data, parsed, out);
    GlslcOutputs(data, parsed, out);
    UnrealPrograms(data, parsed, out);
    BarePrograms(data, parsed, out);
    // Switch 1 graphics programs anywhere else, by their code header.
    constexpr char magic[4]{0x78, 0x56, 0x34, 0x12};
    size_t range = 0;
    for (size_t at = Find(data, {magic, 4}, 0); at != std::string_view::npos; at = Find(data, {magic, 4}, at + 4))
    {
        if (at % 4) continue;
        if (Inside(parsed, range, at)) continue;
        const std::string_view code = data.substr(at);
        if (code.size() < CodeHeaderSize + 0x50) break;
        const uint8_t stage = HeaderStage(code.substr(CodeHeaderSize, 0x50));
        if (stage == 0xff) continue;
        try
        {
            const std::string_view cut = Switch1Program(code, true);
            out.programs.push_back({Switch1, stage, cut, {}, {}, {}, at + CodeHeaderSize});
            ++out.by_content;
            out.alone.push_back(static_cast<uint32_t>(out.programs.size() - 1));
        }
        catch (const Bad &) {}
    }
}

std::string ReferenceKey(const Program & program)
{
    if (program.control.size() < 0x48 || program.area.empty()) return {};
    std::string bytes;
    if (program.platform == Switch2)
    {
        bytes = program.control.substr(0, 0x48);
        std::memset(bytes.data() + Nvn2OwnSize, 0, 4);
    }
    else
    {
        const uint32_t size = Load<uint32_t>(program.control, 0x20);
        bytes = program.control.substr(0, size >= 0x760 && size < 0x880 ? size : 0x880);
    }
    bytes += program.area;
    return ResourceSha256(bytes).substr(0, 16);
}

bool IsMedia(std::string_view data)
{
    if (data.size() < 12) return false;
    for (const std::string_view magic : {std::string_view{"OggS"}, std::string_view{"RIFF"}, std::string_view{"FWAV"},
                                         std::string_view{"BWAV"}, std::string_view{"FSTM"}, std::string_view{"FWSD"},
                                         std::string_view{"BWSD"}, std::string_view{"CRID"}, std::string_view{"BKHD"},
                                         std::string_view{"AKPK"}, std::string_view{"FSB5"}, std::string_view{"BIK"},
                                         std::string_view{"KB2"}, std::string_view{"BNTX"}, std::string_view{"DDS "},
                                         std::string_view{"\x89PNG", 4}, std::string_view{"\xff\xd8\xff", 3},
                                         std::string_view{"\x1a\x45\xdf\xa3", 4}})
        if (data.starts_with(magic)) return true;
    return data.substr(4, 4) == "ftyp"; // MP4 and QuickTime
}

StreamReport DecodeStreams(std::string_view data, const DictionaryLookup & dictionary,
                           const std::function<void(std::string_view)> & decoded)
{
    StreamReport report;
    std::string run, piece;
    size_t run_end = std::string_view::npos;
    const auto flush = [&] {
        if (!run.empty()) decoded(run);
        run.clear();
    };
    const auto append = [&](size_t start, size_t end) {
        if (run_end == std::string_view::npos || start > run_end + 16 || run.size() >= MaxRun) flush();
        run += piece;
        run_end = end;
        report.decoded_bytes += piece.size();
    };
    constexpr std::string_view zstd_magic{"\x28\xb5\x2f\xfd", 4};
    Inflater inflater;
    size_t next_zstd = Find(data, zstd_magic, 0), next_zlib = 0;
    const auto find_zlib = [&](size_t from) {
        for (size_t at = from; at < data.size();)
        {
            const void * hit = std::memchr(data.data() + at, 0x78, data.size() - at);
            if (!hit) return std::string_view::npos;
            at = static_cast<size_t>(static_cast<const char *>(hit) - data.data());
            if (ZlibHeader(data, at)) return at;
            ++at;
        }
        return std::string_view::npos;
    };
    next_zlib = find_zlib(0);
    size_t at = 0;
    while (next_zstd != std::string_view::npos || next_zlib != std::string_view::npos)
    {
        if (next_zstd != std::string_view::npos && next_zstd < at) next_zstd = Find(data, zstd_magic, at);
        if (next_zlib != std::string_view::npos && next_zlib < at) next_zlib = find_zlib(at);
        if (next_zstd == std::string_view::npos && next_zlib == std::string_view::npos) break;
        const bool zstd = next_zstd <= next_zlib;
        const size_t start = zstd ? next_zstd : next_zlib;
        const std::string_view rest = data.substr(start, std::min(data.size() - start, MaxStream));
        if (zstd)
        {
            const size_t frame = ZSTD_findFrameCompressedSize(rest.data(), rest.size());
            if (ZSTD_isError(frame))
            {
                at = start + 1;
                continue;
            }
            const unsigned id = ZSTD_getDictID_fromFrame(rest.data(), frame);
            const ZstdDictionary * used = id && dictionary ? dictionary(id) : nullptr;
            if ((id && !used) || !InflateZstd(rest.substr(0, frame), used, piece))
            {
                ++report.failed;
                at = start + 1;
                continue;
            }
            ++report.zstd;
            append(start, start + frame);
            at = start + frame;
        }
        else
        {
            size_t used = 0;
            if (!inflater.Run(rest.substr(2), piece, used, Inflater::Raw) || piece.size() < 16)
            {
                at = start + 1;
                continue;
            }
            // The Adler-32 checksum follows the deflate data.
            const size_t end = std::min(data.size(), start + 2 + used + 4);
            ++report.zlib;
            append(start, end);
            at = end;
        }
    }
    flush();
    return report;
}

std::vector<std::pair<uint64_t, uint64_t>> ArchiveMembers(std::string_view data)
{
    std::vector<std::pair<uint64_t, uint64_t>> members;
    try
    {
        if (data.starts_with("SARC") && data.size() >= 0x20)
        {
            bool little;
            if (static_cast<uint8_t>(data[6]) == 0xff && static_cast<uint8_t>(data[7]) == 0xfe) little = true;
            else if (static_cast<uint8_t>(data[6]) == 0xfe && static_cast<uint8_t>(data[7]) == 0xff) little = false;
            else return members;
            const auto u16_at = [&](uint64_t at) -> uint64_t {
                const uint16_t v = Load<uint16_t>(data, at);
                return little ? v : static_cast<uint16_t>((v >> 8) | (v << 8));
            };
            const auto u32_at = [&](uint64_t at) -> uint64_t { return little ? Load<uint32_t>(data, at) : LoadBig(data, at, 4); };
            const uint64_t header = u16_at(4), start = u32_at(12);
            if (Sub(data, header, 4) != "SFAT" || start > data.size()) return members;
            const uint64_t count = u16_at(header + 6), nodes = header + u16_at(header + 4);
            for (uint64_t i = 0; i < count; ++i)
            {
                const uint64_t first = u32_at(nodes + i * 16 + 8), last = u32_at(nodes + i * 16 + 12);
                if (last < first || last > data.size() - start) return {};
                members.emplace_back(start + first, last - first);
            }
        }
        else if (data.starts_with("BND4") && data.size() >= 64)
        {
            const uint32_t count = Load<uint32_t>(data, 12);
            if (Load<uint64_t>(data, 16) != 64 || Load<uint64_t>(data, 32) != 36 || count > 100000) return members;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint64_t record = 64 + uint64_t{i} * 36;
                const uint64_t size = Load<uint64_t>(data, record + 8);
                const uint32_t offset = Load<uint32_t>(data, record + 24);
                Sub(data, offset, size);
                members.emplace_back(offset, size);
            }
        }
    }
    catch (const Bad &)
    {
        members.clear();
    }
    return members;
}

std::string DecodeDcx(std::string_view data)
{
    if (!data.starts_with(std::string_view{"DCX\0", 4}) || Sub(data, 0x18, 4) != std::string_view{"DCS\0", 4} ||
        Sub(data, 0x24, 4) != std::string_view{"DCP\0", 4})
        throw Bad("not a DCX file");
    const uint32_t offset = static_cast<uint32_t>(LoadBig(data, 0x14, 4)), size = static_cast<uint32_t>(LoadBig(data, 0x1c, 4)), compressed = static_cast<uint32_t>(LoadBig(data, 0x20, 4));
    if (size > MaxDecodedResource) throw Bad("DCX too large");
    const std::string_view payload = Sub(data, offset, compressed);
    std::string out;
    if (Sub(data, 0x28, 4) == "ZSTD")
    {
        if (!InflateZstd(payload, nullptr, out)) throw Bad("bad DCX zstd payload");
    }
    else if (Sub(data, 0x28, 4) == "DFLT")
    {
        Inflater inflater;
        size_t used = 0;
        if (!inflater.Run(payload, out, used)) throw Bad("bad DCX deflate payload");
    }
    else
        throw Bad("unknown DCX compression");
    if (out.size() != size) throw Bad("DCX size mismatch");
    return out;
}

// Records and their compression from Peanuts Native's shader_split.py (GPL-3.0).
uint64_t DecodeUnrealShaders(std::string_view data, const std::function<void(std::string_view)> & decoded)
{
    constexpr std::string_view magic{"LSLG", 4};
    constexpr size_t Batch = 16 * 1024 * 1024;
    constexpr uint32_t MaxShader = 4 * 1024 * 1024;
    uint64_t total = 0;
    std::string batch, piece;
    const auto take = [&](std::string_view shader) {
        total += shader.size();
        batch += shader;
        while (batch.size() & 3) batch.push_back('\0');
        if (batch.size() < Batch) return;
        decoded(batch);
        batch.clear();
    };
    // An LZ4 block starts with the record's first bytes as they are, after its token and the
    // bytes that lengthen it. A record may also be stored as it is.
    for (size_t at = Find(data, magic, 0); at != std::string_view::npos; at = Find(data, magic, at + 4))
    {
        const uint32_t whole = at >= 4 ? Load<uint32_t>(data, at - 4) : 0;
        if (whole >= 0x100 && whole <= MaxShader && whole <= data.size() - at)
        {
            take(data.substr(at, whole));
            continue;
        }
        for (size_t start = at; start > 4 && at - start < 5;)
        {
            const uint8_t token = static_cast<uint8_t>(data[--start]);
            const size_t more = at - start - 1;
            if ((token >> 4) < 4 || ((token >> 4) == 15) != (more != 0)) continue;
            const uint32_t stored = Load<uint32_t>(data, start - 4);
            if (stored < 8 || stored > MaxShader || stored + size_t{4} > data.size() - start) continue;
            const uint32_t size = Load<uint32_t>(data, start + stored);
            if (size < 8 || size > MaxShader) continue;
            try
            {
                take(DecodeLz4(data.substr(start, stored), size));
                at = start + stored - 4;
                break;
            }
            catch (const std::exception &)
            {
            }
        }
    }
    Inflater inflater;
    for (size_t at = Find(data, "\x78", 4); at != std::string_view::npos;)
    {
        size_t used = 0;
        const uint32_t stored = ZlibHeader(data, at) ? Load<uint32_t>(data, at - 4) : 0;
        if (stored >= 8 && stored <= MaxShader && stored <= data.size() - at && inflater.Run(data.substr(at, stored), piece, used) && used == stored && piece.starts_with(magic))
        {
            take(piece);
            at += stored - 1;
        }
        at = Find(data, "\x78", at + 1);
    }
    if (!batch.empty()) decoded(batch);
    return total;
}

std::vector<ZipMember> ZipMembers(std::string_view data)
{
    if (!data.starts_with(std::string_view{"PK\3\4", 4})) return {};
    const auto read = [&](uint64_t offset, uint64_t size) { return std::string(Sub(data, offset, size)); };
    std::vector<ZipMember> members;
    try
    {
        for (const ZipEntry & entry : ZipDirectory(data.size(), read))
        {
            const uint64_t offset = ZipDataOffset(entry, data.size(), read);
            if (!entry.encrypted && entry.size != 0 && (entry.method == 8 || (entry.method == 0 && entry.stored == entry.size)))
                members.push_back({offset, entry.stored, entry.size, entry.method == 8, entry.name});
        }
    }
    catch (const Bad &)
    {
        return {};
    }
    return members;
}

std::string DecodeZipMember(std::string_view data, const ZipMember & member)
{
    std::string out;
    size_t used = 0;
    Inflater inflater;
    if (!inflater.Run(Sub(data, member.offset, member.stored), out, used, Inflater::Raw) || out.size() != member.size) throw Bad("bad ZIP member");
    return out;
}

uint32_t PakEntryCount(std::string_view header)
{
    // Version 4 without features: a plain table.
    if (header.size() < PakHeaderSize || !header.starts_with("KPKA") || header[4] != 4 || Load<uint16_t>(header, 6) != 0) return 0;
    return Load<uint32_t>(header, 8);
}

PakEntry ReadPakEntry(std::string_view entry)
{
    return {Load<uint64_t>(entry, 0), Load<uint64_t>(entry, 8), Load<uint64_t>(entry, 16), Load<uint64_t>(entry, 24), static_cast<uint32_t>(Load<uint64_t>(entry, 32) & 15)};
}

bool IsPakShader(const PakEntry & entry, std::string_view head)
{
    std::array<char, 4> start{};
    if (entry.compression == 0) return head.starts_with(std::string_view{"SDF\0", 4});
    if (entry.compression == 1)
    {
        z_stream stream{};
        if (inflateInit2(&stream, -15) != Z_OK) return false;
        stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(head.data()));
        stream.avail_in = static_cast<uInt>(head.size());
        stream.next_out = reinterpret_cast<Bytef *>(start.data());
        stream.avail_out = static_cast<uInt>(start.size());
        inflate(&stream, Z_SYNC_FLUSH);
        inflateEnd(&stream);
    }
    else if (entry.compression == 2)
    {
        const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{ZSTD_createDCtx(), &ZSTD_freeDCtx};
        ZSTD_inBuffer in{head.data(), head.size(), 0};
        ZSTD_outBuffer to{start.data(), start.size(), 0};
        while (context && to.pos < to.size)
        {
            const size_t before_in = in.pos, before_out = to.pos;
            if (ZSTD_isError(ZSTD_decompressStream(context.get(), &to, &in)) || (in.pos == before_in && to.pos == before_out)) break;
        }
    }
    return std::string_view{start.data(), start.size()} == std::string_view{"SDF\0", 4};
}

std::string DecodePakEntry(const PakEntry & entry, std::string_view data)
{
    std::string out;
    if (entry.compression == 0) return std::string(data);
    if (entry.compression == 1)
    {
        size_t used = 0;
        Inflater inflater;
        if (!inflater.Run(data, out, used, Inflater::Raw)) throw Bad("bad pak deflate entry");
    }
    else if (entry.compression != 2 || !InflateZstd(data, nullptr, out))
        throw Bad("bad pak entry");
    if (out.size() != entry.size) throw Bad("bad pak entry size");
    return out;
}
} // namespace VideoCommon::ShaderProfile::Harvest
