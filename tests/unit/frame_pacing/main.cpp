// SPDX-License-Identifier: GPL-2.0-or-later
#include <chrono>
#include <string_view>
#include "../../common/paired_benchmark.h"
#include "yuzu_video_core/frame_hold.h"

int main() {
    using namespace std::chrono_literals;
    using PairedBench::Check;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::time_point{};
    VideoCore::FrameHold policy{nullptr, nullptr};
    Check(!policy.ShouldHold(10, 10, true, start), "never hide the first image");
    policy.Submitted();
    Check(!policy.ShouldHold(100, 9, false, start + 5ms), "small draw deficit");
    Check(policy.ShouldHold(100, 10, false, start + 10ms), "scene threshold");
    Check(policy.ShouldHold(100, 70, true, start + 1509ms), "within default hold");
    Check(!policy.ShouldHold(100, 70, true, start + 1510ms), "no extension by new targets");
    Check(!policy.ShouldHold(0, 0, false, start + 1520ms), "complete frame resets run");
    Check(!policy.ShouldHold(10, 1, false, start + 2510ms), "scene window expired");
    Check(!policy.ShouldHold(10, 1, true, start + 2520ms), "no mid-run hold");
    VideoCore::FrameHold play{"1200", nullptr, nullptr};
    play.Submitted();
    Check(!play.ShouldHold(1771, 605, false, start), "a new effect during play is never held");
    Check(!play.ShouldHold(1771, 605, true, start + 10ms), "no hold in the middle of a run");
    Check(!play.ShouldHold(985, 66, false, start + 20ms), "nearly complete frame ends the run");
    Check(play.ShouldHold(300, 32, false, start + 30ms), "scene after new targets");
    for (const char* limit : {"100", "0", "100x", "-1", "1501", ""}) {
        VideoCore::FrameHold adjusted{limit, nullptr};
        adjusted.Submitted();
        Check(adjusted.ShouldHold(10, 1, true, start) == (std::string_view{limit} != "0"),
              "optional bypass");
        Check(adjusted.ShouldHold(10, 1, false, start + 100ms) ==
                  (std::string_view{limit} != "0" && std::string_view{limit} != "100"),
              "invalid hold limits fall back to default");
    }
}
