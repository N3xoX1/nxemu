// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/am/service/application_functions.h"
#include "nxemu-loader/core/file_sys/common_funcs.h"
#include "core/file_sys/errors.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/am/am_results.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/glue/glue_manager.h"
#include "core/hle/service/ns/application_manager_interface.h"
#include "core/hle/service/ns/service_getter_interface.h"
#include "core/hle/service/sm/sm.h"
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <common/uuid.h>
#include <array>
#include <cstdint>
#include <yuzu_common/logging/log.h>

namespace FileSys {

constexpr uint64_t GetUpdateTitleID(uint64_t base_title_id) {
    return base_title_id | 0x800;
}

}

namespace Service::AM {

IApplicationFunctions::IApplicationFunctions(Core::System& system_, std::shared_ptr<Applet> applet)
    : ServiceFramework{system_, "IApplicationFunctions"}, m_applet{std::move(applet)} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {1, D<&IApplicationFunctions::PopLaunchParameter>, "PopLaunchParameter"},
        {10, nullptr, "CreateApplicationAndPushAndRequestToStart"},
        {11, nullptr, "CreateApplicationAndPushAndRequestToStartForQuest"},
        {12, D<&IApplicationFunctions::CreateApplicationAndRequestToStart>, "CreateApplicationAndRequestToStart"},
        {13, nullptr, "CreateApplicationAndRequestToStartForQuest"},
        {14, nullptr, "CreateApplicationWithAttributeAndPushAndRequestToStartForQuest"},
        {15, nullptr, "CreateApplicationWithAttributeAndRequestToStartForQuest"},
        {20, D<&IApplicationFunctions::EnsureSaveData>, "EnsureSaveData"},
        {21, D<&IApplicationFunctions::GetDesiredLanguage>, "GetDesiredLanguage"},
        {22, D<&IApplicationFunctions::SetTerminateResult>, "SetTerminateResult"},
        {23, D<&IApplicationFunctions::GetDisplayVersion>, "GetDisplayVersion"},
        {24, nullptr, "GetLaunchStorageInfoForDebug"},
        {25, D<&IApplicationFunctions::ExtendSaveData>, "ExtendSaveData"},
        {26, D<&IApplicationFunctions::GetSaveDataSize>, "GetSaveDataSize"},
        {27, D<&IApplicationFunctions::CreateCacheStorage>, "CreateCacheStorage"},
        {28, D<&IApplicationFunctions::GetSaveDataSizeMax>, "GetSaveDataSizeMax"},
        {29, D<&IApplicationFunctions::GetCacheStorageMax>, "GetCacheStorageMax"},
        {30, D<&IApplicationFunctions::BeginBlockingHomeButtonShortAndLongPressed>, "BeginBlockingHomeButtonShortAndLongPressed"},
        {31, D<&IApplicationFunctions::EndBlockingHomeButtonShortAndLongPressed>, "EndBlockingHomeButtonShortAndLongPressed"},
        {32, D<&IApplicationFunctions::BeginBlockingHomeButton>, "BeginBlockingHomeButton"},
        {33, D<&IApplicationFunctions::EndBlockingHomeButton>, "EndBlockingHomeButton"},
        {34, nullptr, "SelectApplicationLicense"},
        {35, nullptr, "GetDeviceSaveDataSizeMax"},
        {36, nullptr, "GetLimitedApplicationLicense"},
        {37, nullptr, "GetLimitedApplicationLicenseUpgradableEvent"},
        {40, D<&IApplicationFunctions::NotifyRunning>, "NotifyRunning"},
        {50, D<&IApplicationFunctions::GetPseudoDeviceId>, "GetPseudoDeviceId"},
        {60, D<&IApplicationFunctions::SetMediaPlaybackStateForApplication>, "SetMediaPlaybackStateForApplication"},
        {65, D<&IApplicationFunctions::IsGamePlayRecordingSupported>, "IsGamePlayRecordingSupported"},
        {66, D<&IApplicationFunctions::InitializeGamePlayRecording>, "InitializeGamePlayRecording"},
        {67, D<&IApplicationFunctions::SetGamePlayRecordingState>, "SetGamePlayRecordingState"},
        {68, nullptr, "RequestFlushGamePlayingMovieForDebug"},
        {70, nullptr, "RequestToShutdown"},
        {71, nullptr, "RequestToReboot"},
        {72, nullptr, "RequestToSleep"},
        {80, nullptr, "ExitAndRequestToShowThanksMessage"},
        {90, D<&IApplicationFunctions::EnableApplicationCrashReport>, "EnableApplicationCrashReport"},
        {100, D<&IApplicationFunctions::InitializeApplicationCopyrightFrameBuffer>, "InitializeApplicationCopyrightFrameBuffer"},
        {101, D<&IApplicationFunctions::SetApplicationCopyrightImage>, "SetApplicationCopyrightImage"},
        {102, D<&IApplicationFunctions::SetApplicationCopyrightVisibility>, "SetApplicationCopyrightVisibility"},
        {110, D<&IApplicationFunctions::QueryApplicationPlayStatistics>, "QueryApplicationPlayStatistics"},
        {111, D<&IApplicationFunctions::QueryApplicationPlayStatisticsByUid>, "QueryApplicationPlayStatisticsByUid"},
        {120, D<&IApplicationFunctions::ExecuteProgram>, "ExecuteProgram"},
        {121, D<&IApplicationFunctions::ClearUserChannel>, "ClearUserChannel"},
        {122, D<&IApplicationFunctions::UnpopToUserChannel>, "UnpopToUserChannel"},
        {123, D<&IApplicationFunctions::GetPreviousProgramIndex>, "GetPreviousProgramIndex"},
        {124, nullptr, "EnableApplicationAllThreadDumpOnCrash"},
        {130, D<&IApplicationFunctions::GetGpuErrorDetectedSystemEvent>, "GetGpuErrorDetectedSystemEvent"},
        {131, nullptr, "SetDelayTimeToAbortOnGpuError"},
        {140, D<&IApplicationFunctions::GetFriendInvitationStorageChannelEvent>, "GetFriendInvitationStorageChannelEvent"},
        {141, D<&IApplicationFunctions::TryPopFromFriendInvitationStorageChannel>, "TryPopFromFriendInvitationStorageChannel"},
        {150, D<&IApplicationFunctions::GetNotificationStorageChannelEvent>, "GetNotificationStorageChannelEvent"},
        {151, nullptr, "TryPopFromNotificationStorageChannel"},
        {160, D<&IApplicationFunctions::GetHealthWarningDisappearedSystemEvent>, "GetHealthWarningDisappearedSystemEvent"},
        {170, D<&IApplicationFunctions::SetHdcpAuthenticationActivated>, "SetHdcpAuthenticationActivated"},
        {180, nullptr, "GetLaunchRequiredVersion"},
        {181, nullptr, "UpgradeLaunchRequiredVersion"},
        {190, nullptr, "SendServerMaintenanceOverlayNotification"},
        {200, nullptr, "GetLastApplicationExitReason"},
        {210, D<&IApplicationFunctions::GetUnknownEvent210>, "Unknown210"},
        {320, D<&IApplicationFunctions::Unknown320>, "Unknown320"},
        {321, D<&IApplicationFunctions::Unknown321>, "Unknown321"},
        {330, D<&IApplicationFunctions::Unknown330>, "Unknown330"},
        {500, nullptr, "StartContinuousRecordingFlushForDebug"},
        {1000, nullptr, "CreateMovieMaker"},
        {1001, D<&IApplicationFunctions::PrepareForJit>, "PrepareForJit"},
    };
    // clang-format on

    RegisterHandlers(functions);
}

