// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <charconv>
#include <optional>
#include <string_view>
#include "core/memory/dmnt_cheat_types.h"

namespace Core::Memory {

// Parse legacy Atmosphere text. Do not interpret group marker opcodes here.
// A malformed file fails closed; the master placeholder remains entry zero.
inline std::vector<CheatEntry> ParseCheatText(std::string_view text) {
    if (text.size() > MaxCheatTextBytes || text.find('\0') != std::string_view::npos) {
        return {};
    }
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }
    const auto whitespace = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    };
    std::vector<CheatEntry> entries(1);
    std::optional<std::size_t> current;
    bool master_seen = false;
    std::size_t total = 0;
    for (std::size_t pos = 0; pos < text.size();) {
        const char c = text[pos];
        if (whitespace(c)) {
            ++pos;
            continue;
        }
        if (c == '[' || c == '{') {
            const std::string_view::size_type end = text.find(c == '[' ? ']' : '}', pos + 1);
            if (end == std::string_view::npos || end == pos + 1 ||
                end - pos - 1 > MaxCheatNameBytes) {
                return {};
            }
            const std::string_view name = text.substr(pos + 1, end - pos - 1);
            if (name.find_first_of("\r\n") != std::string_view::npos) {
                return {};
            }
            if (c == '{') {
                if (master_seen) {
                    return {};
                }
                master_seen = true;
                current = 0;
            } else {
                if (entries.size() >= MaxCheatEntries) {
                    return {};
                }
                current = entries.size();
                entries.emplace_back();
            }
            entries[*current].definition.readable_name = name;
            pos = end + 1;
            continue;
        }
        if (!current || text.size() - pos < 8 || total >= MaxCheatProgramOpcodes) {
            return {};
        }
        std::vector<uint32_t>& words = entries[*current].definition.opcodes;
        if (words.size() >= MaxCheatOpcodes) {
            return {};
        }
        uint32_t word{};
        const char* const first = text.data() + pos;
        const auto [end, error] = std::from_chars(first, first + 8, word, 16);
        if (error != std::errc{} || end != first + 8) {
            return {};
        }
        pos += 8;
        // Atmosphere words are eight hex characters; adjacent words must be separated.
        if (pos < text.size() && !whitespace(text[pos]) && text[pos] != '[' && text[pos] != '{') {
            return {};
        }
        words.push_back(word);
        ++total;
    }
    entries[0].is_master = master_seen;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries[i].cheat_id = static_cast<uint32_t>(i);
        entries[i].enabled = !entries[i].definition.opcodes.empty();
    }
    return entries;
}

} // namespace Core::Memory
