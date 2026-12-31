// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <fmt/format.h>

namespace Shader::IR {

enum class Pred : uint64_t {
    P0,
    P1,
    P2,
    P3,
    P4,
    P5,
    P6,
    PT,
    // Ampere's uniform predicates, for programs translated straight from Switch 2 code
    UP0,
    UP1,
    UP2,
    UP3,
    UP4,
    UP5,
    UP6,
    UPT,
};

constexpr size_t NUM_USER_PREDS = 7;
constexpr size_t NUM_PREDS = 8;
/// Predicates that can hold a value: P0-P6, then (PT never does) UP0-UP6
constexpr size_t NUM_PRED_SLOTS = 15;

/// PT and UPT always read as true and ignore writes
[[nodiscard]] constexpr bool IsTruePred(Pred pred) noexcept {
    return pred == Pred::PT || pred == Pred::UPT;
}

[[nodiscard]] constexpr size_t PredIndex(Pred pred) noexcept {
    return static_cast<size_t>(pred);
}

} // namespace Shader::IR

template <>
struct fmt::formatter<Shader::IR::Pred> {
    constexpr format_parse_context::iterator parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    template <typename FormatContext>
    typename FormatContext::iterator format(const Shader::IR::Pred& pred, FormatContext& ctx) const {
        if (pred == Shader::IR::Pred::PT) {
            return fmt::format_to(ctx.out(), "PT");
        } else if (pred == Shader::IR::Pred::UPT) {
            return fmt::format_to(ctx.out(), "UPT");
        } else if (pred >= Shader::IR::Pred::UP0) {
            return fmt::format_to(ctx.out(), "UP{}", static_cast<int>(pred) - static_cast<int>(Shader::IR::Pred::UP0));
        } else {

            return fmt::format_to(ctx.out(), "P{}", static_cast<int>(pred));
        }
    }
};
