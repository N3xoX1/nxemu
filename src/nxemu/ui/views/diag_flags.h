// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Auto-bisect diagnostic switches for crash reports. Keeps state in log/diag_auto.txt and mirrors
// the active environment variables in log/diag_flags.txt. A lock file (log/diag_running.lock) is
// created when a game starts and removed on a clean stop; if it is still present at the next app
// start, the previous session crashed and the build advances to the next step automatically.
// All steps force AOT off (NXEMU_AOT_TIER=0) because the crash predates AOT.

#pragma once

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/backend.h"
#include "yuzu_common/logging/log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace DiagFlags {

struct Flag {
    const char * env;
    const char * label;
    const char * hint;
    bool inverted = false; // checked sets the variable to 0
};

// The guest write journal (NXEMU_DIAG_JOURNAL) stays on in test builds.
// Every step keeps NXEMU_AOT_TIER=0 so Dynarmic / memory / GPU are tested directly.
inline constexpr std::array<Flag, 7> kFlags{{
    {"NXEMU_DIAG_JIT_FASTMEM_CHECK", "1. Check fast memory addresses",
     "Removes the 64-bit fast memory of Automatic: 36-bit addresses with a range check, as in "
     "Accurate. Also turns off folded addresses of the NXEmu JIT."},
    {"NXEMU_DIAG_JIT_NO_FOLD", "2. No folded addresses",
     "NXEmu JIT: memory accesses no longer fold base + offset into the fast memory address."},
    {"NXEMU_DIAG_JIT_GLOBAL_MONITOR", "3. Keep the exclusive monitor",
     "Removes Unsafe_IgnoreGlobalMonitor of Automatic: atomic operations are checked across all "
     "cores, as in Accurate."},
    {"NXEMU_DIAG_JIT_FUSED_FMA", "4. Keep fused multiply-add",
     "Removes Unsafe_UnfuseFMA of Automatic: FMA instructions keep one rounding, as in Accurate."},
    {"NXEMU_DIAG_JIT_BASELINE", "5. JIT without NXEmu optimizations",
     "NXEmu JIT: the code generation before the NXEmu changes (flags, registers at exits, zero "
     "extensions, loads, cold code, write tracking...). Slower."},
    {"NXEMU_DIAG_SKIP_STALE", "6. Drop stale GPU writes",
     "Skips the GPU results whose game memory moved after they were queued."},
    {"NXEMU_FREE_RELEASE", "7. Keep freed game memory",
     "Keeps freed game memory as it is instead of clearing it.", true},
}};

inline std::filesystem::path FlagsFilePath() {
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) / "diag_flags.txt";
}

inline std::filesystem::path AutoFilePath() {
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) / "diag_auto.txt";
}

inline std::filesystem::path LockFilePath() {
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) / "diag_running.lock";
}

struct AutoState {
    size_t step = 0;
    bool done = false;
    bool initialized = false;
    bool gameActive = false;
    std::chrono::steady_clock::time_point gameStart{};
    std::vector<std::string> history;
};

inline AutoState & State() {
    static AutoState state;
    return state;
}

