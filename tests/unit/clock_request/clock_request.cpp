// SPDX-License-Identifier: GPL-2.0-or-later
// The request for maximum GPU clocks must end while the game is paused, and with the game.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <thread>

#include "common/polyfill_thread.h"

namespace {
std::atomic<bool> boosted{};
} // namespace

void adrenotools_set_turbo(bool turbo) {
    boosted = turbo;
}

// The branch of a phone with an Adreno GPU
#undef ANDROID
#undef ARCHITECTURE_arm64
#define ANDROID
#define ARCHITECTURE_arm64

namespace Vulkan {

struct TurboMode {
    TurboMode() {
        m_submission_time = std::chrono::steady_clock::now();
        m_thread = std::jthread([this](std::stop_token stop_token) { Run(stop_token); });
    }
    ~TurboMode();
    void QueueSubmitted();
    void Run(std::stop_token stop_token);

    std::mutex m_submission_lock;
    std::condition_variable_any m_submission_cv;
    std::chrono::time_point<std::chrono::steady_clock> m_submission_time{};
    std::jthread m_thread;
};

#include "turbo_mode.inc"

} // namespace Vulkan

namespace {

using namespace std::chrono_literals;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

bool WaitFor(bool wanted) {
    const auto limit = std::chrono::steady_clock::now() + 5s;
    while (boosted != wanted && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(1ms);
    }
    return boosted == wanted;
}

} // namespace

int main() {
    std::optional<Vulkan::TurboMode> turbo{std::in_place};
    Check(WaitFor(true), "a running game asks for the clocks");
    Check(WaitFor(false), "a game that submits nothing gives them back");
    turbo->QueueSubmitted();
    Check(WaitFor(true), "the first submission after a pause asks again");
    turbo.reset();
    Check(!boosted, "closing the game gives them back");
    return failures == 0 ? 0 : 1;
}
