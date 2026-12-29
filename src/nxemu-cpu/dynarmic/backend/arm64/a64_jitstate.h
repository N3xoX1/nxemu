/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>

#include <mcl/stdint.hpp>

#include "dynarmic/frontend/A64/a64_location_descriptor.h"

namespace Dynarmic::Backend::Arm64 {

struct A64JitState {
    std::array<u64, 31> reg{};
    u64 sp = 0;
    u64 pc = 0;

    u32 cpsr_nzcv = 0;

    alignas(16) std::array<u64, 64> vec{};

    u32 exclusive_state = 0;

    u32 fpsr = 0;
    u32 fpcr = 0;
    // Cached (fpcr & fpcr_mask) << fpcr_shift to avoid masking/shifting on every dispatch.
    u64 fpcr_descriptor = 0;

    void SetFpcr(u32 value) {
        fpcr = value;
        fpcr_descriptor = static_cast<u64>(value & A64::LocationDescriptor::fpcr_mask) << A64::LocationDescriptor::fpcr_shift;
    }

    IR::LocationDescriptor GetLocationDescriptor() const {
        const u64 pc_u64 = pc & A64::LocationDescriptor::pc_mask;
        return IR::LocationDescriptor{pc_u64 | fpcr_descriptor};
    }
};

}  // namespace Dynarmic::Backend::Arm64
