// SPDX-License-Identifier: GPL-2.0-or-later
// The modules are synthetic: nothing in this file comes from a game.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "core/loader/nvn_function_scanner.h"

namespace
{
using namespace Loader::NvnFunctionScanner;

void Check(bool ok, const char * msg)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::abort();
    }
}

enum class Relocations
{
    Rela,
    ReversedRela,
    Relr,
    Abs64WithSymbol,
};

enum class Reference
{
    None,
    Pointer,
    AdrpAdd,
    Adr,
};

enum class Symbol
{
    None,
    Imported,
    Exported,
};

struct Options
{
    size_t builder_types = 20;
    Relocations relocations = Relocations::Rela;
    Reference reference = Reference::Pointer;
    Symbol symbol = Symbol::Exported;
    uint32_t code_start = 0x1000;
    uint32_t other_pointers_before_list = 0;
    uint32_t other_pointers_after_list = 0;
    int32_t reference_shift_in_entries = 0;
    bool version = true;
    bool list_of_forwarders = false;
    bool duplicate_list = false;
    bool names_out_of_order = false;
    bool wrong_name_offset = false;
    bool anchor_name_outside_list = false;
    bool name_list = true;
    size_t wrong_accessors = 0;
};

struct Synthetic
{
    std::vector<uint8_t> image;
    Module module_without_image;
    std::map<std::string, uint32_t> expected;
};

constexpr uint32_t kStrX1ToObject = 0xF9000401U;
constexpr uint32_t kStpX1ToObject = 0xA9007C01U;
constexpr uint32_t kLdrX0FromObject = 0xF9400400U;
constexpr uint32_t kLdrX1FromTable = 0xF9400101U;
constexpr uint32_t kBrX1 = 0xD61F0020U;
constexpr uint32_t kRet = 0xD65F03C0U;
constexpr uint32_t kCodeSize = 0x1800;
constexpr uint32_t kDynamicSectionSize = 8 * 16;
constexpr uint32_t kModHeaderSize = 8;
constexpr uint32_t kHeadersAtEndOfRodata = kDynamicSectionSize + kModHeaderSize;
constexpr uint64_t kSlotsPerRelrBitmap = 63;
constexpr uint64_t kRelaAbs64 = 257;
constexpr uint64_t kRelaRelative = 1027;

void Write32(std::vector<uint8_t> & image, size_t at, uint32_t value)
{
    std::memcpy(image.data() + at, &value, sizeof(value));
}

void Write64(std::vector<uint8_t> & image, size_t at, uint64_t value)
{
    std::memcpy(image.data() + at, &value, sizeof(value));
}

uint32_t Append(std::vector<uint8_t> & image, const void * data, size_t size, size_t alignment)
{
    image.resize((image.size() + alignment - 1) / alignment * alignment);
    const size_t at = image.size();
    const uint8_t * const bytes = static_cast<const uint8_t *>(data);
    image.insert(image.end(), bytes, bytes + size);
    return static_cast<uint32_t>(at);
}

uint32_t Append64(std::vector<uint8_t> & image, const std::vector<uint64_t> & values)
{
    return Append(image, values.data(), values.size() * sizeof(uint64_t), 8);
}