IApplicationFunctions::~IApplicationFunctions() = default;

Result IApplicationFunctions::PopLaunchParameter(Out<SharedPointer<IStorage>> out_storage,
                                                 LaunchParameterKind launch_parameter_kind) {
    LOG_INFO(Service_AM, "called, kind={}", launch_parameter_kind);

    std::scoped_lock lk{m_applet->lock};

    auto& channel = launch_parameter_kind == LaunchParameterKind::UserChannel
                        ? m_applet->user_channel_launch_parameter
                        : m_applet->preselected_user_launch_parameter;

    if (channel.empty()) {
        LOG_WARNING(Service_AM, "Attempted to pop parameter {} but none was found!",
                    launch_parameter_kind);
        R_THROW(AM::ResultNoDataInChannel);
    }

    auto data = channel.back();
    channel.pop_back();

    *out_storage = std::make_shared<IStorage>(system, std::move(data));
    R_SUCCEED();
}

Result IApplicationFunctions::CreateApplicationAndRequestToStart(uint64_t application_id) {
    LOG_INFO(Service_AM, "called, application_id={:016X} current_program_id={:016X}",
             application_id, m_applet->program_id);

    // ApplicationId=0 requests a relaunch of the current application. Route this through
    // RestartProgram so NXEmu preserves the current program index instead of forcing index 0.
    if (application_id == 0) {
        R_RETURN(ExecuteProgram(ProgramSpecifyKind::RestartProgram, 0));
    }

    // An ApplicationId from the same base title selects a program in the current content.
    const uint64_t application_base_id = FileSys::GetBaseTitleID(application_id);
    const uint64_t current_base_id = FileSys::GetBaseTitleID(m_applet->program_id);
    if (application_base_id == current_base_id) {
        const uint64_t program_index = application_id - application_base_id;
        R_RETURN(ExecuteProgram(ProgramSpecifyKind::ExecuteProgram, program_index));
    }

    // A different base title would require resolving ApplicationId to another installed
    // content path, which the current NXEmu ExecuteProgram frontend contract cannot do.
    LOG_ERROR(Service_AM, "Launching a different application ({:016X}) is not implemented!",
              application_id);
    R_THROW(ResultUnknown);
}

