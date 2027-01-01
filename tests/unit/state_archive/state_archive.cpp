// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>

#include "common/state_archive.h"
#include "common/state_block.h"
#include "common/state_file.h"

namespace
{

int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

template <typename Body>
bool Refuses(Body && body)
{
    try
    {
        body();
    }
    catch (const Common::StateError &)
    {
        return true;
    }
    return false;
}

struct Plain
{
    int a = 0;
    float b = 0;
    bool operator==(const Plain &) const = default;
};

struct Everything
{
    enum class Kind : std::uint8_t
    {
        One,
        Two,
    };

    bool flag = false;
    Kind kind = Kind::One;
    double number = 0;
    std::string text;
    std::u16string wide;
    std::array<std::uint16_t, 3> array{};
    std::vector<bool> bits;
    std::vector<std::string> strings;
    std::vector<Plain> plains;
    std::deque<int> deque;
    std::list<int> list;
    std::queue<int> queue;
    std::map<std::string, std::vector<int>> map;
    std::unordered_map<int, std::string> hash_map;
    std::set<int> set;
    std::optional<int> some;
    std::optional<int> none = 5;
    std::variant<std::monostate, int, std::string> variant;
    std::pair<int, std::string> pair;
    std::chrono::nanoseconds time{};
    int c_array[2]{};

    bool operator==(const Everything &) const = default;

    void Serialize(Common::StateArchive & ar)
    {
        ar(flag, kind, number, text, wide, array, bits, strings, plains, deque, list, queue, map, hash_map, set, some, none);
        ar(variant, pair, time, c_array);
    }
};

} // namespace

template <>
inline constexpr bool Common::IsStatePlain<Plain> = true;

