// SPDX-License-Identifier: GPL-2.0-or-later
// The first start of a game: what is compiled first, how long the loading screen holds the game, and
// what the next starts do.
#include "module_common/log.h"
#include "program_fixture.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "video_settings.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/shader_profile_prebuild.h"
#include "yuzu_video_core/shader_profile_provenance.h"
#include <bit>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>

using namespace VideoCommon::ShaderProfile;
using namespace std::chrono_literals;
VideoSettings videoSettings{};
namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char *, unsigned, const char *, const char *, const fmt::format_args &) {}
}
void assert_fail_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer assertion"); }
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer unreachable"); }
namespace {
void Require(bool ok, const char * what) { if (!ok) throw std::runtime_error(what); }

// A program that sets a register to `value`, and ends.
std::string Code(uint32_t value, bool vertex = true, uint32_t vectors = 1) {
    std::string bytes = ProgramFixture::Program(vertex, vectors, 0);
    ProgramFixture::Put(bytes, 0x188, 0x010000000007f000ull | uint64_t{value} << 20, 8);
    ProgramFixture::Put(bytes, 0x190, 0xe30000000007000full, 8);
    ProgramFixture::Put(bytes, 0x198, 0xe2400fffff87000full, 8);
    return bytes;
}

// A shader seen in play comes first, unless its set is an unlikely one.
void CheckOrder() {
    HarvestReport harvest;
    std::string bytes;
    for (uint32_t i = 0; i < 5; ++i) bytes += Code(i);
    LooseFiles files;
    files.romfs.push_back({"/game.bin", bytes.size(), [&](uint64_t offset, uint64_t size) { return bytes.substr(static_cast<size_t>(offset), static_cast<size_t>(size)); }});
    StaticPipelines found = MakeStaticPipelines(HarvestPrograms(files));
    Require(found.pipelines.size() == 5, "sets of the game");
    std::map<uint64_t, char> names;
    const auto set = [&](size_t index, char name, bool matched, bool unlikely) {
        StaticPipeline & pipeline = found.pipelines[index];
        pipeline.matched = matched;
        pipeline.unlikely = unlikely;
        StaticPipelines one;
        one.shaders = found.shaders;
        one.pipelines = {pipeline};
        const uint64_t hash = StaticRecipes(one).at(0).recipe.shader_hashes[1];
        names[hash] = name;
        return hash;
    };
    set(0, 'a', true, true);
    set(1, 'b', true, false);
    set(2, 'c', false, false);
    StaticOrderOptions played;
    played.preferred_shaders = {set(3, 'd', true, true), set(4, 'e', true, false)};
    const auto order = [&](const StaticOrderOptions & options) {
        std::string result;
        size_t foreground{};
        for (const Recipe & recipe : OrderRecipes(StaticRecipes(found), options, &foreground)) result += names.at(recipe.shader_hashes[1]);
        return result.insert(foreground, 1, '|');
    };
    Require(order({}) == "cbe|ad" || order({}) == "ceb|ad" || order({}) == "cbe|da" || order({}) == "ceb|da", "unlikely sets wait for play");
    Require(order(played) == "ecb|da", "order of the sets");
}

// A program far larger than any a game draws waits for the game to draw it.
void CheckHugeProgram() {
    std::string bytes = Code(0);
    LooseFiles files;
    files.romfs.push_back({"/game.bin", bytes.size(), [&](uint64_t offset, uint64_t size) { return bytes.substr(static_cast<size_t>(offset), static_cast<size_t>(size)); }});
    StaticPipelines found = MakeStaticPipelines(HarvestPrograms(files));
    Require(OrderRecipes(StaticRecipes(found)).size() == 1, "a program of a common size is made ready");
    StaticShader & shader = found.shaders.begin()->second;
    std::string code = *shader.code;
    code.resize(MaxPreparedProgram + 1024);
    shader.environment["guest_read_highest"] = shader.environment["guest_read_lowest"].asUInt64() + code.size() - 8;
    shader.code = std::make_shared<const std::string>(std::move(code));
    size_t foreground{1};
    Require(OrderRecipes(StaticRecipes(found), {}, &foreground).empty() && foreground == 0, "a huge program is left to the game");
}

// A fetch from a 1D texture is taken as one from a buffer, which is what games use it for.
void CheckFetches() {
    std::string bytes = Code(0);
    using ProgramFixture::Put;
    Put(bytes, 0x188, 0xda00008ff0070000ull | 0xffull << 20 | 0xff00, 8);              // TLDS.1D.LZ R0, handle 8
    Put(bytes, 0x190, 0xeff0000000070000ull | 0x70ull << 20 | 0xff00 | 0xffull << 39, 8); // AST a[0x70], R0
    Put(bytes, 0x198, 0xe30000000007000full, 8);
    Put(bytes, 0x1a8, 0xe2400fffff87000full, 8);
    LooseFiles files;
    files.romfs.push_back({"/game.bin", bytes.size(), [&](uint64_t offset, uint64_t size) { return bytes.substr(static_cast<size_t>(offset), static_cast<size_t>(size)); }});
    const StaticPipelines found = MakeStaticPipelines(HarvestPrograms(files));
    for (const auto & [reason, count] : found.left_out) std::cerr << reason << '\n';
    Require(found.shaders.size() == 1, "program with a fetch");
    const JsonValue & types = found.shaders.begin()->second.environment["texture_types"];
    Require(types.size() == 1 && types[0U][1U].asUInt64() == static_cast<uint64_t>(Shader::TextureType::Buffer), "fetch from a buffer");
}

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
        longest = std::max<uint64_t>(longest, length);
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
    static inline std::atomic<uint64_t> longest{};
};
struct OpenNca final : IFileSysNCA {
    explicit OpenNca(std::string bytes_) : bytes(std::move(bytes_)) {}
    LoaderResultStatus GetStatus() const override { return LoaderResultStatus::Success; }
    IVirtualFile * GetBaseFile() override { return new OpenFile(bytes); }
    IVirtualFile * GetRomFS() override { return nullptr; }
    void Release() override { delete this; }
    std::string bytes;
};
// A game of `count` likely sets, four vectors of eight, never the same; and as many unlikely ones,
// with a vertex program that suits all.
std::string Game(size_t count) {
    using ProgramFixture::Put;
    std::string data;
    for (uint32_t vectors = 0; count && vectors < 256; ++vectors)
        if (std::popcount(vectors) == 4) {
            data += Code(vectors, true, vectors) + Code(vectors, false, vectors);
            --count;
        }
    data += Code(999, true, 0xff);
    std::string romfs(80, '\0'), dirs(24, '\0'), entry(48, '\0');
    Put(dirs, 4, UINT32_MAX, 4); Put(dirs, 8, UINT32_MAX, 4);
    Put(entry, 4, UINT32_MAX, 4); Put(entry, 16, data.size(), 8); Put(entry, 28, 8, 4);
    entry.replace(32, 8, "game.bin");
    const uint64_t header[]{80, 80, 0, 80, dirs.size(), 80, 0, 80 + dirs.size(), entry.size(), 80 + dirs.size() + entry.size()};
    for (size_t i = 0; i < 10; ++i) Put(romfs, i * 8, header[i], 8);
    romfs += dirs + entry + data;
    std::string nca(0xc00, '\0');
    nca.replace(0x200, 4, "DNCA"); Put(nca, 0x210, 0x1000, 8);
    Put(nca, 0x400 + 3, 3, 1); Put(nca, 0x400 + 20, 2, 4); Put(nca, 0x400 + 32, romfs.size(), 8);
    nca += romfs;
    nca.resize((nca.size() + 511) & ~size_t{511});
    Put(nca, 0x240, 6, 4); Put(nca, 0x244, nca.size() / 512, 4);
    return nca;
}
void CheckStarts(const std::filesystem::path & root) {
    constexpr size_t Sets = 40;
    const std::string game = Game(Sets);
    std::atomic<size_t> compiled{};
    size_t opened{};
    const auto options = [&](std::string build) {
        StaticPrebuild::Options result;
        result.title_id = 0x1000;
        result.game = "game"; result.driver = "driver"; result.build = std::move(build);
        result.receipt = root / "game-shaders.json";
        result.threads = 2;
        result.compile = [&](const Recipe &) { std::this_thread::sleep_for(10ms); ++compiled; return Built::Ready; };
        return result;
    };
    const auto start = [&](std::string build, VideoCore::ShaderNotify & notify, const std::string & bytes) {
        compiled = 0;
        return StaticPrebuild::Start([&] { ++opened; ActiveGameFiles files; files.base.reset(new OpenNca(bytes)); return files; }, notify, options(std::move(build)));
    };
    // Returns how often the loading screen was shown. The player may ask to play once it compiles.
    const auto wait = [&](StaticPrebuild & prebuild, VideoCore::ShaderNotify * play = nullptr) {
        size_t shown{};
        prebuild.WaitWhileLoading({}, [&](VideoCore::LoadCallbackStage stage, size_t done, size_t total) {
            ++shown;
            Require(done <= total, "progress within its total");
            if (stage != VideoCore::LoadCallbackStage::BuildGame) return;
            Require(total == Sets, "only the likely sets are waited for");
            if (play) play->RequestBackgroundWarmup();
        });
        return shown;
    };
    const auto finish = [&](VideoCore::ShaderNotify & notify) {
        for (int i = 0; i < 1000 && (notify.BackgroundWarmupTotal() == 0 || notify.BackgroundWarmupDone() < notify.BackgroundWarmupTotal()); ++i) std::this_thread::sleep_for(20ms);
        std::this_thread::sleep_for(100ms); // the receipt
    };
    // The player leaves from the loading screen: the game never started, so the next start waits again.
    {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, game);
        std::stop_source leave;
        prebuild->WaitWhileLoading(leave.get_token(), [&](VideoCore::LoadCallbackStage, size_t, size_t) { leave.request_stop(); });
        Require(!ReadVersionFile(root / "game-shaders.json")["ready"].asBool(), "a start that did not get to the game");
    }
    // The player plays now: the start stops there, and the next one does the rest without a wait.
    {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, game);
        Require(wait(*prebuild, &notify) > 0 && compiled < Sets, "the player does not wait");
        prebuild->ContinueInBackground();
        Require(notify.BackgroundWarmupTotal() > Sets, "the rest is counted in the background");
        prebuild->Stop();
        Require(compiled < Sets, "stopped before the likely sets");
        const std::unique_ptr<StaticPrebuild> next = start("one", notify, game);
        Require(next && wait(*next) == 0, "the loading screen does not come back to it");
        for (int i = 0; i < 1000 && compiled == 0; ++i) std::this_thread::sleep_for(5ms);
        Require(compiled > 0, "what is left is done during play");
    }
    // All likely sets are ready before the game, the others go on by themselves; the next start, even
    // when this one was stopped then, does not wait.
    std::filesystem::remove(root / "game-shaders.json");
    {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, game);
        Require(wait(*prebuild) > 0 && compiled >= Sets && compiled < 2 * Sets, "the likely sets are ready before the game");
        Require(notify.BackgroundWarmupTotal() > 0 && notify.BackgroundWarmupTotal() <= Sets, "the unlikely sets go to the background");
        prebuild->Stop();
        Require(compiled < 2 * Sets, "stopped");
    }
    {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, game);
        Require(prebuild && wait(*prebuild) == 0, "the next start does not wait");
        finish(notify);
        Require(compiled == 2 * Sets, "the next start goes on");
    }
    // All done: nothing more for this version, and no wait for another one.
    opened = 0;
    {
        VideoCore::ShaderNotify notify;
        Require(!start("one", notify, game) && opened == 0, "nothing left");
        const std::unique_ptr<StaticPrebuild> prebuild = start("two", notify, game);
        Require(prebuild && wait(*prebuild) == 0, "a new version does not wait");
    }
    // The same after the player asked to play: the likely sets still come first.
    std::filesystem::remove(root / "game-shaders.json");
    {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, game);
        wait(*prebuild, &notify);
        prebuild->ContinueInBackground();
        for (int i = 0; i < 1000 && compiled < Sets; ++i) std::this_thread::sleep_for(5ms);
        Require(compiled >= Sets && compiled < 2 * Sets, "ready during play");
        prebuild->Stop();
        const std::unique_ptr<StaticPrebuild> next = start("one", notify, game);
        Require(next && wait(*next) == 0, "likely sets made ready during play are not waited for");
    }
    // A search that fails is tried again, without a wait.
    std::filesystem::remove(root / "game-shaders.json");
    std::string damaged = game;
    ProgramFixture::Put(damaged, 0xc00, 81, 8);
    for (int run = 0; run < 2; ++run) {
        VideoCore::ShaderNotify notify;
        const std::unique_ptr<StaticPrebuild> prebuild = start("one", notify, damaged);
        Require(bool(prebuild), "a failed search is tried again");
        const size_t shown = wait(*prebuild);
        Require(run == 0 || shown == 0, "and does not hold the game twice");
        std::this_thread::sleep_for(200ms);
    }
}
// A shader that never ends does not hold the loading screen, and the others still get ready.
void CheckStall(const std::filesystem::path & root) {
    constexpr size_t Sets = 12;
    const std::filesystem::path receipt = root / "game-shaders.json";
    std::filesystem::remove(receipt);
    std::atomic<size_t> compiled{};
    std::atomic<bool> released{};
    StaticPrebuild::Options options;
    options.title_id = 0x1000;
    options.game = "game"; options.driver = "driver"; options.build = "stall"; options.receipt = receipt;
    options.threads = 2;
    options.stall_limit = 300ms;
    options.compile = [&](const Recipe &) {
        if (compiled++ == 0) while (!released) std::this_thread::sleep_for(5ms);
        return Built::Ready;
    };
    VideoCore::ShaderNotify notify;
    const std::unique_ptr<StaticPrebuild> prebuild = StaticPrebuild::Start([&] { ActiveGameFiles files; files.base.reset(new OpenNca(Game(Sets))); return files; }, notify, std::move(options));
    const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
    prebuild->WaitWhileLoading({}, [](VideoCore::LoadCallbackStage, size_t, size_t) {});
    const std::chrono::steady_clock::duration waited = std::chrono::steady_clock::now() - begin;
    const bool ready = ReadVersionFile(receipt)["ready"].asBool();
    prebuild->ContinueInBackground();
    released = true;
    Require(waited >= 300ms && waited < 10s, "a shader that never ends does not hold the game");
    Require(compiled >= Sets && ready, "the others are ready, and the next start does not wait for that one");
}
// Starts that do not end well: what is left is tried again, but not for ever.
void CheckBadEnds(const std::filesystem::path & root) {
    const std::filesystem::path receipt = root / "game-shaders.json", copy = root / "copy.json";
    const std::string game = Game(4);
    size_t compiled{};
    // One thread at a time, to its end; returns whether the start did anything.
    const auto start = [&](const std::string & build, const std::function<Built(size_t)> & result, bool kept = true, bool crash = false) {
        VideoCore::ShaderNotify notify;
        StaticPrebuild::Options options;
        options.title_id = 0x1000;
        options.game = "game"; options.driver = "driver"; options.build = build; options.receipt = receipt;
        compiled = 0;
        options.compile = [&](const Recipe &) {
            if (crash && compiled == 0) std::filesystem::copy_file(receipt, copy, std::filesystem::copy_options::overwrite_existing);
            return result(compiled++);
        };
        options.save = [&] { return kept; };
        const std::unique_ptr<StaticPrebuild> prebuild = StaticPrebuild::Start([&] { ActiveGameFiles files; files.base.reset(new OpenNca(game)); return files; }, notify, std::move(options));
        if (!prebuild) return false;
        prebuild->WaitWhileLoading({}, [](VideoCore::LoadCallbackStage, size_t, size_t) {});
        for (int i = 0; i < 1000 && compiled < 8; ++i) std::this_thread::sleep_for(5ms);
        std::this_thread::sleep_for(100ms); // the receipt
        return true;
    };
    const auto ready = [](size_t) { return Built::Ready; };
    const auto one_fails = [](size_t i) { return i == 2 ? Built::Failed : Built::Ready; };
    const auto none_supported = [](size_t) { return Built::Unsupported; };
    // A crash leaves the receipt as it was while compiling.
    std::filesystem::remove(receipt);
    for (int crash = 0; crash < 3; ++crash) {
        Require(start("one", ready, true, true), "a crash is tried again");
        std::filesystem::copy_file(copy, receipt, std::filesystem::copy_options::overwrite_existing);
    }
    Require(!start("one", ready), "not for ever");
    Require(start("two", ready) && !start("two", ready), "a new version tries again");
    // The driver may fail: a later start can do better. What cannot be translated is done.
    Require(start("three", one_fails) && start("three", ready) && !start("three", ready), "a failed build is tried again");
    Require(start("four", one_fails) && start("four", one_fails) && start("four", one_fails) && !start("four", one_fails), "a build that always fails is left");
    Require(start("five", none_supported) && !start("five", ready), "unsupported shaders are not tried again");
    // Nothing is promised when the driver's cache was not written.
    std::filesystem::remove(receipt);
    Require(start("six", ready, false) && !ReadVersionFile(receipt)["done"].asBool() && start("six", ready) && !start("six", ready), "a cache that was not kept is made again");
}
// During play the loader is asked for little at a time, and is left alone in between.
void CheckGentleReads() {
    const std::string nca = Game(70) + std::string(8 * 1024 * 1024, '\0');
    ActiveGameFiles files;
    files.base.reset(new OpenNca(nca));
    const std::atomic<bool> playing{true};
    OpenFile::longest = 0;
    const HarvestReport during = HarvestPrograms(files, 0x1000, {}, &playing);
    Require(OpenFile::longest <= 1024 * 1024, "short reads");
    Require(during.programs.size() == HarvestPrograms(files, 0x1000, {}).programs.size(), "the same programs");
}
} // namespace
int main(int argc, char ** argv) try {
    Require(argc == 2, "folder missing");
    const std::filesystem::path root = std::filesystem::u8path(argv[1]) / std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root);
    CheckOrder();
    CheckHugeProgram();
    CheckFetches();
    CheckStarts(root);
    CheckStall(root);
    CheckBadEnds(root);
    CheckGentleReads();
    std::filesystem::remove_all(root);
    std::cout << "first start verified\n";
} catch (const std::exception & error) { std::cerr << error.what() << '\n'; return 1; }
