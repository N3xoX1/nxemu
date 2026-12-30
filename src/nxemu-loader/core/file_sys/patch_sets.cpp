// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sstream>
#include <unordered_map>

#include "core/file_sys/patch_sets.h"
#include "core/file_sys/vfs/vfs.h"
#include "module_common/log.h"

namespace FileSys {

namespace {

// A64 encodings the loader moves into caves (Arm ARM C4.1)
bool IsB(uint32_t w) { return (w & 0x7C000000) == 0x14000000; } // b, bl
bool IsBCond(uint32_t w) { return (w & 0xFF000010) == 0x54000000; }
bool IsCb(uint32_t w) { return (w & 0x7E000000) == 0x34000000; } // cbz, cbnz
bool IsTb(uint32_t w) { return (w & 0x7E000000) == 0x36000000; } // tbz, tbnz
bool IsBrReg(uint32_t w) { return (w & 0xFF9FFC1F) == 0xD61F0000; } // br, blr, ret
bool IsAdr(uint32_t w) { return (w & 0x1F000000) == 0x10000000; } // adr, adrp
bool IsLdrLiteral(uint32_t w) { return (w & 0x3B000000) == 0x18000000; }

bool IsBranch(uint32_t w)
{
    return IsB(w) || IsBCond(w) || IsCb(w) || IsTb(w) || IsBrReg(w);
}

bool IsConditional(uint32_t w)
{
    return (IsBCond(w) && (w & 0xE) != 0xE) || IsCb(w) || IsTb(w);
}

int64_t SignExtend(uint64_t value, int bits)
{
    const uint64_t sign = uint64_t{1} << (bits - 1);
    return static_cast<int64_t>((value ^ sign) - sign);
}

bool Fits(int64_t value, int bits)
{
    return value >= -(int64_t{1} << (bits - 1)) && value < (int64_t{1} << (bits - 1));
}

std::optional<uint32_t> EncodeB(uint64_t from, uint64_t to, bool link = false)
{
    const int64_t delta = static_cast<int64_t>(to - from);
    if ((delta & 3) != 0 || !Fits(delta >> 2, 26))
    {
        return std::nullopt;
    }
    return (link ? 0x94000000U : 0x14000000U) | (static_cast<uint32_t>(delta >> 2) & 0x3FFFFFF);
}

std::optional<uint32_t> EncodeAdrp(uint64_t pc, uint64_t target, uint32_t rd)
{
    const int64_t pages = static_cast<int64_t>((target >> 12) - (pc >> 12));
    if (!Fits(pages, 21))
    {
        return std::nullopt;
    }
    const uint32_t imm = static_cast<uint32_t>(pages) & 0x1FFFFF;
    return 0x90000000U | (imm & 3) << 29 | (imm >> 2) << 5 | rd;
}

// The branch target of a b, b.cond, cbz or tbz encoded at pc
uint64_t BranchTarget(uint32_t w, uint64_t pc)
{
    if (IsB(w))
    {
        return pc + (SignExtend(w & 0x3FFFFFF, 26) << 2);
    }
    if (IsTb(w))
    {
        return pc + (SignExtend((w >> 5) & 0x3FFF, 14) << 2);
    }
    return pc + (SignExtend((w >> 5) & 0x7FFFF, 19) << 2);
}

// The word encoded at from re-encoded at to, so it reaches the same target; nullopt when out of range. Words that
// are not PC-relative are returned as they are.
std::optional<uint32_t> Relocate(uint32_t w, uint64_t from, uint64_t to)
{
    if (IsB(w))
    {
        return EncodeB(to, BranchTarget(w, from), (w & 0x80000000) != 0);
    }
    if (IsAdr(w))
    {
        const int64_t imm = SignExtend(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3), 21);
        if ((w & 0x80000000) != 0)
        {
            return EncodeAdrp(to, (from & ~uint64_t{0xFFF}) + (imm << 12), w & 0x1F);
        }
        const int64_t delta = static_cast<int64_t>(from + imm - to);
        if (!Fits(delta, 21))
        {
            return std::nullopt;
        }
        const uint32_t value = static_cast<uint32_t>(delta) & 0x1FFFFF;
        return (w & 0x9F00001F) | (value & 3) << 29 | (value >> 2) << 5;
    }
    if (IsLdrLiteral(w))
    {
        const int64_t delta = static_cast<int64_t>(from + (SignExtend((w >> 5) & 0x7FFFF, 19) << 2) - to);
        if (!Fits(delta >> 2, 19))
        {
            return std::nullopt;
        }
        return (w & 0xFF00001F) | (static_cast<uint32_t>(delta >> 2) & 0x7FFFF) << 5;
    }
    return w;
}

// A conditional branch inverted to skip the next word (b.cond / cbz / tbz to pc + 8)
uint32_t InvertToSkipNext(uint32_t w)
{
    if (IsBCond(w))
    {
        return (w & 0xFF000010) | ((w & 0xF) ^ 1) | 2 << 5;
    }
    if (IsTb(w))
    {
        return ((w & 0xFFF8001F) ^ 0x01000000) | 2 << 5;
    }
    return ((w & 0xFF00001F) ^ 0x01000000) | 2 << 5;
}

// Why the host cannot run this word from a cave with native code execution, or nullptr. The native code patcher
// rewrites these in .text (nxemu-cpu nce/patcher.cpp); a cave is not in .text.
const char * NativeCodeProblem(uint32_t w, const PatchSets::Support & support)
{
    const bool svc = (w & 0xFFE0001F) == 0xD4000001;
    const bool rewritten_svc = svc && ((w >> 5) & 0xFFFF) <= support.max_svc_id;
    if (support.native_svc && rewritten_svc)
    {
        return nullptr;
    }
    if ((w & 0xFF000000) == 0xD4000000)
    {
        return "an exception (svc, brk)";
    }
    if ((w & 0xFFC00000) == 0xD5000000)
    {
        // System instructions: hints and barriers run, and the NZCV, FPCR and FPSR registers (mrs and msr)
        const uint32_t reg = (w >> 5) & 0xFFFF;
        const bool move = (w & 0xFFD00000) == 0xD5100000; // mrs, msr (register)
        if ((w & 0xFFFFF01F) == 0xD503201F || (w & 0xFFFFF01F) == 0xD503301F ||
            (move && (reg == 0xDA10 || reg == 0xDA20 || reg == 0xDA21)))
        {
            return nullptr;
        }
        return "a system instruction or register";
    }
    if ((w & 0x3F800000) == 0x08000000)
    {
        return "an exclusive load or store";
    }
    return nullptr;
}

uint32_t AlignUp(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

// A b, b.cond, cbz or tbz encoded at pc to target, nullopt out of its range
std::optional<uint32_t> EncodeLocalBranch(uint32_t w, uint64_t pc, uint64_t target)
{
    const int64_t delta = static_cast<int64_t>(target - pc) >> 2;
    if (IsB(w))
    {
        return EncodeB(pc, target);
    }
    if (IsTb(w))
    {
        return Fits(delta, 14) ? std::optional<uint32_t>((w & 0xFFF8001F) | (static_cast<uint32_t>(delta) & 0x3FFF) << 5) : std::nullopt;
    }
    return Fits(delta, 19) ? std::optional<uint32_t>((w & 0xFF00001F) | (static_cast<uint32_t>(delta) & 0x7FFFF) << 5) : std::nullopt;
}

// The branches a <branch>@<n> word may be: b (not bl), b.cond, cbz, cbnz, tbz, tbnz
bool IsLocalBranch(uint32_t w)
{
    return (w & 0xFC000000) == 0x14000000 || IsBCond(w) || IsCb(w) || IsTb(w);
}

// Lines of totk-pc-recomp's patch files that only its code generator reads, and those that name a set needing its
// runtime (the set is left out)
bool IsRecompHint(const std::string & keyword)
{
    return keyword == "spin" || keyword == "hook" || keyword == "stub" || keyword == "seed" || keyword == "entry";
}
bool IsRecompRuntime(const std::string & keyword)
{
    return keyword == "plugin" || keyword == "expect" || keyword == "orig" || keyword == "code";
}

bool ParseHex(const std::string & text, uint32_t & out)
{
    if (text.empty() || text.size() > 8)
    {
        return false;
    }
    char * end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, 16);
    if (end == nullptr || *end != '\0')
    {
        return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

std::string LowerHex(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return text;
}

uint32_t ReadWord(std::span<const uint8_t> image, uint32_t offset)
{
    uint32_t word;
    std::memcpy(&word, image.data() + offset, sizeof(word));
    return word;
}

void WriteWord(std::span<uint8_t> image, uint32_t offset, uint32_t word)
{
    std::memcpy(image.data() + offset, &word, sizeof(word));
}

// On when the default is 1, unless the environment variable says otherwise
bool SetSwitch(const std::string & env, const std::string & default_value)
{
    if (const char * value = env != "-" ? std::getenv(env.c_str()) : nullptr; value != nullptr && *value != '\0')
    {
        return std::strcmp(value, "0") != 0;
    }
    return default_value == "1";
}

// A parameter name or value: letters, digits, '.', '_' and '-'
bool IsToken(const std::string & text)
{
    return !text.empty() && text.size() <= 32 &&
           std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-'; });
}

bool IsNumber(const std::string & text)
{
    return !text.empty() && text.size() <= 9 && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c); });
}

