// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <compare>

#include <fmt/format.h>

#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"

namespace Shader::Maxwell {

class Location {
    static constexpr uint32_t VIRTUAL_BIAS{4};
    static constexpr uint32_t OUTER_VIRTUAL_BIAS{6};

public:
    constexpr Location() = default;

    constexpr Location(uint32_t initial_offset) : offset{initial_offset} {
        if (initial_offset % 8 != 0) {
            throw InvalidArgument("initial_offset={} is not a multiple of 8", initial_offset);
        }
        Align();
    }

    constexpr Location Virtual() const noexcept {
        Location virtual_location;
        virtual_location.offset = offset - VIRTUAL_BIAS;
        return virtual_location;
    }

    /// A second virtual location in front of Virtual(), for an instruction tested by two
    /// conditions in turn (an Ampere flow instruction's guard, then its own condition)
    constexpr Location OuterVirtual() const noexcept {
        Location virtual_location;
        virtual_location.offset = offset - OUTER_VIRTUAL_BIAS;
        return virtual_location;
    }

    [[nodiscard]] constexpr uint32_t Offset() const noexcept {
        return offset;
    }

    [[nodiscard]] constexpr bool IsVirtual() const {
        return offset % 8 == VIRTUAL_BIAS || offset % 8 == OUTER_VIRTUAL_BIAS;
    }

    constexpr std::strong_ordering operator<=>(const Location&) const noexcept = default;

    constexpr Location operator++() noexcept {
        const Location copy{*this};
        Step();
        return copy;
    }

    constexpr Location operator++(int) noexcept {
        Step();
        return *this;
    }

    constexpr Location operator--() noexcept {
        const Location copy{*this};
        Back();
        return copy;
    }

    constexpr Location operator--(int) noexcept {
        Back();
        return *this;
    }

    constexpr Location operator+(int number) const {
        Location new_pc{*this};
        while (number > 0) {
            --number;
            ++new_pc;
        }
        while (number < 0) {
            ++number;
            --new_pc;
        }
        return new_pc;
    }

    constexpr Location operator-(int number) const {
        return operator+(-number);
    }

private:
    constexpr void Align() {
        offset += offset % 32 == 0 ? 8 : 0;
    }

    constexpr void Step() {
        offset += 8 + (offset % 32 == 24 ? 8 : 0);
    }

    constexpr void Back() {
        offset -= 8 + (offset % 32 == 8 ? 8 : 0);
    }

    uint32_t offset{0xcccccccc};
};

} // namespace Shader::Maxwell

template <>
struct fmt::formatter<Shader::Maxwell::Location> {
    constexpr format_parse_context::iterator parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    template <typename FormatContext>
    typename FormatContext::iterator format(const Shader::Maxwell::Location& location, FormatContext& ctx) const {
        return fmt::format_to(ctx.out(), "{:04x}", location.Offset());
    }
};
