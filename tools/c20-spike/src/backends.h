// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "spike.h"
#include "aot/aot_fault_site.h"

namespace C20 {

struct CompiledCode {
    const u8* code = nullptr;  // host entry, in executable memory
    size_t size = 0;           // bytes of host code (with constant pools)
    size_t entry_offset = 0;   // of `code` from the start of the host code
    double compile_ms = 0.0;   // backend time only (front end excluded)
    u32 trap_sites = 0;        // guest memory accesses: host offset -> fallback (fastmem fault table)
    u32 call_sites = 0;        // calls through RIP-relative slot table / lookup
    bool hle_memcpy = false;
    u32 relocations = 0;       // RIP-relative slot relocations patched at placement
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual const char* Name() const = 0;
    virtual const u8* MissingStub() const { return nullptr; }
    virtual bool AapcsCheck() const { return false; }
    virtual bool HwWriteTrack() const { return false; }
    virtual std::string Compile(const FunctionIR& fn, CompiledCode& out) = 0;
};

// Executable memory with an adjacent RIP-relative slot table (mirrors ExecutableArena).
class CodeArena {
public:
    CodeArena();
    ~CodeArena();
    u8* Place(const u8* code, size_t size);
    u8* Alloc(size_t size);
    void Seal(u8* start, size_t size);
    u64* SlotBase() const { return slot_base; }
    size_t SlotCount() const { return slot_count; }
    void SyncSlots(const std::vector<u64>& slots) const;
    size_t Mark() const { return used; }
    bool Contains(const void* p) const { return p >= code_base && p < code_base + capacity; }
    void Rewind(size_t mark) { used = mark; }

private:
    u8* reservation = nullptr;
    u64* slot_base = nullptr;
    size_t slot_count = 0;
    u8* code_base = nullptr;
    size_t used = 0;
    size_t capacity = 0;
};

struct OwnOptions {
    bool hw_write_track = false;
    bool fast_nan = false;
    bool aapcs_abi = false;
    bool hle_mem = false;
    bool aggressive_alloc = false;
    bool verified_abi = false;
    bool preempt_check = false;
    bool fastmem_traps = false;
    bool call_liveness = false;
    bool pin_x8 = false;
    bool local_branch = false;
    bool checked_access = false;  // test for a held page before every access
    const char* name = "own";
};

std::unique_ptr<Backend> MakeOwnBackend(CodeArena& arena, OwnOptions opts = {});
bool FindFaultSite(uintptr_t rip, uintptr_t& code_base, NxCpu::Aot::Fault::Site& site);
void ClearFaultSites();

}  // namespace C20
