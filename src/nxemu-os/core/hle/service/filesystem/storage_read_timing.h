// SPDX-FileCopyrightText: 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <utility>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/cmif_serialization.h"
#include "nxemu-module-spec/system_loader.h"

namespace Service::FileSystem
{

template <typename ReadHandler>
void ReplyWithStorageReadTiming(Core::System & system, HLERequestContext & ctx, ReadHandler && read)
{
    auto & loader = system.GetSystemloader();
    StorageReadTraffic before{};
    loader.GetBackingReadTraffic(&before);
    const uint64_t start = static_cast<uint64_t>(system.CoreTiming().GetGlobalTimeNs().count());
    // An open NVDEC session means a video is playing: its stream reads take game card time.
    const bool video_decoding = system.GetNVDECActive();
    std::forward<ReadHandler>(read)();
    StorageReadTraffic after{};
    loader.GetBackingReadTraffic(&after);
    for (size_t domain = 0; domain < static_cast<size_t>(StorageReadDomain::Count); ++domain)
    {
        const auto bytes = after.bytes[domain] - before.bytes[domain];
        if (bytes)
        {
            const auto deadline = system.CoreTiming().ReserveStorageRead(static_cast<StorageReadDomain>(domain), start, bytes, video_decoding);
            ctx.SetCompletionTime(std::max(ctx.GetCompletionTime(), deadline));
        }
    }
}

} // namespace Service::FileSystem
