// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-FileCopyrightText: 2022 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/asserts.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include <nxemu-module-spec/video.h>

namespace Service::Nvidia::NvCore {

SyncpointManager::SyncpointManager(IVideo & video_) : video{video_} {
    constexpr uint32_t VBlank0SyncpointId{26};
    constexpr uint32_t VBlank1SyncpointId{27};

    // Reserve both vblank syncpoints as client managed as they use Continuous Mode
    // Refer to section 14.3.5.3 of the TRM for more information on Continuous Mode
    // https://github.com/Jetson-TX1-AndroidTV/android_kernel_jetson_tx1_hdmi_primary/blob/8f74a72394efb871cb3f886a3de2998cd7ff2990/drivers/gpu/host1x/drm/dc.c#L660
    ReserveSyncpoint(VBlank0SyncpointId, true);
    ReserveSyncpoint(VBlank1SyncpointId, true);

    for (uint32_t syncpoint_id : channel_syncpoints) {
        if (syncpoint_id) {
            ReserveSyncpoint(syncpoint_id, false);
        }
    }
}

SyncpointManager::~SyncpointManager() = default;

uint32_t SyncpointManager::ReserveSyncpoint(uint32_t id, bool client_managed) {
    auto& syncpoint = syncpoints.at(id);

    if (syncpoint.reserved) {
        ASSERT_MSG(false, "Requested syncpoint is in use");
        return 0;
    }

    syncpoint.reserved = true;
    syncpoint.interface_managed = client_managed;

    return id;
}

uint32_t SyncpointManager::FindFreeSyncpoint() {
    for (uint32_t i{1}; i < syncpoints.size(); i++) {
        if (!syncpoints[i].reserved) {
            return i;
        }
    }
    ASSERT_MSG(false, "Failed to find a free syncpoint!");
    return 0;
}

uint32_t SyncpointManager::AllocateSyncpoint(bool client_managed) {
    std::lock_guard lock(reservation_lock);
    const uint32_t id = FindFreeSyncpoint();
    if (id == 0) {
        return 0;
    }
    return ReserveSyncpoint(id, client_managed);
}

void SyncpointManager::FreeSyncpoint(uint32_t id) {
    if (id == 0) {
        return;
    }

    std::lock_guard lock(reservation_lock);
    auto& syncpoint = syncpoints.at(id);
    ASSERT(syncpoint.reserved);
    syncpoint.reserved = false;
}

bool SyncpointManager::IsSyncpointAllocated(uint32_t id) const {
    return (id < SyncpointCount) && syncpoints[id].reserved;
}

bool SyncpointManager::HasSyncpointExpired(uint32_t id, uint32_t threshold) const {
    const SyncpointInfo& syncpoint{syncpoints.at(id)};

    // If the interface manages counters then we don't keep track of the maximum value as it handles
    // sanity checking the values then
    if (syncpoint.interface_managed) {
        return static_cast<int32_t>(syncpoint.counter_min - threshold) >= 0;
    } else {
        return (syncpoint.counter_max - threshold) >= (syncpoint.counter_min - threshold);
    }
}

uint32_t SyncpointManager::IncrementSyncpointMaxExt(uint32_t id, uint32_t amount) {
    auto& syncpoint = syncpoints.at(id);

    if (!syncpoint.reserved) {
        ASSERT(false);
        return 0;
    }

    return syncpoint.counter_max += amount;
}

void SyncpointManager::IncrementSyncpoint(uint32_t id) {
    auto& syncpoint = syncpoints.at(id);

    if (syncpoint.interface_managed) {
        ++syncpoint.counter_max;
    }

    video.HostSyncpointIncrement(id);
}

uint32_t SyncpointManager::ReadSyncpointValue(uint32_t id) {
    auto& syncpoint = syncpoints.at(id);
    syncpoint.counter_min = video.HostSyncpointValue(id);
    return syncpoint.counter_min;
}

uint32_t SyncpointManager::ReadSyncpointMaxValue(uint32_t id) const {
    return syncpoints.at(id).counter_max.load(std::memory_order_acquire);
}

bool SyncpointManager::PollSyncpoint(uint32_t id, uint32_t threshold, uint32_t* value) {
    if (value) {
        *value = 0;
    }

    if (HasSyncpointExpired(id, threshold)) {
        if (value) {
            *value = ReadSyncpointMinValue(id);
        }
        return true;
    }

    const uint32_t current = UpdateMin(id);
    if (HasSyncpointExpired(id, threshold)) {
        if (value) {
            *value = current;
        }
        return true;
    }

    return false;
}

uint32_t SyncpointManager::ReadSyncpointMinValue(uint32_t id) {
    return syncpoints.at(id).counter_min;
}

uint32_t SyncpointManager::UpdateMin(uint32_t id) {
    auto& syncpoint = syncpoints.at(id);

    syncpoint.counter_min = video.HostSyncpointValue(id);
    return syncpoint.counter_min;
}

NvFence SyncpointManager::GetSyncpointFence(uint32_t id) {
    auto& syncpoint = syncpoints.at(id);

    if (!syncpoint.reserved) {
        ASSERT(false);
        return NvFence{};
    }

    return {
        .id = static_cast<int32_t>(id),
        .value = syncpoint.counter_max,
    };
}

} // namespace Service::Nvidia::NvCore