const PatchSets::Param * FindParam(const std::vector<PatchSets::Param> & params, const std::string & name)
{
    const auto param = std::find_if(params.begin(), params.end(), [&](const PatchSets::Param & p) { return p.name == name; });
    return param != params.end() ? &*param : nullptr;
}

// "param <name> <default> <value>...": an error, or empty
std::string ParseParam(const std::vector<std::string> & parts, const std::vector<PatchSets::Param> & params, PatchSets::Param & out)
{
    if (parts.size() < 5 || parts.size() - 3 > PatchSets::MaxParamValues || !IsToken(parts[1]) || FindParam(params, parts[1]) != nullptr)
    {
        return fmt::format("expected \"param <name> <default> <value>...\" with a new name and 2 to {} values", PatchSets::MaxParamValues);
    }
    if (params.size() >= PatchSets::MaxParamsPerFile)
    {
        return fmt::format("more than {} parameters", PatchSets::MaxParamsPerFile);
    }
    out = {.name = parts[1], .default_value = parts[2], .values = {parts.begin() + 3, parts.end()}, .live = true};
    for (size_t i = 0; i < out.values.size(); i++)
    {
        if (!IsToken(out.values[i]) || std::find(out.values.begin(), out.values.begin() + i, out.values[i]) != out.values.begin() + i)
        {
            return fmt::format("parameter {}: value \"{}\" is not a token or is listed twice", out.name, out.values[i]);
        }
    }
    if (std::find(out.values.begin(), out.values.end(), out.default_value) == out.values.end())
    {
        return fmt::format("parameter {}: the default {} is not one of its values", out.name, out.default_value);
    }
    return {};
}

