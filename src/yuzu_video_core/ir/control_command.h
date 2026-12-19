// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "yuzu_video_core/query_cache/types.h"

namespace VideoCommon::IR {

struct QueryCommand {
    GPUVAddr gpu_addr;
    QueryType type;
    QueryPropertiesFlags flags;
    u32 payload;
    u32 subreport;
};

enum class SyncOperation { WaitForIdle, FragmentBarrier, TiledCacheBarrier, Signal, SignalAtDecode };

struct SyncCommand {
    SyncOperation operation;
    u32 value{};
};

} // namespace VideoCommon::IR
