// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <functional>
#include <mutex>
#include <utility>

namespace VideoCore {

// What a start goes through, in this order. Each stage may be missing, none comes back.
// The user interface knows them by number (LoadStage).
enum class LoadCallbackStage {
    Prepare,       ///< Opens the game.
    ReadProfile,   ///< Reads a shader file to import.
    ImportProfile, ///< Adds it to the shader cache.
    BuildProfile,  ///< Compiles the shader cache with what was imported.
    Build,         ///< Reloads the shader cache.
    Compile,       ///< Takes over from Build once the driver turns out to compile the cache.
    SearchGame,    ///< First start of a game: looks for shaders in its files.
    BuildGame,     ///< Compiles the shaders found there.
    Complete,
};
using DiskResourceLoadCallback = std::function<void(LoadCallbackStage, std::size_t, std::size_t)>;

// Keeps the reports of one start in order. They come from several threads, some of them late: a build may
// still run when its loader was cancelled, or report its count after the next one did.
class LoadProgress {
public:
    explicit LoadProgress(DiskResourceLoadCallback report_) : report{std::move(report_)} {}

    void operator()(LoadCallbackStage new_stage, std::size_t new_done, std::size_t new_total) {
        const std::scoped_lock lock{mutex};
        if (new_stage < stage || (new_stage == stage && new_total == total && new_done < done)) {
            return;
        }
        stage = new_stage;
        done = new_done;
        total = new_total;
        report(stage, done, total);
    }

private:
    const DiskResourceLoadCallback report;
    std::mutex mutex;
    LoadCallbackStage stage{LoadCallbackStage::Prepare};
    std::size_t done{};
    std::size_t total{};
};

} // namespace VideoCore
