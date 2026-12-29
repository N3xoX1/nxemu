// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>

#include "yuzu_video_core/buffer_cache/transfer_profile.h"

using VideoCommon::TransferProfile;
using VideoCommon::TransferUse;
using namespace std::chrono_literals;

int main() {
    TransferProfile profile{true};
    const TransferProfile::Clock::time_point now{1h};
    const auto expect = [](const std::string& text, const char* expected) {
        if (text != expected) {
            std::fprintf(stderr, "got      \"%s\"\nexpected \"%s\"\n", text.c_str(), expected);
            return false;
        }
        return true;
    };
    // Starts the interval
    bool ok = !profile.Frame(now).empty();
    profile.Add(TransferUse::Vertex, 4096);
    profile.Add(TransferUse::Vertex, 2048);
    profile.Add(TransferUse::WaitedReadback, 1024);
    ok = expect(profile.Frame(now + 4s), "") && ok;
    ok = expect(profile.Frame(now + 6s),
                "vertex=3.0KiB(1.0) index=0.0KiB(0.0) uniform=0.0KiB(0.0) "
                "uniform-stream=0.0KiB(0.0) storage=0.0KiB(0.0) written-storage=0.0KiB(0.0) "
                "texel=0.0KiB(0.0) other=0.0KiB(0.0) readback=0.0KiB(0.0) "
                "waited-readback=0.5KiB(0.5)") &&
         ok;
    // The counts restart
    ok = profile.Frame(now + 12s).starts_with("vertex=0.0KiB(0.0) ") && ok;
    return ok ? 0 : 1;
}
