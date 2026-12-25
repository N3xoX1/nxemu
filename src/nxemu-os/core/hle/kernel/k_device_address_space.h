// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "core/hle/kernel/k_process_page_table.h"
#include "core/hle/kernel/k_typed_address.h"
#include "core/hle/kernel/slab_helpers.h"
#include "core/hle/result.h"

namespace Kernel {

class KDeviceAddressSpace final
    : public KAutoObjectWithSlabHeapAndContainer<KDeviceAddressSpace, KAutoObjectWithList> {
    KERNEL_AUTOOBJECT_TRAITS(KDeviceAddressSpace, KAutoObject);

public:
    explicit KDeviceAddressSpace(KernelCore& kernel);
    ~KDeviceAddressSpace();

    Result Initialize(uint64_t address, uint64_t size);
    void Finalize() override;

    bool IsInitialized() const override {
        return m_is_initialized;
    }
    static void PostDestroy(uintptr_t arg) {}

    Result Attach(Svc::DeviceName device_name);
    Result Detach(Svc::DeviceName device_name);

    Result MapByForce(KProcessPageTable* page_table, KProcessAddress process_address, size_t size,
                      uint64_t device_address, uint32_t option) {
        R_RETURN(this->Map(page_table, process_address, size, device_address, option, false));
    }

    Result MapAligned(KProcessPageTable* page_table, KProcessAddress process_address, size_t size,
                      uint64_t device_address, uint32_t option) {
        R_RETURN(this->Map(page_table, process_address, size, device_address, option, true));
    }

    Result Unmap(KProcessPageTable* page_table, KProcessAddress process_address, size_t size,
                 uint64_t device_address);

    static void Initialize();

private:
    Result Map(KProcessPageTable* page_table, KProcessAddress process_address, size_t size,
               uint64_t device_address, uint32_t option, bool is_aligned);

private:
    KLightLock m_lock;
    // KDevicePageTable m_table;
    uint64_t m_space_address{};
    uint64_t m_space_size{};
    bool m_is_initialized{};
};

} // namespace Kernel