// The conditions after "set <name> <env> <default>", each "<param>=<value>[,<value>]": an error, or empty
using Conditions = std::vector<std::pair<const PatchSets::Param *, std::vector<std::string>>>;
std::string ParseConditions(const std::vector<std::string> & parts, const std::vector<PatchSets::Param> & params, Conditions & out)
{
    for (size_t i = 4; i < parts.size(); i++)
    {
        if (i == 4 && parts[i] == "ordered")
        {
            continue; // recomp's load order of mods: no effect here
        }
        const size_t equals = parts[i].find('=');
        const PatchSets::Param * param = equals != std::string::npos ? FindParam(params, parts[i].substr(0, equals)) : nullptr;
        if (param == nullptr)
        {
            return fmt::format("\"{}\" is not <param>=<value>[,<value>] of a parameter declared before", parts[i]);
        }
        std::vector<std::string> values;
        std::istringstream list(parts[i].substr(equals + 1));
        for (std::string value; std::getline(list, value, ',');)
        {
            if (std::find(param->values.begin(), param->values.end(), value) == param->values.end())
            {
                return fmt::format("parameter {} has no value \"{}\"", param->name, value);
            }
            values.push_back(value);
        }
        if (values.empty())
        {
            return fmt::format("\"{}\" lists no value", parts[i]);
        }
        out.emplace_back(param, std::move(values));
    }
    return {};
}

// The chosen value of a parameter: the one given when the parameter has it, else its default
const std::string & Chosen(const PatchSets::Param & param, const PatchSets::ParamValues & values)
{
    for (const auto & [name, value] : values)
    {
        if (name == param.name && std::find(param.values.begin(), param.values.end(), value) != param.values.end())
        {
            return value;
        }
    }
    return param.default_value;
}

bool ConditionsHold(const Conditions & conditions, const PatchSets::ParamValues & values)
{
    return std::all_of(conditions.begin(), conditions.end(), [&](const auto & condition) {
        const std::string & chosen = Chosen(*condition.first, values);
        return std::find(condition.second.begin(), condition.second.end(), chosen) != condition.second.end();
    });
}

std::vector<std::string> Tokens(const std::string & line)
{
    std::istringstream tokens(line.substr(0, line.find('#')));
    std::vector<std::string> parts;
    for (std::string part; tokens >> part;)
    {
        parts.push_back(part);
    }
    return parts;
}

// "@nxpatch <format>": whether the file is of a format this build reads
bool FormatSupported(const std::vector<std::string> & parts)
{
    return parts.size() == 2 && parts[1].size() <= 3 && IsNumber(parts[1]) && std::atoi(parts[1].c_str()) >= 1 &&
           std::atoi(parts[1].c_str()) <= PatchSets::Format;
}

} // namespace

std::optional<uint32_t> PatchSets::BindingValue(const Binding & binding, const std::string & value)
{
    const auto found = std::find(binding.values.begin(), binding.values.end(), value);
    if (found == binding.values.end())
    {
        return std::nullopt;
    }
    // The value itself only when every value is a whole number: a parameter never mixes values and indexes
    if (std::all_of(binding.values.begin(), binding.values.end(), IsNumber))
    {
        return static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    }
    return static_cast<uint32_t>(found - binding.values.begin());
}

