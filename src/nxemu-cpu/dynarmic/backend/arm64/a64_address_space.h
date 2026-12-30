/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <memory>

#include "dynarmic/backend/arm64/address_space.h"
#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/config.h"

namespace Dynarmic::Backend::Arm64 {

struct EmittedBlockInfo;

class A64AddressSpace final : public AddressSpace {
public:
    explicit A64AddressSpace(const A64::UserConfig& conf);

    IR::Block GenerateIR(IR::LocationDescriptor) const override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

protected:
    friend class A64Core;

    void NotifyCompilation(bool compiling) override;
    void EmitPrelude();
    EmitConfig GetEmitConfig() override;
    void ClearBlockRanges() override {
        block_ranges.ClearCache();
        if (dispatch) dispatch->fill({});
    }
    void InvalidateDispatchEntry(IR::LocationDescriptor location) override {
        if (!dispatch) return;
        DispatchEntry& entry = DispatchSlot(location.Value());
        if (entry.tag == location.Value()) {
            entry = {};
        }
    }
    void RegisterNewBasicBlock(const IR::Block& block, const EmittedBlockInfo& block_info) override;

    // This address space belongs to one emulated core. A full tag check includes
    // FPCR and distinguishes collisions, even when the guest PCs differ by 4 GiB.
    struct alignas(16) DispatchEntry {
        u64 tag = ~u64{0};
        CodePtr target{};
    };
    static_assert(sizeof(DispatchEntry) == 16);
    static constexpr size_t DispatchShift = 12;
    static constexpr size_t DispatchCount = size_t{1} << DispatchShift;
    using DispatchTable = std::array<DispatchEntry, DispatchCount>;
    std::unique_ptr<DispatchTable> dispatch;
    DispatchEntry& DispatchSlot(u64 tag) {
        return (*dispatch)[((tag ^ (tag >> 12) ^ (tag >> 32)) >> 2) & (DispatchCount - 1)];
    }

    const A64::UserConfig conf;
    BlockRangeInformation<u64> block_ranges;
};

}  // namespace Dynarmic::Backend::Arm64
