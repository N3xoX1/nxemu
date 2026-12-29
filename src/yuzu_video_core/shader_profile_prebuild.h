// SPDX-License-Identifier: GPL-2.0-or-later
// Finds every shader of a game in its files and compiles each once, the first time the game starts:
// what stays is the driver's own shader cache, so play finds them there. No recording is needed.
// Shared by the renderers, which only say how to compile one recipe.
#pragma once
#include "common/stack_thread.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_static.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace VideoCore
{
class ShaderNotify;
}
namespace VideoCommon::ShaderProfile
{
enum class Built : uint8_t
{
    Ready,
    Unsupported, // no use trying again: the recompiler has no way to make it
    Failed,      // by the driver, which may do better later
};
class StaticPrebuild
{
public:
    struct Options
    {
        uint64_t title_id{};
        std::string game;   // context of the game's own files
        std::string driver; // everything the driver's cache depends on, but NXEmu
        std::string build;  // version of what makes the shaders in NXEmu
        std::filesystem::path receipt; // tells a later start what is already done
        size_t threads{1};
        // How long the loading screen waits for the next shader. A driver may take minutes over one,
        // or never end, and the game may not even draw it.
        std::chrono::milliseconds stall_limit{std::chrono::seconds{20}};
        StaticOrderOptions priority;
        // Compiles a recipe and drops the result. Called from several threads.
        std::function<Built(const Recipe &)> compile;
        // What the search would find, when an imported profile holds it for this very game; else empty.
        // While `playing`, the reads leave the loader to the game.
        std::function<std::vector<FoundRecipe>(const ActiveGameFiles &, const ResourceProgress &, const std::atomic<bool> * playing)> known;
        // Writes the driver's cache, before the receipt says what is ready: a phone may never close
        // the game properly. Returns whether it is kept.
        std::function<bool()> save;
    };
    // Null when an earlier start did all of it, when several in a row did not get to the end (a
    // driver that crashes must not take the game with it at every start), or when the game is not
    // identified. `open` gives the files of the game, only when they are needed.
    static std::unique_ptr<StaticPrebuild> Start(const std::function<ActiveGameFiles()> & open, VideoCore::ShaderNotify & notify, Options options);
    ~StaticPrebuild();
    // Holds the loading screen until all likely shaders are ready, the player chooses to play now, or
    // the search or a single shader takes too long. A new version of NXEmu changes few shaders: that
    // case does not wait at all, nor does any start after the first that got to the game.
    void WaitWhileLoading(std::stop_token stop, const VideoCore::DiskResourceLoadCallback & callback);
    // The game starts: the rest goes on with few threads, at low priority.
    void ContinueInBackground();
    void Stop();

private:
    // What the next starts need to know.
    struct Receipt
    {
        bool ready{};     // the likely shaders are or cannot be, or the game started without them: no more wait
        bool done{};      // all of it
        uint32_t tries{}; // starts in a row that did not end well
        // Null when it is about another game or driver.
        static std::optional<Receipt> Read(const Options & options);
    };
    StaticPrebuild(VideoCore::ShaderNotify & notify, Options options, ActiveGameFiles files, Receipt receipt);
    void Run(std::stop_token stop);
    std::vector<FoundRecipe> Search(const std::function<bool()> & proceed);
    // Returns how many the driver failed to build.
    size_t Compile(std::stop_token stop, std::vector<Recipe> recipes, size_t foreground_count);
    void CountInBackground(); // with the mutex held
    bool Save() const;
    void UpdateReceipt(const std::function<void(Receipt &)> & change);

    VideoCore::ShaderNotify & notify;
    const Options options;
    ActiveGameFiles files;
    const bool wait;
    std::mutex receipt_mutex;
    Receipt receipt;
    std::mutex mutex;
    std::condition_variable changed;
    VideoCore::LoadCallbackStage stage{VideoCore::LoadCallbackStage::SearchGame};
    size_t done{}, total{}, foreground_done{}, foreground_total{};
    uint64_t work_done{}, work_total{}, foreground_work_done{}, foreground_work_total{}; // while compiling
    bool finished{}, foreground_finished{}, counted{};
    std::atomic<bool> background{};
    Common::StackThread thread; // last: it uses all of the above
};
} // namespace VideoCommon::ShaderProfile