PatchSets::PatchSets(const std::vector<VirtualFile> & files, const std::string & build_id, const std::string & module_name, Support support) :
    PatchSets(
        [&] {
            std::vector<File> out;
            for (const VirtualFile & file : files)
            {
                out.push_back({.file = file});
            }
            return out;
        }(),
        build_id, module_name, support)
{
}

PatchSets::PatchSets(const std::vector<File> & files, const std::string & build_id, const std::string & module_name, Support support) :
    m_cave_alignment(std::max(support.cave_alignment, PageSize)),
    m_native_code(support.native_code),
    m_features(support.features)
{
    for (const File & file : files)
    {
        Parse(file, build_id, module_name);
    }
    for (Set & set : m_sets)
    {
        if (!set.enabled || set.sites.empty())
        {
            continue;
        }
        bool reads_page = false;
        uint32_t cave_bytes = 0; // the words, the branch back and, for a conditional last word, the long branch it becomes
        std::string native;
        for (const Site & site : set.sites)
        {
            for (const Word & word : site.words)
            {
                reads_page |= word.page_reg >= 0;
                const char * problem = word.page_reg < 0 && site.words.size() > 1 ? NativeCodeProblem(word.value, support) : nullptr;
                if (support.native_code && problem != nullptr && native.empty())
                {
                    native = fmt::format("the cave word {:08x} at module offset {:#x} ({}:{}) is {}, which native code execution cannot run "
                                         "from a cave",
                                         word.value, site.offset, set.file, site.line, problem);
                }
            }
            if (site.words.size() > 1)
            {
                cave_bytes += static_cast<uint32_t>(site.words.size() + 1 + (LongLastBranch(site) ? 1 : 0)) * 4;
            }
        }
        const std::string missing = reads_page && !support.page_written ? "it reads the patch page, which this build does not write"
                                    : !native.empty()                   ? native
                                    : m_cave_bytes + uint64_t{cave_bytes} > MaxCaveBytes ? "the module's caves would pass the limit"
                                                                                         : "";
        if (!missing.empty())
        {
            m_problems.push_back(fmt::format("Patch set {} of {} left out: {}", set.name, set.file, missing));
            set.enabled = false;
            continue;
        }
        m_uses_page |= reads_page;
        m_cave_bytes += cave_bytes;
    }
}

uint32_t PatchSets::FeatureBit(const std::string & name)
{
    return name == "frame_step" ? FrameStep : name == "gpu_list_counts" ? GpuListCounts : 0;
}

bool PatchSets::LongLastBranch(const Site & site)
{
    const Word & last = site.words.back();
    return last.label < 0 && last.page_reg < 0 && IsConditional(last.value);
}

bool PatchSets::FileChangesShaders(const VirtualFile & file)
{
    if (file == nullptr || file->GetSize() > MaxFileSize)
    {
        return false;
    }
    const std::vector<uint8_t> bytes = file->ReadAllBytes();
    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    for (std::string line; std::getline(text, line);)
    {
        const std::vector<std::string> parts = Tokens(line);
        if (parts.empty())
        {
            continue;
        }
        if (parts[0] == "@nxpatch" && !FormatSupported(parts))
        {
            return false;
        }
        if (parts[0] == "@changes_shaders")
        {
            return parts.size() == 1;
        }
        if (!parts[0].starts_with("@"))
        {
            return false; // the header has ended
        }
    }
    return false;
}

std::string PatchSets::FileVersion(const VirtualFile & file)
{
    if (file == nullptr || file->GetSize() > MaxFileSize)
    {
        return {};
    }
    const std::vector<uint8_t> bytes = file->ReadAllBytes();
    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    for (std::string line; std::getline(text, line);)
    {
        std::istringstream tokens(line.substr(0, line.find('#')));
        std::string directive, version;
        tokens >> directive >> version;
        if (directive == "@version")
        {
            return version;
        }
        if (directive == "set" || directive == "site")
        {
            break;
        }
    }
    return {};
}

std::string PatchSets::FileSetSwitches(const VirtualFile & file, const ParamValues & values)
{
    if (file == nullptr || file->GetSize() > MaxFileSize)
    {
        return {};
    }
    const std::vector<uint8_t> bytes = file->ReadAllBytes();
    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    std::string switches;
    std::vector<Param> params;
    for (std::string line; std::getline(text, line);)
    {
        const std::vector<std::string> parts = Tokens(line);
        if (parts.empty())
        {
            continue;
        }
        if (parts[0] == "@nxpatch" && !FormatSupported(parts))
        {
            return {};
        }
        if (Param param; parts[0] == "param" && ParseParam(parts, params, param).empty())
        {
            params.push_back(std::move(param));
        }
        if (parts[0] == "set" && parts.size() >= 4)
        {
            Conditions conditions;
            const bool on = SetSwitch(parts[2], parts[3]) && ParseConditions(parts, params, conditions).empty() && ConditionsHold(conditions, values);
            switches += parts[1] + (on ? "=1\n" : "=0\n");
        }
    }
    return switches;
}

