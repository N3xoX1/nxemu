// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/renderer/nodes/edge_matrix.h"

namespace AudioCore::Renderer {

void EdgeMatrix::Initialize([[maybe_unused]] std::span<uint8_t> buffer,
                            [[maybe_unused]] const uint64_t node_buffer_size, const uint32_t count_) {
    count = count_;
    edges.buffer.resize(count_ * count_);
    edges.size = count_ * count_;
    edges.reset();
}

bool EdgeMatrix::Connected(const uint32_t id, const uint32_t destination_id) const {
    return edges.buffer[count * id + destination_id];
}

void EdgeMatrix::Connect(const uint32_t id, const uint32_t destination_id) {
    edges.buffer[count * id + destination_id] = true;
}

void EdgeMatrix::Disconnect(const uint32_t id, const uint32_t destination_id) {
    edges.buffer[count * id + destination_id] = false;
}

void EdgeMatrix::RemoveEdges(const uint32_t id) {
    for (uint32_t dest = 0; dest < count; dest++) {
        Disconnect(id, dest);
    }
}

uint32_t EdgeMatrix::GetNodeCount() const {
    return count;
}

} // namespace AudioCore::Renderer
