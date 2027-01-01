// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/renderer/splitter/splitter_destinations_data.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace AudioCore::Renderer {
/**
 * Represents a splitter, wraps multiple output destinations to split an input mix into.
 */
class SplitterInfo {
public:
    struct InParameter {
        /* 0x00 */ uint32_t magic; // 'SNDI'
        /* 0x04 */ int32_t id;
        /* 0x08 */ uint32_t sample_rate;
        /* 0x0C */ uint32_t destination_count;
    };
    static_assert(sizeof(InParameter) == 0x10, "SplitterInfo::InParameter has the wrong size!");

    explicit SplitterInfo(int32_t id);

    /**
     * Initialize the given splitters.
     *
     * @param splitters - Splitters to initialize.
     * @param count     - Number of splitters given.
     */
    static void InitializeInfos(SplitterInfo* splitters, uint32_t count);

    /**
     * Update this splitter.
     *
     * @param params - Input parameters to update with.
     * @return The size in bytes of this splitter.
     */
    uint32_t Update(const InParameter* params);

    /**
     * Get a destination in this splitter.
     *
     * @param id - Destination id to get.
     * @return Pointer to the destination, may be nullptr.
     */
    SplitterDestinationData* GetData(uint32_t id);

    /**
     * Get the number of destinations in this splitter.
     *
     * @return The number of destinations.
     */
    uint32_t GetDestinationCount() const;

    /**
     * Set the number of destinations in this splitter.
     *
     * @param count - The new number of destinations.
     */
    void SetDestinationCount(uint32_t count);

    /**
     * Check if the splitter has a new connection.
     *
     * @return True if there is a new connection, otherwise false.
     */
    bool HasNewConnection() const;

    /**
     * Reset the new connection flag.
     */
    void ClearNewConnectionFlag();

    /**
     * Mark as having a new connection.
     */
    void SetNewConnectionFlag();

    /**
     * Update the state of all destinations.
     */
    void UpdateInternalState();

    /**
     * Set this splitter's destinations.
     *
     * @param destinations - The new destination list for this splitter.
     */
    void SetDestinations(SplitterDestinationData* destinations);

    void Serialize(Common::StateArchive& ar, std::span<SplitterDestinationData> all_destinations);

private:
    /// Id of this splitter
    int32_t id;
    /// Sample rate of this splitter
    uint32_t sample_rate{};
    /// Number of destinations in this splitter
    uint32_t destination_count{};
    /// Does this splitter have a new connection?
    bool has_new_connection{true};
    /// Pointer to the destinations of this splitter
    SplitterDestinationData* destinations{};
    /// Number of channels this splitter manages
    uint32_t channel_count{};
};

} // namespace AudioCore::Renderer
