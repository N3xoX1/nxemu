// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Massive multi-threaded differential fuzzer for the x86-64 AOT compiler.
// Compares Dynarmic (callbacks-only reference) against the production AOT backend across:
//   - structured : long sequences (24-96 insts), bounded loops/back-edges, diamonds, FPCR=0/FZ
//   - calls      : multi-function BL/BLR/tail-call/self-recursion + uncompiled fallback + call_liveness/pin_x8
//   - memory     : 256 KiB windows, unmapped hole page 14, cross-page loads/stores, high/unmapped writes
//   - hle        : HLE memcpy/memset (AVX2/AVX-512), overlaps, alignments, 0..68 KiB+, RetryCopy page faults
//   - real       : unmodified TOTK functions from main.bin/sdk.bin with real call closures & multi-states
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "backends.h"
#include "spike.h"

namespace C20 {

struct MassiveFuzzConfig {
    u64 count = 10000;          // total programs/batches across all threads (0 = unlimited if seconds > 0)
    double seconds = 0.0;       // optional wall-clock duration cap (seconds)
    u64 seed = 1;
    int threads = 0;            // 0 = auto (hardware_concurrency, clamped 1..16)
    int states_per_prog = 8;    // randomized initial states per compiled program
    std::string mode = "all";   // all | structured | calls | memory | hle | real
    bool fault_pages = false;   // protect data+stack windows (PAGE_NOACCESS / PROT_NONE) to exercise Fault::Emulate
    bool test_unmapped_writes = false; // also exercise out-of-range/unmapped stores (MemFallback + write_track_map)
    std::string out_repro;      // optional directory to dump unique reproducer files
    // The emulator's tier, compiler and options (ProductionTier), stopped at random points and
    // sometimes finished by Dynarmic. Otherwise the backend alone, with backend_opts.
    bool tier = true;
    bool recomp = false;                // tier: with the options of NXEMU_AOT_RECOMP
    bool hot = false;                   // tier: everything compiled like the hot code of a later start
    std::vector<Region> real_modules;   // text of the images, for real_func_pcs
    OwnOptions backend_opts;
};

int RunMassiveFuzz(const MassiveFuzzConfig& cfg,
                   const GuestMemory& image_mem,
                   const std::vector<u64>& real_func_pcs,
                   const std::vector<u32>& hot_inst_pool);

}  // namespace C20
