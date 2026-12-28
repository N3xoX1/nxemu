// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <bitset>
#include <chrono>
#include <cstddef>

namespace VideoCore {

// Time this thread has spent in the driver compiling shaders and creating pipelines. The disk loaders build
// each pipeline on one thread, so what a build adds to it tells a compile from what the driver already had.
inline thread_local std::chrono::steady_clock::duration native_build_time{};

class NativeBuildTimer {
public:
    NativeBuildTimer() = default;
    ~NativeBuildTimer() {
        native_build_time += std::chrono::steady_clock::now() - start;
    }
    NativeBuildTimer(const NativeBuildTimer&) = delete;
    NativeBuildTimer& operator=(const NativeBuildTimer&) = delete;

private:
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

// Tells whether the shader cache is being compiled or only reloaded. No API says it on every driver: one that
// keeps its own cache does not report its hits. So a build counts as a compile by its time in the driver, and
// the cache as compiled once half of the latest builds were. It then stays so: the loading screen must not
// change its mind on every shader. Not synchronized.
class CompileDetector {
public:
    // Wider than the workers are many: each one's first build also waits for the driver to wake up.
    static constexpr std::size_t Window = 64;
    static constexpr std::chrono::milliseconds CompileTime{4};

    void Add(std::chrono::steady_clock::duration native_time) noexcept {
        latest <<= 1;
        latest[0] = native_time >= CompileTime;
        compiling = compiling || latest.count() >= Window / 2;
    }
    [[nodiscard]] bool Compiling() const noexcept {
        return compiling;
    }

private:
    std::bitset<Window> latest;
    bool compiling{};
};

} // namespace VideoCore