inline void SetEnv(const char * name, const char * value) {
#ifdef _WIN32
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

inline std::array<bool, kFlags.size()> & Values() {
    static std::array<bool, kFlags.size()> values{};
    return values;
}

inline void SaveState() {
    const AutoState & st = State();
    const auto & values = Values();
    {
        std::ofstream flagsFile(FlagsFilePath(), std::ios::trunc);
        flagsFile << "NXEMU_AOT_TIER=0\n";
        flagsFile << "NXEMU_AOT_RECOMP=0\n";
        for (size_t i = 0; i < kFlags.size(); ++i) {
            flagsFile << kFlags[i].env << '=' << (values[i] != kFlags[i].inverted ? 1 : 0) << '\n';
        }
    }
    {
        std::ofstream autoFile(AutoFilePath(), std::ios::trunc);
        autoFile << "step=" << st.step << '\n';
        autoFile << "done=" << (st.done ? 1 : 0) << '\n';
        autoFile << "active=" << (st.step + 1) << '/' << kFlags.size() << ": "
                 << kFlags[st.step].label << " [AOT=off]\n";
        for (const std::string & line : st.history) {
            autoFile << line << '\n';
        }
    }
}

inline void ApplyEnv() {
    const auto & values = Values();
    SetEnv("NXEMU_AOT_TIER", "0");
    SetEnv("NXEMU_AOT_RECOMP", "0");
    for (size_t i = 0; i < kFlags.size(); ++i) {
        const char * value = values[i] != kFlags[i].inverted ? "1" : "0";
        SetEnv(kFlags[i].env, value);
    }
}

inline void SelectStep(size_t step, bool clearDone) {
    AutoState & st = State();
    if (step >= kFlags.size()) {
        step = kFlags.size() - 1;
    }
    st.step = step;
    if (clearDone) {
        st.done = false;
    }
    auto & values = Values();
    values.fill(false);
    values[st.step] = true;
}

inline std::string BadgeText() {
    const AutoState & st = State();
    return "Diag " + std::to_string(st.step + 1) + "/" + std::to_string(kFlags.size()) +
           (st.done ? "!" : "");
}

inline void Apply() {
    AutoState & st = State();
    if (!st.initialized) {
        st.initialized = true;
        {
            std::ifstream file(AutoFilePath());
            std::string line;
            while (std::getline(file, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.rfind("step=", 0) == 0) {
                    const long parsed = std::strtol(line.c_str() + 5, nullptr, 10);
                    if (parsed >= 0 && static_cast<size_t>(parsed) < kFlags.size()) {
                        st.step = static_cast<size_t>(parsed);
                    }
                } else if (line.rfind("done=", 0) == 0) {
                    st.done = line.size() > 5 && line[5] != '0';
                } else if (line.rfind("result=", 0) == 0) {
                    st.history.push_back(line);
                }
            }
        }
        std::error_code ec;
        const std::filesystem::path lockPath = LockFilePath();
        if (std::filesystem::exists(lockPath, ec) && !ec) {
            size_t crashedStep = st.step;
            {
                std::ifstream lockFile(lockPath);
                std::string stepLine;
                if (std::getline(lockFile, stepLine)) {
                    const long parsed = std::strtol(stepLine.c_str(), nullptr, 10);
                    if (parsed >= 0 && static_cast<size_t>(parsed) < kFlags.size()) {
                        crashedStep = static_cast<size_t>(parsed);
                    }
                }
            }
            std::filesystem::remove(lockPath, ec);
            st.history.push_back("result=step " + std::to_string(crashedStep + 1) + "/" +
                                 std::to_string(kFlags.size()) + " (" +
                                 kFlags[crashedStep].label + "): CRASH");
            if (crashedStep + 1 < kFlags.size()) {
                st.step = crashedStep + 1;
            } else {
                st.step = kFlags.size() - 1;
                st.done = true;
                st.history.push_back("result=ALL " + std::to_string(kFlags.size()) +
                                     " STEPS CRASHED");
            }
        }
        SelectStep(st.step, false);
        SaveState();
    }
    ApplyEnv();
    LOG_WARNING(Frontend, "[diag] auto step {}/{}: {} [AOT=off] done={} file={}",
                st.step + 1, kFlags.size(), kFlags[st.step].label, st.done,
                Common::FS::PathToUTF8String(AutoFilePath()));
    Common::Log::Flush();
}

/// Manual override from the Diag menu: jumps directly to the chosen step.
inline void Toggle(size_t index) {
    if (index >= kFlags.size()) {
        return;
    }
    AutoState & st = State();
    SelectStep(index, true);
    st.history.push_back("result=manual switch to step " + std::to_string(st.step + 1) + "/" +
                         std::to_string(kFlags.size()) + " (" + kFlags[st.step].label + ")");
    SaveState();
    ApplyEnv();
    LOG_WARNING(Frontend, "[diag] manual step {}/{}: {} [AOT=off]",
                st.step + 1, kFlags.size(), kFlags[st.step].label);
    Common::Log::Flush();
}

inline void BeginGame(const std::string & path) {
    AutoState & st = State();
    ApplyEnv();
    {
        std::ofstream lockFile(LockFilePath(), std::ios::trunc);
        lockFile << st.step << '\n' << path << '\n';
    }
    st.gameActive = true;
    st.gameStart = std::chrono::steady_clock::now();
    LOG_WARNING(Frontend, "[diag] auto game started: step {}/{}: {} [AOT=off]",
                st.step + 1, kFlags.size(), kFlags[st.step].label);
    Common::Log::Flush();
}

inline void EndGame() {
    AutoState & st = State();
    if (!st.gameActive) {
        return;
    }
    st.gameActive = false;
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - st.gameStart)
                          .count();
    std::error_code ec;
    std::filesystem::remove(LockFilePath(), ec);
    st.history.push_back("result=step " + std::to_string(st.step + 1) + "/" +
                         std::to_string(kFlags.size()) + " (" + kFlags[st.step].label +
                         "): OK (" + std::to_string(secs) + "s)");
    SaveState();
    LOG_WARNING(Frontend, "[diag] auto game stopped cleanly: step {}/{}: {} after {}s",
                st.step + 1, kFlags.size(), kFlags[st.step].label, secs);
    Common::Log::Flush();
}

} // namespace DiagFlags
