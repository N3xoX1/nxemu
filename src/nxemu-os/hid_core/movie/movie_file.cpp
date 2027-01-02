// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hid_core/movie/movie_file.h"

#include <algorithm>
#include <charconv>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <system_error>
#include <utility>

namespace Core::HID::Movie
{
namespace
{
constexpr std::string_view Magic = "nxmovie";
constexpr uint32_t Version = 1;
constexpr std::string_view EndMark = "end";
constexpr std::size_t FlushSize = 256 * 1024;

template <typename T>
bool ReadNumber(std::string_view text, T & value, int base = 10)
{
    const std::from_chars_result result = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
}

// FNV-1a
constexpr uint64_t EmptyChecksum = 0xCBF29CE484222325;

uint64_t AddToChecksum(uint64_t checksum, std::string_view text)
{
    for (const char c : text)
    {
        checksum = (checksum ^ static_cast<unsigned char>(c)) * 0x100000001B3;
    }
    return checksum;
}

std::string FormatHeader(const MovieHeader & header)
{
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << Magic << ' ' << Version << '\n'
         << std::hex << std::setfill('0')
         << "id " << std::setw(16) << header.id << '\n'
         << "start " << (header.start == MovieStart::Boot ? "boot" : "state") << '\n'
         << "program " << std::setw(16) << header.program_id << '\n'
         << std::dec
         << "version " << header.version << '\n'
         << "seed " << header.random_seed << '\n'
         << "time " << header.time << '\n'
         << "docked " << (header.docked ? "yes" : "no") << '\n'
         << "clock " << (header.fixed_clock ? "fixed" : "host") << '\n'
         << '\n';
    return text.str();
}
} // namespace

MovieReader::MovieReader(const std::filesystem::path & path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        throw MovieError("The file cannot be opened");
    }
    m_text.assign(std::istreambuf_iterator<char>(file), {});
    if (file.bad())
    {
        throw MovieError("The file cannot be read");
    }
    Parse();
}

void MovieReader::Parse()
{
    bool in_header = true;
    bool has_end = false;
    std::size_t number = 0;
    std::size_t offset = 0;
    while (offset < m_text.size() && !has_end)
    {
        const std::size_t start = offset;
        const std::size_t end = m_text.find('\n', start);
        const bool is_cut = end == std::string::npos;
        std::string_view line = std::string_view(m_text).substr(start, is_cut ? std::string::npos : end - start);
        offset = is_cut ? m_text.size() : end + 1;
        number++;
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
        // The last line of a recording that was cut may be incomplete.
        if (is_cut && !line.ends_with(EndMark))
        {
            break;
        }
        try
        {
            if (in_header)
            {
                in_header = !line.empty();
                ParseHeader(line, number == 1);
                m_end_offset = offset;
                continue;
            }
            if (line.empty() || line.starts_with('#'))
            {
                continue;
            }
            const Position position = ReadPosition(line);
            if (position < m_end)
            {
                throw MovieError("it is before the line above it");
            }
            m_end = position;
            if (line == EndMark)
            {
                has_end = true;
                m_end_offset = start;
                continue;
            }
            ApplyChanges(line, m_sample);
            m_lines.push_back({position, start, line});
            m_end_offset = offset;
        }
        catch (const MovieError & error)
        {
            throw MovieError("Line " + std::to_string(number) + ": " + error.what());
        }
    }
    if (number == 0)
    {
        throw MovieError("The file is empty");
    }
    if (in_header)
    {
        throw MovieError("It is not a whole recording of inputs");
    }
    m_sample = {};
}

void MovieReader::ParseHeader(std::string_view line, bool first)
{
    const std::size_t space = std::min(line.find(' '), line.size());
    const std::string_view key = line.substr(0, space);
    const std::string_view value = line.substr(std::min(space + 1, line.size()));
    if (first)
    {
        uint32_t version = 0;
        if (key != Magic || !ReadNumber(value, version))
        {
            throw MovieError("it is not a recording of inputs");
        }
        if (version != Version)
        {
            throw MovieError("it was made by a newer version of NXEmu");
        }
        return;
    }
    bool valid = true;
    if (key == "id")
    {
        valid = ReadNumber(value, m_header.id, 16);
    }
    else if (key == "start")
    {
        valid = value == "boot" || value == "state";
        m_header.start = value == "boot" ? MovieStart::Boot : MovieStart::SaveState;
    }
    else if (key == "program")
    {
        valid = ReadNumber(value, m_header.program_id, 16);
    }
    else if (key == "version")
    {
        valid = ReadNumber(value, m_header.version);
    }
    else if (key == "seed")
    {
        valid = ReadNumber(value, m_header.random_seed);
    }
    else if (key == "time")
    {
        valid = ReadNumber(value, m_header.time);
    }
    else if (key == "docked")
    {
        valid = value == "yes" || value == "no";
        m_header.docked = value == "yes";
    }
    else if (key == "clock")
    {
        valid = value == "fixed" || value == "host";
        m_header.fixed_clock = value == "fixed";
    }
    // Other keys may come from a later version that this one can still play.
    if (!valid)
    {
        throw MovieError("not a valid value of " + std::string(key) + ": " + std::string(value));
    }
}

