// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/query_cache/types.h"

namespace VideoCommon::IR {

struct QueryCommand {
    GPUVAddr gpu_addr;
    QueryType type;
    QueryPropertiesFlags flags;
    uint32_t payload;
    uint32_t subreport;
};

enum class SyncOperation { WaitForIdle, FragmentBarrier, TiledCacheBarrier, Signal, SignalAtDecode };

struct SyncCommand {
    SyncOperation operation;
    uint32_t value{};
};

} // namespace VideoCommon::IR
