// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_prebuild.h"
#include "module_common/log.h"
#include "common/thread.h"
#include "yuzu_common/thread_worker.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/shader_profile_provenance.h"
#include "yuzu_video_core/shader_profile_static.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace VideoCommon::ShaderProfile
{
namespace
{
// The search cannot be skipped by the player, and the files of a large game on a slow card can take
// many minutes to read: past this the game starts.
constexpr std::chrono::seconds SearchLimit{120};
// Starts in a row that may end badly (a crash, a full memory, shaders the driver did not build).
constexpr uint32_t MaxTries = 3;

void LowerPriority()
{
    thread_local bool lowered{};
    if (!std::exchange(lowered, true)) Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
}
double Seconds(std::chrono::steady_clock::time_point since)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
}
} // namespace

std::unique_ptr<StaticPrebuild> StaticPrebuild::Start(const std::function<ActiveGameFiles()> & open, VideoCore::ShaderNotify & notify, Options options)
{
    if (options.game.empty()) return {};
    options.driver = std::to_string(SearchMethod) + ":" + options.driver;
    const Receipt receipt = Receipt::Read(options).value_or(Receipt{});
    if (receipt.done) return {};
    if (receipt.tries >= MaxTries)
    {
        LOG_WARNING(Render, "Game shaders not prepared: the last {} starts did not get to the end", receipt.tries);
        return {};
    }
    ActiveGameFiles files = open();
    if (!files.base) return {};
    return std::unique_ptr<StaticPrebuild>(new StaticPrebuild(notify, std::move(options), std::move(files), receipt));
}

std::optional<StaticPrebuild::Receipt> StaticPrebuild::Receipt::Read(const Options & options)
{
    try
    {
        const JsonValue saved = ReadVersionFile(options.receipt);
        if (!saved.isObject() || saved["game"].asString() != options.game || saved["driver"].asString() != options.driver) return {};
        Receipt receipt{.ready = saved["ready"].asBool()};
        if (saved["build"].asString() == options.build)
        {
            receipt.done = saved["done"].asBool();
            receipt.tries = static_cast<uint32_t>(std::min<uint64_t>(saved["tries"].asUInt64(), MaxTries));
        }
        return receipt;
    }
    catch (const std::exception &) // an unreadable receipt proves nothing
    {
        return {};
    }
}

StaticPrebuild::StaticPrebuild(VideoCore::ShaderNotify & notify_, Options options_, ActiveGameFiles files_, Receipt receipt_) :
    notify(notify_), options(std::move(options_)), files(std::move(files_)), wait(!receipt_.ready), receipt(receipt_), background(receipt_.ready)
{
    thread = Common::StackThread(Common::CompilerStackSize, [this](std::stop_token stop) { Run(stop); });
}

StaticPrebuild::~StaticPrebuild()
{
    Stop();
}

void StaticPrebuild::Stop()
{
    if (!thread.joinable()) return;
    thread.request_stop();
    thread.join();
}

