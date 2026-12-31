// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdio>

#include "nxemu-input/vibration_filter.h"

namespace {

using std::chrono::milliseconds;
using Verdict = VibrationFilter::Verdict;

unsigned failures{};

void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

constexpr SwitchHid_VibrationValue Vibration(float amplitude) {
    return {amplitude, 160.0f, amplitude, 320.0f};
}

constexpr VibrationFilter::TimePoint START{std::chrono::hours(1)};

void RefusedVibrationCanBeSentAgain() {
    VibrationFilter filter;
    Check(filter.Check(Vibration(0.5f), START, true) == Verdict::Send, "the first one is sent");
    Check(filter.Check(Vibration(0.8f), START + milliseconds(5), true) == Verdict::TooSoon,
          "a change after 5 ms is too soon");
    Check(filter.Check(Vibration(0.8f), START + milliseconds(20), true) == Verdict::Send,
          "the same change is sent when the game asks again");
    Check(filter.Check(Vibration(0.8f), START + milliseconds(40), true) == Verdict::Duplicate,
          "a vibration that was sent is a duplicate");
}

void StartAndStopAreNeverRefused() {
    VibrationFilter filter;
    Check(filter.Check(Vibration(0.5f), START, true) == Verdict::Send, "a vibration starts");
    Check(filter.Check(Vibration(0.0f), START + milliseconds(2), true) == Verdict::Send,
          "it stops at once");
    Check(filter.Check(Vibration(0.5f), START + milliseconds(4), true) == Verdict::Send,
          "the next one starts at once");
}

void ReturnToTheRunningVibration() {
    VibrationFilter filter;
    filter.Check(Vibration(0.5f), START, true);
    filter.Check(Vibration(0.8f), START + milliseconds(5), true);
    Check(filter.Check(Vibration(0.5f), START + milliseconds(10), true) == Verdict::Duplicate,
          "the controller still plays the vibration from before the refused one");
}

void NoLimitWithAccurateVibrations() {
    VibrationFilter filter;
    filter.Check(Vibration(0.5f), START, false);
    Check(filter.Check(Vibration(0.8f), START + milliseconds(1), false) == Verdict::Send,
          "every change is sent without the limit");
}

} // namespace

int main() {
    RefusedVibrationCanBeSentAgain();
    StartAndStopAreNeverRefused();
    ReturnToTheRunningVibration();
    NoLimitWithAccurateVibrations();
    if (failures != 0) {
        return 1;
    }
    std::puts("Vibration filter tests passed");
    return 0;
}
