// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>

#include <cstdint>
#include "core/hle/service/nvnflinger/binder.h"
#include "common/state_archive.h"

namespace Core {
class System;
}

namespace Service::Nvnflinger {

class HosBinderDriverServer final {
public:
    explicit HosBinderDriverServer();
    ~HosBinderDriverServer();

    int32_t RegisterBinder(std::shared_ptr<android::IBinder>&& binder);
    /// Puts a binder back under the number that it had in a state.
    void RestoreBinder(int32_t binder_id, std::shared_ptr<android::IBinder> binder);
    void UnregisterBinder(int32_t binder_id);

    std::shared_ptr<android::IBinder> TryGetBinder(int32_t id) const;

    void AdjustRefcount(int32_t binder_id, int32_t delta, bool is_weak);

    /// Saves or loads how often the binders are used. Each is made again by the queue it belongs to.
    void Serialize(Common::StateArchive& ar);

private:
    struct RefCounts {
        int32_t strong{1};
        int32_t weak{0};

        void Serialize(Common::StateArchive& ar) {
            ar(strong, weak);
        }
    };

    std::unordered_map<int32_t, std::shared_ptr<android::IBinder>> binders;
    std::unordered_map<int32_t, RefCounts> refcounts;
    mutable std::mutex lock;
    int32_t last_id{};
};

} // namespace Service::Nvnflinger
