// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Diagnostic switches of the Diag menu. They are kept in log/diag_flags.txt and passed to the
// modules as environment variables, which the modules read when a game starts.

#pragma once

#include <array>
#include <fstream>
#include <string>

#include "yuzu_common/fs/path_util.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace DiagFlags {

struct Flag {
    const char * env;
    const char * label;
    const char * hint;
    bool inverted = false; // checked sets the variable to 0
};

// The guest write journal (NXEMU_DIAG_JOURNAL) has no switch: it stays on in test builds
// In the order of the test: one switch at a time (checking one clears the others), the first one
// that stops the crash names the cause. The file keeps the variables' values.
inline constexpr std::array<Flag, 9> kFlags{{
    {"NXEMU_AOT_TIER", "1. Disable AOT tier (Dynarmic only)",
     "Turns off the AOT tier so all guest code runs on Dynarmic (tests whether the crash comes "
     "from AOT).", true},
    {"NXEMU_AOT_RECOMP", "2. Disable AOT HLE/recomp shortcuts",
     "Keeps the AOT tier on in strict mode (no HLE/recomp shortcuts).", true},
    {"NXEMU_DIAG_JIT_FASTMEM_CHECK", "3. Check fast memory addresses",
     "Removes the 64-bit fast memory of Automatic: 36-bit addresses with a range check, as in "
     "Accurate. Also turns off AOT and folded addresses of the NXEmu JIT."},
    {"NXEMU_DIAG_JIT_NO_FOLD", "4. No folded addresses",
     "NXEmu JIT: memory accesses no longer fold base + offset into the fast memory address. Also "
     "turns off AOT."},
    {"NXEMU_DIAG_JIT_GLOBAL_MONITOR", "5. Keep the exclusive monitor",
     "Removes Unsafe_IgnoreGlobalMonitor of Automatic: atomic operations are checked across all "
     "cores, as in Accurate. Also turns off AOT."},
    {"NXEMU_DIAG_JIT_FUSED_FMA", "6. Keep fused multiply-add",
     "Removes Unsafe_UnfuseFMA of Automatic: FMA instructions keep one rounding, as in Accurate."},
    {"NXEMU_DIAG_JIT_BASELINE", "7. JIT without NXEmu optimizations",
     "NXEmu JIT: the code generation before the NXEmu changes (flags, registers at exits, zero "
     "extensions, loads, cold code, write tracking...). Also turns off AOT. Slower."},
    {"NXEMU_DIAG_SKIP_STALE", "8. Drop stale GPU writes",
     "Skips the GPU results whose game memory moved after they were queued."},
    {"NXEMU_FREE_RELEASE", "9. Keep freed game memory",
     "Keeps freed game memory as it is instead of clearing it.", true},
}};

inline std::filesystem::path FilePath() {
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) / "diag_flags.txt";
}

inline std::array<bool, kFlags.size()> & Values() {
    static std::array<bool, kFlags.size()> values = [] {
        std::array<bool, kFlags.size()> loaded{};
        std::ifstream file(FilePath());
        std::string line;
        while (std::getline(file, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            const std::string name = line.substr(0, eq);
            for (size_t i = 0; i < kFlags.size(); ++i) {
                if (name == kFlags[i].env) {
                    const bool value = line.size() > eq + 1 && line[eq + 1] != '0';
                    loaded[i] = value != kFlags[i].inverted;
                }
            }
        }
        // Older files could hold several: keep the first in the test order
        bool seen = false;
        for (bool & checked : loaded) {
            checked = checked && !seen;
            seen = seen || checked;
        }
        return loaded;
    }();
    return values;
}

inline void Apply() {
    const auto & values = Values();
    for (size_t i = 0; i < kFlags.size(); ++i) {
        const char * value = values[i] != kFlags[i].inverted ? "1" : "0";
#ifdef _WIN32
        SetEnvironmentVariableA(kFlags[i].env, value);
        _putenv_s(kFlags[i].env, value);
#else
        setenv(kFlags[i].env, value, 1);
#endif
    }
}

/// Checking a test clears the others: one test at a time
inline void Toggle(size_t index) {
    auto & values = Values();
    const bool checked = !values[index];
    values.fill(false);
    values[index] = checked;
    std::ofstream file(FilePath(), std::ios::trunc);
    for (size_t i = 0; i < kFlags.size(); ++i) {
        file << kFlags[i].env << '=' << (values[i] != kFlags[i].inverted ? 1 : 0) << '\n';
    }
    Apply();
}

} // namespace DiagFlags
