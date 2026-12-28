// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <semaphore>
#include "yuzu_video_core/host1x/syncpoint_manager.h"

namespace Tegra {

namespace Host1x {

uint32_t SyncpointManager::RegisterAction(
    std::atomic<uint32_t>& syncpoint, std::list<RegisteredAction>& action_storage, uint32_t expected_value,
    std::function<void()>&& action) {
    if (HasReached(syncpoint.load(std::memory_order_acquire), expected_value)) {
        action();
        return {};
    }

    std::unique_lock lk(guard);
    if (HasReached(syncpoint.load(std::memory_order_relaxed), expected_value)) {
        action();
        return {};
    }
    std::list<RegisteredAction>::iterator it = action_storage.begin();
    while (it != action_storage.end()) {
        if (HasReached(it->expected_value, expected_value)) {
            break;
        }
        ++it;
    }
    uint32_t action_id = next_action_id.fetch_add(1);
    action_storage.emplace(it, expected_value, action_id, std::move(action));
    return action_id;
}

void SyncpointManager::RegisterCompletionAction(uint32_t syncpoint_id, uint32_t expected_value,
                                                std::function<void()>&& action) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        action();
        return;
    }
    RegisterAction(syncpoints_completed[syncpoint_id], completion_action_storage[syncpoint_id], expected_value,
                   std::move(action));
}

void SyncpointManager::DeregisterAction(std::list<RegisteredAction>& action_storage,
                                        uint32_t handle) {
    std::unique_lock lk(guard);
    for (std::list<RegisteredAction>::iterator it = action_storage.begin(); it != action_storage.end(); it++) {
        if (it->action_id == handle) {
            action_storage.erase(it);
            return;
        }
    }
}

void SyncpointManager::DeregisterGuestAction(uint32_t syncpoint_id, uint32_t handle) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    DeregisterAction(guest_action_storage[syncpoint_id], handle);
}

void SyncpointManager::DeregisterHostAction(uint32_t syncpoint_id, uint32_t handle) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    DeregisterAction(host_action_storage[syncpoint_id], handle);
}

void SyncpointManager::IncrementGuest(uint32_t syncpoint_id) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Increment(syncpoints_guest[syncpoint_id], wait_guest_cv, guest_action_storage[syncpoint_id]);
}

void SyncpointManager::IncrementHost(uint32_t syncpoint_id) {
    IncrementHostAtDecode(syncpoint_id);
    IncrementCompleted(syncpoint_id);
}

void SyncpointManager::IncrementHostAtDecode(uint32_t syncpoint_id) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Increment(syncpoints_host[syncpoint_id], wait_host_cv, host_action_storage[syncpoint_id]);
}

void SyncpointManager::IncrementCompleted(uint32_t syncpoint_id) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Increment(syncpoints_completed[syncpoint_id], wait_completed_cv, completion_action_storage[syncpoint_id]);
}

bool SyncpointManager::WaitHost(uint32_t id, uint32_t value, std::stop_token stop)
{
    if (id >= NUM_MAX_SYNCPOINTS) {
        return true;
    }
    return WaitOrStop(syncpoints_host[id], host_action_storage[id], value, stop);
}

bool SyncpointManager::WaitCompleted(uint32_t id, uint32_t value, std::stop_token stop)
{
    if (id >= NUM_MAX_SYNCPOINTS) {
        return true;
    }
    return WaitOrStop(syncpoints_completed[id], completion_action_storage[id], value, stop);
}

bool SyncpointManager::WaitOrStop(std::atomic<uint32_t> & syncpoint, std::list<RegisteredAction> & action_storage,
                                  uint32_t expected_value, std::stop_token stop)
{
    if (HasReached(syncpoint.load(std::memory_order_acquire), expected_value)) return true;
    // Completion and cancellation can each signal once. The stop callback must
    // not acquire guard: a registered syncpoint action may request cancellation
    // while Increment already holds that mutex.
    std::counting_semaphore<2> wake{0};
    std::stop_callback notify{stop, [&] { wake.release(); }};
    const uint32_t handle = RegisterAction(syncpoint, action_storage, expected_value, [&] { wake.release(); });
    wake.acquire();
    // Serialize with any running completion callback before wake is destroyed.
    DeregisterAction(action_storage, handle);
    return !stop.stop_requested();
}
void SyncpointManager::WaitGuest(uint32_t syncpoint_id, uint32_t expected_value)
{
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Wait(syncpoints_guest[syncpoint_id], wait_guest_cv, expected_value);
}

void SyncpointManager::WaitHost(uint32_t syncpoint_id, uint32_t expected_value)
{
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Wait(syncpoints_host[syncpoint_id], wait_host_cv, expected_value);
}

void SyncpointManager::Increment(std::atomic<uint32_t> & syncpoint, std::condition_variable & wait_cv,
                                 std::list<RegisteredAction> & action_storage)
{
    // CPU ioctl increments can race GPU increments; order values with callback dispatch.
    std::unique_lock lk(guard);
    const uint32_t new_value{syncpoint.fetch_add(1, std::memory_order_acq_rel) + 1};
    std::list<RegisteredAction>::iterator it = action_storage.begin();
    while (it != action_storage.end()) {
        if (!HasReached(new_value, it->expected_value)) {
            break;
        }
        it->action();
        it = action_storage.erase(it);
    }
    wait_cv.notify_all();
}

void SyncpointManager::Wait(std::atomic<uint32_t>& syncpoint, std::condition_variable& wait_cv,
                            uint32_t expected_value) {
    const auto pred = [&]() {
        return HasReached(syncpoint.load(std::memory_order_acquire), expected_value);
    };
    if (pred()) {
        return;
    }

    std::unique_lock lk(guard);
    wait_cv.wait(lk, pred);
}


} // namespace Host1x

} // namespace Tegra