Result IApplicationFunctions::EnsureSaveData(Out<uint64_t> out_size, Common::UUID user_id)
{
    LOG_INFO(Service_AM, "called, uid={}", user_id.FormattedString());

    ISystemloader & loader = system.GetSystemloader();
    SaveDataAttribute attribute{};
    attribute.program_id = m_applet->program_id;
    static_assert(sizeof(attribute.user_id) == sizeof(user_id.uuid));
    memcpy(&attribute.user_id, user_id.uuid.data(), sizeof(attribute.user_id));
    attribute.type = SaveDataType::Account;

    IVirtualDirectoryPtr save_data;
    bool opened = ISaveDataControllerPtr(loader.FileSystemController().OpenSaveDataController())->CreateSaveData(save_data.GetAddressForSet(), SaveDataSpaceId::User, attribute);
    R_TRY(opened ? ResultSuccess : FileSys::ResultTargetNotFound);
    *out_size = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::GetDesiredLanguage(Out<uint64_t> out_language_code)
{
    // FIXME: all of this stuff belongs to ns
    // TODO(bunnei): This should be configurable
    LOG_DEBUG(Service_AM, "called");

    // Get supported languages from NACP, if possible
    // Default to 0 (all languages supported)
    uint32_t supported_languages = 0;

    ISystemloader & loader = system.GetSystemloader();
    IFileSysNACPPtr metadata(loader.GetPMControlMetadata(m_applet->program_id));
    if (!metadata)
    {
        metadata = loader.GetPMControlMetadata(FileSys::GetUpdateTitleID(m_applet->program_id));
    }

    if (metadata) {
        supported_languages = metadata->GetSupportedLanguages();
    }

    // Call IApplicationManagerInterface implementation.
    auto& service_manager = system.ServiceManager();
    auto ns_am2 = service_manager.GetService<NS::IServiceGetterInterface>("ns:am2");

    std::shared_ptr<NS::IApplicationManagerInterface> app_man;
    R_TRY(ns_am2->GetApplicationManagerInterface(&app_man));

    // Get desired application language
    NS::ApplicationLanguage desired_language{};
    R_TRY(app_man->GetApplicationDesiredLanguage(&desired_language, supported_languages));

    // Convert to settings language code.
    R_TRY(app_man->ConvertApplicationLanguageToLanguageCode(out_language_code, desired_language));

    LOG_DEBUG(Service_AM, "got desired_language={:016X}", *out_language_code);
    R_SUCCEED();
}

Result IApplicationFunctions::SetTerminateResult(Result terminate_result)
{
    LOG_INFO(Service_AM, "(STUBBED) called, result={:#x} ({}-{})", terminate_result.GetInnerValue(), static_cast<uint32_t>(terminate_result.GetModule()) + 2000, terminate_result.GetDescription());

    std::scoped_lock lk{m_applet->lock};
    m_applet->terminate_result = terminate_result;

    R_SUCCEED();
}

Result IApplicationFunctions::GetDisplayVersion(Out<DisplayVersion> out_display_version)
{
    LOG_DEBUG(Service_AM, "called");

    ISystemloader & loader = system.GetSystemloader();
    IFileSysNACPPtr metadata(loader.GetPMControlMetadata(m_applet->program_id));
    if (!metadata)
    {
        metadata = loader.GetPMControlMetadata(FileSys::GetUpdateTitleID(m_applet->program_id));
    }

    if (metadata)
    {
        std::string version(metadata->GetVersionString());
        std::memcpy(out_display_version->string.data(), version.data(), std::min(version.size(), out_display_version->string.size()));
    }
    else
    {
        static constexpr char default_version[]{ "1.0.0" };
        std::memcpy(out_display_version->string.data(), default_version, sizeof(default_version));
    }
    out_display_version->string[out_display_version->string.size() - 1] = '\0';
    R_SUCCEED();
}

Result IApplicationFunctions::ExtendSaveData(Out<uint64_t> out_required_size, SaveDataSizeRequest request, uint64_t normal_size, uint64_t journal_size)
{
    LOG_DEBUG(Service_AM, "called with type={} user_id={} normal={:#x} journal={:#x}", (uint8_t)request.type, request.user_id.FormattedString(), normal_size, journal_size);

    const std::array<uint64_t, 2> userId = request.user_id.AsU128();
    ISaveDataControllerPtr(system.GetSystemloader().FileSystemController().OpenSaveDataController())->WriteSaveDataSize(request.type, m_applet->program_id, userId[1], userId[0], {normal_size, journal_size});

    // The following value is used to indicate the amount of space remaining on failure
    // due to running out of space. Since we always succeed, this should be 0.
    *out_required_size = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::GetSaveDataSize(Out<uint64_t> out_normal_size, Out<uint64_t> out_journal_size, SaveDataSizeRequest request)
{
    LOG_DEBUG(Service_AM, "called with type={} user_id={}", (uint8_t)request.type, request.user_id.FormattedString());

    const std::array<uint64_t, 2> userId = request.user_id.AsU128();
    const SaveDataSize size = ISaveDataControllerPtr(system.GetSystemloader().FileSystemController().OpenSaveDataController())->ReadSaveDataSize(request.type, m_applet->program_id, userId[1], userId[0]);

    *out_normal_size = size.normal;
    *out_journal_size = size.journal;
    R_SUCCEED();
}

Result IApplicationFunctions::CreateCacheStorage(Out<uint32_t> out_target_media, Out<uint64_t> out_required_size, uint16_t index, uint64_t normal_size, uint64_t journal_size)
{
    LOG_WARNING(Service_AM, "(STUBBED) called with index={} size={:#x} journal_size={:#x}", index, normal_size, journal_size);
    *out_target_media = 1; // Nand
    *out_required_size = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::GetSaveDataSizeMax(Out<uint64_t> out_max_normal_size,
                                                 Out<uint64_t> out_max_journal_size) {
    LOG_WARNING(Service_AM, "(STUBBED) called");

    *out_max_normal_size = 0xFFFFFFF;
    *out_max_journal_size = 0xFFFFFFF;

    R_SUCCEED();
}

Result IApplicationFunctions::GetCacheStorageMax(Out<uint32_t> out_cache_storage_index_max, Out<uint64_t> out_max_journal_size)
{
    LOG_DEBUG(Service_AM, "called");

    ISystemloader& loader = system.GetSystemloader();
    IFileSysNACPPtr metadata(loader.GetPMControlMetadata(m_applet->program_id));
    if (!metadata)
    {
        metadata = loader.GetPMControlMetadata(FileSys::GetUpdateTitleID(m_applet->program_id));
    }
    R_UNLESS(metadata, FileSys::ResultTargetNotFound);

    *out_cache_storage_index_max = static_cast<uint32_t>(metadata->GetCacheStorageMaxIndex());
    *out_max_journal_size = metadata->GetCacheStorageDataAndJournalMaxSize();

    R_SUCCEED();
}

Result IApplicationFunctions::BeginBlockingHomeButtonShortAndLongPressed(int64_t unused)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->home_button_long_pressed_blocked = true;
    m_applet->home_button_short_pressed_blocked = true;

    R_SUCCEED();
}

Result IApplicationFunctions::EndBlockingHomeButtonShortAndLongPressed()
{
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->home_button_long_pressed_blocked = false;
    m_applet->home_button_short_pressed_blocked = false;

    R_SUCCEED();
}

Result IApplicationFunctions::BeginBlockingHomeButton(int64_t timeout_ns)
{
    LOG_WARNING(Service_AM, "(STUBBED) called, timeout_ns={}", timeout_ns);

    std::scoped_lock lk{m_applet->lock};
    m_applet->home_button_long_pressed_blocked = true;
    m_applet->home_button_short_pressed_blocked = true;
    m_applet->home_button_double_click_enabled = true;

    R_SUCCEED();
}

Result IApplicationFunctions::EndBlockingHomeButton()
{
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->home_button_long_pressed_blocked = false;
    m_applet->home_button_short_pressed_blocked = false;
    m_applet->home_button_double_click_enabled = false;

    R_SUCCEED();
}

Result IApplicationFunctions::NotifyRunning(Out<bool> out_became_running)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_became_running = true;
    R_SUCCEED();
}

Result IApplicationFunctions::GetPseudoDeviceId(Out<Common::UUID> out_pseudo_device_id)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_pseudo_device_id = {};
    R_SUCCEED();
}

