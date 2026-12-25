// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>

#include <cstdint>
#include "core/hle/service/nvnflinger/binder.h"

namespace Core {
class System;
}

namespace Service::Nvnflinger {

class HosBinderDriverServer final {
public:
    explicit HosBinderDriverServer();
    ~HosBinderDriverServer();

    int32_t RegisterBinder(std::shared_ptr<android::IBinder>&& binder);
    void UnregisterBinder(int32_t binder_id);

    std::shared_ptr<android::IBinder> TryGetBinder(int32_t id) const;

    void AdjustRefcount(int32_t binder_id, int32_t delta, bool is_weak);

private:
    struct RefCounts {
        int32_t strong{1};
        int32_t weak{0};
    };

    std::unordered_map<int32_t, std::shared_ptr<android::IBinder>> binders;
    std::unordered_map<int32_t, RefCounts> refcounts;
    mutable std::mutex lock;
    int32_t last_id{};
};

} // namespace Service::Nvnflinger
