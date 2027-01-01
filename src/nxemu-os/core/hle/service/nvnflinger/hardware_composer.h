// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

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

struct ShownFrame {
    ConsumerId consumer_id;
    uint64_t frame_number;
};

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

    /// A frame may be shown before the refresh that acquires it, as long as it is the only thing on
    /// the display. The game cannot tell: its buffers are still released and acquired at the refresh.
    std::optional<ShownFrame> GetShownFrame(const Display& display) const;
    /// Whether one of the `depth` frames after the one shown can be shown now
    bool HasEarlyFrame(const Display& display, int32_t depth) const;
    /// Whether the frame that the next refresh acquires was shown already
    bool IsNextFrameShown(const Display& display) const;
    /// Shows the first of these frames that was not shown yet, so none is left out
    void ShowEarlyLocked(Display& display, Nvidia::Devices::nvdisp_disp0& nvdisp, int32_t depth);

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
        /// The last frame that was shown early, until it is acquired: the game can empty its queue
        /// while the GPU thread still has to read the buffer
        android::BufferItem early_item{};
    };

    enum class CacheStatus : uint32_t {
        NoBufferAvailable,
        BufferAcquired,
        CachedBufferReused,
    };

    boost::container::flat_map<ConsumerId, Framebuffer> m_framebuffers{};
    bool m_has_early_frame{false};

private:
    /// The last of the `depth` frames after the one shown, when it can be shown now
    std::optional<android::BufferItem> PeekEarlyFrame(const Display& display, int32_t depth) const;
    /// The first of them that was not shown yet
    std::optional<android::BufferItem> NextEarlyFrame(const Display& display, int32_t depth) const;
    bool TryAcquireFramebufferLocked(Layer& layer, Framebuffer& framebuffer);
    CacheStatus CacheFramebufferLocked(Layer& layer, ConsumerId consumer_id,
                                       bool allow_framebuffer_update);
};

} // namespace Service::Nvnflinger
