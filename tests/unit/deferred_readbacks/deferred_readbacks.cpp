// SPDX-License-Identifier: GPL-2.0-or-later

// Which GPU written ranges are no longer copied to guest memory at each batch, and which blocks an
// access copies and opens.

#include <cstdio>
#include <stdexcept>
#include <utility>
#include <vector>

#include "yuzu_video_core/buffer_cache/deferred_readbacks.h"

namespace {

using VideoCommon::DeferredReadbacks;
using Action = DeferredReadbacks::Action;
using Runs = std::vector<std::pair<DAddr, uint64_t>>;

constexpr uint64_t BLOCK = DeferredReadbacks::BLOCK_SIZE;
constexpr DAddr BASE = 0x1'0000'0000;
constexpr uint64_t FIRST = BASE / BLOCK;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

void Frames(DeferredReadbacks& readbacks, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        readbacks.TickFrame();
    }
}

/// Commits the blocks once per frame until they are watched
void Watch(DeferredReadbacks& readbacks, uint64_t first, uint64_t count) {
    for (uint32_t frame = 0; frame <= DeferredReadbacks::MIN_REPEATS; ++frame) {
        for (uint64_t i = 0; i < count; ++i) {
            Check(readbacks.OnCommit(first + i) == (frame < DeferredReadbacks::MIN_REPEATS
                                                        ? Action::Copy
                                                        : Action::Watch),
                  "a block is watched after its repeats, not before");
        }
        readbacks.TickFrame();
    }
}

/// Same, until they are deferred
void Defer(DeferredReadbacks& readbacks, uint64_t first, uint64_t count) {
    Watch(readbacks, first, count);
    for (uint32_t frame = 1; frame <= DeferredReadbacks::WATCH_REPEATS + 1; ++frame) {
        for (uint64_t i = 0; i < count; ++i) {
            Check(readbacks.OnCommit(first + i) == (frame <= DeferredReadbacks::WATCH_REPEATS
                                                        ? Action::Copy
                                                        : Action::Defer),
                  "a watched block is copied until nothing accessed it for long");
        }
        readbacks.TickFrame();
    }
}

Runs Take(DeferredReadbacks& readbacks, DAddr addr, uint64_t size) {
    Runs runs;
    readbacks.Take(addr, size, [&](DAddr run, uint64_t bytes) {
        Check(readbacks.MayDefer(run, 1) && readbacks.MayDefer(run + bytes - 1, 1),
              "the entire run is visible during publication");
        runs.emplace_back(run, bytes);
    });
    return runs;
}

Runs OpenWatched(DeferredReadbacks& readbacks, DAddr addr, uint64_t size) {
    Runs runs;
    readbacks.OpenWatched(addr, size,
                          [&](DAddr run, uint64_t bytes) { runs.emplace_back(run, bytes); });
    return runs;
}

void Repeats() {
    DeferredReadbacks readbacks;
    for (int i = 0; i < 100; ++i) {
        Check(readbacks.OnCommit(FIRST) == Action::Copy, "commits of one frame count once");
    }
    DeferredReadbacks paused;
    for (int i = 0; i < 100; ++i) {
        Check(paused.OnCommit(FIRST) == Action::Copy, "a range written now and then is copied");
        Frames(paused, DeferredReadbacks::MAX_PAUSE + 1);
    }
    DeferredReadbacks repeated;
    Defer(repeated, FIRST, 1);
    Check(repeated.OnCommit(FIRST) == Action::Keep, "a deferred block stays protected");
    Check(repeated.NumProtected() == 1, "one deferred block");
}

void Probe() {
    DeferredReadbacks readbacks;
    Check(!readbacks.MayDefer(BASE, BLOCK), "nothing is deferred at first");
    Defer(readbacks, FIRST, 1);
    Check(readbacks.MayDefer(BASE + BLOCK - 1, 1), "last byte of the block");
    Check(readbacks.MayDefer(BASE - 1, 2), "range that enters the block");
    Check(!readbacks.MayDefer(BASE - 1, 1) && !readbacks.MayDefer(BASE + BLOCK, BLOCK),
          "neighbours of the block");
    // Device addresses have 34 bits: the last block has its own bit
    constexpr uint64_t LAST = (1ULL << (DeferredReadbacks::DEVICE_ADDRESS_BITS - 16)) - 1;
    Defer(readbacks, LAST, 1);
    Check(readbacks.MayDefer(LAST * BLOCK, 1) && !readbacks.MayDefer(0, BLOCK),
          "last block of the address space");
}

