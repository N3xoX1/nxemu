/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <functional>
#include <initializer_list>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <mcl/type_traits/integer_of_size.hpp>
#include <xbyak/xbyak.h>

#include "dynarmic/backend/atomic_memory_callbacks.h"
#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    CoreCallback<&A64::UserCallbacks::MemoryRead128>().EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.sub(rsp, 8 + 16 + ABI_SHADOW_SPACE);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    CoreCallback<&A64::UserCallbacks::MemoryRead128>().EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.sub(rsp, 8 + 16 + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    CoreCallback<&A64::UserCallbacks::MemoryWrite128>().EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    CoreCallback<&A64::UserCallbacks::MemoryWrite128>().EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.sub(rsp, 8 + 32 + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive128>().EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive128>().EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

void A64EmitX64::GenWriteMarkThunks() {
    if (!conf.write_track_map || (conf.test_variant & 16384) != 0) {
        return;
    }
    const bool low = WriteTrackMapIsLow(conf);
    const u32 low_base = low ? static_cast<u32>(reinterpret_cast<u64>(conf.write_track_map)) : 0;
    for (int page_idx = 0; page_idx < 16; ++page_idx) {
        if (page_idx == rsp.getIdx()) {
            continue;
        }
        const Xbyak::Reg64 page{page_idx};
        if (low) {
            code.write_mark_thunks[page_idx][BlockOfCode::NoMapRegister] = code.getCurr();
            EmitWriteMark(code, page, std::nullopt, low_base, conf.write_track_l2_offset, conf.write_track_l1_offset);
            code.ret();
            continue;
        }
        for (int map_idx = 0; map_idx < 16; ++map_idx) {
            if (map_idx == page_idx || map_idx == rsp.getIdx()) {
                continue;
            }
            code.write_mark_thunks[page_idx][map_idx] = code.getCurr();
            EmitWriteMark(code, page, Xbyak::Reg64{map_idx}, 0, conf.write_track_l2_offset, conf.write_track_l1_offset);
            code.ret();
        }
    }
}

