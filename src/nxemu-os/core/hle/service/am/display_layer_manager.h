// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <set>

#include <cstdint>
#include "core/hle/result.h"
#include "core/hle/service/am/am_types.h"

namespace SaveState {
class Archive;
}

namespace Core {
class System;
}

namespace Kernel {
class KProcess;
}

namespace Service::VI {
enum class CaptureKind : uint32_t;
class IApplicationDisplayService;
class IManagerDisplayService;
} // namespace Service::VI

namespace Service::AM {

class DisplayLayerManager {
public:
    explicit DisplayLayerManager();
    ~DisplayLayerManager();

    struct DisplayServices {
        std::shared_ptr<VI::IApplicationDisplayService> display;
        std::shared_ptr<VI::IManagerDisplayService> manager;
    };

    // Opening them may wait for vi to start: the applet lock must not be held meanwhile.
    static DisplayServices OpenDisplayServices(Core::System& system);

    void Initialize(DisplayServices services, Kernel::KProcess* process, AppletId applet_id,
                    LibraryAppletMode mode);
    void Finalize();

    Result CreateManagedDisplayLayer(uint64_t* out_layer_id);
    Result CreateManagedDisplaySeparableLayer(uint64_t* out_layer_id, uint64_t* out_recording_layer_id);

    Result IsSystemBufferSharingEnabled();
    Result GetSystemSharedLayerHandle(uint64_t* out_system_shared_buffer_id,
                                      uint64_t* out_system_shared_layer_id);

    void SetWindowVisibility(bool visible);
    bool GetWindowVisibility() const;

    Result WriteAppletCaptureBuffer(bool* out_was_written, int32_t* out_fbshare_layer_index,
                                    VI::CaptureKind kind);
    Result ClearAppletCaptureBuffer(int32_t fbshare_layer_index, uint32_t color);

    void Serialize(SaveState::Archive& ar);

private:
    Kernel::KProcess* m_process{};
    std::shared_ptr<VI::IApplicationDisplayService> m_display_service{};
    std::shared_ptr<VI::IManagerDisplayService> m_manager_display_service{};
    std::set<uint64_t> m_managed_display_layers{};
    std::set<uint64_t> m_managed_display_recording_layers{};
    uint64_t m_system_shared_buffer_id{};
    uint64_t m_system_shared_layer_id{};
    AppletId m_applet_id{};
    bool m_buffer_sharing_enabled{};
    bool m_blending_enabled{};
    bool m_visible{true};
};

} // namespace Service::AM
