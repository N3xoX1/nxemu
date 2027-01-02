// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hid_core/movie/movie_text.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <iterator>
#include <span>

namespace Core::HID::Movie
{
namespace
{
struct ButtonName
{
    std::string_view name;
    uint64_t bit;
};

// nn::hid::NpadButton
constexpr ButtonName ButtonNames[] = {
    {"A", 1ULL << 0},
    {"B", 1ULL << 1},
    {"X", 1ULL << 2},
    {"Y", 1ULL << 3},
    {"LStick", 1ULL << 4},
    {"RStick", 1ULL << 5},
    {"L", 1ULL << 6},
    {"R", 1ULL << 7},
    {"ZL", 1ULL << 8},
    {"ZR", 1ULL << 9},
    {"Plus", 1ULL << 10},
    {"Minus", 1ULL << 11},
    {"Left", 1ULL << 12},
    {"Up", 1ULL << 13},
    {"Right", 1ULL << 14},
    {"Down", 1ULL << 15},
    {"LStickLeft", 1ULL << 16},
    {"LStickUp", 1ULL << 17},
    {"LStickRight", 1ULL << 18},
    {"LStickDown", 1ULL << 19},
    {"RStickLeft", 1ULL << 20},
    {"RStickUp", 1ULL << 21},
    {"RStickRight", 1ULL << 22},
    {"RStickDown", 1ULL << 23},
    {"LeftSL", 1ULL << 24},
    {"LeftSR", 1ULL << 25},
    {"RightSL", 1ULL << 26},
    {"RightSR", 1ULL << 27},
    {"LTrigger", LeftTriggerPressed},
    {"RTrigger", RightTriggerPressed},
    {"Home", HomePressed},
    {"Capture", CapturePressed},
};

// In the order of ControllerType
constexpr std::string_view TypeNames[] = {"pro", "dual", "left", "right", "handheld", "gamecube", "pokeball", "nes", "snes", "n64", "genesis"};
static_assert(std::size(TypeNames) == static_cast<std::size_t>(ControllerType::SegaGenesis) + 1);

constexpr std::string_view PlayerNames[] = {"p1", "p2", "p3", "p4", "p5", "p6", "p7", "p8", "handheld", "other"};
static_assert(std::size(PlayerNames) == INPUT_MAX_PLAYERS);

constexpr std::string_view TouchName = "touch";
constexpr std::string_view KeyboardName = "keyboard";
constexpr std::string_view ConsoleName = "console";
constexpr std::string_view Nothing = "none";

[[noreturn]] void Fail(std::string_view what, std::string_view text)
{
    throw MovieError(std::string(what) + ": " + std::string(text));
}

template <typename T>
void AppendNumber(std::string & text, T value, int base = 10)
{
    char digits[24];
    const std::to_chars_result result = std::to_chars(std::begin(digits), std::end(digits), value, base);
    text.append(digits, result.ptr);
}

template <typename T>
T ParseNumber(std::string_view text, int base = 10)
{
    T value{};
    const std::from_chars_result result = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size())
    {
        Fail("not a valid number", text);
    }
    return value;
}

// Takes the text before the separator, or all of it, and the separator.
std::string_view Take(std::string_view & text, char separator)
{
    const std::size_t end = std::min(text.find(separator), text.size());
    const std::string_view taken = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    return taken;
}

std::string_view TakeWord(std::string_view & text)
{
    text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
    return Take(text, ' ');
}

void AppendPair(std::string & text, const std::array<int32_t, 2> & pair)
{
    AppendNumber(text, pair[0]);
    text += ',';
    AppendNumber(text, pair[1]);
}

std::array<int32_t, 2> ParsePair(std::string_view text)
{
    if (text.find(',') == std::string_view::npos)
    {
        Fail("not two numbers", text);
    }
    const int32_t first = ParseNumber<int32_t>(Take(text, ','));
    return {first, ParseNumber<int32_t>(text)};
}

void AppendFloats(std::string & text, std::span<const float> values)
{
    constexpr char Digits[] = "0123456789abcdef";
    for (const float value : values)
    {
        const uint32_t bits = std::bit_cast<uint32_t>(value);
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            text += Digits[(bits >> shift) & 0xF];
        }
    }
}

