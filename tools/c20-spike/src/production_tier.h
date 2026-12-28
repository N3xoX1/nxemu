// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The background tier with the compiler and the options of the emulator, over the test memory.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

#include "aot/aot_compiler.h"
#include "aot/aot_runtime.h"
#include "spike.h"

namespace C20 {

class ProductionTier {
public:
    struct Code {
        u64 pc;
        std::vector<u8> bytes;
        size_t entry_offset, guest_insts;
        double ms;
    };
    struct Options {
        bool recomp = false;
        size_t arena_bytes = size_t{64} << 20;
        std::filesystem::path cache_dir;  // none: no disk cache
        bool keep_code = false;           // fill Codes()
        bool hot = false;                 // compile everything like the hot code of a later start
        // What these checks cost: not what the emulator runs
        bool no_write_marks = false;
        bool no_nan_checks = false;
    };

    ProductionTier(GuestMemory& mem, const Options& options);

    bool Ready() const { return m_ready; }
    // `more`: other modules follow at once, and what is known of the code waits for them
    void AddModule(u64 base, u64 size, const NxCpu::Aot::AotModuleKey& key, bool more = false);
    void AddModule(u64 base, u64 size, bool more = false);
    // The host entry of `pc`, compiled now if need be. Null when the compiler refuses it.
    const u8* Entry(u64 pc);
    // With `hot`: may the next code be made for FPCR == 0 only?
    void SetFpcrZeroOnly(bool on) { m_fpcr_zero_only = on; }
    u64 Execute(GuestState& st, const u8* entry, u32 max_chain);
    NxCpu::Aot::AotBackgroundTier& Tier() { return *m_tier; }
    const std::vector<Code>& Codes() const { return m_code; }

private:
    GuestMemory& m_mem;
    std::vector<Code> m_code;
    std::unique_ptr<NxCpu::Aot::AotBackgroundTier> m_tier;
    bool m_ready = false;
    std::atomic<bool> m_fpcr_zero_only{false};
};

}  // namespace C20
