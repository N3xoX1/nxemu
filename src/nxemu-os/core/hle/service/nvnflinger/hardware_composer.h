// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <boost/container/flat_map.hpp>

#include "core/hle/service/nvnflinger/buffer_item.h"
#include "core/hle/service/nvnflinger/display.h"

namespace SaveState {
class Archive;
}

namespace Service::android {
class GraphicBufferTable;
}

namespace Service::Nvidia::Devices {
class nvdisp_disp0;
}

namespace Service::Nvnflinger {

using ConsumerId = int32_t;

class HardwareComposer {
public:
    explicit HardwareComposer();
    ~HardwareComposer();

    uint32_t ComposeLocked(float* out_speed_scale, Display& display,
                      Nvidia::Devices::nvdisp_disp0& nvdisp, bool allow_framebuffer_update);
    bool NeedsFramebufferUpdate(Display& display) const;
    void RemoveLayerLocked(Display& display, ConsumerId consumer_id,
                           Nvidia::Devices::nvdisp_disp0& nvdisp);
    void Serialize(SaveState::Archive& ar, android::GraphicBufferTable& buffers);

private:
    uint64_t m_frame_number{0};

private:
    using ReleaseFrameNumber = uint64_t;

    struct Framebuffer {
        android::BufferItem item{};
        ReleaseFrameNumber release_frame_number{};
        bool is_acquired{false};
        bool waiting_for_replacement{false};
        bool needs_present{false};
    };

    enum class CacheStatus : uint32_t {
        NoBufferAvailable,
        BufferAcquired,
        CachedBufferReused,
    };

    boost::container::flat_map<ConsumerId, Framebuffer> m_framebuffers{};

private:
    bool TryAcquireFramebufferLocked(Layer& layer, Framebuffer& framebuffer);
    CacheStatus CacheFramebufferLocked(Layer& layer, ConsumerId consumer_id,
                                       bool allow_framebuffer_update);
};

} // namespace Service::Nvnflinger
