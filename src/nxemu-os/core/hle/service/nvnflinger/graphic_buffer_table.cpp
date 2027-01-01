// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/nvnflinger/graphic_buffer_table.h"

#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "core/save_state/archive.h"

namespace Service::android {

void GraphicBufferTable::Serialize(std::shared_ptr<GraphicBuffer>& buffer) {
    // The number is 0 for no buffer.
    uint32_t number = 0;
    if (m_ar.IsSaving() && buffer) {
        number = m_numbers.try_emplace(buffer.get(), static_cast<uint32_t>(m_numbers.size() + 1))
                     .first->second;
    }
    m_ar(number);
    if (number == 0) {
        buffer = nullptr;
        return;
    }
    if (number <= m_buffers.size()) {
        buffer = m_buffers[number - 1];
        return;
    }
    if (number != m_buffers.size() + 1) {
        throw Common::StateError("The state is damaged: wrong graphic buffer");
    }

    NvGraphicBuffer content = buffer ? *buffer : NvGraphicBuffer{};
    bool uses_handle = buffer && buffer->UsesHandle();
    m_ar.Bytes(&content, sizeof(content));
    m_ar(uses_handle);
    if (m_ar.IsLoading()) {
        buffer = GraphicBuffer::Loaded(uses_handle ? &m_nvmap : nullptr, content);
    }
    m_buffers.push_back(buffer);
}

} // namespace Service::android
