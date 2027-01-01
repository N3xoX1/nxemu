// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>

#include <cstdint>
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nvnflinger/hardware_composer.h"

namespace Core {
class System;
}

namespace SaveState {
class Archive;
}

namespace Service::android {
class GraphicBufferTable;
}

namespace Service::Nvidia {
class Module;
namespace Devices {
class nvdisp_disp0;
}
}

// TODO: ISurfaceComposer
// TODO: ISurfaceComposerClient

namespace Service::Nvnflinger {

struct Display;
class HosBinderDriverServer;
enum class LayerBlending : uint32_t;
struct Layer;

class SurfaceFlinger {
public:
    explicit SurfaceFlinger(Core::System& system, HosBinderDriverServer& server);
    ~SurfaceFlinger();

    void AddDisplay(uint64_t display_id);
    void RemoveDisplay(uint64_t display_id);
    bool ComposeDisplay(int32_t* out_swap_interval, float* out_compose_speed_scale, uint64_t display_id,
                        bool allow_framebuffer_update);
    bool NeedsFramebufferUpdate(uint64_t display_id);
    bool DisplayHasLayers(uint64_t display_id);
    void WaitForComposite();

    /// The frame that the display shows, when the next one can be shown before it is acquired
    std::optional<ShownFrame> GetShownFrame(uint64_t display_id);
    bool HasEarlyFrame(uint64_t display_id, int32_t depth);
    bool IsNextFrameShown(uint64_t display_id);
    void ShowEarly(uint64_t display_id, int32_t depth);

    void CreateLayer(int32_t consumer_binder_id);
    void DestroyLayer(int32_t consumer_binder_id);

    void AddLayerToDisplayStack(uint64_t display_id, int32_t consumer_binder_id);
    void RemoveLayerFromDisplayStack(uint64_t display_id, int32_t consumer_binder_id);

    void SetLayerVisibility(int32_t consumer_binder_id, bool visible);
    void SetLayerBlending(int32_t consumer_binder_id, LayerBlending blending);

    std::shared_ptr<Layer> FindLayer(int32_t consumer_binder_id);

    /// The two ends of the queue of a layer
    struct BufferQueueIds {
        int32_t consumer;
        int32_t producer;
    };
    /// Saves or loads the queues of these layers and what is shown of them. When loading, the layers
    /// are made and there may be no others.
    void Serialize(SaveState::Archive& ar, std::span<const BufferQueueIds> queues);

private:
    Display* FindDisplay(uint64_t display_id);

public:
    // TODO: these don't belong here
    void CreateBufferQueue(int32_t* out_consumer_binder_id, int32_t* out_producer_binder_id);
    void DestroyBufferQueue(int32_t consumer_binder_id, int32_t producer_binder_id);

private:
    void SerializeLayer(SaveState::Archive& ar, android::GraphicBufferTable& buffers,
                        const BufferQueueIds& ids);

    Core::System& m_system;
    HosBinderDriverServer& m_server;
    KernelHelpers::ServiceContext m_context;

    std::vector<Display> m_displays;
    LayerStack m_layers;
    std::shared_ptr<Nvidia::Module> nvdrv;
    std::shared_ptr<Nvidia::Devices::nvdisp_disp0> m_nvdisp;
    int32_t disp_fd;
    HardwareComposer m_composer;
};

} // namespace Service::Nvnflinger
