// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_common/common_funcs.h"
#include "yuzu_common/logging/log.h"
#include "core/core.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/ns/content_management_interface.h"
#include "core/hle/service/ns/ns_types.h"
#include <nxemu-module-spec/system_loader.h>

namespace Service::NS {

IContentManagementInterface::IContentManagementInterface(Core::System& system_)
    : ServiceFramework{system_, "IContentManagementInterface"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {43, D<&IContentManagementInterface::CheckSdCardMountStatus>, "CheckSdCardMountStatus"},
        {47, D<&IContentManagementInterface::GetTotalSpaceSize>, "GetTotalSpaceSize"},
        {48, D<&IContentManagementInterface::GetFreeSpaceSize>, "GetFreeSpaceSize"},
        {71, D<&IContentManagementInterface::Unknown71>, "Unknown71"}, // 20.1.0+
        {600, nullptr, "CountApplicationContentMeta"},
        {601, nullptr, "ListApplicationContentMetaStatus"},
        {605, nullptr, "ListApplicationContentMetaStatusWithRightsCheck"},
        {607, nullptr, "IsAnyApplicationRunning"},
    };
    // clang-format on

    RegisterHandlers(functions);
}

IContentManagementInterface::~IContentManagementInterface() = default;

Result IContentManagementInterface::CheckSdCardMountStatus() {
    LOG_WARNING(Service_NS, "(STUBBED) called");
    R_SUCCEED();
}

Result IContentManagementInterface::GetTotalSpaceSize(Out<int64_t> out_total_space_size,
                                                      uint64_t storage_id) {
    LOG_DEBUG(Service_NS, "called, storage_id={}", storage_id);

    if (storage_id > static_cast<uint64_t>(StorageId::SdCard)) {
        *out_total_space_size = 0;
        R_SUCCEED();
    }

    *out_total_space_size = static_cast<int64_t>(system.GetSystemloader()
                                                 .FileSystemController()
                                                 .GetTotalSpaceSize(static_cast<StorageId>(storage_id)));
    R_SUCCEED();
}

Result IContentManagementInterface::GetFreeSpaceSize(Out<int64_t> out_free_space_size,
                                                     uint64_t storage_id) {
    LOG_DEBUG(Service_NS, "called, storage_id={}", storage_id);

    if (storage_id > static_cast<uint64_t>(StorageId::SdCard)) {
        *out_free_space_size = 0;
        R_SUCCEED();
    }

    *out_free_space_size = static_cast<int64_t>(system.GetSystemloader()
                                                .FileSystemController()
                                                .GetFreeSpaceSize(static_cast<StorageId>(storage_id)));
    R_SUCCEED();
}

// Called by the firmware 23 error applet for each storage. Eden returns zeros too.
Result IContentManagementInterface::Unknown71(Out<uint64_t> out_value_a, Out<uint64_t> out_value_b,
                                              uint8_t flag) {
    LOG_DEBUG(Service_NS, "(STUBBED) called, flag={:02X}", flag);
    *out_value_a = 0;
    *out_value_b = 0;
    R_SUCCEED();
}

} // namespace Service::NS