void ParseFloats(std::string_view text, std::span<float> values)
{
    if (text.size() != values.size() * 8)
    {
        Fail("wrong number of values", text);
    }
    for (std::size_t i = 0; i < values.size(); i++)
    {
        values[i] = std::bit_cast<float>(ParseNumber<uint32_t>(text.substr(i * 8, 8), 16));
    }
}

template <std::size_t N>
void AppendMotion(std::string & text, const MotionSample<N> & motion)
{
    AppendFloats(text, motion.block.values);
    text += motion.at_rest ? ":rest" : ":moving";
}

template <std::size_t N>
MotionSample<N> ParseMotion(std::string_view text)
{
    MotionSample<N> motion;
    ParseFloats(Take(text, ':'), motion.block.values);
    if (text != "rest" && text != "moving")
    {
        Fail("not a valid motion", text);
    }
    motion.at_rest = text == "rest";
    return motion;
}

void AppendButtons(std::string & text, uint64_t buttons)
{
    if (buttons == 0)
    {
        text += Nothing;
        return;
    }
    const std::size_t start = text.size();
    for (const ButtonName & button : ButtonNames)
    {
        if ((buttons & button.bit) != 0)
        {
            text += text.size() == start ? "" : "+";
            text += button.name;
            buttons &= ~button.bit;
        }
    }
    if (buttons != 0)
    {
        text += text.size() == start ? "0x" : "+0x";
        AppendNumber(text, buttons, 16);
    }
}

uint64_t ParseButtons(std::string_view text)
{
    uint64_t buttons = 0;
    if (text == Nothing)
    {
        return buttons;
    }
    do
    {
        const std::string_view name = Take(text, '+');
        const ButtonName * const button = std::ranges::find(ButtonNames, name, &ButtonName::name);
        if (button != std::end(ButtonNames))
        {
            buttons |= button->bit;
        }
        else if (name.starts_with("0x"))
        {
            buttons |= ParseNumber<uint64_t>(name.substr(2), 16);
        }
        else
        {
            Fail("not a button", name);
        }
    } while (!text.empty());
    return buttons;
}

void AppendKeys(std::string & text, const std::array<uint8_t, INPUT_KEYBOARD_KEY_BYTES> & keys)
{
    const std::size_t start = text.size();
    for (std::size_t key = 0; key < keys.size() * 8; key++)
    {
        if ((keys[key / 8] >> (key % 8) & 1) != 0)
        {
            text += text.size() == start ? "" : ",";
            AppendNumber(text, key);
        }
    }
    if (text.size() == start)
    {
        text += Nothing;
    }
}

std::array<uint8_t, INPUT_KEYBOARD_KEY_BYTES> ParseKeys(std::string_view text)
{
    std::array<uint8_t, INPUT_KEYBOARD_KEY_BYTES> keys{};
    if (text == Nothing)
    {
        return keys;
    }
    do
    {
        const std::string_view name = Take(text, ',');
        const std::size_t key = ParseNumber<std::size_t>(name);
        if (key >= keys.size() * 8)
        {
            Fail("not a key", name);
        }
        keys[key / 8] = static_cast<uint8_t>(keys[key / 8] | (1U << (key % 8)));
    } while (!text.empty());
    return keys;
}

// Writes " key=" in front of a value, and the start of the line in front of the first one.
class LineWriter
{
public:
    LineWriter(std::string & text, Position position, std::string_view device) :
        m_text(text),
        m_position(position),
        m_device(device)
    {
    }

    ~LineWriter()
    {
        if (m_started)
        {
            m_text += '\n';
        }
    }

