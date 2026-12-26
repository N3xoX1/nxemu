// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_harvest.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace VideoCommon::ShaderProfile::Harvest
{
namespace
{
constexpr uint64_t SelfBranchA = 0xE2400FFFFF87000FULL, SelfBranchB = 0xE2400FFFFF07000FULL;
constexpr size_t MaxProgram = 0x100000;
constexpr uint32_t CodeHeaderMagic = 0x12345678;   // NVN code header, before a Switch 1 graphics program
constexpr size_t CodeHeaderSize = 0x30;
constexpr uint32_t ControlMagic = 0x98761234;      // NVN control section
constexpr uint32_t Nvn1Control = 1, Nvn2Control = 0xc9;
constexpr size_t BnshMinimum = 0x98;
constexpr std::string_view BnshMagic{"BNSH\0\0\0\0", 8};

struct Bad : std::runtime_error
{
    using std::runtime_error::runtime_error;
};
template <typename T>
T Load(std::string_view data, uint64_t offset)
{
    if (offset > data.size() || sizeof(T) > data.size() - offset) throw Bad("read past the end");
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}
std::string_view Sub(std::string_view data, uint64_t offset, uint64_t size)
{
    if (offset > data.size() || size > data.size() - offset) throw Bad("range past the end");
    return data.substr(static_cast<size_t>(offset), static_cast<size_t>(size));
}

// A Switch 1 program cut from a code area: graphics programs start after the code header.
std::string_view Switch1Program(std::string_view code, bool graphics)
{
    if (graphics)
    {
        if (code.size() < CodeHeaderSize + 0x50 || Load<uint32_t>(code, 0) != CodeHeaderMagic) throw Bad("no NVN code header");
        code.remove_prefix(CodeHeaderSize);
    }
    const size_t size = ProgramSize(code);
    if (size == 0 || (graphics && size <= 0x50)) throw Bad("no self branch");
    return code.substr(0, size);
}

// One BNSH file. The layout is the same for every NVN version: +0x60 'grsc', +0x7c variation
// count, +0x80 the variation table (0x40 bytes each, the program at +0x10). A program has six
// stage records from +0x08 (vertex, tessellation control and evaluation, geometry, fragment,
// compute) and, in NVN2's 1.4.2 layout with program type 2, task and mesh at +0x40 and +0x48. A
// stage record has its control section at +0x08, its code at +0x10, then the code and control
// sizes as uint32_t at +0x18 and +0x1c. Offsets count from the BNSH start.
void Bnsh(std::string_view bnsh, size_t base, Scan & out)
{
    if (Sub(bnsh, 0x60, 4) != "grsc" || Load<uint16_t>(bnsh, 0xc) != 0xfeff) throw Bad("not a little-endian BNSH");
    const std::array<uint8_t, 4> version{static_cast<uint8_t>(bnsh[8]), static_cast<uint8_t>(bnsh[9]), static_cast<uint8_t>(bnsh[10]), static_cast<uint8_t>(bnsh[11])};
    const bool task_mesh = version == std::array<uint8_t, 4>{1, 4, 2, 0};
    const uint32_t count = Load<uint32_t>(bnsh, 0x7c);
    const uint64_t table = Load<uint64_t>(bnsh, 0x80);
    Sub(bnsh, table, uint64_t{count} * 0x40);
    std::vector<Program> found;
    std::vector<std::vector<uint32_t>> groups;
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
        for (const auto [slot, stage] : slots)
        {
            const uint64_t record = Load<uint64_t>(bnsh, program + slot);
            if (record == 0) continue;
            const uint64_t control_offset = Load<uint64_t>(bnsh, record + 0x08), code_offset = Load<uint64_t>(bnsh, record + 0x10);
            const uint32_t code_size = Load<uint32_t>(bnsh, record + 0x18), control_size = Load<uint32_t>(bnsh, record + 0x1c);
            const std::string_view control = Sub(bnsh, control_offset, control_size);
            std::string_view code = Sub(bnsh, code_offset, code_size);
            if (control.size() < 8 || Load<uint32_t>(control, 0) != ControlMagic) throw Bad("stage without an NVN control section");
            const uint32_t control_version = Load<uint32_t>(control, 4);
            Program p{};
            p.stage = stage;
            p.control = control;
            if (control_version == Nvn1Control)
            {
                if (stage >= Task) throw Bad("Switch 1 task or mesh stage");
                const bool graphics = stage != Compute;
                const std::string_view cut = Switch1Program(code, graphics);
                if (graphics && HeaderStage(cut.substr(0, 0x50)) != stage) throw Bad("stage disagrees with the program header");
                p.platform = Switch1;
                p.offset = base + code_offset + static_cast<size_t>(cut.data() - code.data());
                p.code = cut;
                if (control.size() >= 0x708)
                    if (const uint32_t at = Load<uint32_t>(control, 0x700), end = Load<uint32_t>(control, 0x704); at <= end && end <= code.size())
                        p.constants = code.substr(at, end - at);
            }
            else if (control_version == Nvn2Control)
            {
                p.platform = Switch2;
                p.offset = base + code_offset;
                p.code = code;
            }
            else
                throw Bad("unknown NVN control version");
            group.push_back(static_cast<uint32_t>(out.programs.size() + found.size()));
            found.push_back(p);
        }
        if (!group.empty()) groups.push_back(std::move(group));
    }
    // A BNSH is kept whole or not at all.
    out.programs.insert(out.programs.end(), found.begin(), found.end());
    for (std::vector<uint32_t> & group : groups) out.groups.push_back(std::move(group));
    ++out.containers;
}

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

void ScanBytes(std::string_view data, Scan & out)
{
    // Containers first; their ranges are not searched by content again.
    std::vector<std::pair<size_t, size_t>> parsed;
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
            Bnsh(data.substr(at, size), at, out);
            parsed.emplace_back(at, at + size);
            at += size;
        }
        catch (const Bad & error)
        {
            out.errors.push_back("BNSH at " + std::to_string(at) + ": " + error.what());
            at += 8;
        }
    }
    // Switch 1 graphics programs anywhere else, by their code header.
    constexpr char magic[4]{0x78, 0x56, 0x34, 0x12};
    size_t range = 0;
    for (size_t at = Find(data, {magic, 4}, 0); at != std::string_view::npos; at = Find(data, {magic, 4}, at + 4))
    {
        if (at % 4) continue;
        while (range < parsed.size() && parsed[range].second <= at) ++range;
        if (range < parsed.size() && parsed[range].first <= at) continue;
        const std::string_view code = data.substr(at);
        if (code.size() < CodeHeaderSize + 0x50) break;
        const uint8_t stage = HeaderStage(code.substr(CodeHeaderSize, 0x50));
        if (stage == 0xff) continue;
        try
        {
            const std::string_view cut = Switch1Program(code, true);
            out.programs.push_back({Switch1, stage, cut, {}, {}, at + CodeHeaderSize});
            ++out.by_content;
        }
        catch (const Bad &) {}
    }
}
} // namespace VideoCommon::ShaderProfile::Harvest
