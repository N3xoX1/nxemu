// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Which background readback ranges keep their read protection: ranges not copied back in the
// last frames, a range that grew since its last copy, and only the new ranges of a mixed batch.

#include <cstdio>
#include <stdexcept>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/rare_readbacks.h"

namespace {

using VideoCommon::RareReadbacks::CollectRare;
using VideoCommon::RareReadbacks::Ranges;
using VideoCommon::RareReadbacks::TickFrame;

constexpr uint64_t KiB = 1024;
constexpr uint64_t MiB = 1024 * KiB;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

struct Result {
    uint64_t bytes;
    Ranges rare;
};

Result Collect(std::vector<std::pair<DAddr, uint64_t>> ranges) {
    Result result{};
    result.bytes = CollectRare({ranges.data(), ranges.size()}, result.rare);
    return result;
}

void Frames(int count) {
    for (int i = 0; i < count; ++i) {
        TickFrame();
    }
}

void NewAndRepeated() {
    constexpr DAddr addr = 0x1'0000'0000;
    const Result first = Collect({{addr, 4 * KiB}});
    Check(first.bytes == 4 * KiB && first.rare.size() == 1, "a new range is rare");
    Frames(1);
    Check(Collect({{addr, 4 * KiB}}).bytes == 0, "a repeated range is not rare");
    Frames(20);
    Check(Collect({{addr, 4 * KiB}}).bytes == 4 * KiB, "a range not copied for 20 frames is rare");
}

void GrowingRange() {
    // The first 64 pages were copied the frame before; the next 64 never were.
    constexpr DAddr addr = 0x2'0000'0000;
    Collect({{addr, 256 * KiB}});
    Frames(1);
    const Result grown = Collect({{addr, 512 * KiB}});
    Check(grown.bytes == 512 * KiB && grown.rare.size() == 1, "a grown range is rare");
    Frames(1);
    Check(Collect({{addr + 4 * KiB, 508 * KiB}}).bytes == 0,
          "every page of the grown range was marked");
}

void MixedBatch() {
    // A 16 MiB range copied every frame, plus one new 4 KiB range: only the new one is rare.
    constexpr DAddr big = 0x3'0000'0000;
    constexpr DAddr small = 0x4'0000'0000;
    Collect({{big, 16 * MiB}});
    Frames(1);
    const Result mixed = Collect({{big, 16 * MiB}, {small, 4 * KiB}});
    Check(mixed.bytes == 4 * KiB, "only the new range counts");
    Check(mixed.rare.size() == 1 && mixed.rare[0] == std::pair<DAddr, uint64_t>{small, 4 * KiB},
          "only the new range is returned");
}

void LargeRareRange() {
    // A new range above the protection limit is reported in full, so the caller waits on the
    // fence instead of protecting every page.
    constexpr DAddr addr = 0x5'0000'0000;
    Check(Collect({{addr, 16 * MiB}}).bytes == 16 * MiB, "a large new range is reported in full");
}

} // namespace

int main() {
    try {
        NewAndRepeated();
        GrowingRange();
        MixedBatch();
        LargeRareRange();
    } catch (const std::exception& e) {
        std::printf("rare readbacks: FAILED after %u checks: %s\n", checks, e.what());
        return 1;
    }
    std::printf("rare readbacks: OK (%u checks)\n", checks);
    return 0;
}