std::vector<PatchSets::Param> PatchSets::FileParams(const VirtualFile & file)
{
    if (file == nullptr || file->GetSize() > MaxFileSize)
    {
        return {};
    }
    const std::vector<uint8_t> bytes = file->ReadAllBytes();
    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    std::vector<Param> params;
    for (std::string line; std::getline(text, line);)
    {
        const std::vector<std::string> parts = Tokens(line);
        if (parts.empty())
        {
            continue;
        }
        if (parts[0] == "@nxpatch" && !FormatSupported(parts))
        {
            return {};
        }
        Param param;
        Conditions conditions;
        if (parts[0] == "param" && ParseParam(parts, params, param).empty())
        {
            params.push_back(std::move(param));
        }
        else if (parts[0] == "set" && parts.size() > 4 && ParseConditions(parts, params, conditions).empty())
        {
            for (const auto & condition : conditions)
            {
                params[condition.first - params.data()].live = false;
            }
        }
    }
    return params;
}

void PatchSets::Parse(const File & input, const std::string & build_id, const std::string & module_name)
{
    const VirtualFile & file = input.file;
    if (file == nullptr)
    {
        return;
    }
    std::string name = file->GetName();
    if (file->GetSize() > MaxFileSize)
    {
        m_problems.push_back(fmt::format("Patch sets {}: larger than {} bytes; file ignored", name, MaxFileSize));
        return;
    }
    const std::vector<uint8_t> bytes = file->ReadAllBytes();
    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    const std::string want_id = LowerHex(build_id).append(64, '0').substr(0, 64);

    bool matches = false;
    const size_t file_index = m_files.size();
    m_files.emplace_back();
    std::vector<Param> params;
    std::unordered_map<std::string, size_t> sets;
    size_t site_lines = 0;
    int line_number = 0;
    bool body = false; // a param, bind, set or site line came
    // The whole file is ignored: its sets go too (they are the last ones read)
    const auto reject = [&](int line, const std::string & why) {
        m_problems.push_back(fmt::format("Patch sets {}:{}: {}; file ignored", name, line, why));
        m_sets.erase(std::remove_if(m_sets.begin(), m_sets.end(), [&](const Set & set) { return set.file_index == file_index; }), m_sets.end());
        m_files.pop_back();
    };
    for (std::string line; std::getline(text, line);)
    {
        ++line_number;
        line = line.substr(0, line.find('#'));
        std::istringstream tokens(line);
        std::vector<std::string> parts;
        for (std::string part; tokens >> part;)
        {
            parts.push_back(part);
        }
        if (parts.empty())
        {
            continue;
        }
        if (parts[0] == "@nxpatch")
        {
            if (!FormatSupported(parts))
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: format {} is not one this build reads (up to {}); file ignored", name, line_number,
                                                 parts.size() > 1 ? parts[1] : "", Format));
                m_files.pop_back();
                return;
            }
            continue;
        }
        if (parts[0] == "@version" && parts.size() >= 2)
        {
            // Names the sets that follow in logs
            std::string version = parts[1];
            for (size_t i = 2; i < parts.size(); i++)
            {
                version += " " + parts[i];
            }
            name = fmt::format("{} ({})", file->GetName(), version);
            continue;
        }
        if (parts[0].starts_with("@nsobid-"))
        {
            matches = LowerHex(parts[0].substr(8)).append(64, '0').substr(0, 64) == want_id;
            if (!matches)
            {
                m_files.pop_back();
                return;
            }
            continue;
        }
        if (!matches)
        {
            m_problems.push_back(fmt::format("Patch sets {}:{}: no @nsobid line before the sets; file ignored", name, line_number));
            m_files.pop_back();
            return;
        }
        if (parts[0] == "@requires")
        {
            std::string problem = body ? "@requires must come before the param, set and site lines" : parts.size() < 2 ? "@requires names nothing" : "";
            for (size_t i = 1; problem.empty() && i < parts.size(); i++)
            {
                const uint32_t bit = FeatureBit(parts[i]);
                problem = bit == 0                   ? fmt::format("this build does not know the feature {}", parts[i])
                          : (m_features & bit) == 0 ? fmt::format("this build does not provide {}", parts[i])
                                                    : "";
            }
            if (!problem.empty())
            {
                reject(line_number, problem);
                return;
            }
            continue;
        }
        if (parts[0] == "@keeps_shaders" || parts[0] == "@changes_shaders")
        {
            if (body || parts.size() != 1)
            {
                reject(line_number, body ? fmt::format("{} must come before the param, set and site lines", parts[0])
                                         : fmt::format("{} takes nothing", parts[0]));
                return;
            }
            continue;
        }
        if (parts[0].starts_with("@"))
        {
            reject(line_number, fmt::format("unknown directive {}", parts[0]));
            return;
        }
        body = true;
        if (parts[0] == "param")
        {
            Param param;
            if (const std::string error = ParseParam(parts, params, param); !error.empty())
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: {}; line ignored", name, line_number, error));
                continue;
            }
            params.push_back(std::move(param));
        }
        else if (parts[0] == "bind")
        {
            const Param * param = parts.size() >= 3 ? FindParam(params, parts[1]) : nullptr;
            Binding binding;
            std::string error;
            if (param == nullptr)
            {
                error = "expected \"bind <param> present_rate\" or \"bind <param> page <offset>\" of a parameter declared before";
            }
            else if (parts[2] == "present_rate" && parts.size() == 3)
            {
                binding.kind = Binding::Kind::PresentRate;
                for (const std::string & value : param->values)
                {
                    const uint32_t rate = IsNumber(value) ? static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10)) : 0;
                    if (rate < MinPresentRate || rate > MaxPresentRate)
                    {
                        error = fmt::format("present_rate: value {} of {} is not a rate from {} to {} Hz", value, param->name, MinPresentRate, MaxPresentRate);
                    }
                }
            }
            else if (parts[2] == "page" && parts.size() == 4)
            {
                binding.kind = Binding::Kind::Page;
                if (!ParseHex(parts[3], binding.offset) || binding.offset < FirstParamOffset || binding.offset > PageSize - 4 || (binding.offset & 3) != 0)
                {
                    error = fmt::format("page: the offset must be 4-aligned from {:#x} to {:#x}", FirstParamOffset, PageSize - 4);
                }
            }
            else
            {
                error = "expected \"bind <param> present_rate\" or \"bind <param> page <offset>\"";
            }
            if (!error.empty())
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: {}; line ignored", name, line_number, error));
                continue;
            }
            binding.mod = input.mod;
            binding.param = param->name;
            binding.values = param->values;
            binding.value = Chosen(*param, input.values);
            m_files[file_index].bindings.push_back(std::move(binding));
        }
        else if (parts[0] == "set")
        {
            Conditions conditions;
            const std::string error = parts.size() < 4 || sets.contains(parts[1]) ? "expected \"set <name> <env> <default> [<param>=<value>...]\" with a new name"
                                                                                  : ParseConditions(parts, params, conditions);
            if (!error.empty())
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: {}", name, line_number, error));
                continue;
            }
            const bool on = SetSwitch(parts[2], parts[3]) && ConditionsHold(conditions, input.values);
            for (const auto & condition : conditions)
            {
                params[condition.first - params.data()].live = false;
            }
            sets.emplace(parts[1], m_sets.size());
            m_sets.push_back({.name = parts[1], .file = name, .file_index = file_index, .enabled = on, .switched_on = on});
        }
        else if (parts[0] == "site")
        {
            if (++site_lines > MaxSitesPerFile)
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: more than {} sites; the rest of the file is ignored", name, line_number, MaxSitesPerFile));
                return;
            }
            const std::unordered_map<std::string, size_t>::iterator set = parts.size() >= 6 ? sets.find(parts[1]) : sets.end();
            if (set == sets.end())
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: expected \"site <set> <module> <offset> <original> <word>...\" of a set named before", name, line_number));
                continue;
            }
            if (LowerHex(parts[2]) != LowerHex(module_name))
            {
                continue;
            }
            Site site{.set = set->second, .line = line_number};
            bool valid = ParseHex(parts[3], site.offset) && (site.offset & 3) == 0 && ParseHex(parts[4], site.original) &&
                         parts.size() - 5 <= MaxWordsPerSite;
            const size_t word_count = parts.size() - 5;
            for (size_t i = 5; valid && i < parts.size(); i++)
            {
                Word word;
                const size_t at = parts[i].find('@');
                if (parts[i].starts_with("@page:x"))
                {
                    word.page_reg = std::atoi(parts[i].c_str() + 7);
                    valid = word.page_reg >= 0 && word.page_reg <= 30 && parts[i].size() <= 9;
                    word.value = 0x90000000U | static_cast<uint32_t>(word.page_reg);
                }
                else if (at != std::string::npos)
                {
                    // <branch>@<n>: a branch to word n of the cave (n = the word count: the branch back)
                    const std::string target = parts[i].substr(at + 1);
                    valid = ParseHex(parts[i].substr(0, at), word.value) && IsLocalBranch(word.value) && IsNumber(target) && word_count > 1;
                    word.label = valid ? std::atoi(target.c_str()) : -1;
                    valid = valid && static_cast<size_t>(word.label) <= word_count;
                }
                else
                {
                    valid = ParseHex(parts[i], word.value);
                }
                // Only the last word may leave the cave
                valid = valid && (word.label >= 0 || i + 1 == parts.size() || !IsBranch(word.value));
                site.words.push_back(word);
            }
            if (!valid)
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: invalid site, set {} left out", name, line_number, parts[1]));
                m_sets[set->second].enabled = false;
                continue;
            }
            m_sets[set->second].sites.push_back(std::move(site));
        }
        else if (IsRecompRuntime(parts[0]))
        {
            if (const auto set = parts.size() >= 2 ? sets.find(parts[1]) : sets.end(); set != sets.end() && m_sets[set->second].enabled)
            {
                m_problems.push_back(fmt::format("Patch sets {}:{}: set {} left out: its {} line needs the runtime of a recompiled port", name,
                                                 line_number, parts[1], parts[0]));
                m_sets[set->second].enabled = false;
            }
        }
        else if (!IsRecompHint(parts[0]))
        {
            reject(line_number, fmt::format("unknown line \"{}\"", parts[0]));
            return;
        }
    }
    for (Binding & binding : m_files[file_index].bindings)
    {
        binding.live = FindParam(params, binding.param)->live;
    }
}