void A64EmitX64::GenFastmemFallbacks() {
    const std::initializer_list<int> idxes{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::pair<size_t, ArgCallback>, 4> read_callbacks{{
        {8, CoreCallback<&A64::UserCallbacks::MemoryRead8>()},
        {16, CoreCallback<&A64::UserCallbacks::MemoryRead16>()},
        {32, CoreCallback<&A64::UserCallbacks::MemoryRead32>()},
        {64, CoreCallback<&A64::UserCallbacks::MemoryRead64>()},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> write_callbacks{{
        {8, CoreCallback<&A64::UserCallbacks::MemoryWrite8>()},
        {16, CoreCallback<&A64::UserCallbacks::MemoryWrite16>()},
        {32, CoreCallback<&A64::UserCallbacks::MemoryWrite32>()},
        {64, CoreCallback<&A64::UserCallbacks::MemoryWrite64>()},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> exclusive_write_callbacks{{
        {8, CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive8>()},
        {16, CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive16>()},
        {32, CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive32>()},
        {64, CoreCallback<&A64::UserCallbacks::MemoryWriteExclusive64>()},
    }};

    for (bool ordered : {false, true}) {
        for (int vaddr_idx : idxes) {
            if (vaddr_idx == 4 || vaddr_idx == 15) {
                continue;
            }

            for (int value_idx : idxes) {
                code.align();
                read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (ordered) {
                    code.mfence();
                }
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                code.ret();
                PerfMapRegister(read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_read_fallback_128");

                code.align();
                write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStack(code);
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
                if (ordered) {
                    code.mfence();
                }
                ABI_PopCallerSaveRegistersAndAdjustStack(code);
                code.ret();
                PerfMapRegister(write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_write_fallback_128");

                code.align();
                exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                if (code.HasHostFeature(HostFeature::SSE41)) {
                    code.movq(xmm2, rax);
                    code.pinsrq(xmm2, rdx, 1);
                } else {
                    code.movq(xmm2, rax);
                    code.movq(xmm0, rdx);
                    code.punpcklqdq(xmm2, xmm0);
                }
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                code.call(memory_exclusive_write_128);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                code.ret();
                PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_exclusive_write_fallback_128");

                // 32 and 64-bit reads into XMM value_idx (vector loads, movd/movq). Ordered loads
                // stay on the GPR path, so they have none.
                for (const auto& [bitsize, callback] : read_callbacks) {
                    if (ordered || (bitsize != 32 && bitsize != 64)) {
                        continue;
                    }
                    code.align();
                    read_fallbacks_xmm[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    callback.EmitCall(code);
                    if (bitsize == 32) {
                        code.movd(Xbyak::Xmm{value_idx}, code.ABI_RETURN.cvt32());
                    } else {
                        code.movq(Xbyak::Xmm{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                    code.ret();
                    PerfMapRegister(read_fallbacks_xmm[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_read_fallback_xmm_{}", bitsize));
                }

                if (value_idx == 4 || value_idx == 15) {
                    continue;
                }

                for (const auto& [bitsize, callback] : read_callbacks) {
                    code.align();
                    read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    if (ordered) {
                        code.mfence();
                    }
                    callback.EmitCall(code);
                    if (value_idx != code.ABI_RETURN.getIdx()) {
                        code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
                    code.ret();
                    PerfMapRegister(read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_read_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : write_callbacks) {
                    code.align();
                    write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStack(code);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    callback.EmitCall(code);
                    if (ordered) {
                        code.mfence();
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStack(code);
                    code.ret();
                    PerfMapRegister(write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_write_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : exclusive_write_callbacks) {
                    code.align();
                    exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, rax);
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
                    callback.EmitCall(code);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    code.ret();
                    PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_exclusive_write_fallback_{}", bitsize));
                }
            }
        }
    }
}

#define Axx A64
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite8>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite16>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite32>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[r15 + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

namespace
{

bool HasLse2(const A64::UserConfig & conf)
{
    return (conf.arch_features & A64::ArchFeature::LSE2) == A64::ArchFeature::LSE2;
}

constexpr A64::ArchFeature AlignmentFeatures(bool lse2)
{
    return lse2 ? A64::ArchFeature::LSE2 : A64::no_arch_features;
}

u64 InstructionPc(const IR::Inst * inst)
{
    return A64::LocationDescriptor{IR::LocationDescriptor{inst->GetArg(0).GetU64()}}.PC();
}

template <std::size_t bitsize, bool lse2>
u64 AtomicMemoryFallback(A64JitState & state, u64 vaddr, u64 operand, u64 op)
{
    using T = mcl::unsigned_integer_of_size<bitsize>;
    return AtomicMemoryViaCallbacks<T>(*CoreCallbacks(state), AlignmentFeatures(lse2),
                                       &state.halt_reason, vaddr, static_cast<T>(operand),
                                       static_cast<IR::AtomicOp>(op));
}

template <std::size_t bitsize, bool lse2>
u64 CompareAndSwapFallback(A64JitState & state, u64 vaddr, u64 expected, u64 desired)
{
    using T = mcl::unsigned_integer_of_size<bitsize>;
    return CompareAndSwapViaCallbacks<T>(*CoreCallbacks(state), AlignmentFeatures(lse2),
                                         &state.halt_reason, vaddr, static_cast<T>(expected),
                                         static_cast<T>(desired));
}

// A 16-byte access must be aligned with or without FEAT_LSE2
void CompareAndSwap128Fallback(A64JitState & state, u64 vaddr, Vector & expected_and_result,
                               const Vector & desired)
{
    expected_and_result = CompareAndSwapViaCallbacks<Vector>(*CoreCallbacks(state),
                                                             A64::no_arch_features,
                                                             &state.halt_reason, vaddr,
                                                             expected_and_result, desired);
}

// Must reject exactly the accesses AtomicAccessIsAligned rejects
void EmitAtomicAlignmentCheck(BlockOfCode & code, bool lse2, std::size_t bitsize,
                              Xbyak::Reg64 vaddr, std::optional<Xbyak::Reg64> scratch,
                              Xbyak::Label & misaligned)
{
    const u32 bytes = static_cast<u32>(bitsize / 8);
    if (bytes == 1)
    {
        return;
    }
    if (lse2)
    {
        constexpr u32 single_copy_atomic_block = 16;
        code.mov(scratch->cvt32(), vaddr.cvt32());
        code.and_(scratch->cvt32(), single_copy_atomic_block - 1);
        code.cmp(scratch->cvt32(), single_copy_atomic_block - bytes);
        code.ja(misaligned, code.T_NEAR);
    }
    else
    {
        code.test(vaddr.cvt32(), bytes - 1);
        code.jnz(misaligned, code.T_NEAR);
    }
}

std::optional<Xbyak::Reg64> AlignmentCheckScratch(RegAlloc & reg_alloc, bool lse2,
                                                  std::size_t bitsize)
{
    if (!lse2 || bitsize == 8)
    {
        return std::nullopt;
    }
    return reg_alloc.ScratchGpr();
}

Xbyak::Reg OfSize(std::size_t bitsize, Xbyak::Reg64 reg)
{
    switch (bitsize)
    {
    case 8:
        return reg.cvt8();
    case 16:
        return reg.cvt16();
    case 32:
        return reg.cvt32();
    default:
        return reg;
    }
}

Xbyak::Address MemoryOfSize(BlockOfCode & code, std::size_t bitsize, const Xbyak::RegExp & address)
{
    switch (bitsize)
    {
    case 8:
        return code.byte[address];
    case 16:
        return code.word[address];
    case 32:
        return code.dword[address];
    default:
        return code.qword[address];
    }
}

// mov and cmov at 32 bits for 8 and 16-bit operations; the bits above them are never stored
Xbyak::Reg AtLeast32Bits(std::size_t bitsize, Xbyak::Reg64 reg)
{
    return bitsize == 64 ? Xbyak::Reg{reg} : Xbyak::Reg{reg.cvt32()};
}

void EmitLoadZeroExtended(BlockOfCode & code, std::size_t bitsize, Xbyak::Reg64 result,
                          const Xbyak::RegExp & address)
{
    switch (bitsize)
    {
    case 8:
        code.movzx(result.cvt32(), code.byte[address]);
        break;
    case 16:
        code.movzx(result.cvt32(), code.word[address]);
        break;
    case 32:
        code.mov(result.cvt32(), code.dword[address]);
        break;
    default:
        code.mov(result, code.qword[address]);
        break;
    }
}

// The old value is in RAX.
void EmitAtomicOpResult(BlockOfCode & code, std::size_t bitsize, IR::AtomicOp op,
                        Xbyak::Reg64 desired, Xbyak::Reg64 operand)
{
    switch (op)
    {
    case IR::AtomicOp::Clear:
        code.mov(desired, operand);
        code.not_(desired);
        code.and_(desired, rax);
        return;
    case IR::AtomicOp::Eor:
        code.mov(desired, rax);
        code.xor_(desired, operand);
        return;
    case IR::AtomicOp::Set:
        code.mov(desired, rax);
        code.or_(desired, operand);
        return;
    default:
        break;
    }

    code.mov(desired, rax);
    code.cmp(OfSize(bitsize, rax), OfSize(bitsize, operand));
    const Xbyak::Reg cmov_desired = AtLeast32Bits(bitsize, desired);
    const Xbyak::Reg cmov_operand = AtLeast32Bits(bitsize, operand);
    switch (op)
    {
    case IR::AtomicOp::SignedMax:
        code.cmovl(cmov_desired, cmov_operand);
        return;
    case IR::AtomicOp::SignedMin:
        code.cmovg(cmov_desired, cmov_operand);
        return;
    case IR::AtomicOp::UnsignedMax:
        code.cmovb(cmov_desired, cmov_operand);
        return;
    case IR::AtomicOp::UnsignedMin:
        code.cmova(cmov_desired, cmov_operand);
        return;
    default:
        UNREACHABLE();
    }
}

} // namespace

template <std::size_t bitsize>
void A64EmitX64::EmitAtomicMemory(A64EmitContext & ctx, IR::Inst * inst)
{
    RegAlloc::ArgumentInfo args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::AtomicOp op = static_cast<IR::AtomicOp>(args[3].GetImmediateU8());
    const bool lse2 = HasLse2(conf);
    u64 (*const fallback)(A64JitState &, u64, u64, u64) = lse2 ? &AtomicMemoryFallback<bitsize, true> : &AtomicMemoryFallback<bitsize, false>;

    std::optional<DoNotFastmemMarker> fastmem_marker;
    if (!conf.check_halt_on_memory_access) {
        fastmem_marker = ShouldFastmem(ctx, inst);
    }
    if (!fastmem_marker)
    {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2], args[3]);
        code.mov(code.ABI_PARAM1, r15);
        code.CallFunction(fallback);
        EmitExitOnDataAbort(InstructionPc(inst));
        return;
    }

    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 operand = ctx.reg_alloc.UseGpr(args[2]);
    const bool single_instruction = op == IR::AtomicOp::Add || op == IR::AtomicOp::Swap;
    std::optional<Xbyak::Reg64> desired;
    if (!single_instruction)
    {
        desired = ctx.reg_alloc.ScratchGpr();
    }
    const std::optional<Xbyak::Reg64> alignment_scratch = AlignmentCheckScratch(ctx.reg_alloc, lse2, bitsize);
    std::optional<Xbyak::Reg64> track_page, track_map;
    if (conf.write_track_map)
    {
        track_page = ctx.reg_alloc.ScratchGpr();
        if (!WriteTrackMapIsLow(conf))
        {
            track_map = ctx.reg_alloc.ScratchGpr();
        }
    }

    AtomicFallbackSite site{
        .pc = InstructionPc(inst),
        .fallback = mcl::bit_cast<u64>(fallback),
        .vaddr = vaddr,
        .value = operand,
        .second_value = std::nullopt,
        .atomic_op = static_cast<u8>(op),
        .fault_locations = {},
        .abort = GenSharedLabel(),
        .end = GenSharedLabel(),
        .marker = *fastmem_marker,
    };

    EmitAtomicAlignmentCheck(code, lse2, bitsize, vaddr, alignment_scratch, *site.abort);
    bool require_abort_handling = false;
    const Xbyak::RegExp address = EmitFastmemVAddr(code, ctx, *site.abort, vaddr, require_abort_handling);

    if (single_instruction)
    {
        code.mov(AtLeast32Bits(bitsize, result), AtLeast32Bits(bitsize, operand));
        site.fault_locations.push_back(code.getCurr());
        if (op == IR::AtomicOp::Add)
        {
            code.lock();
            code.xadd(MemoryOfSize(code, bitsize, address), OfSize(bitsize, result));
        }
        else
        {
            code.xchg(MemoryOfSize(code, bitsize, address), OfSize(bitsize, result));
        }
    }
    else
    {
        site.fault_locations.push_back(code.getCurr());
        EmitLoadZeroExtended(code, bitsize, result, address);
        Xbyak::Label retry;
        code.L(retry);
        EmitAtomicOpResult(code, bitsize, op, *desired, operand);
        site.fault_locations.push_back(code.getCurr());
        code.lock();
        code.cmpxchg(MemoryOfSize(code, bitsize, address), OfSize(bitsize, *desired));
        code.jnz(retry);
    }
    code.ZeroExtendFrom(bitsize, result);
    if (track_page)
    {
        EmitWriteTrackAccess<bitsize>(code, ctx, vaddr, *track_page, track_map);
    }
    code.L(*site.end);

    ctx.deferred_emits.emplace_back(
        std::bind(&A64EmitX64::EmitAtomicFallback, this, std::move(site)));
    ctx.reg_alloc.DefineValue(inst, result);
}

template <std::size_t bitsize>
void A64EmitX64::EmitCompareAndSwapMemory(A64EmitContext & ctx, IR::Inst * inst)
{
    RegAlloc::ArgumentInfo args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool lse2 = HasLse2(conf);
    u64 (*const fallback)(A64JitState &, u64, u64, u64) = lse2 ? &CompareAndSwapFallback<bitsize, true> : &CompareAndSwapFallback<bitsize, false>;

    std::optional<DoNotFastmemMarker> fastmem_marker;
    if (!conf.check_halt_on_memory_access)
    {
        fastmem_marker = ShouldFastmem(ctx, inst);
    }
    if (!fastmem_marker)
    {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2], args[3]);
        code.mov(code.ABI_PARAM1, r15);
        code.CallFunction(fallback);
        EmitExitOnDataAbort(InstructionPc(inst));
        return;
    }

    ctx.reg_alloc.UseScratch(args[2], HostLoc::RAX);
    const Xbyak::Reg64 expected_and_result = rax;
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(args[3]);
    const std::optional<Xbyak::Reg64> alignment_scratch = AlignmentCheckScratch(ctx.reg_alloc, lse2, bitsize);
    std::optional<Xbyak::Reg64> track_page, track_map;
    if (conf.write_track_map)
    {
        track_page = ctx.reg_alloc.ScratchGpr();
        if (!WriteTrackMapIsLow(conf))
        {
            track_map = ctx.reg_alloc.ScratchGpr();
        }
    }

    AtomicFallbackSite site{
        .pc = InstructionPc(inst),
        .fallback = mcl::bit_cast<u64>(fallback),
        .vaddr = vaddr,
        .value = expected_and_result,
        .second_value = desired,
        .atomic_op = 0,
        .fault_locations = {},
        .abort = GenSharedLabel(),
        .end = GenSharedLabel(),
        .marker = *fastmem_marker,
    };

    EmitAtomicAlignmentCheck(code, lse2, bitsize, vaddr, alignment_scratch, *site.abort);
    bool require_abort_handling = false;
    const Xbyak::RegExp address = EmitFastmemVAddr(code, ctx, *site.abort, vaddr, require_abort_handling);

    site.fault_locations.push_back(code.getCurr());
    code.lock();
    code.cmpxchg(MemoryOfSize(code, bitsize, address), OfSize(bitsize, desired));
    code.ZeroExtendFrom(bitsize, expected_and_result);
    if (track_page)
    {
        EmitWriteTrackAccess<bitsize>(code, ctx, vaddr, *track_page, track_map);
    }
    code.L(*site.end);

    ctx.deferred_emits.emplace_back(
        std::bind(&A64EmitX64::EmitAtomicFallback, this, std::move(site)));
    ctx.reg_alloc.DefineValue(inst, expected_and_result);
}

// Reached from a fault at one of the fault locations, or from the address range check. It keeps
// every register but RAX, which receives the result, like the other fastmem fallbacks.
void A64EmitX64::EmitAtomicFallback(const AtomicFallbackSite & site)
{
    Xbyak::Label stub;
    code.L(*site.abort);
    code.call(stub);
    const u64 resume = mcl::bit_cast<u64>(code.getCurr());
    EmitExitOnDataAbort(site.pc, site.end.get());

    code.L(stub);
    const u64 stub_address = mcl::bit_cast<u64>(code.getCurr());
    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
    code.push(site.vaddr);
    code.push(site.value);
    if (site.second_value)
    {
        code.push(*site.second_value);
        code.pop(code.ABI_PARAM4);
    }
    else
    {
        code.mov(code.ABI_PARAM4, u32{site.atomic_op});
    }
    code.pop(code.ABI_PARAM3);
    code.pop(code.ABI_PARAM2);
    code.mov(code.ABI_PARAM1, r15);
    code.mov(rax, site.fallback);
    code.call(rax);
    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
    code.ret();

    for (const void * location : site.fault_locations)
    {
        fastmem_patch_info.emplace(
            mcl::bit_cast<u64>(location),
            FastmemPatchInfo{
                resume,
                stub_address,
                site.marker,
                conf.recompile_on_fastmem_failure,
            });
    }
}

void A64EmitX64::EmitA64AtomicMemory8(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitAtomicMemory<8>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicMemory16(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitAtomicMemory<16>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicMemory32(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitAtomicMemory<32>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicMemory64(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitAtomicMemory<64>(ctx, inst);
}

void A64EmitX64::EmitA64CompareAndSwapMemory8(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitCompareAndSwapMemory<8>(ctx, inst);
}

void A64EmitX64::EmitA64CompareAndSwapMemory16(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitCompareAndSwapMemory<16>(ctx, inst);
}

void A64EmitX64::EmitA64CompareAndSwapMemory32(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitCompareAndSwapMemory<32>(ctx, inst);
}

void A64EmitX64::EmitA64CompareAndSwapMemory64(A64EmitContext & ctx, IR::Inst * inst)
{
    EmitCompareAndSwapMemory<64>(ctx, inst);
}

void A64EmitX64::EmitA64CompareAndSwapMemory128(A64EmitContext & ctx, IR::Inst * inst)
{
    RegAlloc::ArgumentInfo args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr std::size_t stack_space = 2 * sizeof(Vector) + ABI_SHADOW_SPACE;
    ctx.reg_alloc.Use(args[1], ABI_PARAM2);
    ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
    ctx.reg_alloc.Use(args[3], HostLoc::XMM2);
    ctx.reg_alloc.EndOfAllocScope();
    ctx.reg_alloc.HostCall(nullptr);
    ctx.reg_alloc.AllocStackSpace(stack_space);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + sizeof(Vector)]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    code.mov(code.ABI_PARAM1, r15);
    code.CallFunction(&CompareAndSwap128Fallback);
    code.movaps(xmm1, xword[rsp + ABI_SHADOW_SPACE]);
    ctx.reg_alloc.ReleaseStackSpace(stack_space);
    ctx.reg_alloc.DefineValue(inst, xmm1);
    EmitExitOnDataAbort(InstructionPc(inst));
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext &, IR::Inst * inst, Xbyak::Label * end)
{
    if (!conf.check_halt_on_memory_access)
    {
        return;
    }

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};
    EmitExitOnDataAbort(current_location.PC(), end);
}

void A64EmitX64::EmitExitOnDataAbort(u64 pc, Xbyak::Label * end)
{
    Xbyak::Label skip;

    code.test(dword[r15 + offsetof(A64JitState, halt_reason)], static_cast<u32>(CpuHaltReason::DataAbort));
    if (end) {
        code.jz(*end, code.T_NEAR);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, pc);
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

}  // namespace Dynarmic::Backend::X64
