// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yuzu_common/common_types.h"

namespace Tegra {

/// Combines a semaphore word with a payload (ADD, MIN, MAX, INC, DEC, AND, OR, XOR)
inline uint32_t ReduceSemaphore(uint32_t operation, bool is_signed, uint32_t value, uint32_t payload) {
    const auto min = [&] {
        return is_signed ? static_cast<uint32_t>(std::min(static_cast<int32_t>(value), static_cast<int32_t>(payload)))
                         : std::min(value, payload);
    };
    switch (operation) {
    case 0:
        return value + payload;
    case 1:
        return min();
    case 2:
        return min() == value ? payload : value;
    case 3:
        return value >= payload ? 0 : value + 1;
    case 4:
        return value == 0 || value > payload ? payload : value - 1;
    case 5:
        return value & payload;
    case 6:
        return value | payload;
    default:
        return value ^ payload;
    }
}

// Runs compute launches described by version 3.0 QMDs. Commands name a QMD and what to do with it:
// schedule it, or change the number of launches it waits for.
class QmdScheduler {
public:
    static constexpr size_t NUM_WORDS = 64;
    using Descriptor = std::array<uint32_t, NUM_WORDS>;

    /// Returns what went wrong, empty if nothing did.
    /// read(address, descriptor) -> bool, release(address, payload, flags), dispatch(descriptor) -> bool
    template <typename Read, typename Release, typename Dispatch>
    std::string_view Signal(GPUVAddr address, uint32_t argument, Read&& read, Release&& release, Dispatch&& dispatch) {
        std::string_view error;
        std::vector<Request> requests{{address, static_cast<Action>(argument & 15), static_cast<int32_t>(((argument >> 14) & 0x3FF) + 1)}};
        for (size_t i = 0; i < requests.size(); ++i) {
            const Request request = requests[i];
            DropFinished(request.address);
            State& state = states[request.address];
            Descriptor qmd;
            switch (request.action) {
            case Action::Schedule:
            case Action::Reschedule:
                if (request.action == Action::Reschedule || !state.loaded) {
                    if (!read(request.address, qmd)) {
                        return "unmapped QMD";
                    }
                    if (!IsSupported(qmd)) {
                        return "unsupported QMD version or queue";
                    }
                    state.dependencies = static_cast<int32_t>((qmd[4] >> 14) & 0xFFFF) + state.deferred;
                    state.deferred = 0;
                    state.loaded = true;
                    state.completed = false;
                }
                state.scheduled = true;
                break;
            case Action::RemoveDependencies:
            case Action::AddDependencies: {
                const int32_t delta = request.action == Action::AddDependencies ? request.count : -request.count;
                if (!state.loaded || state.completed) {
                    state.deferred += delta;
                    continue;
                }
                state.dependencies += delta;
                break;
            }
            case Action::None:
            case Action::Invalidate:
                continue;
            default:
                return "unsupported QMD command";
            }
            if (!state.loaded || !state.scheduled || state.completed || state.dependencies > 0) {
                continue;
            }
            if (state.dependencies < 0) {
                return "QMD dependency underflow";
            }
            // The driver patches release payloads while a QMD waits for its dependencies
            if (!read(request.address, qmd)) {
                return "unmapped QMD";
            }
            if (!IsSupported(qmd)) {
                return "unsupported QMD version or queue";
            }
            const bool is_empty = qmd[12] == 0 || (qmd[13] & 0xFFFF) == 0 || (qmd[14] & 0xFFFF) == 0;
            // A launch that fails still completes, others wait for its releases
            if (!is_empty && !dispatch(qmd)) {
                error = "dispatch failed";
            }
            state.completed = true;
            for (const size_t slot : RELEASE_SLOTS) {
                const uint32_t flags = qmd[slot + 1];
                if ((flags & RELEASE_ENABLE) == 0) {
                    continue;
                }
                if (!IsSupportedRelease(flags)) {
                    error = "unsupported QMD release";
                    continue;
                }
                release((GPUVAddr{flags & 0xFF} << 32) | qmd[slot], qmd[slot + 2], flags);
            }
            if ((qmd[16] & 1) != 0) {
                if (requests.size() == MAX_CHAIN) {
                    return "QMD chain is too long";
                }
                const GPUVAddr dependent = GPUVAddr{qmd[15]} << 8;
                switch ((qmd[16] >> 1) & 7) {
                case 1:
                    requests.push_back({dependent, Action::Schedule, 1});
                    break;
                case 3:
                    requests.push_back({dependent, Action::Reschedule, 1});
                    break;
                case 4:
                    requests.push_back({dependent, Action::RemoveDependencies, 1});
                    break;
                default:
                    return "unsupported dependent QMD action";
                }
            }
            if ((qmd[16] & (1U << 5)) != 0) {
                return "second dependent QMD is not supported";
            }
        }
        return error;
    }

    // Release flags. 7:0 hold the high address bits, 22:20 the reduction operation. Bit 19 asks for a system
    // memory barrier before the release, which the release's fence already gives, so it is not read.
    static constexpr uint32_t RELEASE_ENABLE = 1U << 23;
    static constexpr uint32_t RELEASE_SIGNED = 1U << 24;
    static constexpr uint32_t RELEASE_REDUCTION = 1U << 26;
    static constexpr uint32_t RELEASE_64_BIT = 1U << 29;
    static constexpr uint32_t RELEASE_ONE_WORD = 1; ///< Bits 31:30

private:
    static constexpr std::array<size_t, 3> RELEASE_SLOTS{24, 28, 52};
    static constexpr size_t MAX_CHAIN = 256;
    static constexpr size_t MAX_STATES = 4096;

    enum class Action : uint32_t {
        None = 0,
        Invalidate = 1,
        Schedule = 2,
        Reschedule = 3,
        RemoveDependencies = 7,
        AddDependencies = 12,
    };

    struct Request {
        GPUVAddr address;
        Action action;
        int32_t count;
    };

    struct State {
        int32_t dependencies{};
        int32_t deferred{};
        bool loaded{};
        bool scheduled{};
        bool completed{};
    };

    static bool IsSupported(const Descriptor& qmd) {
        constexpr uint32_t VERSION_3_0 = 0x30;
        constexpr uint32_t IS_QUEUE = 0x100;
        return (qmd[18] & 0xFF) == VERSION_3_0 && (qmd[4] & IS_QUEUE) == 0;
    }

    static bool IsSupportedRelease(uint32_t flags) {
        const uint32_t size = flags >> 30;
        if ((flags & RELEASE_64_BIT) != 0) {
            return false;
        }
        if ((flags & RELEASE_REDUCTION) != 0) {
            return size == RELEASE_ONE_WORD && ((flags >> 24) & 3) < 2;
        }
        return size <= RELEASE_ONE_WORD;
    }

    void DropFinished(GPUVAddr kept) {
        if (states.size() < MAX_STATES) {
            return;
        }
        std::erase_if(states, [kept](const auto& entry) {
            return entry.first != kept && entry.second.completed && entry.second.deferred == 0;
        });
    }

    std::unordered_map<GPUVAddr, State> states;
};

} // namespace Tegra