void StaticPrebuild::WaitWhileLoading(std::stop_token stop, const VideoCore::DiskResourceLoadCallback & callback)
{
    if (!wait) return;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point progress = start;
    std::optional<size_t> last_done; // none before it compiles
    std::unique_lock lock{mutex};
    while (!finished && !foreground_finished && !stop.stop_requested() && !notify.BackgroundWarmupRequested())
    {
        const VideoCore::LoadCallbackStage now = stage;
        size_t shown_done = done, shown_total = total;
        if (now == VideoCore::LoadCallbackStage::BuildGame)
        {
            // The small ones come first: a plain count would make the time left look far too short.
            shown_total = foreground_total;
            shown_done = foreground_work_total ? static_cast<size_t>(foreground_work_done * foreground_total / foreground_work_total) : foreground_done;
            if (last_done != done)
            {
                last_done = done;
                progress = std::chrono::steady_clock::now();
            }
            else if (std::chrono::steady_clock::now() - progress > options.stall_limit)
            {
                LOG_WARNING(Render, "Game shaders: one takes long, the game starts with {} of {} ready", foreground_done, foreground_total);
                break;
            }
        }
        else if (std::chrono::steady_clock::now() - start > SearchLimit)
        {
            LOG_INFO(Render, "Game shaders: the search takes long, the game starts before its end");
            break;
        }
        lock.unlock();
        callback(now, shown_done, shown_total);
        lock.lock();
        changed.wait_for(lock, std::chrono::milliseconds(50), [&] { return finished || foreground_finished; });
    }
    const bool handoff = foreground_finished && !finished;
    lock.unlock();
    if (stop.stop_requested())
    {
        Stop();
        return;
    }
    // The game starts: whatever is left, the loading screen does not come back to it at the next starts.
    UpdateReceipt([](Receipt & now) { now.ready = true; });
    if (handoff) ContinueInBackground();
}

void StaticPrebuild::ContinueInBackground()
{
    bool likely_ready{};
    {
        const std::scoped_lock lock{mutex};
        if (background.exchange(true)) return;
        likely_ready = foreground_finished;
        CountInBackground();
    }
    if (likely_ready) Save();
}

bool StaticPrebuild::Save() const
{
    return !options.save || options.save();
}

void StaticPrebuild::UpdateReceipt(const std::function<void(Receipt &)> & change)
{
    const std::scoped_lock lock{receipt_mutex};
    change(receipt);
    try
    {
        JsonValue saved(JsonValueType::Object);
        saved["game"] = options.game;
        saved["driver"] = options.driver;
        saved["build"] = options.build;
        saved["ready"] = receipt.ready;
        saved["done"] = receipt.done;
        saved["tries"] = static_cast<uint64_t>(receipt.tries);
        PublishVersionFile(options.receipt, saved);
    }
    catch (const std::exception & error)
    {
        LOG_WARNING(Render, "Cannot remember that the game shaders are ready: {}", error.what());
    }
}

void StaticPrebuild::CountInBackground()
{
    if (counted || finished || !background || stage != VideoCore::LoadCallbackStage::BuildGame) return;
    counted = true;
    notify.AddBackgroundWarmup(static_cast<uint32_t>(total - done));
}

std::vector<FoundRecipe> StaticPrebuild::Search(const std::function<bool()> & proceed)
{
    const auto show = [&](size_t now, size_t all) {
        const std::scoped_lock lock{mutex};
        done = now;
        total = all;
        return proceed();
    };
    if (options.known)
    {
        try
        {
            if (std::vector<FoundRecipe> found = options.known(files, show, &background); !found.empty())
            {
                LOG_INFO(Render, "Game shaders: {} pipelines from the imported profile, no search", found.size());
                return found;
            }
        }
        catch (const std::exception & error)
        {
            if (!proceed()) throw;
            LOG_WARNING(Render, "Game shaders: the imported profile cannot replace the search: {}", error.what());
        }
    }
    // The loading screen counts in 32 bits.
    const HarvestReport harvest = HarvestPrograms(files, options.title_id, [&](size_t bytes, size_t all) { return show(bytes / 1024, all / 1024); }, &background);
    LOG_INFO(Render, "Game shaders: {} programs found in {} files", harvest.programs.size(), harvest.files);
    return StaticRecipes(MakeStaticPipelines(harvest, [&](size_t, size_t) { return proceed(); }));
}

