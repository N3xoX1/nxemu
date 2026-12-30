// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// The recording and the replay of inputs (hid_core/movie), on real files and with a model of the
// controllers. What the game saw in each frame of a recording has to come back in its replay.
//   test_input_movie [seed]

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/random_seed.h"
#include "hid_core/movie/movie_session.h"

namespace
{

namespace fs = std::filesystem;
using namespace Core::HID::Movie;
using namespace std::chrono_literals;

constexpr uint64_t ButtonA = 1;
constexpr uint64_t ButtonB = 2;
constexpr GameInfo Game{.program_id = 0x0100000000010000, .version = 65536};

int g_failures = 0;
fs::path g_directory;

void Check(bool ok, const std::string & what)
{
    if (!ok)
    {
        ++g_failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}

std::string ErrorOf(const std::function<void()> & function)
{
    try
    {
        function();
    }
    catch (const MovieError & error)
    {
        return error.what();
    }
    return {};
}

std::string ReadFile(const fs::path & path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void WriteFile(const fs::path & path, const std::string & text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

class Random
{
public:
    explicit Random(uint32_t seed) :
        m_engine(seed)
    {
    }

    uint32_t Below(uint32_t limit) { return static_cast<uint32_t>(m_engine() % limit); }
    uint64_t Bits() { return m_engine(); }

    // Any bits: also infinities, denormals, NaN and the negative zero
    template <std::size_t N>
    void Fill(FloatBlock<N> & block)
    {
        for (float & value : block.values)
        {
            const uint32_t bits = static_cast<uint32_t>(m_engine());
            std::memcpy(&value, &bits, sizeof(value));
        }
    }

    // Changes a few things of a sample.
    void Change(InputSample & sample)
    {
        for (uint32_t i = Below(4); i != 0; i--)
        {
            PlayerSample & player = sample.players[Below(INPUT_MAX_PLAYERS)];
            const std::array<int32_t, 2> pair{static_cast<int32_t>(Bits()), static_cast<int32_t>(Bits())};
            switch (Below(15))
            {
            case 0: player.connected = !player.connected; break;
            case 1: player.type = static_cast<ControllerType>(Below(static_cast<uint32_t>(ControllerType::SegaGenesis) + 1)); break;
            case 2: player.buttons = Bits(); break;
            case 3: player.buttons = Below(2) != 0 ? ButtonA : 0; break;
            case 4: player.debug_buttons = static_cast<uint32_t>(Bits()); break;
            case 5: player.left_stick = pair; break;
            case 6: player.right_stick = pair; break;
            case 7: player.triggers = pair; break;
            case 8: Fill(player.ring_force); break;
            case 9:
            {
                ControllerMotionSample & motion = player.motion[Below(2)];
                Fill(motion.block);
                motion.at_rest = Below(2) != 0;
                break;
            }
            case 10:
            {
                // A finger that does not touch has no position.
                TouchSample & touch = sample.touch[Below(INPUT_MAX_TOUCH_FINGERS)];
                touch.pressed = !touch.pressed;
                touch.id = Below(100);
                touch.position = touch.pressed ? pair : std::array<int32_t, 2>{};
                break;
            }
            case 11: sample.keyboard.keys[Below(INPUT_KEYBOARD_KEY_BYTES)] = static_cast<uint8_t>(Bits()); break;
            case 12: sample.keyboard.modifiers = static_cast<uint32_t>(Bits()); break;
            case 13:
                Fill(sample.console_motion.block);
                sample.console_motion.at_rest = Below(2) != 0;
                break;
            case 14: sample.idle_steps = Below(50); break;
            }
        }
    }

private:
    std::mt19937_64 m_engine;
};

// The controllers of the player. A replay connects them.
class Devices final : public InputDevices
{
public:
    void Read(InputSample & sample) const override { sample = live; }

    void Connect(const InputSample & /*from*/, const InputSample & to) override
    {
        for (std::size_t i = 0; i < to.players.size(); i++)
        {
            live.players[i].connected = to.players[i].connected;
            live.players[i].type = to.players[i].type;
        }
        connections++;
    }

    bool IsDocked() const override { return docked; }

    InputSample live;
    int connections = 0;
    bool docked = true;
};

InputSample SeenBy(const MovieSession & session, const Devices & devices)
{
    InputSample seen = devices.live;
    session.WithSample([&](const InputSample & sample) { seen = sample; });
    return seen;
}

void TestText(uint32_t seed)
{
    Random random(seed);
    InputSample from;
    InputSample applied;
    for (int i = 0; i < 20000; i++)
    {
        InputSample to = from;
        random.Change(to);
        const Position position{random.Bits(), random.Below(3)};
        std::string text;
        AppendChanges(text, position, from, to);
        Check(text.empty() == (from == to), "a line only for a change");
        for (std::size_t start = 0; start < text.size();)
        {
            const std::size_t end = text.find('\n', start);
            std::string_view line = std::string_view(text).substr(start, end - start);
            Check(ReadPosition(line) == position, "position of a line");
            ApplyChanges(line, applied);
            start = end + 1;
        }
        if (applied != to)
        {
            Check(false, "round trip of: " + text);
            return;
        }
        from = to;
    }
}

void TestFile()
{
    const fs::path path = g_directory / fs::path(u8"enregistr\u00e9").concat(".nxmovie");
    MovieHeader header{.id = 0x1234, .start = MovieStart::SaveState, .program_id = Game.program_id, .version = 3, .random_seed = 0xFFFFFFFF, .time = -5, .docked = true, .fixed_clock = true};
    InputSample pressed;
    pressed.players[0].buttons = ButtonA;
    {
        MovieWriter writer(path);
        writer.Begin(header);
        writer.Add({10, 0}, pressed);
        writer.Add({12, 0}, {});
        writer.Add({12, 4}, pressed);
        writer.Finish({20, 0});
    }
    const std::string text = ReadFile(path);
    {
        MovieReader reader(path);
        Check(reader.Header() == header, "header");
        Check(reader.Peek({11, 0}) == pressed && reader.Peek({12, 3}) == InputSample{} && reader.Sample() == InputSample{}, "a later sample");
        Check(reader.End() == Position{20, 0}, "end");
        Check(reader.Advance({9, 7}) && reader.Sample() == InputSample{}, "before the first line");
        Check(reader.Advance({10, 0}) && reader.Sample() == pressed, "first line");
        Check(reader.Advance({12, 3}) && reader.Sample() == InputSample{}, "second line");
        Check(reader.Advance({13, 0}) && reader.Sample() == pressed, "a line that was skipped");
        Check(!reader.Advance({20, 0}), "over at the end");
        reader.Seek({11, 0});
        Check(reader.Sample() == pressed, "back to a place");
    }

    // Cut anywhere, as after a crash, it either plays or says why not. It never has a wrong value.
    const std::size_t body = text.find("\n\n") + 2;
    for (std::size_t size = 0; size < text.size(); size++)
    {
        WriteFile(path, text.substr(0, size));
        const std::string error = ErrorOf([&] {
            MovieReader reader(path);
            reader.Seek({11, 0});
            Check(reader.Sample() == pressed || reader.Sample() == InputSample{}, "a cut file");
        });
        Check(error.empty() == (size >= body), "a cut file plays once it has its header (" + std::to_string(size) + "): " + error);
    }

    // The line of a mistake is named.
    const std::string valid = text.substr(0, body);
    const auto error_of = [&](const std::string & content) {
        WriteFile(path, content);
        return ErrorOf([&] { MovieReader reader(path); });
    };
    Check(error_of(valid + "1 p1 buttons=A+B\r\n# a comment\n\n2 p1 buttons=none\n").empty(), "edited by hand");
    Check(error_of(valid + "1 p1 buttons=Q\n").starts_with("Line 11: "), "unknown button");
    for (const char * line : {"1 p11 buttons=A", "x p1 buttons=A", "1.x p1 buttons=A", "1 p1 left=5", "1 p1 left=5,99999999999", "1 p1 connected=maybe",
                              "1 p1 type=wii", "1 p1 motion1=00:rest", "1 p1 speed=1", "1 touch0 at=1,1", "1 touch17 at=1,1", "1 touch at=1,1", "1 keyboard keys=9999",
                              "1 console motion=0", "1 console idle=x", "1 console shake=1", "1", "-1 p1 buttons=A"})
    {
        Check(!error_of(valid + line + "\n").empty(), std::string("refused: ") + line);
    }
    Check(!error_of(valid + "2 p1 buttons=A\n1 p1 buttons=B\n").empty(), "lines out of order");
    Check(!error_of("").empty(), "empty file");
    for (const char * other : {"PK\x03\x04\n", "PK\x03\x04", "not a movie", "the end", "nxmovie 1", "nxmovie 1\n", "nxmovie 1\nid 123\n", "nxmovie 1\nid 123\nend"})
    {
        Check(!error_of(other).empty(), std::string("another file: ") + other);
    }
    Check(error_of("nxmovie 2\n\n").find("newer") != std::string::npos, "a newer version");
    Check(!ErrorOf([] { MovieReader reader(g_directory / "missing"); }).empty(), "missing file");
    Check(!ErrorOf([] { MovieWriter writer(g_directory); }).empty(), "a file that cannot be written");
}

// Records what a player does at random and compares every frame with a replay that has another number
// of updates between the frames.
void TestReplay(uint32_t seed)
{
    const fs::path path = g_directory / "replay.nxmovie";
    Random random(seed);
    std::vector<InputSample> seen;
    {
        Devices devices;
        MovieSession session(devices);
        Check(!session.RandomSeed(), "no seed without a movie");
        session.Record(path, MovieStart::Boot, 77, 1000);
        Check(session.RandomSeed() == 77u && session.ConsoleTime(1003) == 1003, "start of a recording");
        session.StartGame(Game);
        std::chrono::nanoseconds now = 5s;
        for (int frame = 0; frame < 3000; frame++)
        {
            for (uint32_t i = random.Below(4); i != 0; i--)
            {
                random.Change(devices.live);
                session.Tick(now += 4ms);
            }
            seen.push_back(SeenBy(session, devices));
            Check(session.EndFrame(now += 1ms), "a new sample after a frame");
        }
        Check(session.GetStatus().frame == 3000, "frames of the recording");
        session.Stop();
        Check(session.GetStatus().error.empty() && !session.GetStatus().finished, "end of the recording");
    }
    Devices devices;
    random.Change(devices.live);
    MovieSession session(devices);
    session.Play(path, 5000);
    Check(session.RandomSeed() == 77u && session.ConsoleTime(5003) == 1003, "start of a replay");
    session.StartGame(Game);
    std::chrono::nanoseconds now = 90s;
    for (std::size_t frame = 0; frame < seen.size(); frame++)
    {
        for (uint32_t i = 1 + random.Below(3); i != 0; i--)
        {
            // What the player does now changes nothing.
            devices.live.players[0].buttons = random.Bits();
            session.Tick(now += 1ms);
        }
        const InputSample sample = SeenBy(session, devices);
        // The first frame can be read before the recording starts, with the first update.
        if (sample != seen[frame] && frame != 0)
        {
            Check(false, "frame " + std::to_string(frame) + " of the replay");
            return;
        }
        for (std::size_t i = 0; i < sample.players.size(); i++)
        {
            Check(devices.live.players[i].connected == sample.players[i].connected && devices.live.players[i].type == sample.players[i].type, "connected controllers");
        }
        session.EndFrame(now += 1ms);
    }
    const MovieSession::Status status = session.GetStatus();
    Check(status.mode == MovieSession::Mode::None && status.finished && status.error.empty(), "the replay is over: " + status.error);
    Check(SeenBy(session, devices) == devices.live, "the player is back after the replay");
}

// A press that is shorter than a frame is seen in the next one.
void TestShortPress()
{
    Devices devices;
    MovieSession session(devices);
    session.Record(g_directory / "short.nxmovie", MovieStart::Boot, 0, 0);
    session.StartGame(Game);
    session.Tick(1ms);
    session.EndFrame(2ms);
    devices.live.players[0].buttons = ButtonA | (1ULL << 16);
    session.Tick(3ms);
    devices.live.players[0].buttons = ButtonB;
    session.Tick(4ms);
    Check(SeenBy(session, devices).players[0].buttons == 0, "the sample stays until the end of the frame");
    session.EndFrame(5ms);
    Check(SeenBy(session, devices).players[0].buttons == (ButtonA | ButtonB), "a short press, without the direction of the stick");
    session.EndFrame(6ms);
    Check(SeenBy(session, devices).players[0].buttons == ButtonB, "a short press ends");
}

// While the game shows nothing, the inputs go on.
void TestIdle()
{
    const fs::path path = g_directory / "idle.nxmovie";
    {
        Devices devices;
        MovieSession session(devices);
        session.Record(path, MovieStart::Boot, 0, 0);
        session.StartGame(Game);
        for (int i = 0; i < 1000; i++)
        {
            devices.live.players[0].buttons = i >= 500 ? ButtonA : 0;
            session.Tick(i * 5ms);
        }
    }
    Devices devices;
    MovieSession session(devices);
    session.Play(path, 0);
    session.StartGame(Game);
    std::chrono::nanoseconds pressed{};
    for (int i = 0; i < 2000 && pressed == 0ns; i++)
    {
        session.Tick(i * 5ms);
        if (SeenBy(session, devices).players[0].buttons == ButtonA)
        {
            pressed = i * 5ms;
        }
    }
    Check(pressed >= 2400ms && pressed <= 2700ms, "a press without frames, at " + std::to_string(pressed / 1ms) + " ms");
}

// With the fixed clock, the game reads the same time after the same frame, however long the frames and
// the waits take.
void TestClock(uint32_t seed)
{
    const fs::path path = g_directory / "clock.nxmovie";
    std::optional<std::chrono::nanoseconds> clock;
    int changes = 0;
    const auto set_clock = [&](std::optional<std::chrono::nanoseconds> time) {
        Check(!time || !clock || *time >= *clock, "the clock never goes back");
        clock = time;
        changes++;
    };
    // The clock after each frame, for waits of so many idle steps before some of them
    const auto run = [&](MovieSession & session, uint32_t run_seed, int max_steps) {
        Random random(run_seed);
        Random waits(seed + 100);
        std::vector<std::chrono::nanoseconds> times;
        std::chrono::nanoseconds now = 7s;
        session.StartGame(Game);
        for (int frame = 0; frame < 500 && clock; frame++)
        {
            const std::chrono::nanoseconds before = *clock;
            const uint32_t steps = waits.Below(20) == 0 ? random.Below(max_steps) : 0;
            session.Tick(now += 1ms);
            for (uint32_t i = 0; i < steps; i++)
            {
                session.Tick(now += 100ms);
            }
            Check(max_steps < 20 || steps < 30 || *clock > before, "the clock goes on without frames");
            session.EndFrame(now += std::chrono::milliseconds(random.Below(99)), 1 + waits.Below(2));
            if (clock)
            {
                times.push_back(*clock);
            }
        }
        return times;
    };

    std::vector<std::chrono::nanoseconds> recorded;
    {
        Devices devices;
        MovieSession session(devices);
        session.SetClockCallback(set_clock);
        session.Record(path, MovieStart::Boot, 0, 0);
        run(session, seed, 5);
        Check(!clock && changes != 0 && !session.UsesFixedClock(), "no fixed clock unless it is asked for");
        session.Stop();
    }
    {
        Devices devices;
        MovieSession session(devices);
        session.SetClockCallback(set_clock);
        session.Record(path, MovieStart::Boot, 0, 0, true);
        Check(clock.has_value() && session.UsesFixedClock(), "the clock is set before the game starts");
        recorded = run(session, seed, 5);
        session.Stop();
        Check(!clock, "the clock is free after the recording");
    }
    Check(recorded.size() == 500 && recorded[1] > recorded[0], "times of the recording");
    // Fewer steps, more of them, and as many as a game that seems to hang
    for (const int max_steps : {1, 20})
    {
        Devices devices;
        MovieSession session(devices);
        session.SetClockCallback(set_clock);
        session.Play(path, 9000);
        const std::chrono::nanoseconds start = *clock;
        Check(session.ConsoleTime(9007) == 0, "the console starts at the time of the recording");
        session.StartGame(Game);
        for (int frame = 0; frame < 120; frame++)
        {
            session.EndFrame(1s);
        }
        Check(session.ConsoleTime(9007) == (*clock - start) / 1s, "the clock of the console follows the frames");
        session.Stop();
        Check(session.ConsoleTime(9007) == 7, "the clock of the console after a replay");

        clock.reset();
        MovieSession again(devices);
        again.SetClockCallback(set_clock);
        again.Play(path, 9000);
        std::vector<std::chrono::nanoseconds> replayed = run(again, seed + 7, max_steps);
        // The end of the replay frees the clock.
        Check(replayed.size() == recorded.size() - 1 && !clock, "length of the replay");
        Check(std::ranges::equal(replayed, std::vector(recorded.begin(), recorded.end() - 1)), "times of a replay with up to " + std::to_string(max_steps) + " idle steps");
    }
    Devices devices;
    MovieSession session(devices);
    session.SetClockCallback(set_clock);
    session.Play(path, 0);
    run(session, seed, 200);
    session.Stop();
    Check(!clock, "the clock is free after a replay that was stopped");
}

void TestRefused()
{
    const fs::path path = g_directory / "refused.nxmovie";
    {
        Devices devices;
        MovieSession session(devices);
        session.Record(path, MovieStart::Boot, 0, 0);
        session.StartGame(Game);
        session.EndFrame(1ms);
        session.EndFrame(2ms);
    }
    const auto play = [&](const GameInfo & game, bool docked = true) {
        Devices devices;
        devices.docked = docked;
        MovieSession session(devices);
        session.Play(path, 0);
        session.StartGame(game);
        session.Tick(1ms);
        const MovieSession::Status status = session.GetStatus();
        Check(status.error.empty() == (status.mode == MovieSession::Mode::Playing), "either an error or a replay");
        return status.error;
    };
    Check(play(Game).empty(), "same game");
    Check(!play({Game.program_id + 1, Game.version}).empty(), "another game");
    Check(!play({Game.program_id, Game.version + 1}).empty(), "another version");
    Check(!play(Game, false).empty(), "another console mode");

    Devices devices;
    MovieSession session(devices);
    session.StartGame(Game);
    Check(!ErrorOf([&] { session.Play(path, 0); }).empty(), "a replay after the start of the game");
    const std::string before = ReadFile(path);
    Check(!ErrorOf([&] { session.Record(path, MovieStart::Boot, 0, 0); }).empty(), "a recording after the start of the game");
    Check(ReadFile(path) == before, "a refused recording leaves the file alone");
}

// Save states: to go back in a recording replaces what came after, and to go anywhere in a replay works.
void TestStates()
{
    const fs::path path = g_directory / "states.nxmovie";
    const auto play_frames = [](MovieSession & session, Devices & devices, std::chrono::nanoseconds & now, uint64_t buttons, int count) {
        devices.live.players[0].buttons = buttons;
        for (int i = 0; i < count; i++)
        {
            session.EndFrame(now += 16ms);
        }
    };
    Mark start;
    Mark at_ten;
    Mark replaced;
    {
        Devices devices;
        MovieSession session(devices);
        std::chrono::nanoseconds now = 1s;
        session.Record(path, MovieStart::SaveState, 0, 0);
        session.StartGame(Game);
        play_frames(session, devices, now, ButtonB, 5);
        Check(session.GetStatus().frame == 0, "waits for the state");
        Check(session.GetStatus().waits_for_state, "says that it waits for the state");
        start = session.OnStateSaved(5s);
        Check(start.movie != 0 && start.position == Position{} && start.clock.now == 5s, "mark of the start");
        Check(!session.GetStatus().waits_for_state, "the recording has begun");
        play_frames(session, devices, now, ButtonA, 10);
        at_ten = session.OnStateSaved(6s);
        play_frames(session, devices, now, ButtonB, 5);
        replaced = session.OnStateSaved(7s);
        play_frames(session, devices, now, ButtonA | ButtonB, 5);
        // The clock of the game goes back too.
        now -= 160ms;
        session.OnStateLoaded(at_ten);
        Check(session.GetStatus().frame == at_ten.position.frame, "back in the recording");
        Check(SeenBy(session, devices).players[0].buttons == ButtonA, "sample of that place");
        play_frames(session, devices, now, 0, 5);
        session.Stop();
        Check(session.GetStatus().error.empty(), "recording with states: " + session.GetStatus().error);
    }
    MovieReader reader(path);
    Check(reader.End() == Position{15, 0}, "length of the new recording");
    reader.Seek({10, 0});
    Check(reader.Sample().players[0].buttons == ButtonA, "kept part");
    reader.Seek({11, 0});
    Check(reader.Sample().players[0].buttons == 0, "replaced part");
    Check(ReadFile(path).find("A+B") == std::string::npos, "nothing is left of what was replaced");

    Devices devices;
    MovieSession session(devices);
    std::chrono::nanoseconds now = 1s;
    session.Play(path, 0);
    session.StartGame(Game);
    session.EndFrame(now += 16ms);
    Check(SeenBy(session, devices) == devices.live, "a replay waits for its state");
    session.OnStateLoaded(start);
    play_frames(session, devices, now, ButtonB, 12);
    Check(SeenBy(session, devices).players[0].buttons == 0, "replay from a state");
    session.OnStateLoaded(at_ten);
    Check(SeenBy(session, devices).players[0].buttons == ButtonA, "back in the replay");
    // A jump of the clock is not time without frames.
    session.Tick(now += 10s);
    session.OnStateLoaded(at_ten);
    session.Tick(now += 10s);
    Check(session.OnStateSaved(6s).position == at_ten.position, "the clock of a state");
    play_frames(session, devices, now, ButtonB, 5);
    Check(session.GetStatus().finished, "end of the replay");

    // A state from elsewhere ends the recording, which keeps what it has.
    const fs::path other = g_directory / "other.nxmovie";
    session.Record(other, MovieStart::SaveState, 0, 0);
    const Mark other_start = session.OnStateSaved(1s);
    play_frames(session, devices, now, ButtonA, 3);
    session.OnStateLoaded(at_ten);
    const MovieSession::Status status = session.GetStatus();
    Check(status.mode == MovieSession::Mode::None && !status.error.empty(), "a state from elsewhere");
    Check(MovieReader(other).End() == Position{3, 0}, "the recording is kept");

    // So does a state of a part that was replaced since then.
    session.Play(path, 0);
    session.OnStateLoaded(start);
    session.OnStateLoaded(replaced);
    Check(session.CurrentMode() == MovieSession::Mode::None && !session.GetStatus().error.empty(), "a state of a replaced part");

    session.Play(path, 0);
    session.OnStateLoaded(other_start);
    Check(session.CurrentMode() == MovieSession::Mode::None && !session.GetStatus().error.empty(), "a replay with the state of another recording");
}

// A recording from a state can have the fixed clock too. It goes on from the time of the state.
// The controllers are read before the game starts, and the game can end before the last idle steps of the movie.
void TestStartAndEnd()
{
    const fs::path path = g_directory / "start_and_end.nxmovie";
    const auto run = [&](const std::string & lines, int idle_steps) {
        {
            MovieWriter writer(path);
            writer.Begin({.id = 1, .start = MovieStart::Boot, .program_id = Game.program_id, .version = Game.version, .docked = true});
        }
        std::ofstream(path, std::ios::binary | std::ios::app) << lines;
        Devices devices;
        MovieSession session(devices);
        session.Play(path, 0);
        std::chrono::nanoseconds now = 1s;
        for (int i = 0; i < 20; i++)
        {
            session.Tick(now += 10ms);
        }
        Check(session.CurrentMode() == MovieSession::Mode::Playing && session.GetStatus().frame == 0, "waits for the game: " + session.GetStatus().error);
        session.StartGame(Game);
        session.Tick(now += 10ms);
        Check(!session.GetStatus().can_end, "the game may not end at the start");
        session.EndFrame(now += 16ms);
        session.EndFrame(now += 16ms);
        for (int i = 0; i < idle_steps; i++)
        {
            session.Tick(now += 1s);
        }
        return session.GetStatus();
    };
    const std::string press = "1 p1 buttons=B\n2 p1 buttons=none\n2.3 p1 buttons=A\n2.5 p1 buttons=none\n2.9 end\n";
    Check(!run(press, 2).can_end, "a button is still to be pressed");
    Check(run(press, 4).can_end, "only a release is left");
    Check(!run(press, 4).finished && run(press, 9).finished && run(press, 9).can_end, "the whole movie");
    Check(!run("2.3 touch1 at=1,1\n2.9 end\n", 1).can_end, "a touch is still to come");
    Check(run("2.3 p1 left=5,5\n2.9 end\n", 1).can_end, "a stick that moves");
}

void TestStateClock()
{
    const fs::path path = g_directory / "state-clock.nxmovie";
    std::optional<std::chrono::nanoseconds> clock;
    Mark start;
    std::chrono::nanoseconds recorded{};
    {
        Devices devices;
        MovieSession session(devices);
        session.SetClockCallback([&](std::optional<std::chrono::nanoseconds> time) { clock = time; });
        session.StartGame(Game);
        session.Record(path, MovieStart::SaveState, 7, 0, true);
        Check(!clock, "the clock of the host until the state");
        start = session.OnStateSaved(90s);
        Check(clock == 90s && start.clock.now == 90s, "clock of the state");
        Check(session.RandomSeed() == 7u, "seed of a recording from a state");
        Check(session.ConsoleTime(1234) == 1234, "the console keeps its date");
        for (int i = 1; i <= 10; i++)
        {
            session.EndFrame(i * 5ms);
        }
        recorded = *clock;
        Check(recorded > 90s + 160ms && recorded < 90s + 170ms, "ten frames");
        session.Stop();
        Check(!clock, "the clock of the host again");
    }
    Devices devices;
    MovieSession session(devices);
    session.SetClockCallback([&](std::optional<std::chrono::nanoseconds> time) { clock = time; });
    session.StartGame(Game);
    session.Play(path, 0);
    session.OnStateLoaded(start);
    Check(clock == 90s && session.UsesFixedClock(), "clock of the replay");
    std::optional<std::chrono::nanoseconds> last;
    for (int i = 1; i <= 9; i++)
    {
        session.EndFrame(i * 40ms);
        last = clock;
    }
    session.EndFrame(400ms);
    Check(last && *last < recorded && *last > 90s + 140ms, "the replay has the clock of the recording");
}

// The player can change the mode of the console during the game. A replay that is refused then leaves the game alone.
void TestConsoleMode()
{
    const fs::path path = g_directory / "mode.nxmovie";
    Devices devices;
    MovieSession session(devices);
    session.StartGame(Game);
    devices.docked = false;
    session.Record(path, MovieStart::SaveState, 0, 0);
    const StateMovie movie = session.MovieOfState();
    const Mark start = session.OnStateSaved(1s);
    session.EndFrame(1ms);
    session.EndFrame(2ms);
    const StateMovie later = session.MovieOfState();
    const Mark second = session.OnStateSaved(2s);
    session.Stop();
    Check(movie.movie != 0 && movie.movie == start.movie && movie.is_start, "the movie of the first state");
    Check(later.movie == movie.movie && !later.is_start, "the movie of a later state");
    Check(session.MovieOfState() == StateMovie{}, "no movie after the recording");
    Check(!MovieReader(path).Header().docked, "the mode of the console when the recording began");

    devices.docked = true;
    Check(!ErrorOf([&] { session.Play(path, 0); }).empty(), "another console mode, before the state is loaded");
    devices.docked = false;
    Check(ErrorOf([&] { session.Play(path, 0); }).empty(), "the mode was changed in the running game");
    Check(session.MovieOfState() == StateMovie{} && !session.AcceptsState({}) && !session.AcceptsState({movie.movie + 1, true}), "a replay begins with its own state");
    Check(!session.AcceptsState(later), "not with a later one of the recording");
    Check(session.AcceptsState(movie), "the state of the recording");
    session.OnStateLoaded(start);
    Check(session.MovieOfState() == movie && session.AcceptsState({}), "later any state can be loaded");
    session.Stop();

    Check(ErrorOf([&] { session.Play(path, 0); }).empty(), "once more");
    session.OnStateLoaded(second);
    Check(session.CurrentMode() == MovieSession::Mode::None && !session.GetStatus().error.empty(), "a replay that got a later state");

    MovieSession other(devices);
    other.StartGame({Game.program_id + 1, Game.version});
    Check(!ErrorOf([&] { other.Play(path, 0); }).empty(), "another game, before the state is loaded");
}

// The player has the same controllers after a replay as before it, however it ends.
void TestControllersComeBack()
{
    const fs::path path = g_directory / "controllers.nxmovie";
    Mark start;
    {
        Devices devices;
        MovieSession session(devices);
        session.StartGame(Game);
        for (int i = 0; i < 2; i++)
        {
            devices.live.players[i].connected = true;
            devices.live.players[i].type = ControllerType::ProController;
        }
        session.Record(path, MovieStart::SaveState, 0, 0);
        start = session.OnStateSaved(1s);
        for (int i = 1; i <= 5; i++)
        {
            session.EndFrame(i * 16ms);
        }
        session.Stop();
        session.Tick(1s);
        Check(devices.connections == 0, "a recording changes no controller");
    }
    Devices devices;
    devices.live.players[0].connected = true;
    devices.live.players[0].type = ControllerType::Handheld;
    const InputSample player = devices.live;
    MovieSession session(devices);
    session.StartGame(Game);
    std::chrono::nanoseconds now = 1s;
    const auto play = [&](int frames) {
        session.Play(path, 0);
        session.OnStateLoaded(start);
        session.Tick(now += 1ms);
        Check(devices.live.players[1].connected && devices.live.players[0].type == ControllerType::ProController, "the controllers of the recording");
        for (int i = 0; i < frames; i++)
        {
            session.EndFrame(now += 16ms);
        }
    };
    play(5);
    Check(session.GetStatus().finished, "the replay is over");
    session.Tick(now += 1ms);
    Check(devices.live == player, "the controllers of the player after a replay");
    play(2);
    session.Stop();
    session.Tick(now += 1ms);
    Check(devices.live == player, "the controllers of the player after a replay that was stopped");
    const int connections = devices.connections;
    session.Tick(now += 1ms);
    Check(devices.connections == connections, "once");
    play(2);
    session.Stop();
    play(5);
    session.Tick(now += 1ms);
    Check(devices.live == player, "the controllers of the player after two replays without a pause");
    play(2);
    const int before = devices.connections;
    session.OnStateLoaded({});
    Check(devices.connections == before, "not while a state is loaded");
    session.Tick(now += 1ms);
    Check(devices.live == player, "the controllers of the player after a state from elsewhere");
}

// A state that is saved on a loading screen, where the fixed clock is past the last frame
void TestStateClockBetweenFrames()
{
    const fs::path path = g_directory / "idle-clock.nxmovie";
    std::optional<std::chrono::nanoseconds> clock;
    Devices devices;
    MovieSession session(devices);
    session.SetClockCallback([&](std::optional<std::chrono::nanoseconds> time) { clock = time; });
    session.StartGame(Game);
    session.Record(path, MovieStart::SaveState, 7, 0, true);
    session.OnStateSaved(90s);
    std::chrono::nanoseconds now = 1s;
    session.EndFrame(now);
    for (int i = 0; i < 100; i++)
    {
        session.Tick(now += 10ms);
    }
    Check(clock && *clock > 90s + 900ms, "the clock goes on without frames");
    const std::chrono::nanoseconds saved = clock.value_or(0ns);
    const Mark mark = session.OnStateSaved(0ns);
    session.EndFrame(now += 10ms);
    session.EndFrame(now += 10ms);
    const std::optional<std::chrono::nanoseconds> later = clock;
    session.OnStateLoaded(mark);
    Check(clock == saved, "the game reads the time that it had read before the state was saved");
    session.EndFrame(now += 10ms);
    session.EndFrame(now += 10ms);
    Check(clock == later, "the same time after the same frames");
}

// The interface ends a movie while the game shows its frames on other threads.
void TestStopWhilePlaying()
{
    const fs::path path = g_directory / "stop.nxmovie";
    Devices devices;
    MovieSession session(devices);
    session.StartGame(Game);
    std::atomic<bool> stop{false};
    std::thread frames([&] {
        for (std::chrono::nanoseconds now{}; !stop; now += 16ms)
        {
            session.EndFrame(now);
        }
    });
    std::thread ticks([&] {
        for (std::chrono::nanoseconds now{}; !stop; now += 16ms)
        {
            session.Tick(now);
        }
    });
    for (int i = 0; i < 200; i++)
    {
        session.Record(path, MovieStart::SaveState, 0, 0);
        session.OnStateSaved(1s);
        std::this_thread::sleep_for(100us);
        session.Stop();
    }
    stop = true;
    frames.join();
    ticks.join();
    Check(session.GetStatus().error.empty(), "stopped while the game runs: " + session.GetStatus().error);
}

// The console of a replay starts with the random numbers of the recording.
void TestRandom(uint32_t seed)
{
    using Common::RandomUse;
    const auto draw = [](RandomUse use, int count) {
        std::vector<uint64_t> values(count);
        std::ranges::generate(values, [use] { return Common::RandomU64(use); });
        return values;
    };
    Common::RandomEngines & engines = Common::RandomEngines::Instance();

    engines.Seed(seed);
    const std::vector<uint64_t> layout = draw(RandomUse::MemoryLayout, 8);
    const std::vector<uint64_t> general = draw(RandomUse::General, 8);
    Check(layout != general, "each use has its own numbers");

    engines.Seed(seed);
    draw(RandomUse::ThreadContext, 5);
    Check(draw(RandomUse::General, 8) == general, "the numbers of a seed");
    Check(draw(RandomUse::MemoryLayout, 8) == layout, "another use does not change them");

    engines.Seed(seed + 1);
    Check(draw(RandomUse::MemoryLayout, 8) != layout, "the numbers of another seed");

    engines.Seed(std::nullopt);
    const std::vector<uint64_t> unseeded = draw(RandomUse::MemoryLayout, 8);
    engines.Seed(std::nullopt);
    Check(unseeded != layout && draw(RandomUse::MemoryLayout, 8) != unseeded, "new numbers without a seed");
}

} // namespace

int main(int argc, char ** argv)
{
    const uint32_t seed = argc > 1 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 1;
    g_directory = fs::temp_directory_path() / ("nxemu-input-movie-" + std::to_string(std::random_device{}()));
    fs::create_directories(g_directory);
    try
    {
        TestText(seed);
        TestFile();
        TestReplay(seed);
        TestShortPress();
        TestIdle();
        TestClock(seed);
        TestRefused();
        TestStates();
        TestStartAndEnd();
    TestStateClock();
        TestStateClockBetweenFrames();
        TestConsoleMode();
        TestControllersComeBack();
        TestStopWhilePlaying();
        TestRandom(seed);
    }
    catch (const std::exception & error)
    {
        Check(false, std::string("exception: ") + error.what());
    }
    std::error_code ignored;
    fs::remove_all(g_directory, ignored);
    std::printf("%s (seed %u)\n", g_failures == 0 ? "OK" : "FAILED", seed);
    return g_failures == 0 ? 0 : 1;
}
