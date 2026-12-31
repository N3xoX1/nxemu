// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include <cstdint>
#include "core/hle/service/nvdrv/nvdata.h"
#include <nxemu-module-spec/video.h>

namespace SaveState {
class Archive;
}

namespace Tegra::Host1x {
class Host1x;
} // namespace Tegra::Host1x

namespace Service::Nvidia::NvCore {

class HeapMapper {
public:
    HeapMapper(uint64_t start_vaddress, uint64_t start_daddress, size_t size, Core::Asid asid, IVideo & video);
    ~HeapMapper();

    bool IsInBounds(uint64_t start, size_t size) const {
        uint64_t end = start + size;
        return start >= m_vaddress && end <= (m_vaddress + m_size);
    }

    uint64_t Map(uint64_t start, size_t size);

    void Unmap(uint64_t start, size_t size);

    /// The region and what is in use of it. The mappings themselves are in the state of the GPU.
    static void Serialize(SaveState::Archive& ar, std::unique_ptr<HeapMapper>& mapper, Core::Asid asid,
                          IVideo& video);

    uint64_t GetRegionStart() const {
        return m_daddress;
    }

    size_t GetRegionSize() const {
        return m_size;
    }

private:
    struct HeapMapperInternal;
    uint64_t m_vaddress;
    uint64_t m_daddress;
    size_t m_size;
    Core::Asid m_asid;
    std::unique_ptr<HeapMapperInternal> m_internal;
};

} // namespace Service::Nvidia::NvCore
