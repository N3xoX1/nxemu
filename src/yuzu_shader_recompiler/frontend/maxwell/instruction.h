// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ir/flow_test.h"

namespace Shader::Maxwell {

struct Predicate {
    Predicate() = default;
    Predicate(unsigned index_, bool negated_ = false) : index{index_}, negated{negated_} {}
    Predicate(bool value) : index{7}, negated{!value} {}
    Predicate(uint64_t raw) : index{static_cast<unsigned>(raw & 7)}, negated{(raw & 8) != 0} {}

    unsigned index;
    bool negated;
};

inline bool operator==(const Predicate& lhs, const Predicate& rhs) noexcept {
    return lhs.index == rhs.index && lhs.negated == rhs.negated;
}

inline bool operator!=(const Predicate& lhs, const Predicate& rhs) noexcept {
    return !(lhs == rhs);
}

union Instruction {
    Instruction(uint64_t raw_) : raw{raw_} {}

    uint64_t raw;

    union {
        BitField<5, 1, uint64_t> is_cbuf;
        BitField<0, 5, IR::FlowTest> flow_test;

        [[nodiscard]] uint32_t Absolute() const noexcept {
            return static_cast<uint32_t>(absolute);
        }

        [[nodiscard]] int32_t Offset() const noexcept {
            return static_cast<int32_t>(offset);
        }

    private:
        BitField<20, 24, int64_t> offset;
        BitField<20, 32, uint64_t> absolute;
    } branch;

    [[nodiscard]] Predicate Pred() const noexcept {
        return Predicate{pred};
    }

private:
    BitField<16, 4, uint64_t> pred;
};
static_assert(std::is_trivially_copyable_v<Instruction>);

} // namespace Shader::Maxwell
