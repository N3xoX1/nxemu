// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <optional>

#include "core/hle/service/nvnflinger/hardware_composer.h"
#include "core/hle/service/vi/conductor.h"
#include "core/hle/service/vi/display_list.h"
#include "core/hle/service/vi/layer_list.h"
#include "core/hle/service/vi/shared_buffer_manager.h"

union Result;

namespace SaveState {
class Archive;
}

namespace Service::android {
class BufferQueueProducer;
}

namespace Service::Nvnflinger {
class IHOSBinderDriver;
class SurfaceFlinger;
} // namespace Service::Nvnflinger

namespace Service {
class Event;
}

namespace Service::VI {

class SharedBufferManager;

class Container {
public:
    explicit Container(Core::System& system);
    ~Container();

    void OnTerminate();

    // Whether nothing is being composed, once the emulated time is paused
    bool IsIdle() const;
    void Serialize(SaveState::Archive& ar);

    SharedBufferManager* GetSharedBufferManager();

    Result GetBinderDriver(std::shared_ptr<Nvnflinger::IHOSBinderDriver>* out_binder_driver);
    Result GetLayerProducerHandle(std::shared_ptr<android::BufferQueueProducer>* out_producer,
                                  uint64_t layer_id);

    Result OpenDisplay(uint64_t* out_display_id, const DisplayName& display_name);
    Result CloseDisplay(uint64_t display_id);

    // Managed layers are created by the interaction between am and ommdisp
    // on behalf of an applet. Their lifetime ends with the lifetime of the
    // applet's ISelfController.
    Result CreateManagedLayer(uint64_t* out_layer_id, uint64_t display_id, uint64_t owner_aruid);
    Result DestroyManagedLayer(uint64_t layer_id);
    Result OpenLayer(int32_t* out_producer_binder_id, uint64_t layer_id, uint64_t aruid);
    Result CloseLayer(uint64_t layer_id);

    // Stray layers are created by non-applet sysmodules. Their lifetime ends
    // with the lifetime of the IApplicationDisplayService which created them.
    Result CreateStrayLayer(int32_t* out_producer_binder_id, uint64_t* out_layer_id, uint64_t display_id);
    Result DestroyStrayLayer(uint64_t layer_id);

    Result SetLayerVisibility(uint64_t layer_id, bool visible);
    Result SetLayerBlending(uint64_t layer_id, bool enabled);
    Result SetLayerZIndex(uint64_t layer_id, int32_t z_index);
    Result GetLayerZIndex(uint64_t layer_id, int32_t* out_z_index);

    void LinkVsyncEvent(uint64_t display_id, Event* event);
    void UnlinkVsyncEvent(uint64_t display_id, Event* event);

private:
    Result CreateLayerLocked(uint64_t* out_layer_id, uint64_t display_id, uint64_t owner_aruid);
    void CountFrames(const Layer& layer);
    Result DestroyLayerLocked(uint64_t layer_id);
    Result OpenLayerLocked(int32_t* out_producer_binder_id, uint64_t layer_id, uint64_t aruid);
    Result CloseLayerLocked(uint64_t layer_id);

public:
    bool ComposeOnDisplay(int32_t* out_swap_interval, float* out_compose_speed_scale, uint64_t display_id);
    /// Shows one of the next `depth` frames of a display before the refresh that acquires it.
    /// Returns whether there was one.
    bool ShowEarlyOnDisplay(uint64_t display_id, int32_t depth);
    std::optional<Nvnflinger::ShownFrame> GetShownFrame(uint64_t display_id);

private:
    Core::System& m_system;
    std::mutex m_lock{};
    DisplayList m_displays{};
    LayerList m_layers{};
    std::shared_ptr<Nvnflinger::IHOSBinderDriver> m_binder_driver{};
    std::shared_ptr<Nvnflinger::SurfaceFlinger> m_surface_flinger{};
    std::optional<SharedBufferManager> m_shared_buffer_manager{};
    std::optional<Conductor> m_conductor{};
    bool m_is_shut_down{};
};

} // namespace Service::VI
