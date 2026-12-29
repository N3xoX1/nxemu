// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>

#include "yuzu_video_core/fence_profile.h"

using VideoCommon::FenceDelay;
using VideoCommon::FenceProfile;
using namespace std::chrono_literals;

int main() {
    FenceProfile profile;
    FenceProfile::Clock::time_point now{1h};
    const auto expect = [](const std::string& text, const char* expected) {
        if (text != expected) {
            std::fprintf(stderr, "got      \"%s\"\nexpected \"%s\"\n", text.c_str(), expected);
            return false;
        }
        return true;
    };
    // Starts the interval
    profile.Frame();
    bool ok = !profile.Report(now).empty();

    for (int frame = 0; frame < 4; ++frame) {
        profile.Queued(FenceDelay::None);
        profile.Queued(FenceDelay::Readback);
        profile.Queued(FenceDelay::Behind);
        profile.Retired(FenceDelay::Readback, frame == 0 ? 5ms : 1ms);
        profile.Retired(FenceDelay::Behind, 3ms);
        profile.Frame();
    }
    ok = expect(profile.Report(now + 4s), "") && ok;
    ok = expect(profile.Report(now + 6s),
                "early=1.0 requested=0.0(0.00ms max 0.0ms) exact=0.0(0.00ms max 0.0ms) "
                "readback=1.0(2.00ms max 5.0ms) behind=1.0(3.00ms max 3.0ms)") &&
         ok;
    // The counts restart, and no frame gives no report
    ok = expect(profile.Report(now + 12s), "") && ok;
    return ok ? 0 : 1;
}
