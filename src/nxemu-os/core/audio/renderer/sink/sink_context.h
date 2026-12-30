// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "core/audio/renderer/sink/sink_info_base.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace AudioCore::Renderer {
/**
 * Manages output sinks.
 */
class SinkContext {
public:
    /**
     * Initialize the sink context.
     *
     * @param sink_infos - Workbuffer for the sinks.
     * @param sink_count - Number of sinks in the buffer.
     */
    void Initialize(std::span<SinkInfoBase> sink_infos, uint32_t sink_count);

    /**
     * Get a given index's info.
     *
     * @param index - Sink index to get.
     * @return The sink info base for the given index.
     */
    SinkInfoBase* GetInfo(uint32_t index);

    /**
     * Get the current number of sinks.
     *
     * @return The number of sinks.
     */
    uint32_t GetCount() const;

    void Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools);

private:
    /// Buffer of sink infos
    std::span<SinkInfoBase> sink_infos{};
    /// Number of sinks in the buffer
    uint32_t sink_count{};
};

} // namespace AudioCore::Renderer
