/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/constant_pool.h"

#include <cstring>

#include <mcl/assert.hpp>

#include "dynarmic/backend/x64/block_of_code.h"

namespace Dynarmic::Backend::X64 {

ConstantPool::ConstantPool(BlockOfCode& code, size_t size)
        : code(code), insertion_point(0) {
    code.EnsureMemoryCommitted(align_size + size);
    code.int3();
    code.align(align_size);
    pool = std::span<ConstantT>(
        reinterpret_cast<ConstantT*>(code.AllocateFromCodeSpace(size)), size / align_size);
}

Xbyak::Address ConstantPool::GetConstant(const Xbyak::AddressFrame& frame, u64 lower, u64 upper) {
    const auto constant = ConstantT(lower, upper);
    auto iter = constant_info.find(constant);
    if (iter == constant_info.end()) {
        // The JIT clears its cache before the pool runs low (BlockOfCode::SpaceRemaining), so this
        // only fails if one block needs more constants than that margin.
        ASSERT_MSG(insertion_point < pool.size(), "Constant pool full ({} constants)", pool.size());
        ConstantT& target_constant = pool[insertion_point];
        target_constant = constant;
        iter = constant_info.insert({constant, &target_constant}).first;
        ++insertion_point;
    }
    return frame[code.rip + iter->second];
}

void ConstantPool::KeepCurrentConstants() {
    kept_count = insertion_point;
}

void ConstantPool::Clear() {
    if (insertion_point == kept_count) {
        return;
    }
    constant_info.clear();
    for (std::size_t i = 0; i < kept_count; ++i) {
        constant_info.insert({pool[i], &pool[i]});
    }
    insertion_point = kept_count;
}

}  // namespace Dynarmic::Backend::X64
