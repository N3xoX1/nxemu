// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Native reference of the AOT benchmark: hot game functions written again in C++.
// Guest addresses are host addresses here (GuestMemory::InitIdentity), so guest pointers are
// dereferenced as a native port would do.
#pragma once

#include <cstddef>
#include <cstdint>

namespace NativeRef {

// One call: integer arguments, float arguments, then the stores that put the input back.
struct alignas(64) Block {
    std::uint64_t arg[8];
    struct {
        std::uint64_t addr, value;
    } reset[6];
    double farg[4];
    std::uint64_t pad[8];
};
static_assert(sizeof(Block) == 256);

struct Context {
    std::uint64_t tls = 0;            // guest TPIDRRO_EL0
    std::uint64_t stack_arg[2] = {};  // arguments passed on the guest stack
};

// Calls the function `count` times over the ring of blocks and folds the results.
using RunFn = std::uint64_t (*)(std::uint64_t count, const Block* ring, std::uint64_t mask);

struct Entry {
    const char* name;
    RunFn run;
    const void* fn;      // to flush its code
    const void* callee;  // native target of the guest function pointers of the case, if any
};

struct Table {
    const char* compiler;
    Context* context;
    const Entry* entries;
    std::size_t count;
};

const Table& TableClang();   // clang -O2, when it was found
const Table& TableScalar();  // the same without automatic vectorization
const Table& TableHost();    // the compiler of the whole build
}  // namespace NativeRef
