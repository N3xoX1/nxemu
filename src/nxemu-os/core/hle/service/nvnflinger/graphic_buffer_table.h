// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "common/state_archive.h"
#include "core/hle/service/nvnflinger/ui/fence.h"

template <>
inline constexpr bool Common::IsStatePlain<Service::android::Fence> = true;

namespace SaveState {
class Archive;
}

namespace Service::Nvidia::NvCore {
class NvMap;
}

namespace Service::android {

class GraphicBuffer;

// Saves or loads the pointers to graphic buffers. A queue, its consumer and the composer point to the
// same buffer and compare their pointers, so each buffer is in the state once and the others name it.
class GraphicBufferTable {
public:
    explicit GraphicBufferTable(SaveState::Archive& ar, Nvidia::NvCore::NvMap& nvmap)
        : m_ar{ar}, m_nvmap{nvmap} {}

    void Serialize(std::shared_ptr<GraphicBuffer>& buffer);

private:
    SaveState::Archive& m_ar;
    Nvidia::NvCore::NvMap& m_nvmap;
    std::unordered_map<const GraphicBuffer*, uint32_t> m_numbers;
    std::vector<std::shared_ptr<GraphicBuffer>> m_buffers;
};

} // namespace Service::android