void StaticPrebuild::Run(std::stop_token stop)
{
    Common::SetCurrentThreadName("GameShaders");
    // Counted before the first risk, taken back at a good end.
    UpdateReceipt([](Receipt & now) { ++now.tries; });
    bool complete{};
    try
    {
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        const auto proceed = [&] {
            if (background) LowerPriority();
            return !stop.stop_requested();
        };
        size_t foreground_count{};
        std::vector<Recipe> recipes = OrderRecipes(Search(proceed), options.priority, &foreground_count);
        files = {};
        LOG_INFO(Render, "Game shaders: {} pipelines ({} foreground, {} background) ready to compile in {:.1f} s", recipes.size(), foreground_count,
                 recipes.size() - foreground_count, Seconds(start));
        const size_t failed = Compile(stop, std::move(recipes), foreground_count);
        // What the driver failed to build is tried again at the next starts, during play.
        complete = !stop.stop_requested() && Save() && failed == 0;
    }
    catch (const std::exception & error)
    {
        // This may be a card taken out or a full memory: the next start tries again, during play.
        if (!stop.stop_requested()) LOG_WARNING(Render, "Game shaders not prepared: {}", error.what());
    }
    const bool stopped = stop.stop_requested();
    UpdateReceipt([&](Receipt & now) {
        if (complete || stopped) now.tries = 0;
        if (complete || !stopped) now.ready = true; // a try that failed does not hold the game twice
        now.done = complete;
    });
    const std::scoped_lock lock{mutex};
    finished = true;
    changed.notify_all();
}

size_t StaticPrebuild::Compile(std::stop_token stop, std::vector<Recipe> recipes, size_t foreground_count)
{
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    foreground_count = std::min(foreground_count, recipes.size());
    {
        const std::scoped_lock lock{mutex};
        stage = VideoCore::LoadCallbackStage::BuildGame;
        done = 0;
        total = recipes.size();
        foreground_done = 0;
        foreground_total = foreground_count;
        foreground_finished = (foreground_total == 0);
        for (size_t i = 0; i < recipes.size(); ++i)
        {
            const uint64_t w = RecipeWork(recipes[i]);
            work_total += w;
            if (i < foreground_total) foreground_work_total += w;
        }
        CountInBackground();
        if (foreground_finished) changed.notify_all();
    }
    const size_t background_threads = std::min<size_t>(options.threads, std::clamp(std::thread::hardware_concurrency() / 4, 1U, 4U));
    std::atomic<size_t> next{}, unsupported{}, failed{};
    const auto work = [&](size_t worker) {
        while (!stop.stop_requested())
        {
            if (background)
            {
                if (worker >= background_threads) return;
                LowerPriority();
            }
            const size_t index = next++;
            if (index >= recipes.size()) return;
            Built built = Built::Failed;
            try
            {
                built = options.compile(recipes[index]);
            }
            catch (const std::exception & error)
            {
                LOG_DEBUG(Render, "Game shader not prepared: {}", error.what());
            }
            if (built == Built::Unsupported) ++unsupported;
            if (built == Built::Failed) ++failed;
            bool likely_ready{};
            {
                const std::scoped_lock lock{mutex};
                const uint64_t w = RecipeWork(recipes[index]);
                ++done;
                work_done += w;
                if (index < foreground_total)
                {
                    ++foreground_done;
                    foreground_work_done += w;
                    if (foreground_done >= foreground_total && !foreground_finished)
                    {
                        foreground_finished = true;
                        likely_ready = background;
                        changed.notify_all();
                    }
                }
                if (counted) notify.MarkBackgroundWarmupDone();
            }
            if (likely_ready) Save();
        }
    };
    {
        Common::ThreadWorker workers(options.threads, "GameShaders", {}, Common::ThreadPriority::Normal, Common::CompilerStackSize);
        for (size_t i = 0; i < options.threads; ++i) workers.QueueWork([&work, i] { work(i); });
        workers.WaitForRequests();
    }
    LOG_INFO(Render, "Game shaders: {} of {} compiled in {:.1f} s, {} unsupported, {} failed{}{}", done, recipes.size(), Seconds(start), unsupported.load(), failed.load(),
             background ? ", in the background" : "", stop.stop_requested() ? ", stopped" : "");
    return failed;
}
} // namespace VideoCommon::ShaderProfile
