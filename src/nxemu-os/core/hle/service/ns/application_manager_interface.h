// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/ns/language.h"
#include "core/hle/service/ns/ns_types.h"
#include "core/hle/service/os/event.h"
#include "core/hle/service/service.h"

namespace Service::NS {

class IApplicationManagerInterface final : public ServiceFramework<IApplicationManagerInterface> {
public:
    explicit IApplicationManagerInterface(Core::System& system_);
    ~IApplicationManagerInterface() override;
    void GetApplicationControlDataRequest(HLERequestContext& ctx);
    Result Unknown4105();

    Result GetApplicationControlData(OutBuffer<BufferAttr_HipcMapAlias> out_buffer,
                                     Out<uint32_t> out_actual_size,
                                     ApplicationControlSource application_control_source,
                                     uint64_t application_id);
    Result GetApplicationDesiredLanguage(Out<ApplicationLanguage> out_desired_language,
                                         uint32_t supported_languages);
    Result ConvertApplicationLanguageToLanguageCode(Out<uint64_t> out_language_code,
                                                    ApplicationLanguage application_language);
    Result ListApplicationRecord(OutArray<ApplicationRecord, BufferAttr_HipcMapAlias> out_records,
                                 Out<int32_t> out_count, int32_t offset);
    Result GetApplicationRecordUpdateSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetGameCardMountFailureEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result IsAnyApplicationEntityInstalled(Out<bool> out_is_any_application_entity_installed);
    Result GetApplicationView(
        OutArray<ApplicationView, BufferAttr_HipcMapAlias> out_application_views,
        InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids);
    Result GetApplicationViewWithPromotionInfo(
        OutArray<ApplicationViewWithPromotionInfo, BufferAttr_HipcMapAlias> out_application_views,
        InArray<uint64_t, BufferAttr_HipcMapAlias> application_ids);
    Result GetApplicationRightsOnClient(
        OutArray<ApplicationRightsOnClient, BufferAttr_HipcMapAlias> out_rights, Out<uint32_t> out_count,
        uint32_t flags, uint64_t application_id, Uid account_id);
    Result CheckSdCardMountStatus();
    Result GetTotalSpaceSize(Out<int64_t> out_total_space_size, uint64_t storage_id);
    Result GetFreeSpaceSize(Out<int64_t> out_free_space_size, uint64_t storage_id);
    Result GetSdCardMountStatusChangedEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetGameCardUpdateDetectionEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result ResumeAll();
    Result GetStorageSize(Out<int64_t> out_total_space_size, Out<int64_t> out_free_space_size,
                          uint8_t storage_id);
    Result TouchApplication(uint64_t application_id);
    Result IsApplicationUpdateRequested(Out<bool> out_update_required, Out<uint32_t> out_update_version,
                                        uint64_t application_id);
    Result CheckApplicationLaunchVersion(uint64_t application_id);
    Result GetApplicationTerminateResult(Out<Result> out_result, uint64_t application_id);
};

} // namespace Service::NS
