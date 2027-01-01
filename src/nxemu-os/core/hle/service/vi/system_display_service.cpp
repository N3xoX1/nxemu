// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/vi/system_display_service.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/vi/application_display_service.h"
#include "core/hle/service/vi/container.h"
#include "core/hle/service/vi/vi_types.h"
#include "core/save_state/archive.h"
#include "os_settings.h"
#include "os_settings_identifiers.h"
#include <module_common/log.h>
#include <nxemu-module-spec/operating_system.h>

extern IModuleSettings * g_settings;

namespace Service::VI
{

ISystemDisplayService::ISystemDisplayService(
    Core::System& system_, std::shared_ptr<Container> container,
    std::shared_ptr<IApplicationDisplayService> application_service)
    : ServiceFramework{system_, "ISystemDisplayService"}, m_container{std::move(container)},
      m_application_service{std::move(application_service)}
{
    // clang-format off
    static const FunctionInfo functions[] = {
        {1200, nullptr, "GetZOrderCountMin"},
        {1202, nullptr, "GetZOrderCountMax"},
        {1203, nullptr, "GetDisplayLogicalResolution"},
        {1204, nullptr, "SetDisplayMagnification"},
        {2201, nullptr, "SetLayerPosition"},
        {2203, nullptr, "SetLayerSize"},
        {2204, C<&ISystemDisplayService::GetLayerZ>, "GetLayerZ"},
        {2205, C<&ISystemDisplayService::SetLayerZ>, "SetLayerZ"},
        {2207, C<&ISystemDisplayService::SetLayerVisibility>, "SetLayerVisibility"},
        {2209, nullptr, "SetLayerAlpha"},
        {2210, nullptr, "SetLayerPositionAndSize"},
        {2312, C<&ISystemDisplayService::CreateStrayLayer>, "CreateStrayLayer"},
        {2400, nullptr, "OpenIndirectLayer"},
        {2401, nullptr, "CloseIndirectLayer"},
        {2402, nullptr, "FlipIndirectLayer"},
        {3000, C<&ISystemDisplayService::ListDisplayModes>, "ListDisplayModes"},
        {3001, nullptr, "ListDisplayRgbRanges"},
        {3002, nullptr, "ListDisplayContentTypes"},
        {3200, C<&ISystemDisplayService::GetDisplayMode>, "GetDisplayMode"},
        {3201, nullptr, "SetDisplayMode"},
        {3202, nullptr, "GetDisplayUnderscan"},
        {3203, nullptr, "SetDisplayUnderscan"},
        {3204, nullptr, "GetDisplayContentType"},
        {3205, nullptr, "SetDisplayContentType"},
        {3206, nullptr, "GetDisplayRgbRange"},
        {3207, nullptr, "SetDisplayRgbRange"},
        {3208, nullptr, "GetDisplayCmuMode"},
        {3209, nullptr, "SetDisplayCmuMode"},
        {3210, nullptr, "GetDisplayContrastRatio"},
        {3211, nullptr, "SetDisplayContrastRatio"},
        {3214, nullptr, "GetDisplayGamma"},
        {3215, nullptr, "SetDisplayGamma"},
        {3216, nullptr, "GetDisplayCmuLuma"},
        {3217, nullptr, "SetDisplayCmuLuma"},
        {3218, nullptr, "SetDisplayCrcMode"},
        {6013, nullptr, "GetLayerPresentationSubmissionTimestamps"},
        {8225, C<&ISystemDisplayService::GetSharedBufferMemoryHandleId>, "GetSharedBufferMemoryHandleId"},
        {8250, C<&ISystemDisplayService::OpenSharedLayer>, "OpenSharedLayer"},
        {8251, nullptr, "CloseSharedLayer"},
        {8252, C<&ISystemDisplayService::ConnectSharedLayer>, "ConnectSharedLayer"},
        {8253, nullptr, "DisconnectSharedLayer"},
        {8254, C<&ISystemDisplayService::AcquireSharedFrameBuffer>, "AcquireSharedFrameBuffer"},
        {8255, C<&ISystemDisplayService::PresentSharedFrameBuffer>, "PresentSharedFrameBuffer"},
        {8256, C<&ISystemDisplayService::GetSharedFrameBufferAcquirableEvent>, "GetSharedFrameBufferAcquirableEvent"},
        {8257, nullptr, "FillSharedFrameBufferColor"},
        {8258, C<&ISystemDisplayService::CancelSharedFrameBuffer>, "CancelSharedFrameBuffer"},
        {9000, nullptr, "GetDp2hdmiController"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

ISystemDisplayService::~ISystemDisplayService() = default;

Result ISystemDisplayService::GetLayerZ(Out<int64_t> out_z_value, uint64_t layer_id)
{
    LOG_DEBUG(Service_VI, "called. layer_id={}", layer_id);

    int32_t z_value{};
    R_TRY(m_container->GetLayerZIndex(layer_id, &z_value));
    *out_z_value = static_cast<int64_t>(z_value);
    R_SUCCEED();
}

Result ISystemDisplayService::SetLayerZ(uint64_t layer_id, int64_t z_value)
{
    LOG_DEBUG(Service_VI, "called. layer_id={}, z_value={}", layer_id, z_value);
    R_RETURN(m_container->SetLayerZIndex(layer_id, static_cast<int32_t>(z_value)));
}

Result ISystemDisplayService::SetLayerVisibility(bool visible, uint64_t layer_id)
{
    LOG_DEBUG(Service_VI, "called, layer_id={}, visible={}", layer_id, visible);
    R_RETURN(m_container->SetLayerVisibility(layer_id, visible));
}

Result ISystemDisplayService::CreateStrayLayer(
    Out<uint64_t> out_layer_id, Out<uint64_t> out_size,
    OutBuffer<BufferAttr_HipcMapAlias> out_native_window, uint32_t flags, uint64_t display_id)
{
    LOG_DEBUG(Service_VI, "called. flags={}, display_id={}", flags, display_id);
    R_RETURN(m_application_service->CreateStrayLayer(out_layer_id, out_size, out_native_window,
                                                      flags, display_id));
}

Result ISystemDisplayService::ListDisplayModes(Out<uint64_t> out_count, uint64_t display_id,OutArray<DisplayMode, BufferAttr_HipcMapAlias> out_display_modes)
{
    LOG_WARNING(Service_VI, "(STUBBED) called, display_id={}", display_id);

    if (!out_display_modes.empty())
    {
        out_display_modes[0] = {
            .width = 1920,
            .height = 1080,
            .refresh_rate = 60.f,
            .unknown = {},
        };
        *out_count = 1;
    }
    else
    {
        *out_count = 0;
    }

    R_SUCCEED();
}

Result ISystemDisplayService::GetDisplayMode(Out<DisplayMode> out_display_mode, uint64_t display_id)
{
    LOG_WARNING(Service_VI, "(STUBBED) called, display_id={}", display_id);

    const bool is_docked = osSettings.use_docked_mode == DockedMode::Docked;
    if (is_docked)
    {
        out_display_mode->width = static_cast<uint32_t>(DisplayResolution::DockedWidth);
        out_display_mode->height = static_cast<uint32_t>(DisplayResolution::DockedHeight);
    }
    else
    {
        out_display_mode->width = static_cast<uint32_t>(DisplayResolution::UndockedWidth);
        out_display_mode->height = static_cast<uint32_t>(DisplayResolution::UndockedHeight);
    }

    out_display_mode->refresh_rate = 60.f; // This wouldn't seem to be correct for 30 fps games.
    out_display_mode->unknown = 0;

    R_SUCCEED();
}

Result ISystemDisplayService::GetSharedBufferMemoryHandleId(Out<int32_t> out_nvmap_handle, Out<uint64_t> out_size, OutLargeData<SharedMemoryPoolLayout, BufferAttr_HipcMapAlias> out_pool_layout, uint64_t buffer_id, ClientAppletResourceUserId aruid)
{
    LOG_INFO(Service_VI, "called. buffer_id={}, aruid={:#x}", buffer_id, aruid.pid);
    R_RETURN(m_container->GetSharedBufferManager()->GetSharedBufferMemoryHandleId(out_size, out_nvmap_handle, out_pool_layout, buffer_id, aruid.pid));
}

Result ISystemDisplayService::OpenSharedLayer(uint64_t layer_id)
{
    LOG_INFO(Service_VI, "(STUBBED) called. layer_id={}", layer_id);
    R_SUCCEED();
}

Result ISystemDisplayService::ConnectSharedLayer(uint64_t layer_id)
{
    LOG_INFO(Service_VI, "(STUBBED) called. layer_id={}", layer_id);
    R_SUCCEED();
}

Result ISystemDisplayService::AcquireSharedFrameBuffer(Out<android::Fence> out_fence, Out<std::array<int32_t, 4>> out_slots, Out<int64_t> out_target_slot, uint64_t layer_id)
{
    LOG_DEBUG(Service_VI, "called");
    R_RETURN(m_container->GetSharedBufferManager()->AcquireSharedFrameBuffer(out_fence, *out_slots, out_target_slot, layer_id));
}

Result ISystemDisplayService::PresentSharedFrameBuffer(android::Fence fence, Common::Rectangle<int32_t> crop_region, uint32_t window_transform, int32_t swap_interval, uint64_t layer_id, int64_t surface_id)
{
    LOG_DEBUG(Service_VI, "called");
    R_RETURN(m_container->GetSharedBufferManager()->PresentSharedFrameBuffer(fence, crop_region, window_transform, swap_interval, layer_id, surface_id));
}

Result ISystemDisplayService::GetSharedFrameBufferAcquirableEvent(OutCopyHandle<Kernel::KReadableEvent> out_event, uint64_t layer_id)
{
    LOG_DEBUG(Service_VI, "called");
    R_RETURN(m_container->GetSharedBufferManager()->GetSharedFrameBufferAcquirableEvent(out_event,
                                                                                        layer_id));
}

Result ISystemDisplayService::CancelSharedFrameBuffer(uint64_t layer_id, int64_t slot)
{
    LOG_DEBUG(Service_VI, "called");
    R_RETURN(m_container->GetSharedBufferManager()->CancelSharedFrameBuffer(layer_id, slot));
}

void ISystemDisplayService::Serialize(SaveState::Archive& ar) {
    ar.Shared(*m_container);
}

} // namespace Service::VI
