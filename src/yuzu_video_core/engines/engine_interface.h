// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bitset>
#include <limits>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/command_header.h"

namespace Tegra::Engines {

enum class EngineTypes : uint32_t {
    KeplerCompute,
    Maxwell3D,
    Fermi2D,
    MaxwellDMA,
    KeplerMemory,
};

class EngineInterface {
public:
    virtual ~EngineInterface() = default;

    /// Write the value to the register identified by method.
    virtual void CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) = 0;

    /// Write multiple values to the register identified by method.
    virtual void CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                                 uint32_t methods_pending) = 0;

    /// Queue a non-executable register write, preserving command order.
    virtual void PushMethod(uint32_t method, uint32_t argument) {
        method_sink.emplace_back(method, argument);
    }

    virtual void StartUniformPrefetch() {}
    /// Copies again unless prefetch is stopped
    virtual void RefreshUniformPrefetch() {}
    /// False when it wasn't prefetching
    virtual bool StopUniformPrefetch() {
        return false;
    }

    /// The caller must stop the run before any executable method.
    virtual void PushMethodRun(uint32_t method, std::span<const CommandHeader> arguments) {
        for (const CommandHeader& argument : arguments) {
            method_sink.emplace_back(method++, argument.argument);
        }
    }

    void ConsumeSink() {
        if (method_sink.empty()) {
            return;
        }
        ConsumeSinkImpl();
    }

    std::bitset<std::numeric_limits<uint16_t>::max()> execution_mask{};
    std::vector<std::pair<uint32_t, uint32_t>> method_sink{};
    bool current_dirty{};
    /// The parameters of the current call come from their own GP entry
    bool current_payload{};
    GPUVAddr current_dma_segment;

protected:
    virtual void ConsumeSinkImpl() {
        for (auto [method, value] : method_sink) {
            CallMethod(method, value, true);
        }
        method_sink.clear();
    }
};

} // namespace Tegra::Engines
