// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/uuid.h"
#include <cstdint>
#include "core/hle/service/am/am_types.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"
#include <nxemu-module-spec/system_loader.h>

namespace Kernel {
class KReadableEvent;
}

namespace Service::AM {

struct Applet;
class IStorage;

class IApplicationFunctions final : public ServiceFramework<IApplicationFunctions> {
public:
    explicit IApplicationFunctions(Core::System& system_, std::shared_ptr<Applet> applet);
    ~IApplicationFunctions() override;

private:
    struct SaveDataSizeRequest {
        SaveDataType type;
        INSERT_PADDING_BYTES(7);
        Common::UUID user_id;
    };
    static_assert(sizeof(SaveDataSizeRequest) == 0x18);

    Result PopLaunchParameter(Out<SharedPointer<IStorage>> out_storage, LaunchParameterKind launch_parameter_kind);
    Result CreateApplicationAndRequestToStart(uint64_t application_id);
    Result EnsureSaveData(Out<uint64_t> out_size, Common::UUID user_id);
    Result GetDesiredLanguage(Out<uint64_t> out_language_code);
    Result SetTerminateResult(Result terminate_result);
    Result GetDisplayVersion(Out<DisplayVersion> out_display_version);
    Result ExtendSaveData(Out<uint64_t> out_required_size, SaveDataSizeRequest request, uint64_t normal_size, uint64_t journal_size);
    Result GetSaveDataSize(Out<uint64_t> out_normal_size, Out<uint64_t> out_journal_size, SaveDataSizeRequest request);
    Result CreateCacheStorage(Out<uint32_t> out_target_media, Out<uint64_t> out_required_size, uint16_t index, uint64_t normal_size, uint64_t journal_size);
    Result GetSaveDataSizeMax(Out<uint64_t> out_max_normal_size, Out<uint64_t> out_max_journal_size);
    Result GetCacheStorageMax(Out<uint32_t> out_cache_storage_index_max, Out<uint64_t> out_max_journal_size);
    Result BeginBlockingHomeButtonShortAndLongPressed(int64_t unused);
    Result EndBlockingHomeButtonShortAndLongPressed();
    Result BeginBlockingHomeButton(int64_t timeout_ns);
    Result EndBlockingHomeButton();
    Result NotifyRunning(Out<bool> out_became_running);
    Result GetPseudoDeviceId(Out<Common::UUID> out_pseudo_device_id);
    Result IsGamePlayRecordingSupported(Out<bool> out_is_game_play_recording_supported);
    Result InitializeGamePlayRecording(uint64_t transfer_memory_size, InCopyHandle<Kernel::KTransferMemory> transfer_memory_handle);
    Result SetMediaPlaybackStateForApplication(bool enabled);
    Result SetGamePlayRecordingState(GamePlayRecordingState game_play_recording_state);
    Result EnableApplicationCrashReport(bool enabled);
    Result InitializeApplicationCopyrightFrameBuffer(int32_t width, int32_t height, uint64_t transfer_memory_size, InCopyHandle<Kernel::KTransferMemory> transfer_memory_handle);
    Result SetApplicationCopyrightImage(int32_t x, int32_t y, int32_t width, int32_t height, WindowOriginMode window_origin_mode, InBuffer<BufferAttr_HipcMapTransferAllowsNonSecure | BufferAttr_HipcMapAlias> image_data);
    Result SetApplicationCopyrightVisibility(bool visible);
    Result QueryApplicationPlayStatistics(Out<int32_t> out_entries, OutArray<ApplicationPlayStatistics, BufferAttr_HipcMapAlias> out_play_statistics, InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids);
    Result QueryApplicationPlayStatisticsByUid(Out<int32_t> out_entries, OutArray<ApplicationPlayStatistics, BufferAttr_HipcMapAlias> out_play_statistics, Common::UUID user_id, InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids);
    Result ExecuteProgram(ProgramSpecifyKind kind, uint64_t value);
    Result ClearUserChannel();
    Result UnpopToUserChannel(SharedPointer<IStorage> storage);
    Result GetPreviousProgramIndex(Out<int32_t> out_previous_program_index);
    Result GetGpuErrorDetectedSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetFriendInvitationStorageChannelEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result TryPopFromFriendInvitationStorageChannel(Out<SharedPointer<IStorage>> out_storage);
    Result GetNotificationStorageChannelEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetHealthWarningDisappearedSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result SetHdcpAuthenticationActivated(bool activated);
    Result GetUnknownEvent210(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result Unknown320(Out<uint16_t> out);
    Result Unknown321(Out<uint8_t> out);
    Result Unknown330(Out<uint8_t> out);
    Result PrepareForJit();

    const std::shared_ptr<Applet> m_applet;
};

} // namespace Service::AM
