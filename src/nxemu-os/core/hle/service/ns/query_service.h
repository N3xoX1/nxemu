// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/uuid.h"
#include <cstdint>
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/ns/ns_types.h"
#include "core/hle/service/service.h"

namespace Service::NS {

struct PlayStatistics {
    uint64_t application_id{};
    uint32_t first_entry_index{};
    uint32_t first_timestamp_user{};
    uint32_t first_timestamp_network{};
    uint32_t last_entry_index{};
    uint32_t last_timestamp_user{};
    uint32_t last_timestamp_network{};
    uint32_t play_time_in_minutes{};
    uint32_t total_launches{};
};
static_assert(sizeof(PlayStatistics) == 0x28, "PlayStatistics is an invalid size");

class IQueryService final : public ServiceFramework<IQueryService> {
public:
    explicit IQueryService(Core::System& system_);
    ~IQueryService() override;

private:
    Result QueryPlayStatisticsByApplicationIdAndUserAccountId(
        Out<PlayStatistics> out_play_statistics, bool unknown, uint64_t application_id, Uid account_id);
};

} // namespace Service::NS
