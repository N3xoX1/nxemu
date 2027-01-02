// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hid_core/movie/movie_session.h"

#include <algorithm>
#include <random>
#include <utility>

namespace Core::HID::Movie
{
namespace
{
constexpr std::chrono::seconds FlushPeriod{1};
// What the fixed clock shows when the game starts. A console has been on for a while by then.
constexpr std::chrono::nanoseconds ClockStart = std::chrono::seconds{10};

uint64_t NewMovieId()
{
    std::random_device random;
    uint64_t id = 0;
    while (id == 0)
    {
        id = (static_cast<uint64_t>(random()) << 32) | random();
    }
    return id;
}

bool SameConnections(const InputSample & a, const InputSample & b)
{
    return std::ranges::equal(a.players, b.players, [](const PlayerSample & x, const PlayerSample & y) {
        return x.connected == y.connected && x.type == y.type;
    });
}
} // namespace

MovieSession::MovieSession(InputDevices & devices) :
    m_devices(devices)
{
}

MovieSession::~MovieSession()
{
    Stop();
}

void MovieSession::Record(const std::filesystem::path & path, MovieStart start, uint32_t random_seed, int64_t time, bool fixed_clock)
{
    std::scoped_lock lock{m_mutex};
    if (start == MovieStart::Boot && m_game)
    {
        throw MovieError("The game has already started");
    }
    Finish(false);
    m_writer = std::make_unique<MovieWriter>(path);
    MovieHeader header;
    header.id = NewMovieId();
    header.start = start;
    header.random_seed = random_seed;
    header.time = time;
    header.fixed_clock = fixed_clock;
    m_time_offset = 0;
    Prepare(Mode::Recording, header);
}

void MovieSession::Play(const std::filesystem::path & path, int64_t time)
{
    std::unique_ptr<MovieReader> reader = std::make_unique<MovieReader>(path);
    std::scoped_lock lock{m_mutex};
    const MovieHeader & header = reader->Header();
    if (header.start == MovieStart::Boot)
    {
        if (m_game)
        {
            throw MovieError("The game has already started");
        }
        m_time_offset = header.time - time;
    }
    else if (m_game)
    {
        CheckGame(header); // now, while the game goes on if the replay is refused
    }
    Finish(false);
    m_reader = std::move(reader);
    Prepare(Mode::Playing, m_reader->Header());
}

void MovieSession::Prepare(Mode mode, const MovieHeader & header)
{
    m_header = header;
    m_begun = false;
    m_position = {};
    m_last_step.reset();
    m_last_flush = {};
    m_pressed = {};
    m_must_connect = false;
    m_finished = false;
    m_error.clear();
    if (m_header.start == MovieStart::Boot)
    {
        SetClock(MovieClock::At(ClockStart));
    }
    m_mode.store(mode, std::memory_order_release);
}

void MovieSession::Stop()
{
    std::scoped_lock lock{m_mutex};
    Finish(false);
}

void MovieSession::Finish(bool played_to_end)
{
    m_finished = played_to_end;
    if (CurrentMode() == Mode::Recording && m_begun)
    {
        try
        {
            m_writer->Finish(m_position);
        }
        catch (const MovieError & error)
        {
            m_error = error.what();
        }
    }
    Close();
}

void MovieSession::Fail(const std::string & error)
{
    m_error = error;
    Close();
}

void MovieSession::Close()
{
    m_mode.store(Mode::None, std::memory_order_release);
    m_has_sample.store(false, std::memory_order_release);
    if (m_clock_callback)
    {
        m_clock_callback(std::nullopt);
    }
    if (m_reader && m_begun && !SameConnections(m_connected, m_before_replay))
    {
        // Not here: the services that it waits for can be stopped, for a save state.
        m_must_restore.store(true, std::memory_order_release);
    }
    m_reader.reset();
    m_writer.reset();
}

MovieSession::Status MovieSession::GetStatus() const
{
    std::scoped_lock lock{m_mutex};
    return {
        .mode = CurrentMode(),
        .finished = m_finished,
        .can_end = m_finished || (m_reader && m_begun && m_position.frame >= m_reader->End().frame && !m_reader->PressesMore()),
        .waits_for_state = CurrentMode() != Mode::None && !m_begun && m_header.start == MovieStart::SaveState,
        .frame = m_position.frame,
        .frame_count = m_reader ? m_reader->End().frame : 0,
        .error = m_error,
    };
}

void MovieSession::StartGame(const GameInfo & game)
{
    std::scoped_lock lock{m_mutex};
    m_game = game;
}

std::optional<uint32_t> MovieSession::RandomSeed() const
{
    std::scoped_lock lock{m_mutex};
    if (CurrentMode() == Mode::None)
    {
        return std::nullopt;
    }
    return m_header.random_seed;
}

bool MovieSession::UsesFixedClock() const
{
    std::scoped_lock lock{m_mutex};
    return CurrentMode() != Mode::None && m_header.fixed_clock;
}

int64_t MovieSession::ConsoleTime(int64_t time) const
{
    std::scoped_lock lock{m_mutex};
    if (CurrentMode() != Mode::None && m_header.fixed_clock && m_header.start == MovieStart::Boot)
    {
        // It is read a while after the start of the movie, which is not the same each time.
        return m_header.time + std::chrono::duration_cast<std::chrono::seconds>(m_clock.Now() - ClockStart).count();
    }
    return time + m_time_offset;
}

void MovieSession::CheckGame(const MovieHeader & header) const
{
    if (header.program_id != m_game->program_id)
    {
        throw MovieError("It is a recording of another game");
    }
    if (header.version != m_game->version)
    {
        throw MovieError("It is a recording of another version of the game");
    }
    if (header.docked != m_devices.IsDocked())
    {
        throw MovieError(header.docked ? "The recording was made in docked mode. Change the console mode to replay it" : "The recording was made in handheld mode. Change the console mode to replay it");
    }
}

void MovieSession::Begin()
{
    if (!m_game)
    {
        throw MovieError("No game is running");
    }
    m_devices.Read(m_live);
    m_connected = m_live;
    if (m_reader)
    {
        CheckGame(m_header);
        if (!m_must_restore.exchange(false, std::memory_order_acq_rel))
        {
            m_before_replay = m_live;
        }
        m_reader->Seek(m_position);
        Publish(m_reader->Sample());
    }
    else
    {
        m_header.program_id = m_game->program_id;
        m_header.version = m_game->version;
        m_header.docked = m_devices.IsDocked();
        m_writer->Begin(m_header);
        m_writer->Add(m_position, m_live);
        Publish(m_live);
    }
    m_begun = true;
}

bool MovieSession::EndFrame(std::chrono::nanoseconds now, uint32_t refreshes)
{
    if (CurrentMode() == Mode::None)
    {
        return false;
    }
    std::scoped_lock lock{m_mutex};
    // It can have ended since the first look, which is there to cost nothing without a movie.
    if (CurrentMode() == Mode::None || (!m_begun && m_header.start != MovieStart::Boot))
    {
        return false;
    }
    try
    {
        if (!m_begun)
        {
            Begin();
        }
        Step({m_position.frame + 1, 0}, now, refreshes);
        return CurrentMode() != Mode::None;
    }
    catch (const MovieError & error)
    {
        Fail(error.what());
        return false;
    }
}

void MovieSession::Tick(std::chrono::nanoseconds now)
{
    if (CurrentMode() == Mode::None && !m_must_restore.load(std::memory_order_acquire))
    {
        return;
    }
    std::scoped_lock lock{m_mutex};
    if (!m_reader && m_must_restore.exchange(false, std::memory_order_acq_rel))
    {
        m_devices.Connect(m_connected, m_before_replay);
        m_connected = m_before_replay;
    }
    // The controllers are already read while the game is prepared. The movie begins with the game.
    if (CurrentMode() == Mode::None || (!m_begun && (m_header.start != MovieStart::Boot || !m_game)))
    {
        return;
    }
    try
    {
        if (!m_begun)
        {
            Begin();
        }
        if (!m_last_step || now < *m_last_step)
        {
            m_last_step = now;
            m_last_flush = now;
        }
        if (now - *m_last_step >= IdleStep)
        {
            Step({m_position.frame, m_position.idle + 1}, now, 0);
        }
        if (m_writer)
        {
            m_devices.Read(m_live);
            for (std::size_t i = 0; i < m_pressed.size(); i++)
            {
                m_pressed[i] |= m_live.players[i].buttons & ~StickDirections;
            }
            if (now - m_last_flush >= FlushPeriod)
            {
                m_last_flush = now;
                m_writer->Flush();
            }
        }
        ConnectDevices();
    }
    catch (const MovieError & error)
    {
        Fail(error.what());
    }
}

void MovieSession::Step(Position position, std::chrono::nanoseconds now, uint32_t refreshes)
{
    const uint32_t idle_steps = m_position.idle; // before this frame
    m_position = position;
    m_last_step = now;
    if (m_reader)
    {
        const bool goes_on = m_reader->Advance(position);
        UpdateClock(m_reader->Sample().idle_steps, refreshes);
        Publish(m_reader->Sample());
        ConnectDevices();
        if (!goes_on)
        {
            Finish(true);
        }
        return;
    }
    m_devices.Read(m_live);
    for (std::size_t i = 0; i < m_pressed.size(); i++)
    {
        m_live.players[i].buttons |= m_pressed[i];
    }
    m_pressed = {};
    if (m_header.fixed_clock)
    {
        m_live.idle_steps = position.idle == 0 ? idle_steps : m_writer->Sample().idle_steps;
        UpdateClock(idle_steps, refreshes);
    }
    m_writer->Add(position, m_live);
    Publish(m_live);
}

// Before the new sample is there: with it the game may go on.
void MovieSession::UpdateClock(uint32_t idle_steps, uint32_t refreshes)
{
    if (!m_header.fixed_clock)
    {
        return;
    }
    if (m_position.idle == 0)
    {
        m_clock.EndFrame(refreshes, idle_steps);
    }
    else if (m_reader)
    {
        m_clock.Idle(m_position.idle, m_reader->Peek({m_position.frame + 1, 0}).idle_steps);
    }
    else
    {
        m_clock.Idle(m_position.idle);
    }
    if (m_clock_callback)
    {
        m_clock_callback(m_clock.Now());
    }
}

void MovieSession::Publish(const InputSample & sample)
{
    m_must_connect = m_reader && !SameConnections(m_connected, sample);
    {
        std::scoped_lock lock{m_sample_mutex};
        m_sample = sample;
    }
    m_has_sample.store(true, std::memory_order_release);
}

void MovieSession::ConnectDevices()
{
    if (!m_must_connect || !m_reader)
    {
        return;
    }
    m_must_connect = false;
    m_devices.Connect(m_connected, m_reader->Sample());
    m_connected = m_reader->Sample();
}

void MovieSession::BeginAtState(const MovieClock::State & clock)
{
    Begin();
    SetClock(clock);
}

Mark MovieSession::OnStateSaved(std::chrono::nanoseconds clock)
{
    std::scoped_lock lock{m_mutex};
    const Mark no_movie{.clock = MovieClock::At(clock)};
    if (CurrentMode() == Mode::None)
    {
        return no_movie;
    }
    const bool begun = m_begun;
    try
    {
        if (!begun)
        {
            if (m_header.start != MovieStart::SaveState || m_reader)
            {
                return no_movie;
            }
            BeginAtState(no_movie.clock);
        }
        return {m_header.id, m_position, m_reader ? m_reader->Checksum() : m_writer->Checksum(), m_header.fixed_clock ? m_clock.Get() : no_movie.clock};
    }
    catch (const MovieError & error)
    {
        Fail(error.what());
        if (!begun)
        {
            // The state would say that the movie begins with it.
            throw;
        }
        return no_movie;
    }
}

StateMovie MovieSession::MovieOfState() const
{
    std::scoped_lock lock{m_mutex};
    const bool in_movie = m_begun || (m_writer && m_header.start == MovieStart::SaveState);
    if (CurrentMode() == Mode::None || !in_movie)
    {
        return {};
    }
    return {.movie = m_header.id, .is_start = m_position == Position{}};
}

bool MovieSession::AcceptsState(const StateMovie & state) const
{
    std::scoped_lock lock{m_mutex};
    return !m_reader || m_begun || m_header.start != MovieStart::SaveState || state == StateMovie{.movie = m_header.id, .is_start = true};
}

void MovieSession::OnStateLoaded(const Mark & mark)
{
    std::scoped_lock lock{m_mutex};
    if (CurrentMode() == Mode::None)
    {
        return;
    }
    m_last_step.reset();
    m_pressed = {};
    try
    {
        if (mark.movie != m_header.id)
        {
            LeaveMovie();
            return;
        }
        if (!m_begun)
        {
            if (m_header.start == MovieStart::SaveState)
            {
                // The checksum may differ: the inputs can be edited before the replay.
                if (mark.position != Position{})
                {
                    LeaveMovie();
                    return;
                }
                BeginAtState(mark.clock);
            }
            return;
        }
        if (m_reader)
        {
            const Position before = m_position;
            m_reader->Seek(mark.position);
            if (m_reader->Checksum() != mark.checksum)
            {
                m_reader->Seek(before);
                LeaveMovie();
                return;
            }
            Publish(m_reader->Sample());
        }
        else
        {
            if (!m_writer->Rewind(mark.position, mark.checksum))
            {
                LeaveMovie();
                return;
            }
            Publish(m_writer->Sample());
        }
        m_position = mark.position;
        SetClock(mark.clock);
    }
    catch (const MovieError & error)
    {
        Fail(error.what());
    }
}

// The game is now at a place that the movie does not know. What was recorded so far is kept.
void MovieSession::LeaveMovie()
{
    const bool waited = !m_begun;
    Finish(false);
    m_error = waited ? "The save state is not the one of the recording" : "A state from outside the recording was loaded";
}

void MovieSession::SetClock(const MovieClock::State & clock)
{
    m_clock.Set(clock);
    if (m_header.fixed_clock && m_clock_callback)
    {
        m_clock_callback(m_clock.Now());
    }
}

} // namespace Core::HID::Movie