namespace
{

Everything Example()
{
    Everything value;
    value.flag = true;
    value.kind = Everything::Kind::Two;
    value.number = 1.5;
    value.text = "text";
    value.wide = u"wide";
    value.array = {1, 2, 3};
    value.bits = {true, false, true};
    value.strings = {"", "a", "bc"};
    value.plains = {{1, 2.0f}, {3, 4.0f}};
    value.deque = {4, 5};
    value.list = {6, 7, 8};
    value.queue.push(10);
    value.queue.push(11);
    value.map = {{"x", {1}}, {"y", {}}};
    value.hash_map = {{1, "one"}, {2, "two"}};
    value.set = {3, 1, 2};
    value.some = 9;
    value.none.reset();
    value.variant = std::string("held");
    value.pair = {1, "second"};
    value.time = std::chrono::nanoseconds(77);
    value.c_array[1] = 12;
    return value;
}

template <typename T>
std::vector<std::uint8_t> Save(T & value)
{
    Common::StateArchive ar;
    ar(value);
    return ar.TakeData();
}

void TestRoundTrip()
{
    Everything saved = Example();
    const std::vector<std::uint8_t> data = Save(saved);
    Everything loaded;
    // What was there before is replaced
    loaded.map["old"] = {1};
    loaded.set.insert(100);
    loaded.strings.resize(20);
    Common::StateArchive ar(data);
    ar(loaded);
    Check(loaded == saved, "every type comes back");

    for (std::size_t size = 0; size < data.size(); ++size)
    {
        if (!Refuses([&] {
                Common::StateArchive cut(std::span(data).first(size));
                Everything other;
                cut(other);
            }))
        {
            Check(false, "a cut archive is refused");
            break;
        }
    }
}

void TestDamage()
{
    Everything saved = Example();
    const std::vector<std::uint8_t> good = Save(saved);
    std::mt19937 random(1);
    for (int i = 0; i < 20000; ++i)
    {
        std::vector<std::uint8_t> bad = good;
        for (int change = 0; change < 3; ++change)
        {
            bad[random() % bad.size()] = static_cast<std::uint8_t>(random());
        }
        // Either is fine, as long as it neither crashes nor allocates without limit
        (void)Refuses([&] {
            Common::StateArchive ar(bad);
            Everything other;
            ar(other);
        });
    }
}

void TestSections()
{
    int a = 1;
    int b = 2;
    int after = 3;
    Common::StateArchive old_build;
    old_build.Section("part", 1, [&](std::uint32_t) { old_build(a); });
    old_build(after);
    const std::vector<std::uint8_t> old_data = old_build.TakeData();

    const auto load = [&](std::uint32_t version, std::string_view name, bool read_b) {
        Common::StateArchive ar(old_data);
        a = b = after = 0;
        ar.Section(name, version, [&](std::uint32_t saved_version) {
            ar(a);
            if (read_b && saved_version >= 2)
            {
                ar(b);
            }
        });
        ar(after);
    };
    load(2, "part", true);
    Check(a == 1 && b == 0 && after == 3, "a newer build loads an older section");
    Check(Refuses([&] { load(0, "part", false); }), "a section of a newer build is refused");
    Check(Refuses([&] { load(1, "other", false); }), "another section is refused");
    Check(Refuses([&] {
        Common::StateArchive ar(old_data);
        ar.Section("part", 1, [](std::uint32_t) {});
    }), "a section that is not read to its end is refused");
    Check(Refuses([&] {
        Common::StateArchive ar(old_data);
        ar.Section("part", 1, [&](std::uint32_t) { ar(a, b); });
    }), "a section cannot read past its end");

    Common::StateArchive expect;
    expect.Expect(5, "five");
    const std::vector<std::uint8_t> expect_data = expect.TakeData();
    Check(Refuses([&] { Common::StateArchive(expect_data).Expect(6, "six"); }), "a different value is refused");
    Check(!Refuses([&] { Common::StateArchive(expect_data).Expect(5, "five"); }), "the same value is accepted");
}

// A module that keeps one value, behind an interface without containers and exceptions
void TestBlock()
{
    int kept = 7;
    const auto serialize = [&](Common::StateArchive & ar) {
        ar.Section("module", 1, [&](std::uint32_t) { ar(kept); });
    };
    const auto save = [&](auto... arguments) { return Common::SaveStateBlock(arguments..., serialize); };
    const auto load = [&](auto... arguments) { return Common::LoadStateBlock(arguments..., serialize); };

    Common::StateArchive saving;
    Common::SerializeStateBlock(saving, save, load);
    const std::vector<std::uint8_t> data = saving.TakeData();
    kept = 0;
    Common::StateArchive loading(data);
    Common::SerializeStateBlock(loading, save, load);
    Check(kept == 7, "the part of another module comes back");

    std::vector<std::uint8_t> bad = data;
    bad.back() ^= 1;
    bad[sizeof(std::uint64_t) * 2] ^= 1; // in the name of the section
    std::string reason;
    try
    {
        Common::StateArchive damaged(bad);
        Common::SerializeStateBlock(damaged, save, load);
    }
    catch (const Common::StateError & error)
    {
        reason = error.what();
    }
    Check(reason.find("expects \"module\"") != std::string::npos, "the reason of another module reaches the caller");
}

void TestFile()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "nxemu_state_archive_test.nxstate";
    std::mt19937 random(2);
    std::vector<std::uint8_t> memory(5 * 1024 * 1024 + 123);
    for (std::size_t i = 0; i < memory.size(); i += 1 + random() % 64)
    {
        memory[i] = static_cast<std::uint8_t>(random());
    }
    // Pieces of every size, some of them empty, over several blocks
    std::vector<std::span<const std::uint8_t>> pieces;
    std::vector<std::uint8_t> loaded(memory.size());
    std::vector<std::span<std::uint8_t>> loaded_pieces;
    for (std::size_t offset = 0; offset < memory.size();)
    {
        const std::size_t size = std::min<std::size_t>(random() % 3 == 0 ? random() % 3000000 : random() % 5000, memory.size() - offset);
        pieces.push_back(std::span(memory).subspan(offset, size));
        loaded_pieces.push_back(std::span(loaded).subspan(offset, size));
        offset += size;
    }
    const std::vector<std::uint8_t> small{1, 2, 3};
    {
        Common::StateFileWriter writer;
        writer.Add("info", small);
        writer.Add("empty", std::span<const std::uint8_t>());
        writer.Add("memory", pieces);
        Check(writer.CompressedSize() < memory.size() / 2, "the memory is compressed");
        writer.Write(path);
        writer.Write(path);
    }
    {
        const Common::StateFileReader reader(path);
        reader.Verify();
        Check(reader.Read("info") == small, "a small stream comes back");
        Check(reader.Read("empty").empty(), "an empty stream comes back");
        Check(reader.Read("memory") == memory, "a large stream comes back");
        reader.Read("memory", loaded_pieces);
        Check(loaded == memory, "a scattered stream comes back");
        Check(Refuses([&] { reader.Read("missing"); }), "a missing stream is refused");
        Check(Refuses([&] { reader.Read("memory", std::span(loaded_pieces).first(1)); }), "a wrong size is refused");
    }

    std::vector<char> bytes;
    {
        std::ifstream file(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), {});
    }
    const auto refuses_file = [&](const std::vector<char> & content) {
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        return Refuses([&] {
            const Common::StateFileReader reader(path);
            reader.Verify();
        });
    };
    for (const std::size_t position : {std::size_t{0}, std::size_t{9}, std::size_t{30}, bytes.size() / 2, bytes.size() - 3})
    {
        std::vector<char> bad = bytes;
        bad[position] = static_cast<char>(bad[position] ^ 0x55);
        Check(refuses_file(bad), "a changed byte is found");
        bad = bytes;
        bad.resize(position);
        Check(refuses_file(bad), "a cut file is refused");
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Check(Refuses([&] { Common::StateFileReader reader(path); }), "a missing file is refused");
}

} // namespace

int main()
{
    TestRoundTrip();
    TestDamage();
    TestSections();
    TestBlock();
    TestFile();
    if (failures == 0)
    {
        std::puts("state archive tests passed");
    }
    return failures == 0 ? 0 : 1;
}
