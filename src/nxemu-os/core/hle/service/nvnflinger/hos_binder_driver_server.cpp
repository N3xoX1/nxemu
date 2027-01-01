// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>

#include <cstdint>
#include "core/hle/service/nvnflinger/hos_binder_driver_server.h"
#include "module_common/log.h"

namespace Service::Nvnflinger {

HosBinderDriverServer::HosBinderDriverServer() = default;
HosBinderDriverServer::~HosBinderDriverServer() = default;

int32_t HosBinderDriverServer::RegisterBinder(std::shared_ptr<android::IBinder>&& binder) {
    std::scoped_lock lk{lock};

    last_id++;

    binders[last_id] = std::move(binder);
    refcounts[last_id] = {};

    return last_id;
}

void HosBinderDriverServer::UnregisterBinder(int32_t binder_id) {
    std::scoped_lock lk{lock};

    binders.erase(binder_id);
    refcounts.erase(binder_id);
}

void HosBinderDriverServer::AdjustRefcount(int32_t binder_id, int32_t delta, bool is_weak) {
    std::scoped_lock lk{lock};

    const auto search = refcounts.find(binder_id);
    if (search == refcounts.end()) {
        LOG_WARNING(Service_VI, "AdjustRefcount called for unknown binder id {}", binder_id);
        return;
    }

    auto& refcount = search->second;
    int32_t& counter = is_weak ? refcount.weak : refcount.strong;
    counter += delta;

    if (counter < 0) {
        counter = 0;
    }

    if (refcount.strong == 0 && refcount.weak == 0) {
        binders.erase(binder_id);
        refcounts.erase(search);
    }
}

std::shared_ptr<android::IBinder> HosBinderDriverServer::TryGetBinder(int32_t id) const {
    std::scoped_lock lk{lock};

    if (auto search = binders.find(id); search != binders.end()) {
        return search->second;
    }

    return {};
}

void HosBinderDriverServer::RestoreBinder(int32_t binder_id,
                                          std::shared_ptr<android::IBinder> binder) {
    std::scoped_lock lk{lock};
    binders[binder_id] = std::move(binder);
}

void HosBinderDriverServer::Serialize(Common::StateArchive& ar) {
    std::scoped_lock lk{lock};
    ar(last_id, refcounts);
}

} // namespace Service::Nvnflinger
