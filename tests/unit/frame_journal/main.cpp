// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>
#include <utility>

#include "yuzu_video_core/frame_journal.h"

using VideoCommon::FrameJournal;
using VideoCommon::FrameTime;
using namespace std::chrono_literals;

namespace {

int failures = 0;

void Expect(bool condition, const char* what, const std::string& text) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n  text: \"%s\"\n", what, text.c_str());
        ++failures;
    }
}

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

struct Game {
    FrameJournal journal;
    FrameJournal::Clock::time_point now{1h};
    FrameJournal::Duration running{};

    void Work(FrameJournal::Duration time) {
        now += time;
        running += time;
    }
    void Wait(FrameTime part, FrameJournal::Duration time, FrameJournal::Duration decoding = {}) {
        journal.Begin(part, now);
        now += time;
        journal.End(part, now, decoding);
    }
    std::string End(FrameJournal::Duration recorder_shaders = {}) {
        return journal.Frame(now, std::exchange(running, {}), recorder_shaders);
    }
    /// 10 ms of drawing, then the wait of a game with a frame limit
    std::string Usual() {
        Work(10ms);
        Wait(FrameTime::Game, 6ms);
        return End();
    }
    void Learn() {
        std::string text = End();
        for (uint32_t frame = 0; frame < FrameJournal::LEARNED_FRAMES; ++frame) {
            text += Usual();
        }
        Expect(text.empty(), "the usual frames write nothing", text);
    }
};

void Causes() {
    Game game;
    game.Learn();
    Expect(game.Usual().empty(), "a usual frame writes nothing", "");

    game.Work(10ms);
    game.Wait(FrameTime::Gpu, 20ms);
    game.Wait(FrameTime::Game, 6ms);
    std::string text = game.End();
    Expect(Has(text, "36.0 ms instead of 16.0. Cause: waiting for the GPU, 20.0 ms more"),
           "the wait for the GPU is the cause", text);

    // The frame limit takes the most time, but it always does
    game.Work(22ms);
    game.Wait(FrameTime::Game, 6ms);
    text = game.End();
    Expect(Has(text, "Cause: drawing, 12.0 ms more"), "more work is the cause", text);

    game.Work(10ms);
    game.Wait(FrameTime::Game, 40ms, 30ms);
    text = game.End();
    Expect(Has(text, "Cause: decoding commands, 30.0 ms more"), "the commands came late", text);
    Expect(Has(text, "waiting for the game 10.0"), "the rest is the game", text);

    // Another program had the CPU for 15 ms of the drawing
    game.Work(10ms);
    game.now += 15ms;
    game.Wait(FrameTime::Game, 6ms);
    text = game.End();
    Expect(Has(text, "Cause: stopped (lock or other program), 15.0 ms more"), "the thread was stopped",
           text);

    // Past the first second, whose lines are used up
    for (int frame = 0; frame < 70; ++frame) {
        game.Usual();
    }
    // The GPU thread waits for the recording thread, which waits for a shader
    game.Work(10ms);
    game.Wait(FrameTime::Recorder, 30ms);
    text = game.End(28ms);
    Expect(Has(text, "Cause: building shaders"), "the shader is the cause", text);
    Expect(Has(text, "shaders the recording waited for 28.0"), "the wait is in the text", text);
}

void Nested() {
    Game game;
    game.Learn();
    // The wait for the GPU inside of a readback is part of the readback, and it is not a stop
    game.Work(10ms);
    game.journal.Begin(FrameTime::Readback, game.now);
    game.Wait(FrameTime::Gpu, 20ms);
    game.journal.End(FrameTime::Readback, game.now);
    game.Wait(FrameTime::Game, 6ms);
    std::string text = game.End();
    Expect(Has(text, "Cause: reading back, 20.0 ms more"), "the outer part counts", text);
    Expect(!Has(text, "waiting for the GPU") && !Has(text, "stopped"), "and only once", text);

    // A frame that ends inside of a part
    game.Work(10ms);
    game.journal.Begin(FrameTime::Textures, game.now);
    game.Work(20ms);
    text = game.End();
    Expect(Has(text, "30.0 ms") && Has(text, "Cause: loading textures, 20.0 ms more"),
           "the part counts up to the end of the frame", text);
    game.Work(4ms);
    game.journal.End(FrameTime::Textures, game.now);
    game.Work(24ms);
    text = game.End();
    Expect(Has(text, "28.0 ms") && Has(text, "loading textures 4.0"), "and then in the next one", text);
}

void Limits() {
    Game game;
    game.Learn();
    // One line for each long frame, but not hundreds in a second
    uint32_t lines = 0;
    for (int frame = 0; frame < 8; ++frame) {
        game.Work(30ms);
        lines += !game.End().empty();
        game.Usual();
    }
    Expect(lines == FrameJournal::MAX_LINES_PER_SECOND, "the lines are limited", std::to_string(lines));

    // The summary still counts them all
    std::string text;
    while (text.empty()) {
        text = game.Usual();
    }
    Expect(Has(text, "Long frames: 8 of ") && Has(text, "longest 30.0 ms") && Has(text, " drawing 8 (112.0 ms lost)."),
           "the summary has every long frame", text);

    // A game that now runs at half the speed is not made of long frames
    lines = 0;
    for (uint32_t frame = 0; frame < 3 * FrameJournal::NEW_PACE_FRAMES; ++frame) {
        game.Work(33ms);
        text = game.End();
        if (frame >= FrameJournal::NEW_PACE_FRAMES) {
            lines += !text.empty();
        }
    }
    Expect(lines == 0, "the new pace becomes the usual one", std::to_string(lines));
    game.Work(60ms);
    text = game.End();
    Expect(Has(text, "60.0 ms instead of 33.0"), "and it is the new reference", text);
}

} // namespace

int main() {
    Causes();
    Nested();
    Limits();
    return failures == 0 ? 0 : 1;
}
