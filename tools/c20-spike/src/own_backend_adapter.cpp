// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Thin Backend adapter that delegates directly to the production x86-64 AOT compiler
// in src/nxemu-cpu/aot/ (single source of truth between NXEmu and the offline fuzzer).
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "backends.h"
#include "aot/aot_ir_types.h"
#include "dynarmic/ir/opcodes.h"

namespace C20 {
namespace {

thread_local std::unordered_map<uintptr_t, std::pair<uintptr_t, NxCpu::Aot::Fault::Site>> g_fault_sites;

NxCpu::Aot::AotCompilerOptions ToCompilerOptions(const OwnOptions& o) {
    NxCpu::Aot::AotCompilerOptions co;
    co.hw_write_track = o.hw_write_track;
    co.fast_nan = o.fast_nan;
    co.aapcs_abi = o.aapcs_abi;
    co.hle_mem = o.hle_mem;
    co.aggressive_alloc = o.aggressive_alloc;
    co.preempt_check = o.preempt_check;
    co.fastmem_traps = o.fastmem_traps;
    co.float_traps = o.float_traps;
    co.call_liveness = o.call_liveness;
    co.pin_x8 = o.pin_x8;
    co.local_branch = o.local_branch;
    return co;
}

class OwnBackendAdapter final : public Backend {
public:
    explicit OwnBackendAdapter(CodeArena& a, OwnOptions o = {}) : arena(a), opts(o) {
        std::vector<u8> stub_code;
        if (NxCpu::Aot::Internal::EmitMissingTargetStub(0, stub_code)) {
            missing_stub = arena.Place(stub_code.data(), stub_code.size());
        }
    }

    const char* Name() const override { return opts.name; }
    const u8* MissingStub() const override { return missing_stub; }
    bool AapcsCheck() const override { return opts.aapcs_abi; }
    bool HwWriteTrack() const override { return opts.hw_write_track; }

    std::string Compile(const FunctionIR& fn, CompiledCode& out) override {
        const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        NxCpu::Aot::Internal::CompiledBlob blob;
        const bool host_entry = (fn.entry == 0x7F000000);
        const NxCpu::Aot::Internal::AccessChecks checks{0, {}, true};
        const std::string err = NxCpu::Aot::Internal::CompileFunctionX64(fn, ToCompilerOptions(opts), blob, host_entry, {},
                                                                         opts.checked_access ? &checks : nullptr);
        out.compile_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!err.empty()) {
            return err;
        }
        if (const char* dir = std::getenv("C20_OWN_DUMP")) {
            char name[512];
            std::snprintf(name, sizeof(name), "%s/%s_%llx_%x.bin", dir, opts.name,
                          static_cast<unsigned long long>(fn.entry), blob.entry_offset);
            if (FILE* f = std::fopen(name, "wb")) {
                std::fwrite(blob.code.data(), 1, blob.code.size(), f);
                std::fclose(f);
            }
        }
        u8* p = arena.Place(blob.code.data(), blob.code.size());
        if (!p) {
            return "code arena full";
        }
        for (const NxCpu::Aot::Internal::RelocRec& rel : blob.relocs) {
            if (size_t(rel.code_offset) + 4 > blob.code.size() || rel.slot_index >= arena.SlotCount()) {
                return "slot relocation out of range";
            }
            const u8* const target = reinterpret_cast<const u8*>(arena.SlotBase() + rel.slot_index) + rel.addend;
            const std::ptrdiff_t delta = target - (p + rel.code_offset + 4);
            if (delta < INT32_MIN || delta > INT32_MAX) {
                return "slot relocation displacement overflow";
            }
            const s32 disp = static_cast<s32>(delta);
            std::memcpy(p + rel.code_offset, &disp, sizeof(disp));
        }
        for (const NxCpu::Aot::Fault::Site& site : blob.traps) {
            if (site.kind == NxCpu::Aot::Fault::Float) continue;
            g_fault_sites[reinterpret_cast<uintptr_t>(p) + site.host_offset] = {reinterpret_cast<uintptr_t>(p), site};
        }
        out.code = p + blob.entry_offset;
        out.entry_offset = blob.entry_offset;
        out.size = blob.code.size();
        out.trap_sites = blob.trap_sites;
        out.call_sites = blob.call_sites;
        out.hle_memcpy = blob.hle_memcpy;
        out.relocations = static_cast<u32>(blob.relocs.size());
        return {};
    }

private:
    CodeArena& arena;
    OwnOptions opts;
    const u8* missing_stub = nullptr;
};

}  // namespace

std::string OpcodeName(u16 op) {
    return Dynarmic::IR::GetNameOf(static_cast<Dynarmic::IR::Opcode>(op));
}

std::map<std::string, u64> OpcodeHistogram(const FunctionIR& fn) {
    std::map<std::string, u64> h;
    for (const InstRec& inst : fn.insts) {
        h[OpcodeName(inst.opcode)]++;
    }
    return h;
}

bool FindFaultSite(uintptr_t rip, uintptr_t& code_base, NxCpu::Aot::Fault::Site& site) {
    const std::unordered_map<uintptr_t, std::pair<uintptr_t, NxCpu::Aot::Fault::Site>>::iterator it = g_fault_sites.find(rip);
    if (it == g_fault_sites.end()) return false;
    code_base = it->second.first;
    site = it->second.second;
    return true;
}

void ClearFaultSites() {
    g_fault_sites.clear();
}

std::unique_ptr<Backend> MakeOwnBackend(CodeArena& arena, OwnOptions opts) {
    return std::make_unique<OwnBackendAdapter>(arena, opts);
}

}  // namespace C20