void Accesses() {
    DeferredReadbacks readbacks;
    Defer(readbacks, FIRST, 64);
    const Runs first = Take(readbacks, BASE + 5 * BLOCK + 12, 4);
    Check(first == Runs{{BASE, 16 * BLOCK}}, "an access copies the megabyte around it");
    Check(readbacks.NumProtected() == 48 && !readbacks.MayDefer(BASE, 16 * BLOCK),
          "copied blocks are open");
    Check(Take(readbacks, BASE, 4).empty(), "an open block is not copied again");
    const Runs second = Take(readbacks, BASE + 16 * BLOCK, 4);
    Check(second == Runs{{BASE + 16 * BLOCK, 16 * BLOCK}}, "the next access reaches further");
    const Runs third = Take(readbacks, BASE + 32 * BLOCK, 4);
    Check(third == Runs{{BASE + 32 * BLOCK, 32 * BLOCK}}, "a sequential read takes few calls");
    Check(readbacks.NumProtected() == 0, "every block was taken");

    // Copied each time for a while after an access
    uint64_t frames = 0;
    while (readbacks.OnCommit(FIRST) == Action::Copy) {
        readbacks.TickFrame();
        ++frames;
    }
    Check(frames >= DeferredReadbacks::RETRY_FRAMES - 1, "an accessed block is copied for a while");
    Check(OpenWatched(readbacks, BASE, 4) == Runs{{BASE, BLOCK}}, "then it is watched again");
    uint64_t second_frames = 0;
    while (readbacks.OnCommit(FIRST) == Action::Copy) {
        readbacks.TickFrame();
        ++second_frames;
    }
    Check(second_frames >= 2 * DeferredReadbacks::RETRY_FRAMES - 1, "longer after each access");
}

void Watched() {
    DeferredReadbacks readbacks;
    Watch(readbacks, FIRST, 32);
    Check(readbacks.MayDefer(BASE, 1) && readbacks.NumProtected() == 32, "watched pages are protected");
    Check(Take(readbacks, BASE, 4).empty(), "a watched block needs no copy");
    Check(OpenWatched(readbacks, BASE, 4) == Runs{{BASE, 16 * BLOCK}}, "an access only opens it");
    Check(!readbacks.MayDefer(BASE, 16 * BLOCK) && readbacks.MayDefer(BASE + 16 * BLOCK, 1),
          "the blocks around it stay watched");

    // A range that the game reads from time to time is never deferred
    DeferredReadbacks read;
    for (uint64_t frame = 0; frame < 40'000; ++frame) {
        const Action action = read.OnCommit(FIRST);
        Check(action != Action::Defer && action != Action::Keep, "a range that is read is copied");
        // At the end of the frame: each watch lasts a few commits before the next access
        if (frame % 100 == 99) {
            OpenWatched(read, BASE, 4);
        }
        read.TickFrame();
    }

    // A pause starts the watch again
    DeferredReadbacks paused;
    Watch(paused, FIRST, 1);
    for (uint32_t i = 0; i < 1000; ++i) {
        if (i % 100 == 0) {
            Frames(paused, DeferredReadbacks::MAX_PAUSE + 1);
        }
        Check(paused.OnCommit(FIRST) == Action::Copy, "a range with pauses stays watched");
        paused.TickFrame();
    }
}

/// Runs a game that reads the block every period frames. Returns how often it waits for a copy.
uint32_t Waits(uint32_t period, uint32_t frames) {
    DeferredReadbacks readbacks;
    uint32_t waits = 0;
    for (uint32_t frame = 1; frame <= frames; ++frame) {
        (void)readbacks.OnCommit(FIRST);
        if (frame % period == 0) {
            OpenWatched(readbacks, BASE, 4);
            waits += Take(readbacks, BASE, 4).empty() ? 0 : 1;
        }
        readbacks.TickFrame();
    }
    return waits;
}