bool PatchSets::Empty() const
{
    return std::none_of(m_sets.begin(), m_sets.end(), [](const Set & set) { return set.enabled && !set.sites.empty(); });
}

uint32_t PatchSets::ReservedSize() const
{
    if (!m_uses_page && m_cave_bytes == 0)
    {
        return 0;
    }
    return CaveOffset() + CaveSize();
}

PatchSets::Layout PatchSets::Reserve(uint32_t image_end) const
{
    const uint32_t reserved = ReservedSize();
    if (reserved == 0)
    {
        return {image_end, 0, 0};
    }
    // The patch page starts on the cave alignment, so the caves after it do. With native code execution the caves
    // stay out of the data segment, so the guest never maps them, as with the padding after the image: once they
    // are read-write data, the kernel refuses to hide them.
    const uint32_t page_offset = AlignUp(image_end, m_cave_alignment);
    const uint32_t padding = page_offset - image_end;
    return {page_offset, padding + (m_native_code ? CaveOffset() : reserved), padding + reserved};
}

uint32_t PatchSets::CaveOffset() const
{
    return AlignUp(PageSize, m_cave_alignment);
}

uint32_t PatchSets::CaveSize() const
{
    return AlignUp(m_cave_bytes, m_cave_alignment);
}

std::optional<std::vector<uint32_t>> PatchSets::CaveWords(const Site & site, uint32_t cave, uint32_t page_offset)
{
    // The words are encoded as if each were at the site; each is encoded again for where it lands. Word i lands at
    // cave + 4 * i; the branch back after them, one word later when the last word becomes a long branch.
    const size_t count = site.words.size();
    const auto position = [&](size_t i) { return cave + static_cast<uint32_t>(4 * (i + (i == count && LongLastBranch(site) ? 1 : 0))); };
    std::vector<uint32_t> out;
    uint32_t pc = cave;
    for (size_t i = 0; i < count; i++)
    {
        const Word & word = site.words[i];
        const bool last = i + 1 == count;
        std::optional<uint32_t> value;
        if (word.page_reg >= 0)
        {
            value = EncodeAdrp(pc, page_offset, word.page_reg);
        }
        else if (word.label >= 0)
        {
            value = EncodeLocalBranch(word.value, pc, position(static_cast<size_t>(word.label)));
        }
        else if (last && IsBCond(word.value) && !IsConditional(word.value))
        {
            // b.al and b.nv are always taken
            value = EncodeB(pc, BranchTarget(word.value, site.offset));
        }
        else if (last && IsConditional(word.value))
        {
            // Out of a cave a conditional branch may not reach its target: skip a long branch to it instead
            out.push_back(InvertToSkipNext(word.value));
            pc += 4;
            value = EncodeB(pc, BranchTarget(word.value, site.offset));
        }
        else
        {
            value = Relocate(word.value, site.offset, pc);
        }
        if (!value)
        {
            return std::nullopt;
        }
        out.push_back(*value);
        pc += 4;
    }
    const std::optional<uint32_t> back = EncodeB(pc, site.offset + 4);
    if (!back)
    {
        return std::nullopt;
    }
    out.push_back(*back);
    return out;
}

