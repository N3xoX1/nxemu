// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include "common/polyfill_thread.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <mutex>

#include <cstdint>

#include "common/state_archive.h"

namespace VideoCapture {
class StateAccess;
}

namespace Tegra {

namespace Host1x {

class SyncpointManager {
public:
    friend class ::VideoCapture::StateAccess;

    // The guest gives the syncpoint ids. One past the table never counts and never makes anyone wait.
    uint32_t GetGuestSyncpointValue(uint32_t id) const {
        return id < NUM_MAX_SYNCPOINTS ? syncpoints_guest[id].load(std::memory_order_acquire) : 0;
    }

    uint32_t GetHostSyncpointValue(uint32_t id) const {
        return id < NUM_MAX_SYNCPOINTS ? syncpoints_host[id].load(std::memory_order_acquire) : 0;
    }

    struct RegisteredAction {
        explicit RegisteredAction(uint32_t expected_value_, uint32_t action_id_, std::function<void()>&& action_)
            : expected_value{expected_value_}, action_id{ action_id_}, action{std::move(action_)} {}
        uint32_t action_id;
        uint32_t expected_value;
        std::function<void()> action;
    };

    template <typename Func>
    uint32_t RegisterGuestAction(uint32_t syncpoint_id, uint32_t expected_value, Func&& action) {
        if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
            action();
            return {};
        }
        return RegisterAction(syncpoints_guest[syncpoint_id], guest_action_storage[syncpoint_id],
                              expected_value, std::move(action));
    }

    template <typename Func>
    uint32_t RegisterHostAction(uint32_t syncpoint_id, uint32_t expected_value, Func&& action) {
        if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
            action();
            return {};
        }
        return RegisterAction(syncpoints_host[syncpoint_id], host_action_storage[syncpoint_id],
                              expected_value, std::move(action));
    }

    /// Runs once the completed value reaches expected_value, see IncrementCompleted
    void RegisterCompletionAction(uint32_t syncpoint_id, uint32_t expected_value, std::function<void()>&& action);

    void DeregisterGuestAction(uint32_t syncpoint_id, uint32_t handle);

    void DeregisterHostAction(uint32_t syncpoint_id, uint32_t handle);

    void IncrementGuest(uint32_t syncpoint_id);

    void IncrementHost(uint32_t syncpoint_id);

    /// IncrementHost without IncrementCompleted, which follows when the GPU thread signals the work's fence
    void IncrementHostAtDecode(uint32_t syncpoint_id);

    /// Where IncrementHost would be without fences passed at decode: once the fence is signalled, or later when
    /// the fence waits for readbacks
    void IncrementCompleted(uint32_t syncpoint_id);

    void WaitGuest(uint32_t syncpoint_id, uint32_t expected_value);

    void WaitHost(uint32_t syncpoint_id, uint32_t expected_value);
    bool WaitCompleted(uint32_t syncpoint_id, uint32_t expected_value, std::stop_token stop);

    /// Saves or loads the values. The actions that wait for one belong to who registered them.
    void Serialize(Common::StateArchive& ar) {
        std::scoped_lock lock{guard};
        ar(syncpoints_guest, syncpoints_host, syncpoints_completed);
    }

    bool IsReadyGuest(uint32_t syncpoint_id, uint32_t expected_value) const {
        return syncpoint_id >= NUM_MAX_SYNCPOINTS ||
               HasReached(syncpoints_guest[syncpoint_id].load(std::memory_order_acquire), expected_value);
    }

    bool IsReadyHost(uint32_t syncpoint_id, uint32_t expected_value) const {
        return syncpoint_id >= NUM_MAX_SYNCPOINTS ||
               HasReached(syncpoints_host[syncpoint_id].load(std::memory_order_acquire), expected_value);
    }

    bool IsCompleted(uint32_t syncpoint_id, uint32_t expected_value) const {
        return syncpoint_id >= NUM_MAX_SYNCPOINTS ||
               HasReached(syncpoints_completed[syncpoint_id].load(std::memory_order_acquire), expected_value);
    }

private:
    // Syncpoint fences use modulo-2^32 ordering within a half-counter range.
    static bool HasReached(uint32_t value, uint32_t threshold) {
        return static_cast<int32_t>(value - threshold) >= 0;
    }

    void Increment(std::atomic<uint32_t>& syncpoint, std::condition_variable& wait_cv,
                   std::list<RegisteredAction>& action_storage);

    uint32_t RegisterAction(std::atomic<uint32_t>& syncpoint,
                                std::list<RegisteredAction>& action_storage, uint32_t expected_value,
                                std::function<void()>&& action);

    void DeregisterAction(std::list<RegisteredAction>& action_storage, uint32_t handle);

    void Wait(std::atomic<uint32_t>& syncpoint, std::condition_variable& wait_cv, uint32_t expected_value);

    bool WaitOrStop(std::atomic<uint32_t>& syncpoint, std::list<RegisteredAction>& action_storage,
                    uint32_t expected_value, std::stop_token stop);

    static constexpr size_t NUM_MAX_SYNCPOINTS = 192;

    std::array<std::atomic<uint32_t>, NUM_MAX_SYNCPOINTS> syncpoints_guest{};
    std::array<std::atomic<uint32_t>, NUM_MAX_SYNCPOINTS> syncpoints_host{};
    std::array<std::atomic<uint32_t>, NUM_MAX_SYNCPOINTS> syncpoints_completed{};

    std::atomic<uint32_t> next_action_id{ 1 };
    std::array<std::list<RegisteredAction>, NUM_MAX_SYNCPOINTS> guest_action_storage;
    std::array<std::list<RegisteredAction>, NUM_MAX_SYNCPOINTS> host_action_storage;
    std::array<std::list<RegisteredAction>, NUM_MAX_SYNCPOINTS> completion_action_storage;

    std::mutex guard;
    std::condition_variable wait_guest_cv;
    std::condition_variable wait_host_cv;
    std::condition_variable wait_completed_cv;
};

} // namespace Host1x

} // namespace Tegra
