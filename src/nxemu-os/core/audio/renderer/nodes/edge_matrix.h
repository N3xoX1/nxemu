// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "core/audio/renderer/nodes/bit_array.h"
#include "common/alignment.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace AudioCore::Renderer {
/**
 * An edge matrix, holding the connections for each node to every other node in the graph.
 */
class EdgeMatrix {
public:
    /**
     * Calculate the size required for its workbuffer.
     *
     * @param count - The number of nodes in the graph.
     * @return The required workbuffer size.
     */
    static uint64_t GetWorkBufferSize(uint32_t count) {
        return Common::AlignUp(count * count, 0x40) / sizeof(uint64_t);
    }

    /**
     * Initialize this edge matrix.
     *
     * @param buffer           - The workbuffer to use. Unused.
     * @param node_buffer_size - The size of the workbuffer. Unused.
     * @param count            - The number of nodes in the graph.
     */
    void Initialize(std::span<uint8_t> buffer, uint64_t node_buffer_size, uint32_t count);

    /**
     * Check if a node is connected to another.
     *
     * @param id             - The node id to check.
     * @param destination_id - Node id to check connection with.
     */
    bool Connected(uint32_t id, uint32_t destination_id) const;

    /**
     * Connect a node to another.
     *
     * @param id             - The node id to connect.
     * @param destination_id - Destination to connect it to.
     */
    void Connect(uint32_t id, uint32_t destination_id);

    /**
     * Disconnect a node from another.
     *
     * @param id             - The node id to disconnect.
     * @param destination_id - Destination to disconnect it from.
     */
    void Disconnect(uint32_t id, uint32_t destination_id);

    /**
     * Remove all connections for a given node.
     *
     * @param id - The node id to disconnect.
     */
    void RemoveEdges(uint32_t id);

    /**
     * Get the number of nodes in the graph.
     *
     * @return Number of nodes.
     */
    uint32_t GetNodeCount() const;

    void Serialize(Common::StateArchive& ar);

private:
    /// Edges for the current graph
    BitArray edges;
    /// Number of nodes (not edges) in the graph
    uint32_t count;
};

} // namespace AudioCore::Renderer