Result IApplicationFunctions::IsGamePlayRecordingSupported(Out<bool> out_is_game_play_recording_supported)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_is_game_play_recording_supported = m_applet->game_play_recording_supported;
    R_SUCCEED();
}

Result IApplicationFunctions::InitializeGamePlayRecording(
    uint64_t transfer_memory_size, InCopyHandle<Kernel::KTransferMemory> transfer_memory_handle) {
    LOG_WARNING(Service_AM, "(STUBBED) called");
    R_SUCCEED();
}

Result IApplicationFunctions::SetMediaPlaybackStateForApplication(bool enabled) {
    LOG_WARNING(Service_AM, "(STUBBED) called, enabled={}", enabled);
    std::scoped_lock lk{m_applet->lock};
    m_applet->media_playback_state = enabled;
    R_SUCCEED();
}

Result IApplicationFunctions::SetGamePlayRecordingState(GamePlayRecordingState game_play_recording_state)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->game_play_recording_state = game_play_recording_state;

    R_SUCCEED();
}

Result IApplicationFunctions::EnableApplicationCrashReport(bool enabled)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->application_crash_report_enabled = enabled;

    R_SUCCEED();
}

Result IApplicationFunctions::InitializeApplicationCopyrightFrameBuffer(int32_t width, int32_t height, uint64_t transfer_memory_size, InCopyHandle<Kernel::KTransferMemory> transfer_memory_handle)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    R_SUCCEED();
}