void Learned() {
    for (const uint32_t period : {1U, 30U, 100U, 119U}) {
        Check(Waits(period, 200'000) == 0, "a watch sees the accesses of a game that reads often");
    }
    for (const uint32_t period : {130U, 200U, 333U, 700U, 1200U, 1700U}) {
        // Each wait doubles the watch, up to the period: the first ones can come right after it began
        Check(Waits(period, 400'000) <= 4, "a game that reads now and then stops to wait");
    }
    Check(Waits(20'000, 400'000) <= 20, "a rare access waits at most once each time");

    // The watch does not grow when the access was too rare to be seen
    DeferredReadbacks readbacks;
    Defer(readbacks, FIRST, 1);
    Frames(readbacks, DeferredReadbacks::MAX_WATCH_REPEATS);
    Check(Take(readbacks, BASE, 4).size() == 1, "the access waits");
    uint32_t watched = 0;
    for (Action action = Action::Copy; action != Action::Defer; readbacks.TickFrame()) {
        action = readbacks.OnCommit(FIRST);
        watched += readbacks.NumProtected() != 0 ? 1 : 0;
    }
    Check(watched == DeferredReadbacks::WATCH_REPEATS + 2, "the next watch is as short as the first");
}

void Unmapped() {
    DeferredReadbacks readbacks;
    Defer(readbacks, FIRST, 2);
    Defer(readbacks, FIRST + 3, 1);
    Defer(readbacks, FIRST + 8, 1);
    Watch(readbacks, FIRST + 4, 1);
    Watch(readbacks, FIRST + 9, 1);
    Runs copied;
    Runs opened;
    readbacks.Drop(
        BASE + BLOCK / 2, 5 * BLOCK, [&](DAddr run, uint64_t bytes) { copied.emplace_back(run, bytes); },
        [&](DAddr run, uint64_t bytes) { opened.emplace_back(run, bytes); });
    Check(copied == Runs{{BASE, 2 * BLOCK}, {BASE + 3 * BLOCK, BLOCK}},
          "runs of deferred blocks, without the holes or the blocks outside");
    Check(opened == Runs{{BASE + 4 * BLOCK, BLOCK}}, "watched blocks are only opened");
    Check(readbacks.NumProtected() == 2, "blocks outside the range stay protected");
}

void Remapped() {
    DeferredReadbacks readbacks;
    Defer(readbacks, FIRST, 2);
    Watch(readbacks, FIRST + 2, 1);
    Runs opened;
    readbacks.Remap(BASE + BLOCK / 2, 2 * BLOCK,
                    [&](DAddr run, uint64_t bytes) { opened.emplace_back(run, bytes); });
    Check(opened == Runs{{BASE + BLOCK, BLOCK}, {BASE + 2 * BLOCK, BLOCK}},
          "a remap releases replaced blocks and watches without copying");
    Check(readbacks.OnCommit(FIRST + 1) == Action::Copy, "a reused block has no protection");
    Check(readbacks.OnCommit(FIRST) == Action::Resume, "a partial remap forces a full copy");
    Check(readbacks.NumProtected() == 0, "every hold released once");
}

void Resume() {
    DeferredReadbacks readbacks;
    Defer(readbacks, FIRST, 2);
    readbacks.MarkAccessed(BASE + BLOCK, 4);
    Check(readbacks.OnCommit(FIRST) == Action::Keep, "the other block stays deferred");
    Check(readbacks.OnCommit(FIRST + 1) == Action::Resume, "a block copied apart is copied again");
    Check(readbacks.OnCommit(FIRST + 1) == Action::Copy && readbacks.NumProtected() == 1,
          "its protection is removed once");

    DeferredReadbacks watched;
    Watch(watched, FIRST, 1);
    watched.MarkAccessed(BASE, 4);
    Check(watched.OnCommit(FIRST) == Action::Resume, "same for a watched block");
}

} // namespace

int main() {
    try {
        Repeats();
        Probe();
        Accesses();
        Watched();
        Learned();
        Unmapped();
        Remapped();
        Resume();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    std::printf("deferred readbacks: %u checks\n", checks);
    return 0;
}
