// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/macro/macro.h"

namespace Tegra::Macro {

// Per invocation, including recursive calls. Generated code keeps the FIFO index,
// never a pointer into caller storage across a Send that can replace that storage.
struct JITState {
    Engines::Maxwell3D* maxwell3d;
    const uint32_t* parameters;
    size_t count;
    std::vector<uint32_t>* snapshot;
    std::array<uint32_t, NUM_MACRO_REGISTERS> registers{};
    uint32_t carry_flag{};

    static void Send(JITState* state, uint32_t raw_method, uint32_t value) {
        const MethodAddress method{raw_method};
        if (method.address.Value() >= 0xE00 && state->snapshot->empty()) [[unlikely]] {
            state->snapshot->assign(state->parameters, state->parameters + state->count);
            state->parameters = state->snapshot->data();
        }
        state->maxwell3d->CallMethod(method.address, value, true);
    }
};
static_assert(offsetof(JITState, maxwell3d) == 0);

using ProgramType = void (*)(JITState*, size_t);

inline void RunProgram(ProgramType program, Engines::Maxwell3D& engine,
                       const std::vector<uint32_t>& parameters) {
    if (parameters.empty()) [[unlikely]] {
        return;
    }
    std::vector<uint32_t> snapshot;
    JITState state{&engine, parameters.data(), parameters.size(), &snapshot};
    state.registers[1] = parameters.front();
    program(&state, state.count);
}

} // namespace Tegra::Macro
