// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "hid_core/movie/movie_text.h"

namespace Core::HID::Movie
{

enum class MovieStart
{
    Boot,      // frame 0 is the first one of the game
    SaveState, // frame 0 is the first one after a save state
};

struct MovieHeader
{
    uint64_t id = 0; // tells the movies apart, for the save states made in them
    MovieStart start = MovieStart::Boot;
    uint64_t program_id = 0;
    uint32_t version = 0; // of the game
    uint32_t random_seed = 0;
    int64_t time = 0; // of the console when the game started, in seconds since 1970
    bool docked = false;
    bool fixed_clock = false; // the game reads a time that follows its frames (MovieClock)

    bool operator==(const MovieHeader &) const = default;
};

// Reads and checks a whole movie, then plays it line by line.
class MovieReader
{
public:
    // Throws MovieError when the file is not a movie or has a mistake, with the number of the line.
    explicit MovieReader(const std::filesystem::path & path);

    MovieReader(const MovieReader &) = delete;
    MovieReader & operator=(const MovieReader &) = delete;

    const MovieHeader & Header() const { return m_header; }
    Position End() const { return m_end; }
    const InputSample & Sample() const { return m_sample; }

    // Brings the sample to a later position. Returns false when the movie is over there.
    bool Advance(Position position);
    // Brings the sample to any position.
    void Seek(Position position);
    // The sample at a later position, without going there
    InputSample Peek(Position position) const;
    // Whether a later line presses something that is not pressed now. Sticks and motion do not count: they move all the time.
    bool PressesMore() const;
    // Where the file has the first line after the position of the sample
    std::size_t NextOffset() const;
    // Of the lines up to the position of the sample
    uint64_t Checksum() const;

private:
    struct Line
    {
        Position position;
        std::size_t offset;
        std::string_view changes;
    };

    void Parse();
    void ParseHeader(std::string_view line, bool first);

    std::string m_text;
    MovieHeader m_header;
    std::vector<Line> m_lines;
    std::size_t m_next = 0;
    std::size_t m_end_offset = 0;
    Position m_end;
    InputSample m_sample;
};

// Writes a movie as it is made, so that a crash only loses its last second.
class MovieWriter
{
public:
    // Throws MovieError when the file cannot be written. It is only replaced by Begin.
    explicit MovieWriter(std::filesystem::path path);

    MovieWriter(const MovieWriter &) = delete;
    MovieWriter & operator=(const MovieWriter &) = delete;

    void Begin(const MovieHeader & header);
    void Add(Position position, const InputSample & sample);
    void Flush();
    // Of what was added so far
    uint64_t Checksum();
    // Removes everything after the position, to go on from there. Returns false, and changes nothing,
    // when the lines up to there are not the ones of the checksum.
    bool Rewind(Position position, uint64_t checksum);
    void Finish(Position end);

    const InputSample & Sample() const { return m_sample; }

private:
    void Open(std::ios::openmode mode);
    void Check() const;

    const std::filesystem::path m_path;
    std::ofstream m_file;
    std::string m_text; // not in the file yet
    uint64_t m_checksum = 0; // of what is in the file
    InputSample m_sample;
};

} // namespace Core::HID::Movie
