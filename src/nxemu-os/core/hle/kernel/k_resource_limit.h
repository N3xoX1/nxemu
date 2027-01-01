// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include "core/hle/kernel/k_light_condition_variable.h"
#include "core/hle/kernel/k_light_lock.h"

union Result;

namespace Core::Timing {
class CoreTiming;
}

namespace Common {
class StateArchive;
}

namespace Kernel {
class KernelCore;

using LimitableResource = Svc::LimitableResource;

constexpr bool IsValidResourceType(LimitableResource type) {
    return type < LimitableResource::Count;
}

class KResourceLimit final
    : public KAutoObjectWithSlabHeapAndContainer<KResourceLimit, KAutoObjectWithList> {
    KERNEL_AUTOOBJECT_TRAITS(KResourceLimit, KAutoObject);

public:
    explicit KResourceLimit(KernelCore& kernel);
    ~KResourceLimit() override;

    void Initialize();
    void Finalize() override;

    int64_t GetLimitValue(LimitableResource which) const;
    int64_t GetCurrentValue(LimitableResource which) const;
    int64_t GetPeakValue(LimitableResource which) const;
    int64_t GetFreeValue(LimitableResource which) const;

    Result SetLimitValue(LimitableResource which, int64_t value);

    bool Reserve(LimitableResource which, int64_t value);
    bool Reserve(LimitableResource which, int64_t value, int64_t timeout);
    void Release(LimitableResource which, int64_t value);
    void Release(LimitableResource which, int64_t value, int64_t hint);

    static void PostDestroy(uintptr_t arg) {}

    void Serialize(Common::StateArchive& ar);

private:
    using ResourceArray = std::array<int64_t, static_cast<std::size_t>(LimitableResource::Count)>;
    ResourceArray m_limit_values{};
    ResourceArray m_current_values{};
    ResourceArray m_current_hints{};
    ResourceArray m_peak_values{};
    mutable KLightLock m_lock;
    int32_t m_waiter_count{};
    KLightConditionVariable m_cond_var;
};

KResourceLimit* CreateResourceLimitForProcess(Core::System& system, int64_t physical_memory_size);

} // namespace Kernel
