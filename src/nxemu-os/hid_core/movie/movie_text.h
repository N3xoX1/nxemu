// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <compare>
#include <compare>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

#include "hid_core/movie/input_sample.h"

// The lines of a movie: what changed for one device at one moment. docs/input-movies.md has the format.
namespace Core::HID::Movie
{

// The message is shown to the user.
class MovieError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// A moment of the game: how many frames it has shown, then how many idle steps went by without a
// new one, as on a loading screen.
struct Position
{
    uint64_t frame = 0;
    uint32_t idle = 0;

    std::strong_ordering operator<=>(const Position &) const = default;
};

// Appends one line for each device that differs.
void AppendChanges(std::string & text, Position position, const InputSample & from, const InputSample & to);

// Both take the text that is left to read from the front of the line. They throw MovieError.
Position ReadPosition(std::string_view & line);
void ApplyChanges(std::string_view line, InputSample & sample);

} // namespace Core::HID::Movie