Result IApplicationFunctions::SetApplicationCopyrightImage(int32_t x, int32_t y, int32_t width, int32_t height, WindowOriginMode window_origin_mode, InBuffer<BufferAttr_HipcMapTransferAllowsNonSecure | BufferAttr_HipcMapAlias> image_data)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    R_SUCCEED();
}

Result IApplicationFunctions::SetApplicationCopyrightVisibility(bool visible)
{
    LOG_WARNING(Service_AM, "(STUBBED) called, is_visible={}", visible);
    R_SUCCEED();
}

Result IApplicationFunctions::QueryApplicationPlayStatistics(Out<int32_t> out_entries, OutArray<ApplicationPlayStatistics, BufferAttr_HipcMapAlias> out_play_statistics, InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_entries = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::QueryApplicationPlayStatisticsByUid(Out<int32_t> out_entries, OutArray<ApplicationPlayStatistics, BufferAttr_HipcMapAlias> out_play_statistics, Common::UUID user_id, InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_entries = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::ExecuteProgram(ProgramSpecifyKind kind, uint64_t value)
{
    LOG_DEBUG(Service_AM, "called, kind={}, value={}", kind, value);
    ASSERT(kind == ProgramSpecifyKind::ExecuteProgram || kind == ProgramSpecifyKind::RestartProgram);

    // RestartProgram carries value=0 on HOS/libnx, but it means restart the *current* program.
    // NXEmu's frontend callback takes an explicit program index, so preserve the current index
    // instead of forwarding the command value and accidentally falling back to program 0.
    const auto program_index = kind == ProgramSpecifyKind::RestartProgram
                                   ? static_cast<uint64_t>(m_applet->program_index)
                                   : value;

    // Copy user channel ownership into the system so that it will be preserved.
    system.GetUserChannel() = m_applet->user_channel_launch_parameter;
    system.ExecuteProgram(program_index);
    R_SUCCEED();
}

Result IApplicationFunctions::ClearUserChannel()
{
    LOG_DEBUG(Service_AM, "called");
    m_applet->user_channel_launch_parameter.clear();
    R_SUCCEED();
}

Result IApplicationFunctions::UnpopToUserChannel(SharedPointer<IStorage> storage)
{
    LOG_DEBUG(Service_AM, "called");
    m_applet->user_channel_launch_parameter.push_back(storage->GetData());
    R_SUCCEED();
}

Result IApplicationFunctions::GetPreviousProgramIndex(Out<int32_t> out_previous_program_index)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_previous_program_index = m_applet->previous_program_index;
    R_SUCCEED();
}

Result IApplicationFunctions::GetGpuErrorDetectedSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event)
{
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out_event = m_applet->gpu_error_detected_event.GetHandle();
    R_SUCCEED();
}

