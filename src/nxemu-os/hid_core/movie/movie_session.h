// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "hid_core/movie/movie_clock.h"
#include "hid_core/movie/movie_file.h"

namespace Core::HID::Movie
{

// The game that runs
struct GameInfo
{
    uint64_t program_id = 0;
    uint32_t version = 0;
};

// What the session needs from the emulated controllers
class InputDevices
{
public:
    // What the player does now
    virtual void Read(InputSample & sample) const = 0;
    // Connects, changes and disconnects controllers.
    virtual void Connect(const InputSample & from, const InputSample & to) = 0;
    // The mode of the console now: the player can change it during the game.
    virtual bool IsDocked() const = 0;

protected:
    ~InputDevices() = default;
};

// A place in a movie that a save state keeps
struct Mark
{
    uint64_t movie = 0; // 0 is no movie
    Position position;
    uint64_t checksum = 0;   // of the recording up to there
    MovieClock::State clock; // that the game reads
};

// What the header of a save state says about the movie that it was made in
struct StateMovie
{
    uint64_t movie = 0;    // 0 is no movie
    bool is_start = false; // the movie begins there

    bool operator==(const StateMovie &) const = default;
};

// Records what the player does, or plays it back.
//
// While a movie runs, the game sees one sample from the end of a frame to the end of the next one, in
// both cases. So a game that reads its input once a frame gets the same values again in the same
// frame, at any speed of the emulator.
class MovieSession
{
public:
    enum class Mode
    {
        None,
        Recording,
        Playing,
    };

    struct Status
    {
        Mode mode = Mode::None;
        bool finished = false; // the last movie was played to its end
        bool can_end = false;  // the same, or it shows its last frame and has nothing more to press: the game may end now
        bool waits_for_state = false;
        uint64_t frame = 0;
        uint64_t frame_count = 0; // of the movie that is played
        std::string error;        // why the last movie stopped before its end
    };

    explicit MovieSession(InputDevices & devices);
    ~MovieSession();

    MovieSession(const MovieSession &) = delete;
    MovieSession & operator=(const MovieSession &) = delete;

    // A movie that starts with the game has to be asked for before StartGame. One that starts with a
    // save state waits until its state is saved or loaded. They throw MovieError.
    void Record(const std::filesystem::path & path, MovieStart start, uint32_t random_seed, int64_t time, bool fixed_clock = false);
    void Play(const std::filesystem::path & path, int64_t time);
    void Stop();
    Status GetStatus() const;

    void StartGame(const GameInfo & game);
    // For the random numbers from the start of the movie on, when there is one
    std::optional<uint32_t> RandomSeed() const;
    // The clock of the console, in seconds since 1970, from what it would be without a movie
    int64_t ConsoleTime(int64_t time) const;
    // The game has to read the time that the callback gets.
    bool UsesFixedClock() const;

    // The function gets the time that the game has to read, or nothing when it is the one of the host.
    // To be set before the first movie.
    void SetClockCallback(std::function<void(std::optional<std::chrono::nanoseconds>)> callback) { m_clock_callback = std::move(callback); }

    // The game has shown a frame, for a number of refreshes of the display. Returns true when there is
    // a new sample for the next one.
    bool EndFrame(std::chrono::nanoseconds now, uint32_t refreshes = 1);
    // Called more often than there are frames.
    void Tick(std::chrono::nanoseconds now);

    // For save states, while the game is at rest. To load a state that was made in the movie which is
    // recorded goes back to that place, and what was recorded after it is replaced. The clock is what
    // the game reads. Throws MovieError when a recording cannot begin with the state.
    Mark OnStateSaved(std::chrono::nanoseconds clock);
    void OnStateLoaded(const Mark & mark);
    // Of the state that is about to be saved
    StateMovie MovieOfState() const;
    // To ask before the state replaces the game. A replay can only begin with the state that its recording
    // began with, not with one that was made later in it.
    bool AcceptsState(const StateMovie & state) const;

    Mode CurrentMode() const { return m_mode.load(std::memory_order_acquire); }

    // Gives the sample that the game has to see to the function. Returns false without a movie.
    template <typename Function>
    bool WithSample(Function && function) const
    {
        if (!m_has_sample.load(std::memory_order_acquire))
        {
            return false;
        }
        std::scoped_lock lock{m_sample_mutex};
        function(m_sample);
        return true;
    }

private:
    void Prepare(Mode mode, const MovieHeader & header);
    void Begin();
    void BeginAtState(const MovieClock::State & clock);
    void CheckGame(const MovieHeader & header) const;
    void SetClock(const MovieClock::State & clock);
    void LeaveMovie();
    void Step(Position position, std::chrono::nanoseconds now, uint32_t refreshes);
    void UpdateClock(uint32_t idle_steps, uint32_t refreshes);
    void Finish(bool played_to_end);
    void Fail(const std::string & error);
    void Close();
    void Publish(const InputSample & sample);
    void ConnectDevices();

    InputDevices & m_devices;

    mutable std::mutex m_mutex; // for everything but the sample
    std::atomic<Mode> m_mode{Mode::None};
    std::unique_ptr<MovieReader> m_reader;
    std::unique_ptr<MovieWriter> m_writer;
    MovieHeader m_header;
    std::optional<GameInfo> m_game;
    bool m_begun = false;
    Position m_position;
    std::optional<std::chrono::nanoseconds> m_last_step; // none when the clock of the game was changed
    std::chrono::nanoseconds m_last_flush{};
    // Buttons pressed since the last sample, so that a press shorter than a frame is not lost
    std::array<uint64_t, INPUT_MAX_PLAYERS> m_pressed{};
    InputSample m_live;
    // The controllers as they are connected, and whether the sample has others
    InputSample m_connected;
    bool m_must_connect = false;
    // Those of the player before the replay, which get them back at the next tick after it
    InputSample m_before_replay;
    std::atomic<bool> m_must_restore{false};
    int64_t m_time_offset = 0;
    MovieClock m_clock;
    std::function<void(std::optional<std::chrono::nanoseconds>)> m_clock_callback;
    bool m_finished = false;
    std::string m_error;

    // A lock of its own: connecting a controller, under the other one, waits for services that read the sample.
    mutable std::mutex m_sample_mutex;
    std::atomic<bool> m_has_sample{};
    InputSample m_sample;
};

} // namespace Core::HID::Movie