    LineWriter(const LineWriter &) = delete;
    LineWriter & operator=(const LineWriter &) = delete;

    std::string & Key(std::string_view key)
    {
        if (!m_started)
        {
            m_started = true;
            AppendNumber(m_text, m_position.frame);
            if (m_position.idle != 0)
            {
                m_text += '.';
                AppendNumber(m_text, m_position.idle);
            }
            m_text += ' ';
            m_text += m_device;
        }
        m_text += ' ';
        m_text += key;
        m_text += '=';
        return m_text;
    }

private:
    std::string & m_text;
    const Position m_position;
    const std::string_view m_device;
    bool m_started = false;
};

void AppendPlayer(LineWriter line, const PlayerSample & from, const PlayerSample & to)
{
    if (from.connected != to.connected)
    {
        line.Key("connected") += to.connected ? "yes" : "no";
    }
    if (from.type != to.type)
    {
        line.Key("type") += TypeNames[static_cast<std::size_t>(to.type)];
    }
    if (from.buttons != to.buttons)
    {
        AppendButtons(line.Key("buttons"), to.buttons);
    }
    if (from.left_stick != to.left_stick)
    {
        AppendPair(line.Key("left"), to.left_stick);
    }
    if (from.right_stick != to.right_stick)
    {
        AppendPair(line.Key("right"), to.right_stick);
    }
    if (from.triggers != to.triggers)
    {
        AppendPair(line.Key("triggers"), to.triggers);
    }
    if (from.debug_buttons != to.debug_buttons)
    {
        AppendNumber(line.Key("debug"), to.debug_buttons, 16);
    }
    if (from.ring_force != to.ring_force)
    {
        AppendFloats(line.Key("ring"), to.ring_force.values);
    }
    if (from.motion[0] != to.motion[0])
    {
        AppendMotion(line.Key("motion1"), to.motion[0]);
    }
    if (from.motion[1] != to.motion[1])
    {
        AppendMotion(line.Key("motion2"), to.motion[1]);
    }
}

void ApplyPlayer(std::string_view key, std::string_view value, PlayerSample & player)
{
    if (key == "connected")
    {
        if (value != "yes" && value != "no")
        {
            Fail("not yes or no", value);
        }
        player.connected = value == "yes";
    }
    else if (key == "type")
    {
        const std::string_view * const type = std::ranges::find(TypeNames, value);
        if (type == std::end(TypeNames))
        {
            Fail("not a controller", value);
        }
        player.type = static_cast<ControllerType>(type - std::begin(TypeNames));
    }
    else if (key == "buttons")
    {
        player.buttons = ParseButtons(value);
    }
    else if (key == "left")
    {
        player.left_stick = ParsePair(value);
    }
    else if (key == "right")
    {
        player.right_stick = ParsePair(value);
    }
    else if (key == "triggers")
    {
        player.triggers = ParsePair(value);
    }
    else if (key == "debug")
    {
        player.debug_buttons = ParseNumber<uint32_t>(value, 16);
    }
    else if (key == "ring")
    {
        ParseFloats(value, player.ring_force.values);
    }
    else if (key == "motion1")
    {
        player.motion[0] = ParseMotion<21>(value);
    }
    else if (key == "motion2")
    {
        player.motion[1] = ParseMotion<21>(value);
    }
    else
    {
        Fail("not a value of a controller", key);
    }
}

void AppendTouch(LineWriter line, const TouchSample & from, const TouchSample & to)
{
    if (from.pressed != to.pressed || from.position != to.position)
    {
        std::string & text = line.Key("at");
        if (to.pressed)
        {
            AppendPair(text, to.position);
        }
        else
        {
            text += Nothing;
        }
    }
    if (from.id != to.id)
    {
        AppendNumber(line.Key("id"), to.id);
    }
}

