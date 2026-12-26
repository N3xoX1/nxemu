// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/ns/ns_types.h"
#include "core/hle/service/service.h"

namespace Service::NS {

class IContentManagementInterface final : public ServiceFramework<IContentManagementInterface> {
public:
    explicit IContentManagementInterface(Core::System& system_);
    ~IContentManagementInterface() override;

public:
    Result CheckSdCardMountStatus();
    Result GetTotalSpaceSize(Out<int64_t> out_total_space_size, uint64_t storage_id);
    Result GetFreeSpaceSize(Out<int64_t> out_free_space_size, uint64_t storage_id);
    Result Unknown71(Out<uint64_t> out_value_a, Out<uint64_t> out_value_b, uint8_t flag);
};

} // namespace Service::NS
