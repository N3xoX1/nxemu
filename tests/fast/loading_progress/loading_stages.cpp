#include "nxemu/ui/views/load_stage.h"
#include "yuzu_video_core/load_progress.h"
#include <cstdlib>
#include <iostream>
#include <thread>
#include <tuple>
#include <vector>

using Stage = VideoCore::LoadCallbackStage;

// The user interface reads the number the video module writes.
constexpr bool Same(LoadStage ui, Stage video) { return static_cast<int>(ui) == static_cast<int>(video); }
static_assert(Same(LoadStage::Game, Stage::Prepare) && Same(LoadStage::ReadProfile, Stage::ReadProfile) &&
              Same(LoadStage::ImportProfile, Stage::ImportProfile) && Same(LoadStage::BuildProfile, Stage::BuildProfile) &&
              Same(LoadStage::Shaders, Stage::Build) && Same(LoadStage::Compile, Stage::Compile) &&
              Same(LoadStage::SearchGame, Stage::SearchGame) && Same(LoadStage::BuildGame, Stage::BuildGame) &&
              Same(LoadStage::Launch, Stage::Complete));

using Reports = std::vector<std::tuple<Stage, std::size_t, std::size_t>>;

static void Check(bool ok, const char * what)
{
    if (ok) return;
    std::cerr << "FAIL: " << what << '\n';
    std::exit(1);
}

int main()
{
    Reports seen;
    const auto record = [&](Stage stage, std::size_t done, std::size_t total) { seen.emplace_back(stage, done, total); };
    {
        VideoCore::LoadProgress progress(record);
        progress(Stage::Prepare, 0, 0);
        progress(Stage::ImportProfile, 3, 9);
        progress(Stage::Prepare, 0, 0); // an import that failed
        progress(Stage::Build, 0, 100);
        progress(Stage::Build, 20, 100);
        progress(Stage::Build, 19, 100); // overtaken by another worker
        progress(Stage::Compile, 64, 100);
        progress(Stage::Build, 65, 100);
        progress(Stage::SearchGame, 0, 5000);
        progress(Stage::SearchGame, 10, 6000);
        progress(Stage::BuildGame, 0, 40);
        progress(Stage::Complete, 0, 0);
        progress(Stage::Compile, 66, 100); // a build that outlived its loader
    }
    Check(seen == Reports{{Stage::Prepare, 0, 0}, {Stage::ImportProfile, 3, 9}, {Stage::Build, 0, 100}, {Stage::Build, 20, 100},
                          {Stage::Compile, 64, 100}, {Stage::SearchGame, 0, 5000}, {Stage::SearchGame, 10, 6000},
                          {Stage::BuildGame, 0, 40}, {Stage::Complete, 0, 0}},
          "the stages only go forward");

    seen.clear();
    {
        VideoCore::LoadProgress progress(record);
        std::vector<std::thread> workers;
        for (int worker = 0; worker < 4; ++worker)
            workers.emplace_back([&] {
                for (int stage = 0; stage <= static_cast<int>(Stage::Complete); ++stage)
                    for (std::size_t done = 0; done <= 500; ++done) progress(static_cast<Stage>(stage), done, 500);
            });
        for (std::thread & worker : workers) worker.join();
    }
    for (std::size_t i = 1; i < seen.size(); ++i) Check(seen[i - 1] <= seen[i], "in order from several threads");
    Check(seen.back() == std::tuple(Stage::Complete, std::size_t{500}, std::size_t{500}), "up to the end");
    std::cout << "PASS\n";
}