void ApplyTouch(std::string_view key, std::string_view value, TouchSample & touch)
{
    if (key == "at")
    {
        touch.pressed = value != Nothing;
        touch.position = touch.pressed ? ParsePair(value) : std::array<int32_t, 2>{};
    }
    else if (key == "id")
    {
        touch.id = ParseNumber<uint32_t>(value);
    }
    else
    {
        Fail("not a value of a finger", key);
    }
}

void AppendKeyboard(LineWriter line, const KeyboardSample & from, const KeyboardSample & to)
{
    if (from.keys != to.keys)
    {
        AppendKeys(line.Key("keys"), to.keys);
    }
    if (from.modifiers != to.modifiers)
    {
        AppendNumber(line.Key("modifiers"), to.modifiers, 16);
    }
}

void ApplyKeyboard(std::string_view key, std::string_view value, KeyboardSample & keyboard)
{
    if (key == "keys")
    {
        keyboard.keys = ParseKeys(value);
    }
    else if (key == "modifiers")
    {
        keyboard.modifiers = ParseNumber<uint32_t>(value, 16);
    }
    else
    {
        Fail("not a value of the keyboard", key);
    }
}
} // namespace

void AppendChanges(std::string & text, Position position, const InputSample & from, const InputSample & to)
{
    for (std::size_t i = 0; i < to.players.size(); i++)
    {
        AppendPlayer({text, position, PlayerNames[i]}, from.players[i], to.players[i]);
    }
    for (std::size_t i = 0; i < to.touch.size(); i++)
    {
        if (from.touch[i] != to.touch[i])
        {
            std::string name{TouchName};
            AppendNumber(name, i + 1);
            AppendTouch({text, position, name}, from.touch[i], to.touch[i]);
        }
    }
    AppendKeyboard({text, position, KeyboardName}, from.keyboard, to.keyboard);
    LineWriter console{text, position, ConsoleName};
    if (from.console_motion != to.console_motion)
    {
        AppendMotion(console.Key("motion"), to.console_motion);
    }
    if (from.idle_steps != to.idle_steps)
    {
        AppendNumber(console.Key("idle"), to.idle_steps);
    }
}

Position ReadPosition(std::string_view & line)
{
    std::string_view word = TakeWord(line);
    Position position;
    const bool has_idle = word.find('.') != std::string_view::npos;
    position.frame = ParseNumber<uint64_t>(Take(word, '.'));
    if (has_idle)
    {
        position.idle = ParseNumber<uint32_t>(word);
    }
    return position;
}

void ApplyChanges(std::string_view line, InputSample & sample)
{
    const std::string_view device = TakeWord(line);
    const std::string_view * const player = std::ranges::find(PlayerNames, device);
    const bool is_touch = device.starts_with(TouchName);
    std::size_t finger = 0;
    if (is_touch)
    {
        finger = ParseNumber<std::size_t>(device.substr(TouchName.size())) - 1;
    }
    if ((is_touch && finger >= sample.touch.size()) ||
        (!is_touch && player == std::end(PlayerNames) && device != KeyboardName && device != ConsoleName))
    {
        Fail("not a device", device);
    }

    for (std::string_view word = TakeWord(line); !word.empty(); word = TakeWord(line))
    {
        const std::string_view key = Take(word, '=');
        if (player != std::end(PlayerNames))
        {
            ApplyPlayer(key, word, sample.players[static_cast<std::size_t>(player - std::begin(PlayerNames))]);
        }
        else if (is_touch)
        {
            ApplyTouch(key, word, sample.touch[finger]);
        }
        else if (device == KeyboardName)
        {
            ApplyKeyboard(key, word, sample.keyboard);
        }
        else if (key == "motion")
        {
            sample.console_motion = ParseMotion<26>(word);
        }
        else if (key == "idle")
        {
            sample.idle_steps = ParseNumber<uint32_t>(word);
        }
        else
        {
            Fail("not a value of the console", key);
        }
    }
}

} // namespace Core::HID::Movie
