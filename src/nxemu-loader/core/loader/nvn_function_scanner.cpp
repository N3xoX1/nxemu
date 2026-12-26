// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loader/nvn_function_scanner.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <type_traits>
#include <utility>

namespace Loader::NvnFunctionScanner
{
namespace
{
constexpr std::string_view kPrefixMissingFromStoredNames = "nvn";
// Every NVN has this name: nvnBootstrapLoader gives a game this function, and it gives all the others.
constexpr std::string_view kAnchorName = "DeviceGetProcAddress";
constexpr std::string_view kBootstrapSymbol = "nvnBootstrapLoader";
constexpr std::string_view kVersionTag = "NintendoSDK_NVN-";

constexpr size_t kMaxNameLength = 128;
constexpr size_t kNeighboursToMatch = 6;
constexpr size_t kNeighbourOffsetsSize = (kNeighboursToMatch + 1) * sizeof(uint32_t);
constexpr size_t kMinFunctions = 64;
constexpr size_t kMaxCandidateNameLists = 4;
constexpr size_t kMaxCandidateFunctionLists = 64;
constexpr std::nullopt_t kTooManyCandidates = std::nullopt;

constexpr size_t kMaxDynamicEntries = 512;
constexpr size_t kSymbolSize = 24;
constexpr size_t kRelaSize = 24;
constexpr uint32_t kInstructionSize = sizeof(uint32_t);
constexpr uint32_t kPointerSize = sizeof(uint64_t);

constexpr size_t kMaxAccessorInstructions = 16;
constexpr size_t kMinCheckedAccessors = 24;
constexpr size_t kMaxWrongAccessorPercent = 5;

using NameList = std::vector<std::string_view>;
using NeighbourLengths = std::array<uint32_t, kNeighboursToMatch>;

struct RelocatedPointer
{
    uint32_t slot{};
    uint32_t target{};
};

struct StartRange
{
    uint32_t first{};
    uint32_t last{};
};

struct Accessor
{
    size_t index{};
    bool writes{};
};

enum class Access
{
    Unknown,
    ReadsObject,
    WritesObject,
};

template <typename T>
bool Read(std::span<const uint8_t> data, uint64_t offset, T & value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (offset > data.size() || data.size() - offset < sizeof(T))
    {
        return false;
    }
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return true;
}

std::span<const uint8_t> PartOrEmpty(std::span<const uint8_t> data, uint64_t offset, uint64_t size)
{
    if (offset > data.size() || size > data.size() - offset)
    {
        return {};
    }
    return data.subspan(static_cast<size_t>(offset), static_cast<size_t>(size));
}

std::span<const uint8_t> PartOrEmpty(std::span<const uint8_t> data, const Extent & extent)
{
    return PartOrEmpty(data, extent.offset, extent.size);
}

std::string_view Text(std::span<const uint8_t> data)
{
    return {reinterpret_cast<const char *>(data.data()), data.size()};
}

std::string_view ReadFunctionName(std::span<const uint8_t> rodata, uint64_t offset)
{
    if (offset >= rodata.size())
    {
        return {};
    }
    const std::string_view text = Text(rodata.subspan(static_cast<size_t>(offset)));
    size_t length = 0;
    while (length < text.size() && length <= kMaxNameLength)
    {
        const char c = text[length];
        const bool upper = c >= 'A' && c <= 'Z';
        if (c == '\0')
        {
            return text.substr(0, length);
        }
        if (!upper && (length == 0 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')))
        {
            return {};
        }
        length++;
    }
    return {};
}

enum class BootstrapSymbol
{
    Absent,
    Imported,
    Exported,
};

BootstrapSymbol FindBootstrapSymbol(std::span<const uint8_t> rodata, const Module & module)
{
    const std::string_view strings = Text(PartOrEmpty(rodata, module.dynstr_in_rodata));
    const std::span<const uint8_t> symbols = PartOrEmpty(rodata, module.dynsym_in_rodata);
    for (size_t at = 0; symbols.size() - at >= kSymbolSize; at += kSymbolSize)
    {
        uint32_t name = 0;
        uint16_t section = 0;
        Read(symbols, at, name);
        Read(symbols, at + 6, section);
        if (name < strings.size() && strings.size() - name > kBootstrapSymbol.size() &&
            strings[name + kBootstrapSymbol.size()] == '\0' &&
            strings.substr(name, kBootstrapSymbol.size()) == kBootstrapSymbol)
        {
            return section == 0 ? BootstrapSymbol::Imported : BootstrapSymbol::Exported;
        }
    }
    return BootstrapSymbol::Absent;
}

std::string ReadVersion(std::span<const uint8_t> rodata, const Module & module)
{
    constexpr size_t kMaxVersionLength = 32;

    // For example "SDK MW+Nintendo+NintendoSDK_NVN-15_3_1-Release"
    const std::string_view info = Text(PartOrEmpty(rodata, module.api_info_in_rodata));
    const size_t tag = info.find(kVersionTag);
    if (tag == std::string_view::npos)
    {
        return {};
    }
    std::string version;
    for (const char c : info.substr(tag + kVersionTag.size(), kMaxVersionLength))
    {
        if (c == '_')
        {
            version.push_back('.');
        }
        else if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
        {
            version.push_back(c);
        }
        else
        {
            break;
        }
    }
    return version;
}

std::optional<NameList> ReadNameListAround(std::span<const uint8_t> rodata, uint64_t anchor_entry, uint64_t anchor_name)
{
    uint32_t anchor_offset = 0;
    if (!Read(rodata, anchor_entry, anchor_offset) || anchor_offset > anchor_name)
    {
        return std::nullopt;
    }
    const uint64_t strings = anchor_name - anchor_offset;
    const std::string_view anchor = ReadFunctionName(rodata, anchor_name);

    // NVN finds a name by binary search, so names that are not contiguous and sorted are not its list.
    NameList names = {anchor};
    uint64_t first_entry = anchor_entry;
    for (uint32_t current = anchor_offset; current != 0;)
    {
        uint32_t previous = 0;
        if (first_entry < sizeof(uint32_t) || !Read(rodata, first_entry - sizeof(uint32_t), previous) || previous >= current)
        {
            return std::nullopt;
        }
        const std::string_view name = ReadFunctionName(rodata, strings + previous);
        if (name.empty() || static_cast<uint64_t>(previous) + name.size() + 1 != current || name >= names.back())
        {
            return std::nullopt;
        }
        names.push_back(name);
        first_entry -= sizeof(uint32_t);
        current = previous;
    }
    std::reverse(names.begin(), names.end());

    uint64_t end = anchor_offset + static_cast<uint64_t>(anchor.size()) + 1;
    for (uint64_t next_entry = anchor_entry + sizeof(uint32_t);; next_entry += sizeof(uint32_t))
    {
        uint32_t next = 0;
        const bool offsets_go_on = Read(rodata, next_entry, next) && next == end;
        const std::string_view name = ReadFunctionName(rodata, strings + end);
        const bool names_go_on = !name.empty() && name > names.back();
        if (offsets_go_on != names_go_on)
        {
            return std::nullopt;
        }
        if (!offsets_go_on)
        {
            break;
        }
        names.push_back(name);
        end += name.size() + 1;
    }
    return names.size() >= kMinFunctions ? std::optional<NameList>(std::move(names)) : std::nullopt;
}

std::optional<NeighbourLengths> ReadSortedNeighbourLengths(std::span<const uint8_t> rodata, uint64_t first_name)
{
    NeighbourLengths lengths;
    std::string_view last = ReadFunctionName(rodata, first_name);
    uint64_t next_name = first_name;
    for (uint32_t & length : lengths)
    {
        length = static_cast<uint32_t>(last.size() + 1);
        next_name += length;
        const std::string_view name = ReadFunctionName(rodata, next_name);
        if (name.empty() || name <= last)
        {
            return std::nullopt;
        }
        last = name;
    }
    return lengths;
}

bool OffsetsAreSpacedBy(const NeighbourLengths & lengths, std::span<const uint8_t, kNeighbourOffsetsSize> offsets)
{
    for (size_t i = 0; i < lengths.size(); i++)
    {
        std::array<uint32_t, 2> pair;
        std::memcpy(pair.data(), offsets.data() + i * sizeof(uint32_t), sizeof(pair));
        if (pair[1] - pair[0] != lengths[i])
        {
            return false;
        }
    }
    return true;
}

std::optional<std::vector<NameList>> FindNameLists(std::span<const uint8_t> rodata)
{
    std::string pattern(1, '\0');
    pattern += kAnchorName;
    pattern += '\0';

    // string_view::find would stop at every '\0', and .rodata is full of them.
    const std::boyer_moore_horspool_searcher searcher(pattern.begin(), pattern.end());
    const std::string_view text = Text(rodata);
    std::vector<NameList> lists;
    size_t anchors_in_a_list = 0;
    for (std::string_view::const_iterator match = std::search(text.begin(), text.end(), searcher); match != text.end();
         match = std::search(match + 1, text.end(), searcher))
    {
        const uint64_t anchor_name = static_cast<uint64_t>(match - text.begin()) + 1;
        const std::optional<NeighbourLengths> lengths = ReadSortedNeighbourLengths(rodata, anchor_name);
        if (!lengths)
        {
            continue;
        }
        if (++anchors_in_a_list > kMaxCandidateNameLists)
        {
            return kTooManyCandidates;
        }
        for (size_t entry = 0; entry + kNeighbourOffsetsSize <= rodata.size(); entry += sizeof(uint32_t))
        {
            if (!OffsetsAreSpacedBy(*lengths, rodata.subspan(entry).first<kNeighbourOffsetsSize>()))
            {
                continue;
            }
            if (std::optional<NameList> list = ReadNameListAround(rodata, entry, anchor_name))
            {
                if (lists.size() == kMaxCandidateNameLists)
                {
                    return kTooManyCandidates;
                }
                lists.push_back(std::move(*list));
            }
        }
    }
    return lists;
}

struct DynamicSection
{
    uint64_t symtab{};
    uint64_t rela{};
    uint64_t rela_size{};
    uint64_t relr{};
    uint64_t relr_size{};
};

std::optional<DynamicSection> ReadDynamicSection(const Module & module)
{
    constexpr uint64_t DT_NULL = 0;
    constexpr uint64_t DT_SYMTAB = 6;
    constexpr uint64_t DT_RELA = 7;
    constexpr uint64_t DT_RELASZ = 8;
    constexpr uint64_t DT_RELRSZ = 0x23;
    constexpr uint64_t DT_RELR = 0x24;
    constexpr std::array<char, 4> kModMagic = {'M', 'O', 'D', '0'};

    const std::span<const uint8_t> image = module.unrelocated_image;
    uint32_t mod = 0;
    std::array<char, 4> magic{};
    int32_t dynamic_offset = 0;
    if (!Read(image, static_cast<uint64_t>(module.text.offset) + 4, mod) || !Read(image, mod, magic) || magic != kModMagic ||
        !Read(image, static_cast<uint64_t>(mod) + 4, dynamic_offset))
    {
        return std::nullopt;
    }
    const int64_t dynamic = static_cast<int64_t>(mod) + dynamic_offset;
    if (dynamic < 0)
    {
        return std::nullopt;
    }

    DynamicSection section;
    for (size_t i = 0; i < kMaxDynamicEntries; i++)
    {
        std::array<uint64_t, 2> entry{};
        if (!Read(image, static_cast<uint64_t>(dynamic) + i * sizeof(entry), entry))
        {
            return std::nullopt;
        }
        const uint64_t tag = entry[0];
        const uint64_t value = entry[1];
        if (tag == DT_NULL)
        {
            break;
        }
        switch (tag)
        {
        case DT_SYMTAB: section.symtab = value; break;
        case DT_RELA: section.rela = value; break;
        case DT_RELASZ: section.rela_size = value; break;
        case DT_RELR: section.relr = value; break;
        case DT_RELRSZ: section.relr_size = value; break;
        default: break;
        }
    }
    return section;
}

void AddPointerInImage(std::span<const uint8_t> image, uint64_t slot, uint64_t target, std::vector<RelocatedPointer> & pointers)
{
    if (slot < image.size() && target < image.size())
    {
        pointers.push_back({static_cast<uint32_t>(slot), static_cast<uint32_t>(target)});
    }
}

void ReadRelaPointers(std::span<const uint8_t> image, std::span<const uint8_t> rela, uint64_t symtab, std::vector<RelocatedPointer> & pointers)
{
    constexpr uint32_t R_AARCH64_ABS64 = 257;
    constexpr uint32_t R_AARCH64_GLOB_DAT = 1025;
    constexpr uint32_t R_AARCH64_RELATIVE = 1027;

    for (size_t at = 0; rela.size() - at >= kRelaSize; at += kRelaSize)
    {
        std::array<uint64_t, 3> entry;
        std::memcpy(entry.data(), rela.data() + at, sizeof(entry));
        const uint64_t slot = entry[0];
        const uint32_t type = static_cast<uint32_t>(entry[1]);
        uint64_t target = entry[2];
        if (type == R_AARCH64_ABS64 || type == R_AARCH64_GLOB_DAT)
        {
            const uint64_t symbol = symtab + (entry[1] >> 32) * kSymbolSize;
            uint16_t section = 0;
            uint64_t value = 0;
            const bool readable = Read(image, symbol + 6, section) && Read(image, symbol + 8, value);
            const bool imported = section == 0;
            if (!readable || imported)
            {
                continue;
            }
            target += value;
        }
        else if (type != R_AARCH64_RELATIVE)
        {
            continue;
        }
        AddPointerInImage(image, slot, target, pointers);
    }
}

bool ReadRelrPointers(std::span<const uint8_t> image, std::span<const uint8_t> relr, std::vector<RelocatedPointer> & pointers)
{
    constexpr uint64_t kBytesPerBitmap = 63 * kPointerSize;

    uint64_t next_slot = 0;
    for (size_t at = 0; relr.size() - at >= kPointerSize; at += kPointerSize)
    {
        uint64_t entry = 0;
        uint64_t target = 0;
        std::memcpy(&entry, relr.data() + at, sizeof(entry));
        const bool is_bitmap = (entry & 1) != 0;
        if (!is_bitmap)
        {
            if (entry < next_slot || !Read(image, entry, target))
            {
                return false;
            }
            AddPointerInImage(image, entry, target, pointers);
            next_slot = entry + kPointerSize;
            continue;
        }
        for (uint64_t slot = next_slot, bits = entry >> 1; bits != 0; slot += kPointerSize, bits >>= 1)
        {
            const bool is_pointer = (bits & 1) != 0;
            if (!is_pointer)
            {
                continue;
            }
            if (!Read(image, slot, target))
            {
                return false;
            }
            AddPointerInImage(image, slot, target, pointers);
        }
        next_slot += kBytesPerBitmap;
        if (next_slot > image.size() + kBytesPerBitmap)
        {
            return false;
        }
    }
    return true;
}

std::optional<std::vector<RelocatedPointer>> ReadPointersSortedBySlot(const Module & module)
{
    const std::span<const uint8_t> image = module.unrelocated_image;
    const std::optional<DynamicSection> dynamic = ReadDynamicSection(module);
    if (!dynamic)
    {
        return std::nullopt;
    }
    const std::span<const uint8_t> rela = PartOrEmpty(image, dynamic->rela, dynamic->rela_size);
    const std::span<const uint8_t> relr = PartOrEmpty(image, dynamic->relr, dynamic->relr_size);
    if (rela.size() != dynamic->rela_size || relr.size() != dynamic->relr_size)
    {
        return std::nullopt;
    }

    std::vector<RelocatedPointer> pointers;
    pointers.reserve(std::min(image.size() / kPointerSize, rela.size() / kRelaSize + relr.size() / kPointerSize));
    ReadRelaPointers(image, rela, dynamic->symtab, pointers);
    if (!ReadRelrPointers(image, relr, pointers))
    {
        return std::nullopt;
    }

    const auto by_slot = [](const RelocatedPointer & a, const RelocatedPointer & b) { return a.slot < b.slot; };
    if (!std::is_sorted(pointers.begin(), pointers.end(), by_slot))
    {
        std::sort(pointers.begin(), pointers.end(), by_slot);
    }
    return pointers;
}

bool IsInstruction(const Module & module, uint32_t offset)
{
    return offset % kInstructionSize == 0 && offset >= module.text.offset && offset - module.text.offset < module.text.size;
}

std::optional<std::vector<StartRange>> FindRunsOfCodePointers(const Module & module, const std::vector<RelocatedPointer> & pointers, size_t min_count)
{
    std::vector<StartRange> ranges;
    for (size_t first = 0; first < pointers.size();)
    {
        size_t end = first;
        while (end < pointers.size() && IsInstruction(module, pointers[end].target) &&
               pointers[end].slot - pointers[first].slot == (end - first) * kPointerSize)
        {
            end++;
        }
        if (end - first >= min_count)
        {
            if (ranges.size() == kMaxCandidateFunctionLists)
            {
                return kTooManyCandidates;
            }
            ranges.push_back({pointers[first].slot, pointers[end - min_count].slot});
        }
        first = std::max(end, first + 1);
    }
    return ranges;
}

bool IsAdr(uint32_t insn)
{
    return (insn & 0x9F000000U) == 0x10000000U;
}

bool IsAdrp(uint32_t insn)
{
    return (insn & 0x9F000000U) == 0x90000000U;
}

int64_t AdrImmediate(uint32_t insn)
{
    const int64_t imm = static_cast<int64_t>(((insn >> 5) & 0x7FFFFU) << 2 | ((insn >> 29) & 3U));
    const bool negative = (imm & 0x100000) != 0;
    return negative ? imm - 0x200000 : imm;
}

bool IsAddImmediate64(uint32_t insn)
{
    return (insn & 0xFFC00000U) == 0x91000000U;
}

uint32_t AddImmediate(uint32_t insn)
{
    return (insn >> 10) & 0xFFFU;
}

uint32_t DestinationRegister(uint32_t insn)
{
    return insn & 0x1FU;
}

uint32_t BaseRegister(uint32_t insn)
{
    return (insn >> 5) & 0x1FU;
}

class ReferencedStarts
{
public:
    explicit ReferencedStarts(const std::vector<StartRange> & ranges) :
        m_ranges(ranges)
    {
        for (const StartRange & range : ranges)
        {
            m_lowest = std::min<uint64_t>(m_lowest, range.first);
            m_highest = std::max<uint64_t>(m_highest, range.last);
        }
    }

    void AddIfStart(uint64_t address)
    {
        if (address < m_lowest || address > m_highest || TooMany())
        {
            return;
        }
        const bool is_start = std::any_of(m_ranges.begin(), m_ranges.end(), [address](const StartRange & range) {
            return address >= range.first && address <= range.last && (address - range.first) % kPointerSize == 0;
        });
        if (is_start && std::find(m_starts.begin(), m_starts.end(), address) == m_starts.end())
        {
            m_starts.push_back(static_cast<uint32_t>(address));
        }
    }

    bool TooMany() const
    {
        return m_starts.size() > kMaxCandidateFunctionLists;
    }

    const std::vector<uint32_t> & Starts() const
    {
        return m_starts;
    }

private:
    const std::vector<StartRange> & m_ranges;
    std::vector<uint32_t> m_starts;
    uint64_t m_lowest = std::numeric_limits<uint64_t>::max();
    uint64_t m_highest = 0;
};

void AddAddressesMadeByCode(const Module & module, ReferencedStarts & starts)
{
    constexpr uint64_t kNoPage = ~0ULL;

    // Other writes to a register are ignored: a stale page can only add a candidate, and each is checked by its names.
    std::array<uint64_t, 32> pages;
    pages.fill(kNoPage);
    const uint8_t * const text = module.unrelocated_image.data() + module.text.offset;
    for (size_t at = 0; at + kInstructionSize <= module.text.size; at += kInstructionSize)
    {
        uint32_t insn = 0;
        std::memcpy(&insn, text + at, sizeof(insn));
        const int64_t pc = static_cast<int64_t>(module.text.offset) + static_cast<int64_t>(at);
        if (IsAdrp(insn))
        {
            pages[DestinationRegister(insn)] = static_cast<uint64_t>((pc & ~0xFFFLL) + AdrImmediate(insn) * 0x1000);
        }
        else if (IsAdr(insn))
        {
            starts.AddIfStart(static_cast<uint64_t>(pc + AdrImmediate(insn)));
        }
        else if (IsAddImmediate64(insn) && pages[BaseRegister(insn)] != kNoPage)
        {
            starts.AddIfStart(pages[BaseRegister(insn)] + AddImmediate(insn));
        }
    }
}

std::optional<std::vector<uint32_t>> FindReferencedStarts(const Module & module, const std::vector<RelocatedPointer> & pointers, const std::vector<StartRange> & ranges)
{
    if (ranges.empty())
    {
        return std::vector<uint32_t>{};
    }
    // Unrelated code pointers can touch the list on both sides, so only a reference to it tells where it starts.
    ReferencedStarts starts(ranges);
    for (const RelocatedPointer & pointer : pointers)
    {
        starts.AddIfStart(pointer.target);
    }
    AddAddressesMadeByCode(module, starts);
    if (starts.TooMany())
    {
        return kTooManyCandidates;
    }
    return starts.Starts();
}

bool IsReturn(uint32_t insn)
{
    return insn == 0xD65F03C0U;
}

bool IsPadding(uint32_t insn)
{
    return (insn >> 16) == 0;
}

bool IsBranch(uint32_t insn)
{
    const bool immediate = (insn & 0x7C000000U) == 0x14000000U;
    const bool compare_or_test = (insn & 0x7C000000U) == 0x34000000U;
    const bool conditional = (insn & 0xFE000000U) == 0x54000000U;
    const bool to_register = (insn & 0xFE000000U) == 0xD6000000U;
    return immediate || compare_or_test || conditional || to_register;
}

bool IsStoreOfOneRegister(uint32_t insn)
{
    if ((insn & 0x3A000000U) != 0x38000000U)
    {
        return false;
    }
    const uint32_t opc = (insn >> 22) & 3;
    const bool vector = (insn & 0x04000000U) != 0;
    const bool whole_vector_register = vector && opc == 2 && (insn >> 30) == 0;
    return opc == 0 || whole_vector_register;
}

bool IsStoreOfPair(uint32_t insn)
{
    return (insn & 0x3A400000U) == 0x28000000U;
}

Access ReadAccessor(const Module & module, uint32_t offset)
{
    constexpr uint32_t kObjectRegister = 0;

    bool writes = false;
    for (size_t i = 0; i < kMaxAccessorInstructions; i++, offset += kInstructionSize)
    {
        uint32_t insn = 0;
        if (!IsInstruction(module, offset) || !Read(module.unrelocated_image, offset, insn))
        {
            return Access::Unknown;
        }
        if (IsReturn(insn))
        {
            return writes ? Access::WritesObject : Access::ReadsObject;
        }
        if (IsBranch(insn) || IsPadding(insn))
        {
            return Access::Unknown;
        }
        writes = writes || (BaseRegister(insn) == kObjectRegister && (IsStoreOfOneRegister(insn) || IsStoreOfPair(insn)));
    }
    return Access::Unknown;
}

std::vector<Accessor> FindAccessors(const NameList & names)
{
    constexpr std::string_view kBuilder = "Builder";

    std::vector<Accessor> accessors;
    for (size_t i = 0; i < names.size(); i++)
    {
        const size_t builder = names[i].find(kBuilder);
        if (builder == std::string_view::npos)
        {
            continue;
        }
        const std::string_view action = names[i].substr(builder + kBuilder.size(), 3);
        if (action == "Set" || action == "Get")
        {
            accessors.push_back({i, action == "Set"});
        }
    }
    return accessors;
}

struct AccessorCheck
{
    size_t checked{};
    size_t wrong{};
};

AccessorCheck CheckAccessors(const Module & module, const std::vector<Accessor> & accessors, const std::vector<uint32_t> & functions, ptrdiff_t shift)
{
    AccessorCheck check;
    for (const Accessor & accessor : accessors)
    {
        const ptrdiff_t index = static_cast<ptrdiff_t>(accessor.index) + shift;
        if (index < 0 || index >= static_cast<ptrdiff_t>(functions.size()))
        {
            continue;
        }
        const Access access = ReadAccessor(module, functions[static_cast<size_t>(index)]);
        if (access == Access::Unknown)
        {
            continue;
        }
        check.checked++;
        check.wrong += (access == Access::WritesObject) != accessor.writes ? 1 : 0;
    }
    return check;
}

bool FunctionsDoWhatTheirNamesSay(const Module & module, const std::vector<Accessor> & accessors, const std::vector<uint32_t> & functions)
{
    const AccessorCheck in_place = CheckAccessors(module, accessors, functions, 0);
    if (in_place.checked < kMinCheckedAccessors || in_place.wrong * 100 > in_place.checked * kMaxWrongAccessorPercent)
    {
        return false;
    }
    // Most neighbours are the same kind of accessor, so a list off by one entry can pass the limit above.
    const AccessorCheck one_early = CheckAccessors(module, accessors, functions, -1);
    const AccessorCheck one_late = CheckAccessors(module, accessors, functions, 1);
    return in_place.wrong < one_early.wrong && in_place.wrong < one_late.wrong;
}

std::vector<uint32_t> ReadContiguousTargets(const std::vector<RelocatedPointer> & pointers, uint32_t start, size_t count)
{
    std::vector<RelocatedPointer>::const_iterator pointer = std::lower_bound(
        pointers.begin(), pointers.end(), start, [](const RelocatedPointer & a, uint32_t slot) { return a.slot < slot; });
    std::vector<uint32_t> targets;
    targets.reserve(count);
    for (; targets.size() < count && pointer != pointers.end(); ++pointer)
    {
        targets.push_back(pointer->target);
    }
    return targets;
}

std::vector<Function> NameFunctions(const NameList & names, const std::vector<uint32_t> & offsets)
{
    std::vector<Function> functions;
    functions.reserve(names.size());
    for (size_t i = 0; i < names.size(); i++)
    {
        functions.push_back({std::string(kPrefixMissingFromStoredNames).append(names[i]), offsets[i]});
    }
    return functions;
}

std::vector<Function> FindFunctionsIfUnambiguous(const Module & module, std::span<const uint8_t> rodata)
{
    const std::optional<std::vector<NameList>> name_lists = FindNameLists(rodata);
    if (!name_lists || name_lists->empty())
    {
        return {};
    }
    const std::optional<std::vector<RelocatedPointer>> pointers = ReadPointersSortedBySlot(module);
    if (!pointers)
    {
        return {};
    }

    std::vector<Function> found;
    for (const NameList & names : *name_lists)
    {
        const std::optional<std::vector<StartRange>> ranges = FindRunsOfCodePointers(module, *pointers, names.size());
        if (!ranges)
        {
            return {};
        }
        const std::optional<std::vector<uint32_t>> starts = FindReferencedStarts(module, *pointers, *ranges);
        if (!starts)
        {
            return {};
        }
        const std::vector<Accessor> accessors = FindAccessors(names);
        for (const uint32_t start : *starts)
        {
            const std::vector<uint32_t> offsets = ReadContiguousTargets(*pointers, start, names.size());
            if (offsets.size() != names.size() || !FunctionsDoWhatTheirNamesSay(module, accessors, offsets))
            {
                continue;
            }
            const bool ambiguous = !found.empty();
            if (ambiguous)
            {
                return {};
            }
            found = NameFunctions(names, offsets);
        }
    }
    return found;
}

void ScanModule(const Module & module, Result & result)
{
    const std::span<const uint8_t> image = module.unrelocated_image;
    const std::span<const uint8_t> rodata = PartOrEmpty(image, module.rodata);
    const std::span<const uint8_t> text = PartOrEmpty(image, module.text);
    if (rodata.empty() || text.empty() || image.size() > std::numeric_limits<uint32_t>::max())
    {
        return;
    }
    const BootstrapSymbol bootstrap = FindBootstrapSymbol(rodata, module);
    const bool library_is_in_another_module = bootstrap == BootstrapSymbol::Imported;
    if (library_is_in_another_module)
    {
        return;
    }
    result.version = ReadVersion(rodata, module);
    result.functions = FindFunctionsIfUnambiguous(module, rodata);
    if (!result.functions.empty())
    {
        result.status = Status::Found;
    }
    else if (bootstrap == BootstrapSymbol::Exported || !result.version.empty())
    {
        result.status = Status::NotRecognised;
    }
}
} // namespace

std::optional<uint32_t> Result::FindImageOffset(std::string_view name) const
{
    const std::vector<Function>::const_iterator function = std::lower_bound(
        functions.begin(), functions.end(), name, [](const Function & a, std::string_view b) { return a.name < b; });
    if (function == functions.end() || function->name != name)
    {
        return std::nullopt;
    }
    return function->image_offset;
}

Result Scan(const Module & module)
{
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    Result result;
    ScanModule(module, result);
    result.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    return result;
}
} // namespace Loader::NvnFunctionScanner