Result IApplicationFunctions::GetFriendInvitationStorageChannelEvent(OutCopyHandle<Kernel::KReadableEvent> out_event)
{
    LOG_DEBUG(Service_AM, "called");
    *out_event = m_applet->friend_invitation_storage_channel_event.GetHandle();
    R_SUCCEED();
}

Result IApplicationFunctions::TryPopFromFriendInvitationStorageChannel(Out<SharedPointer<IStorage>> out_storage)
{
    // Games poll this every frame; there are never friend invitations to deliver.
    LOG_DEBUG(Service_AM, "(STUBBED) called");
    R_THROW(AM::ResultNoDataInChannel);
}

Result IApplicationFunctions::GetNotificationStorageChannelEvent(OutCopyHandle<Kernel::KReadableEvent> out_event)
{
    LOG_DEBUG(Service_AM, "called");
    *out_event = m_applet->notification_storage_channel_event.GetHandle();
    R_SUCCEED();
}

Result IApplicationFunctions::GetHealthWarningDisappearedSystemEvent(
    OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_AM, "called");
    *out_event = m_applet->health_warning_disappeared_system_event.GetHandle();
    R_SUCCEED();
}

Result IApplicationFunctions::SetHdcpAuthenticationActivated(bool activated) {
    LOG_DEBUG(Service_AM, "called, activated={}", activated);

    bool state_changed{};
    {
        std::scoped_lock lk{m_applet->lock};
        // HOS AM/OMM analysis maps OMM HDCP states 0..4 to AM states {0, 1, 1, 0, 2}.
        // NXEmu does not model the HDMI/OMM handshake, so keep the public state machine minimal:
        // disabled -> 0, enabled -> 2 (virtual authentication succeeds immediately).
        const int32_t new_state = activated ? 2 : 0;
        state_changed = m_applet->hdcp_authentication_state != new_state;
        m_applet->hdcp_authentication_state = new_state;
    }

    if (state_changed) {
        m_applet->hdcp_authentication_state_changed_event.Signal();
    }

    R_SUCCEED();
}

Result IApplicationFunctions::GetUnknownEvent210(
    OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_AM, "called");
    // The producer for this HOS 20.0.0+ event is still unknown. Expose a stable event object
    // without inventing a signal source.
    *out_event = m_applet->unknown_event.GetHandle();
    R_SUCCEED();
}

Result IApplicationFunctions::Unknown320(Out<uint16_t> out) {
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::Unknown321(Out<uint8_t> out) {
    LOG_WARNING(Service_AM, "(STUBBED) called");
    *out = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::Unknown330(Out<uint8_t> out) {
    LOG_DEBUG(Service_AM, "called");
    *out = 0;
    R_SUCCEED();
}

Result IApplicationFunctions::PrepareForJit() {
    LOG_WARNING(Service_AM, "(STUBBED) called");

    std::scoped_lock lk{m_applet->lock};
    m_applet->jit_service_launched = true;

    R_SUCCEED();
}

} // namespace Service::AM