std::vector<std::string> MakeNames(size_t types)
{
    std::vector<std::string> names = {"DeviceGetProcAddress", "DeviceInitialize", "MemoryPoolFlushMappedRange",
                                      "MemoryPoolInvalidateMappedRange", "QueueFinish", "QueuePresentTexture",
                                      "QueueSubmitCommands", "QueueWaitSync", "WindowSetPresentInterval"};
    for (size_t i = 0; i < types; i++)
    {
        const std::string type = std::string(1, static_cast<char>('A' + i % 26)) + "type" + std::to_string(i) + "Builder";
        for (const char * action : {"GetColor", "GetSize", "Initialize", "SetColor", "SetDefaults", "SetSize"})
        {
            names.push_back(type + action);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

uint32_t EncodeAdr(uint32_t reg, int64_t imm, bool page)
{
    const uint32_t bits = static_cast<uint32_t>(imm) & 0x1FFFFFU;
    return (page ? 0x90000000U : 0x10000000U) | (bits & 3U) << 29 | (bits >> 2) << 5 | reg;
}

uint32_t EncodeAddImmediate(uint32_t reg, uint64_t imm)
{
    return 0x91000000U | static_cast<uint32_t>(imm & 0xFFF) << 10 | reg << 5 | reg;
}

Synthetic Make(const Options & options)
{
    Synthetic out;
    std::vector<uint8_t> & image = out.image;
    std::vector<std::string> names = MakeNames(options.builder_types);
    if (options.names_out_of_order)
    {
        std::swap(names[names.size() / 2], names[names.size() / 2 + 1]);
    }
    const uint32_t count = static_cast<uint32_t>(names.size());

    const uint32_t text_size = options.code_start + 2 * kCodeSize;
    image.resize(text_size);
    std::vector<uint64_t> functions(count);
    std::vector<uint64_t> forwarders(count);
    size_t wrong = options.wrong_accessors;
    for (uint32_t i = 0; i < count; i++)
    {
        const uint32_t shuffled = i * 7 % count;
        const uint32_t at = options.code_start + shuffled * 16;
        bool writes = names[i].find("BuilderSet") != std::string::npos;
        if (names[i].find("Builder") != std::string::npos && wrong != 0 && names[i].find("Initialize") == std::string::npos)
        {
            writes = !writes;
            wrong--;
        }
        if (writes)
        {
            Write32(image, at, i % 2 == 0 ? kStrX1ToObject : kStpX1ToObject);
        }
        else
        {
            Write32(image, at, kLdrX0FromObject);
        }
        Write32(image, at + 4, kRet);
        functions[i] = at;

        forwarders[i] = options.code_start + kCodeSize + i * 16;
        Write32(image, forwarders[i], kLdrX1FromTable);
        Write32(image, forwarders[i] + 4, kBrX1);
        out.expected["nvn" + names[i]] = at;
    }

    image.resize((image.size() + 0xFFF) & ~size_t{0xFFF});
    const uint32_t rodata = static_cast<uint32_t>(image.size());
    const std::string strings = std::string("\0nvnBootstrapLoaderInternal\0nvnBootstrapLoader\0", 47);
    const uint32_t dynstr = Append(image, strings.data(), strings.size(), 1);
    std::vector<uint64_t> symbols(3);
    for (const uint32_t name : {1U, 28U})
    {
        if (options.symbol != Symbol::None)
        {
            symbols.push_back(name | (options.symbol == Symbol::Exported ? 1ULL << 48 : 0));
            symbols.push_back(options.code_start);
            symbols.push_back(4);
        }
    }
    const uint64_t first_function_symbol = symbols.size() / 3;
    if (options.relocations == Relocations::Abs64WithSymbol)
    {
        for (const uint64_t function : functions)
        {
            symbols.insert(symbols.end(), {1ULL << 48, function, 8});
        }
    }
    const uint32_t dynsym = Append64(image, symbols);
    const std::string info = std::string("SDK MW+Maker+Other-1_0-Release\0SDK MW+Nintendo+NintendoSDK_NVN-98_7_6-Release\0", 79);
    const uint32_t api_info = Append(image, info.data(), info.size(), 4);
    if (options.anchor_name_outside_list)
    {
        const std::string lone = std::string("\0DeviceGetProcAddress\0Error %d\0", 31);
        Append(image, lone.data(), lone.size(), 1);
    }
    if (options.name_list)
    {
        const std::string looks_like_part_of_first_name = "222";
        std::string list = looks_like_part_of_first_name;
        std::vector<uint32_t> offsets;
        for (const std::string & name : names)
        {
            offsets.push_back(static_cast<uint32_t>(list.size() - looks_like_part_of_first_name.size()));
            list += name + '\0';
        }
        if (options.wrong_name_offset)
        {
            offsets[count - 10]++;
        }
        offsets.push_back(7);
        Append(image, list.data(), list.size(), 1);
        const uint32_t zeros = 0;
        Append(image, &zeros, sizeof(zeros), 4);
        Append(image, offsets.data(), offsets.size() * sizeof(uint32_t), 4);
    }

    std::map<uint64_t, uint64_t> target_by_slot;
    std::map<uint64_t, uint64_t> symbol_by_slot;
    const uint64_t most_relocation_bytes = count * 3 * 24;
    uint64_t slot = ((image.size() + 0x1FFF + most_relocation_bytes) & ~uint64_t{0xFFF}) + 0x18;
    const uint64_t got = slot;
    slot += 32;
    const auto add_list = [&](const std::vector<uint64_t> & targets, bool symbolic) {
        for (uint32_t i = 0; i < options.other_pointers_before_list; i++, slot += 8)
        {
            target_by_slot[slot] = options.code_start + 2 * kCodeSize - 16;
        }
        const uint64_t start = slot;
        for (size_t i = 0; i < targets.size(); i++, slot += 8)
        {
            target_by_slot[slot] = targets[i];
            if (symbolic)
            {
                symbol_by_slot[slot] = first_function_symbol + i;
            }
        }
        for (uint32_t i = 0; i < options.other_pointers_after_list; i++, slot += 8)
        {
            target_by_slot[slot] = options.code_start + 2 * kCodeSize - 16;
        }
        slot += 16;
        return start;
    };
    const uint64_t forwarder_list = options.list_of_forwarders ? add_list(forwarders, false) : 0;
    const uint64_t function_list = add_list(functions, options.relocations == Relocations::Abs64WithSymbol);
    const uint64_t second_list = options.duplicate_list ? add_list(functions, false) : 0;
    if (options.list_of_forwarders)
    {
        target_by_slot[got + 8] = forwarder_list;
    }
    if (options.duplicate_list)
    {
        target_by_slot[got + 16] = second_list;
    }
    const uint64_t referenced = function_list + static_cast<int64_t>(options.reference_shift_in_entries) * 8;
    const uint32_t reader = 0x100;
    switch (options.reference)
    {
    case Reference::None: break;
    case Reference::Pointer: target_by_slot[got] = referenced; break;
    case Reference::AdrpAdd:
        Write32(image, reader, EncodeAdr(9, static_cast<int64_t>(referenced >> 12) - (reader >> 12), true));
        Write32(image, reader + 8, EncodeAddImmediate(9, referenced));
        break;
    case Reference::Adr: Write32(image, reader, EncodeAdr(9, static_cast<int64_t>(referenced) - reader, false)); break;
    }

    std::vector<uint64_t> rela;
    std::vector<uint64_t> relr;
    if (options.relocations == Relocations::Relr)
    {
        uint64_t next = 0;
        for (const std::pair<const uint64_t, uint64_t> & pointer : target_by_slot)
        {
            if (relr.empty() || pointer.first < next || pointer.first >= next + kSlotsPerRelrBitmap * 8)
            {
                const uint64_t empty_bitmap = 1;
                relr.push_back(pointer.first);
                next = pointer.first + 8;
                relr.push_back(empty_bitmap);
                continue;
            }
            relr.back() |= 1ULL << ((pointer.first - next) / 8 + 1);
        }
    }
    else
    {
        for (const std::pair<const uint64_t, uint64_t> & pointer : target_by_slot)
        {
            const std::map<uint64_t, uint64_t>::const_iterator symbol = symbol_by_slot.find(pointer.first);
            const std::vector<uint64_t> entry = symbol != symbol_by_slot.end()
                ? std::vector<uint64_t>{pointer.first, symbol->second << 32 | kRelaAbs64, 0}
                : std::vector<uint64_t>{pointer.first, kRelaRelative, pointer.second};
            rela.insert(options.relocations == Relocations::ReversedRela ? rela.begin() : rela.end(), entry.begin(), entry.end());
        }
    }
    const uint32_t rela_at = Append64(image, rela);
    const uint32_t relr_at = Append64(image, relr);
    const uint32_t dynamic = Append64(image, {5, dynstr, 6, dynsym, 7, rela_at, 8, rela.size() * 8, 9, 24, 0x24, relr_at, 0x23, relr.size() * 8, 0, 0});
    const uint32_t mod = Append(image, "MOD0", 4, 4);
    const uint32_t dynamic_offset = dynamic - mod;
    Append(image, &dynamic_offset, 4, 4);
    Write32(image, 4, mod);
    const uint32_t rodata_size = static_cast<uint32_t>(image.size()) - rodata;

    Check(image.size() <= got, "the read-only data of the test module fits");
    image.resize(slot);
    if (options.relocations == Relocations::Relr)
    {
        for (const std::pair<const uint64_t, uint64_t> & pointer : target_by_slot)
        {
            Write64(image, pointer.first, pointer.second);
        }
    }

    out.module_without_image.text = {0, text_size};
    out.module_without_image.rodata = {rodata, rodata_size};
    out.module_without_image.dynstr_in_rodata = {dynstr - rodata, static_cast<uint32_t>(strings.size())};
    out.module_without_image.dynsym_in_rodata = {dynsym - rodata, static_cast<uint32_t>(symbols.size() * 8)};
    if (options.version)
    {
        out.module_without_image.api_info_in_rodata = {api_info - rodata, static_cast<uint32_t>(info.size())};
    }
    return out;
}

Result Scan(const Synthetic & synthetic)
{
    Module module = synthetic.module_without_image;
    module.unrelocated_image = synthetic.image;
    return Loader::NvnFunctionScanner::Scan(module);
}

void CheckFound(const Options & options, const char * msg)
{
    const Synthetic synthetic = Make(options);
    const Result result = Scan(synthetic);
    Check(result.status == Status::Found && result.functions.size() == synthetic.expected.size(), msg);
    std::map<std::string, uint32_t>::const_iterator expected = synthetic.expected.begin();
    for (const Function & function : result.functions)
    {
        Check(function.name == expected->first && function.image_offset == expected->second, msg);
        Check(result.FindImageOffset(function.name) == function.image_offset, msg);
        ++expected;
    }
    Check(result.version == (options.version ? "98.7.6" : ""), msg);
}

void CheckStatus(const Options & options, Status status, const char * msg)
{
    const Result result = Scan(Make(options));
    Check(result.status == status && result.functions.empty(), msg);
}

void TestFound()
{
    CheckFound({}, "the plain module");
    CheckFound({.relocations = Relocations::ReversedRela}, "relocations in any order");
    CheckFound({.relocations = Relocations::Relr}, "packed relocations");
    CheckFound({.relocations = Relocations::Abs64WithSymbol}, "relocations by symbol");
    CheckFound({.reference = Reference::AdrpAdd}, "an address the code makes with ADRP and ADD");
    CheckFound({.relocations = Relocations::Relr, .reference = Reference::Adr}, "an address the code makes with ADR");
    CheckFound({.other_pointers_before_list = 4, .other_pointers_after_list = 5}, "other pointers to code around the list");
    CheckFound({.reference = Reference::AdrpAdd, .other_pointers_before_list = 1, .other_pointers_after_list = 1, .list_of_forwarders = true}, "a list of functions that jump on");
    CheckFound({.anchor_name_outside_list = true}, "the known name outside of the list too");
    CheckFound({.symbol = Symbol::None, .version = false}, "a library no symbol tells of");
    CheckFound({.wrong_accessors = 1}, "one accessor that does not do what its name says");

    CheckFound({.builder_types = 60, .code_start = 0x2340}, "a larger library");
    CheckFound({.builder_types = 11, .code_start = 0x10480}, "a smaller library");

    const Result result = Scan(Make({}));
    Check(!result.FindImageOffset("nvnNoSuchFunction") && !result.FindImageOffset("") && !result.FindImageOffset("DeviceGetProcAddress") && !result.FindImageOffset("zzz"), "a name that is not there");
}

void TestNotFound()
{
    CheckStatus({.symbol = Symbol::Imported}, Status::NoLibrary, "a module that uses the library of another");
    CheckStatus({.symbol = Symbol::None, .version = false, .name_list = false}, Status::NoLibrary, "a module without the library");
    CheckStatus({.symbol = Symbol::None, .version = false, .anchor_name_outside_list = true, .name_list = false}, Status::NoLibrary, "only the known name");
    CheckStatus({.reference = Reference::None, .symbol = Symbol::None, .version = false}, Status::NoLibrary, "a list of names in some other module");

    CheckStatus({.name_list = false}, Status::NotRecognised, "names stored in another way");
    CheckStatus({.names_out_of_order = true}, Status::NotRecognised, "names out of order");
    CheckStatus({.wrong_name_offset = true}, Status::NotRecognised, "a list whose offsets end before its names");
    CheckStatus({.builder_types = 8}, Status::NotRecognised, "too few functions");
    CheckStatus({.reference = Reference::None}, Status::NotRecognised, "a list nothing reads");
    CheckStatus({.reference = Reference::None, .list_of_forwarders = true}, Status::NotRecognised, "only the functions that jump on are read");
    CheckStatus({.duplicate_list = true}, Status::NotRecognised, "two lists that fit");
    CheckStatus({.wrong_accessors = 20}, Status::NotRecognised, "functions that do not do what their names say");
    for (const int32_t shift : {-2, -1, 1, 2})
    {
        CheckStatus({.other_pointers_before_list = 3, .other_pointers_after_list = 3, .reference_shift_in_entries = shift}, Status::NotRecognised, "every name with the function of another entry");
    }
}

void ScanHostile(const std::vector<uint8_t> & bytes, size_t size, Module module)
{
    // A copy of exactly this size, so ASan sees a read past it.
    const std::unique_ptr<uint8_t[]> image = std::make_unique<uint8_t[]>(size);
    std::copy_n(bytes.begin(), size, image.get());
    module.unrelocated_image = {image.get(), size};
    const Result result = Loader::NvnFunctionScanner::Scan(module);
    Check((result.status == Status::Found) == !result.functions.empty(), "a list only when it was found");
    for (const Function & function : result.functions)
    {
        Check(function.image_offset % 4 == 0 && function.image_offset - module.text.offset < module.text.size, "every function is code");
    }
    Check(std::equal(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(size), image.get()), "the module is left as it is");
}

void TestTruncated(const Synthetic & synthetic, std::mt19937 & random)
{
    const std::vector<uint8_t> & image = synthetic.image;
    for (size_t size = 0; size < image.size(); size += 1 + random() % 997)
    {
        ScanHostile(image, size, synthetic.module_without_image);
        Module module = synthetic.module_without_image;
        module.text.size = std::min<uint32_t>(module.text.size, static_cast<uint32_t>(size));
        module.rodata.offset = std::min<uint32_t>(module.rodata.offset, static_cast<uint32_t>(size));
        module.rodata.size = std::min<uint32_t>(module.rodata.size, static_cast<uint32_t>(size) - module.rodata.offset);
        ScanHostile(image, size, module);
    }
}

void TestNonsenseExtents(const Synthetic & synthetic, std::mt19937 & random)
{
    for (int round = 0; round < 300; round++)
    {
        Module module = synthetic.module_without_image;
        Extent * const extents[] = {&module.text, &module.rodata, &module.api_info_in_rodata, &module.dynstr_in_rodata, &module.dynsym_in_rodata};
        Extent & extent = *extents[random() % 5];
        uint32_t & field = random() % 2 == 0 ? extent.offset : extent.size;
        field = random() % 2 == 0 ? static_cast<uint32_t>(random()) : 0xFFFFFFFFU - random() % 32;
        ScanHostile(synthetic.image, synthetic.image.size(), module);
    }
}

void TestDamaged(const Synthetic & synthetic, std::mt19937 & random)
{
    const std::vector<uint8_t> & image = synthetic.image;
    for (int round = 0; round < 3000; round++)
    {
        std::vector<uint8_t> damaged = image;
        const uint32_t first = round % 8 == 0 ? 0 : synthetic.module_without_image.rodata.offset;
        for (uint32_t i = 0; i < 1U + random() % 8; i++)
        {
            const size_t at = (first + random() % (damaged.size() - first - 4)) & ~size_t{3};
            const uint32_t values[] = {0, 0xFFFFFFFFU, 0x7FFFFFFFU, static_cast<uint32_t>(random()), static_cast<uint32_t>(random() % damaged.size())};
            Write32(damaged, at, values[random() % 5]);
        }
        if (round % 3 == 0)
        {
            const Extent & rodata = synthetic.module_without_image.rodata;
            const size_t headers = rodata.offset + rodata.size - kHeadersAtEndOfRodata;
            Write32(damaged, headers + random() % (kHeadersAtEndOfRodata / 4) * 4, round % 2 == 0 ? static_cast<uint32_t>(random() % damaged.size()) : static_cast<uint32_t>(random()));
        }
        ScanHostile(damaged, damaged.size(), synthetic.module_without_image);
    }
}

void TestEveryBitSet()
{
    const std::vector<uint8_t> image(0x40000, 0xFF);
    ScanHostile(image, image.size(), {.unrelocated_image = {}, .text = {0, 0x10000}, .rodata = {0x10000, 0x20000}, .api_info_in_rodata = {0, 0x20000}, .dynstr_in_rodata = {0, 0x20000}, .dynsym_in_rodata = {0, 0x20000}});
}

void TestAnchorNameRepeated()
{
    std::vector<uint8_t> image(0x40000);
    const std::string_view name("DeviceGetProcAddress\0", 21);
    for (size_t at = 0; at + name.size() <= image.size(); at += name.size())
    {
        std::memcpy(image.data() + at, name.data(), name.size());
    }
    ScanHostile(image, image.size(), {.unrelocated_image = {}, .text = {0, 0x10000}, .rodata = {0x10000, 0x20000}, .api_info_in_rodata = {}, .dynstr_in_rodata = {}, .dynsym_in_rodata = {}});
}

void TestHostile()
{
    std::mt19937 random(1);
    for (const Relocations relocations : {Relocations::Rela, Relocations::Relr, Relocations::Abs64WithSymbol})
    {
        const Synthetic synthetic = Make({.builder_types = 11, .relocations = relocations, .reference = Reference::AdrpAdd, .list_of_forwarders = true});
        TestTruncated(synthetic, random);
        TestNonsenseExtents(synthetic, random);
        TestDamaged(synthetic, random);
    }

    TestEveryBitSet();
    TestAnchorNameRepeated();
    ScanHostile({}, 0, {});
}
} // namespace

int main()
{
    TestFound();
    TestNotFound();
    TestHostile();
    std::puts("nvn_function_scanner: OK");
    return 0;
}
