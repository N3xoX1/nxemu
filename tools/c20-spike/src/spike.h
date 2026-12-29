// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Shared types for the offline differential fuzzer and benchmark harness.
// Aliases the production AOT IR and guest state types directly from src/nxemu-cpu/aot/.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aot/aot_compiler.h"
#include "aot/aot_ir_types.h"

namespace C20 {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

using GuestState = NxCpu::Aot::AotGuestState;
using CodeReader = NxCpu::Aot::CodeReader;
using ArgRec = NxCpu::Aot::Internal::ArgRec;
using InstRec = NxCpu::Aot::Internal::InstRec;
using BlockKind = NxCpu::Aot::Internal::BlockKind;
using BlockRec = NxCpu::Aot::Internal::BlockRec;
using FunctionIR = NxCpu::Aot::Internal::FunctionIR;
using SlotTable = NxCpu::Aot::Internal::SlotTable;

enum ExitReason : u32 {
    ExitNone = NxCpu::Aot::AotExitNone,
    ExitSvc = NxCpu::Aot::AotExitSvc,
    ExitReturnMismatch = NxCpu::Aot::AotExitReturnMismatch,
    ExitIndirect = NxCpu::Aot::AotExitIndirect,
    ExitUnsupported = NxCpu::Aot::AotExitUnsupported,
    ExitPreempt = NxCpu::Aot::AotExitPreempt,
    ExitDataAbort = NxCpu::Aot::AotExitDataAbort,
};

// Host signature of every compiled host-entry driver function (Windows x64 / System V ABI).
using CompiledFn = void (*)(GuestState* state, u8* membase);

// ---- guest memory -----------------------------------------------------------------------------

constexpr u64 kGuestSpace = u64{1} << 32;  // fastmem arena reserved for the spike
constexpr u64 kPageBits = 12;
constexpr u64 kPages = kGuestSpace >> kPageBits;
constexpr u32 kWriteTrackL2 = static_cast<u32>(kPages);
constexpr u32 kWriteTrackL1 = static_cast<u32>(kPages + (kPages >> 9) + 64);

struct Region {
    u64 base;
    u64 size;
};

struct GuestMemory {
    u8* base = nullptr;
    std::vector<Region> regions;          // committed regions
    std::vector<std::vector<u8>> snapshot;
    std::vector<u8> write_track;
    bool identity = false;

    bool Init();
    // Guest addresses are host addresses: native code can follow guest pointers. One at a time.
    bool InitIdentity();
    void Release();
    bool Commit(u64 addr, u64 size);
    bool LoadFile(const std::string& path, u64 addr, u64 limit = ~u64{0});
    void Snapshot();
    void Restore();
    // Index of the first differing byte between two snapshots, or ~0
    static u64 Diff(const std::vector<std::vector<u8>>& a, const std::vector<std::vector<u8>>& b, const std::vector<Region>& regions);
    std::vector<std::vector<u8>> Capture() const;
    u32 Read32(u64 a) const { return *reinterpret_cast<const u32*>(base + a); }
    void Write32(u64 a, u32 v) { *reinterpret_cast<u32*>(base + a) = v; }
    void Write64(u64 a, u64 v) { *reinterpret_cast<u64*>(base + a) = v; }
    void WriteF32(u64 a, float v) { *reinterpret_cast<float*>(base + a) = v; }
};

using NxCpu::Aot::Internal::BuildFunction;
using NxCpu::Aot::Internal::OptimizeFunctionIR;

std::string OpcodeName(u16 op);
std::map<std::string, u64> OpcodeHistogram(const FunctionIR& fn);

}  // namespace C20