bool MovieReader::Advance(Position position)
{
    for (; m_next < m_lines.size() && m_lines[m_next].position <= position; m_next++)
    {
        ApplyChanges(m_lines[m_next].changes, m_sample);
    }
    return position < m_end;
}

void MovieReader::Seek(Position position)
{
    m_sample = {};
    m_next = 0;
    Advance(position);
}

InputSample MovieReader::Peek(Position position) const
{
    InputSample sample = m_sample;
    for (std::size_t i = m_next; i < m_lines.size() && m_lines[i].position <= position; i++)
    {
        ApplyChanges(m_lines[i].changes, sample);
    }
    return sample;
}

bool MovieReader::PressesMore() const
{
    const auto presses = [](const InputSample & from, const InputSample & to) {
        const bool buttons = !std::ranges::equal(from.players, to.players, [](const PlayerSample & a, const PlayerSample & b) {
            return (b.buttons & ~a.buttons & ~StickDirections) == 0;
        });
        const bool touch = !std::ranges::equal(from.touch, to.touch, [](const TouchSample & a, const TouchSample & b) { return a.pressed || !b.pressed; });
        const bool keys = !std::ranges::equal(from.keyboard.keys, to.keyboard.keys, [](uint8_t a, uint8_t b) { return (b & ~a) == 0; });
        return buttons || touch || keys;
    };
    InputSample from = m_sample;
    InputSample to = m_sample;
    for (std::size_t i = m_next; i < m_lines.size(); i++)
    {
        ApplyChanges(m_lines[i].changes, to);
        if (presses(from, to))
        {
            return true;
        }
        from = to;
    }
    return false;
}

std::size_t MovieReader::NextOffset() const
{
    return m_next < m_lines.size() ? m_lines[m_next].offset : m_end_offset;
}

uint64_t MovieReader::Checksum() const
{
    return AddToChecksum(EmptyChecksum, std::string_view(m_text).substr(0, NextOffset()));
}

MovieWriter::MovieWriter(std::filesystem::path path) :
    m_path(std::move(path))
{
    std::error_code error;
    if (m_path.has_parent_path())
    {
        std::filesystem::create_directories(m_path.parent_path(), error);
    }
    Open(std::ios::app);
}

void MovieWriter::Begin(const MovieHeader & header)
{
    Open(std::ios::trunc);
    m_text = FormatHeader(header);
    m_checksum = EmptyChecksum;
    m_sample = {};
    Flush();
}

void MovieWriter::Add(Position position, const InputSample & sample)
{
    if (sample == m_sample)
    {
        return;
    }
    AppendChanges(m_text, position, m_sample, sample);
    m_sample = sample;
    if (m_text.size() >= FlushSize)
    {
        Flush();
    }
}

void MovieWriter::Flush()
{
    if (m_text.empty())
    {
        return;
    }
    m_file.write(m_text.data(), static_cast<std::streamsize>(m_text.size()));
    m_file.flush();
    Check();
    m_checksum = AddToChecksum(m_checksum, m_text);
    m_text.clear();
}

uint64_t MovieWriter::Checksum()
{
    Flush();
    return m_checksum;
}

bool MovieWriter::Rewind(Position position, uint64_t checksum)
{
    Flush();
    std::size_t size = 0;
    {
        MovieReader reader(m_path);
        reader.Seek(position);
        if (reader.Checksum() != checksum)
        {
            return false;
        }
        m_sample = reader.Sample();
        size = reader.NextOffset();
    }
    m_checksum = checksum;
    m_file.close();
    std::error_code error;
    std::filesystem::resize_file(m_path, size, error);
    if (error)
    {
        throw MovieError("The file cannot be written");
    }
    Open(std::ios::app);
    return true;
}

void MovieWriter::Finish(Position end)
{
    m_text += std::to_string(end.frame);
    if (end.idle != 0)
    {
        m_text += '.' + std::to_string(end.idle);
    }
    m_text += ' ';
    m_text += EndMark;
    m_text += '\n';
    Flush();
    m_file.close();
    Check();
}

void MovieWriter::Open(std::ios::openmode mode)
{
    m_file.close();
    m_file.clear();
    m_file.open(m_path, std::ios::out | std::ios::binary | mode);
    Check();
}

void MovieWriter::Check() const
{
    if (!m_file)
    {
        throw MovieError("The file cannot be written");
    }
}

} // namespace Core::HID::Movie