void PatchSets::LogProblems() const
{
    for (const std::string & problem : m_problems)
    {
        LOG_WARNING(Loader, "{}", problem);
    }
}

bool PatchSets::Apply(std::span<uint8_t> image, uint32_t page_offset, bool report)
{
    const uint32_t reserved = ReservedSize();
    if (page_offset + static_cast<uint64_t>(reserved) > image.size() || (reserved != 0 && page_offset % m_cave_alignment != 0))
    {
        return false;
    }
    const uint32_t cave_end = page_offset + reserved;
    uint32_t cave = page_offset + CaveOffset();
    std::unordered_map<uint32_t, const Set *> claimed;
    bool page_used = false;
    // Per file: whether it has sets that are on for this module, and whether one of them did not apply
    std::vector<char> file_has_sets(m_files.size()), file_missed(m_files.size());
    for (const Set & set : m_sets)
    {
        if (set.switched_on && !set.sites.empty())
        {
            file_has_sets[set.file_index] = 1;
            file_missed[set.file_index] |= set.enabled ? 0 : 1;
        }
    }

    for (const Set & set : m_sets)
    {
        if (set.sites.empty())
        {
            // Its sites are for other modules
            continue;
        }
        if (!set.enabled)
        {
            if (report)
            {
                LOG_INFO(Loader, "Patch set {} of {} is off", set.name, set.file);
            }
            continue;
        }

        // Every word is checked and encoded before any is written, so a set applies whole or not at all
        std::vector<std::pair<uint32_t, uint32_t>> writes;
        std::vector<uint32_t> sites;
        std::string problem;
        uint32_t set_cave = cave;
        size_t in_caves = 0;
        bool set_page = false;
        for (const Site & site : set.sites)
        {
            const std::string where = fmt::format("module offset {:#x} ({}:{})", site.offset, set.file, site.line);
            if (const std::unordered_map<uint32_t, const Set *>::iterator owner = claimed.find(site.offset); owner != claimed.end())
            {
                // Half a fix is worse than none: the earlier set keeps the site and this one stays out
                problem = fmt::format("{} is patched by set {} of {}", where, owner->second->name, owner->second->file);
                break;
            }
            if (site.offset + uint64_t{4} > page_offset || std::find(sites.begin(), sites.end(), site.offset) != sites.end())
            {
                problem = where + " is outside the module or listed twice";
                break;
            }
            if (const uint32_t word = ReadWord(image, site.offset); word != site.original)
            {
                problem = fmt::format("{} holds {:08x}, not {:08x}", where, word, site.original);
                break;
            }
            for (const Word & word : site.words)
            {
                set_page |= word.page_reg >= 0;
            }
            sites.push_back(site.offset);
            if (site.words.size() == 1)
            {
                // In place: only an adrp to the patch page needs a reach check
                const Word & word = site.words[0];
                const std::optional<uint32_t> value =
                    word.page_reg >= 0 ? EncodeAdrp(site.offset, page_offset, word.page_reg) : std::optional<uint32_t>(word.value);
                if (!value)
                {
                    problem = where + ": the patch page is out of adrp range";
                    break;
                }
                writes.emplace_back(site.offset, *value);
                continue;
            }

            // The words run in a cave, then branch back after the site
            const std::optional<uint32_t> branch = EncodeB(site.offset, set_cave);
            const std::optional<std::vector<uint32_t>> words = CaveWords(site, set_cave, page_offset);
            if (!branch || !words || set_cave + words->size() * 4 > cave_end)
            {
                problem = where + (!branch ? ": the caves are out of branch range" : ": a word cannot run from a cave, its target is out of range");
                break;
            }
            writes.emplace_back(site.offset, *branch);
            for (const uint32_t word : *words)
            {
                writes.emplace_back(set_cave, word);
                set_cave += 4;
            }
            ++in_caves;
        }
        if (!problem.empty())
        {
            if (report)
            {
                LOG_WARNING(Loader, "Patch set {} of {} left out: {}", set.name, set.file, problem);
            }
            file_missed[set.file_index] = 1;
            continue;
        }

        for (const auto & [offset, word] : writes)
        {
            WriteWord(image, offset, word);
        }
        for (const uint32_t offset : sites)
        {
            claimed.emplace(offset, &set);
        }
        cave = set_cave;
        page_used |= set_page;
        if (report)
        {
            LOG_INFO(Loader, "Patch set {} of {}: {} sites patched ({} in caves)", set.name, set.file, sites.size(), in_caves);
        }
    }
    m_applied_bindings.clear();
    for (size_t i = 0; i < m_files.size(); i++)
    {
        if (m_files[i].bindings.empty())
        {
            continue;
        }
        if (!file_has_sets[i] || file_missed[i])
        {
            if (report && file_has_sets[i])
            {
                LOG_WARNING(Loader, "Patch sets: a set of mod {} did not apply, so its parameters change nothing", m_files[i].bindings[0].mod);
            }
            continue;
        }
        m_applied_bindings.insert(m_applied_bindings.end(), m_files[i].bindings.begin(), m_files[i].bindings.end());
    }
    return page_used;
}

} // namespace FileSys
