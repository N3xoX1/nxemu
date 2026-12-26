// SPDX-FileCopyrightText: Ryujinx Team and Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <mutex>
#include <vector>
#include <cstdint>

namespace Tegra {

namespace Host1x {

class Host1x;

struct SyncptIncr {
    uint32_t id;
    uint32_t class_id;
    uint32_t syncpt_id;
    bool complete;

    SyncptIncr(uint32_t id_, uint32_t class_id_, uint32_t syncpt_id_, bool done = false)
        : id(id_), class_id(class_id_), syncpt_id(syncpt_id_), complete(done) {}
};

class SyncptIncrManager {
public:
    explicit SyncptIncrManager(Host1x& host1x);
    ~SyncptIncrManager();

    /// Add syncpoint id and increment all
    void Increment(uint32_t id);

    /// Returns a handle to increment later
    uint32_t IncrementWhenDone(uint32_t class_id, uint32_t id);

    /// IncrememntAllDone, including handle
    void SignalDone(uint32_t handle);

    /// Increment all sequential pending increments that are already done.
    void IncrementAllDone();

private:
    std::vector<SyncptIncr> increments;
    std::mutex increment_lock;
    uint32_t current_id{};

    Host1x& host1x;
};

} // namespace Host1x

} // namespace Tegra
