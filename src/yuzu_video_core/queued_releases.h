// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <unordered_map>

#include <cstdint>
#include "yuzu_video_core/switch2.h"

namespace VideoCore {

/// Semaphore values the GPU was told to write but which the CPU cannot see yet, because they wait
/// for the host GPU. The host runs the work of every guest channel in order, so a channel that
/// acquires one of them can go on at once. Switch 2 games pass work between channels this way.
class QueuedReleases {
public:
    void Add(DAddr address, uint32_t value) {
        if (!Tegra::IsSwitch2Gpu()) {
            return;
        }
        std::scoped_lock lock{m_mutex};
        Release& release = m_releases[address];
        release.value = value;
        ++release.count;
    }

    /// Called after the value of an earlier Add was written to guest memory
    void Complete(DAddr address) {
        if (!Tegra::IsSwitch2Gpu()) {
            return;
        }
        std::scoped_lock lock{m_mutex};
        const auto it = m_releases.find(address);
        if (it != m_releases.end() && --it->second.count == 0) {
            m_releases.erase(it);
        }
    }

    /// Returns the value the address holds once the queued work is done, if any writes it
    [[nodiscard]] std::optional<uint32_t> Latest(DAddr address) const {
        std::scoped_lock lock{m_mutex};
        const auto it = m_releases.find(address);
        return it != m_releases.end() ? std::optional{it->second.value} : std::nullopt;
    }

private:
    struct Release {
        uint32_t value;
        uint32_t count;
    };

    mutable std::mutex m_mutex;
    std::unordered_map<DAddr, Release> m_releases;
};

} // namespace VideoCore
