/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <mcl/macro/concatenate_tokens.hpp>

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;

// The running core's objects, as stored in its JIT state
inline auto* CoreMonitor(const AxxJitState& state) {
    return reinterpret_cast<std::remove_pointer_t<decltype(AxxUserConfig::global_monitor)>*>(state.core_monitor);
}
inline auto* CoreCallbacks(const AxxJitState& state) {
    return reinterpret_cast<std::remove_pointer_t<decltype(AxxUserConfig::callbacks)>*>(state.core_callbacks);
}

std::optional<s32> FoldedDisplacement(const EmitContext& ctx, const IR::Value& vaddr) {
    if (vaddr.IsImmediate() || ctx.folded_addresses.empty() || !ctx.folded_addresses.contains(vaddr.GetInst())) {
        return std::nullopt;
    }
    return static_cast<s32>(vaddr.GetInst()->GetArg(1).GetU64());
}

// lea, not add/sub, so the flags survive as they do through the fallback alone; rsp - 8 gives the
// fallback the stack alignment it has when the abort path calls it directly
template<typename Fallback>
u64 EmitFoldedAddressStub(BlockOfCode& code, Xbyak::Label& stub, Fallback fallback, Xbyak::Reg64 vaddr, s32 disp) {
    const u64 entry = mcl::bit_cast<u64>(code.getCurr());
    code.L(stub);
    code.lea(vaddr, code.ptr[vaddr + disp]);
    code.lea(rsp, code.ptr[rsp - 8]);
    code.call(fallback);
    code.lea(rsp, code.ptr[rsp + 8]);
    code.lea(vaddr, code.ptr[vaddr - disp]);
    code.ret();
    return entry;
}
}  // namespace

std::optional<AxxEmitX64::DoNotFastmemMarker> AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.Location(), inst->GetName());
    if (do_not_fastmem.count(marker) > 0) {
        return std::nullopt;
    }
    return marker;
}

FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
    // The fault comes from JIT code, never from code that holds this lock.
    std::unique_lock lock{cache_mutex};
    const auto info = fastmem_patch_info.find(rip_);

    if (!info) {
        fmt::print("dynarmic: Segfault happened within JITted code at rip = {:016x}\n", rip_);
        fmt::print("Segfault wasn't at a fastmem patch location!\n");
        fmt::print("Now dumping code.......\n\n");
        Common::DumpDisassembledX64((void*)(rip_ & ~u64(0xFFF)), 0x1000);
        ASSERT_FALSE("iter != fastmem_patch_info.end()");
    }

    FakeCall result{
        .call_rip = info->callback,
        .ret_rip = info->resume_rip,
    };

    if (info->recompile) {
        const auto marker = info->marker;
        do_not_fastmem.insert(marker);
        InvalidateBasicBlocks({std::get<0>(marker)});
    }

    return result;
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(inst, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            CoreCallback<callback>().EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    // A 32/64-bit vector load (LDR S/D, LDP S/D) on the fastmem path goes straight into an XMM
    // register (movd/movq clear the rest), not through a GPR
    bool to_xmm = false;
    if constexpr (AxxEmitX64::has_xmm_read_fallbacks && (bitsize == 32 || bitsize == 64)) {
        const auto acc = args[2].GetImmediateAccType();
        to_xmm = fastmem_marker && !ordered && (acc == IR::AccType::VEC || acc == IR::AccType::VECSTREAM) && !BaselineLoadsAndImmediates();
    }
    const int value_idx = (bitsize == 128 || to_xmm) ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();
    const auto disp = FoldedDisplacement(ctx, inst->GetArg(1));
    ASSERT(!disp || fastmem_marker);

    void (*wrapped_fn)() = nullptr;
    if constexpr (AxxEmitX64::has_xmm_read_fallbacks) {
        if (to_xmm) {
            wrapped_fn = read_fallbacks_xmm[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];
        }
    }
    if (!to_xmm) {
        wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];
    }

    SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto base_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
        const auto src_ptr = disp ? base_ptr + static_cast<size_t>(static_cast<s64>(*disp)) : base_ptr;

        const void* location = code.getCurr();
        if (to_xmm) {
            if constexpr (bitsize == 32) {
                code.movd(Xbyak::Xmm{value_idx}, dword[src_ptr]);
            } else if constexpr (bitsize == 64) {
                code.movq(Xbyak::Xmm{value_idx}, qword[src_ptr]);
            }
        } else {
            location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);
        }

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            const bool nothing_jumps_to_abort = !require_abort_handling && !conf.check_halt_on_memory_access;
            if (nothing_jumps_to_abort && !FallbackCallPerAccess()) {
                Xbyak::Label stub;
                const u64 fault_call = disp ? EmitFoldedAddressStub(code, stub, wrapped_fn, vaddr, *disp) : mcl::bit_cast<u64>(wrapped_fn);
                fastmem_patch_info.emplace(
                    mcl::bit_cast<u64>(location),
                    FastmemPatchInfo{
                        mcl::bit_cast<u64>(end->getAddress()),
                        fault_call,
                        *fastmem_marker,
                        conf.recompile_on_fastmem_failure,
                    });
                return;
            }
            code.L(*abort);
            Xbyak::Label stub;
            if (disp) {
                code.call(stub);
            } else {
                code.call(wrapped_fn);
            }
            const u64 resume = mcl::bit_cast<u64>(code.getCurr());
            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
            const u64 fault_call = disp ? EmitFoldedAddressStub(code, stub, wrapped_fn, vaddr, *disp) : mcl::bit_cast<u64>(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    resume,
                    fault_call,
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else if (to_xmm) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(nullptr);
            code.CallFunction(memory_write_128);
        } else {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
            CoreCallback<callback>().EmitCall(code);
        }
        if (ordered) {
            code.mfence();
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    // A scalar SIMD store can stay in XMM. Reserve the GPR for its fault
    // callback, but do the transfer only in the cold stub.
    std::optional<Xbyak::Xmm> from_xmm;
    if constexpr (AxxEmitX64::has_xmm_read_fallbacks && (bitsize == 32 || bitsize == 64)) {
        if (fastmem_marker && !ordered && args[2].IsInXmm() && !BaselineLoadsAndImmediates()) {
            from_xmm = ctx.reg_alloc.UseXmm(args[2]);
        }
    }
    const int value_idx = from_xmm ? ctx.reg_alloc.ScratchGpr().getIdx()
                          : bitsize == 128 ? ctx.reg_alloc.UseXmm(args[2]).getIdx()
                          : ordered ? ctx.reg_alloc.UseScratchGpr(args[2]).getIdx()
                                    : ctx.reg_alloc.UseGpr(args[2]).getIdx();

    auto disp = FoldedDisplacement(ctx, inst->GetArg(1));
    ASSERT(!disp || fastmem_marker);
    const bool stores_its_base = bitsize != 128 && value_idx == vaddr.getIdx();
    if (disp && stores_its_base) {
        const Xbyak::Reg64 full = ctx.reg_alloc.ScratchGpr();
        code.lea(full, code.ptr[vaddr + *disp]);
        vaddr = full;
        disp.reset();
    }

    void (*const write_callback)() = write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    std::optional<Xbyak::Reg64> track_page, track_map;
    if (fastmem_marker && conf.write_track_map && !ctx.write_track_skip.contains(inst)) {
        track_page = ctx.reg_alloc.ScratchGpr();
        if (!WriteTrackMapIsLow(conf)) {
            track_map = ctx.reg_alloc.ScratchGpr();
        }
    }

    SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto base_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
        const auto dest_ptr = disp ? base_ptr + static_cast<size_t>(static_cast<s64>(*disp)) : base_ptr;

        const void* location = code.getCurr();
        if (from_xmm) {
            if constexpr (bitsize == 32) {
                code.movd(code.dword[dest_ptr], *from_xmm);
            } else {
                code.movq(code.qword[dest_ptr], *from_xmm);
            }
        } else {
            location = EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);
        }
        // The last write of a group also marks the earlier writes, so its fallback comes back
        // for the marks
        const auto group = track_page ? ctx.write_track_group.find(inst) : ctx.write_track_group.end();
        const bool marks_group = group != ctx.write_track_group.end();
        SharedLabel track = GenSharedLabel();
        code.L(*track);
        const s32 track_disp = disp.value_or(0);
        if (marks_group) {
            EmitWriteTrackRange(code, ctx, vaddr, *track_page, track_map, group->second.first + track_disp,
                                group->second.second + track_disp, true);
        } else if (track_page) {
            EmitWriteTrackAccess<bitsize>(code, ctx, vaddr, *track_page, track_map, track_disp);
        }

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            void (*wrapped_fn)() = write_callback;
            if (from_xmm) {
                wrapped_fn = code.getCurr<void (*)()>();
                if constexpr (bitsize == 32) {
                    code.movd(Xbyak::Reg32{value_idx}, *from_xmm);
                } else {
                    code.movq(Xbyak::Reg64{value_idx}, *from_xmm);
                }
                code.jmp(mcl::bit_cast<const void*>(write_callback), code.T_NEAR);
            }
            const bool nothing_jumps_to_abort = !require_abort_handling && !conf.check_halt_on_memory_access;
            if (nothing_jumps_to_abort && !FallbackCallPerAccess()) {
                Xbyak::Label stub;
                const u64 fault_call = disp ? EmitFoldedAddressStub(code, stub, wrapped_fn, vaddr, *disp) : mcl::bit_cast<u64>(wrapped_fn);
                fastmem_patch_info.emplace(
                    mcl::bit_cast<u64>(location),
                    FastmemPatchInfo{
                        mcl::bit_cast<u64>((marks_group ? *track : *end).getAddress()),
                        fault_call,
                        *fastmem_marker,
                        conf.recompile_on_fastmem_failure,
                    });
                return;
            }
            code.L(*abort);
            Xbyak::Label stub;
            if (disp) {
                code.call(stub);
            } else {
                code.call(wrapped_fn);
            }
            const u64 resume = mcl::bit_cast<u64>(code.getCurr());
            EmitCheckMemoryAbort(ctx, inst, marks_group ? track.get() : end.get());
            code.jmp(marks_group ? *track : *end, code.T_NEAR);
            const u64 fault_call = disp ? EmitFoldedAddressStub(code, stub, wrapped_fn, vaddr, *disp) : mcl::bit_cast<u64>(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    resume,
                    fault_call,
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(write_callback);
            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(inst, {}, args[1]);

        code.mov(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, r15);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxJitState& state, Axx::VAddr vaddr) -> T {
                return CoreMonitor(state)->ReadAndMark<T>(state.core_processor_id, vaddr, [&]() -> T {
                    return (CoreCallbacks(state)->*callback)(vaddr);
                });
            });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(nullptr);

        code.mov(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, r15);
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxJitState& state, Axx::VAddr vaddr, Vector& ret) {
                ret = CoreMonitor(state)->ReadAndMark<Vector>(state.core_processor_id, vaddr, [&]() -> Vector {
                    return (CoreCallbacks(state)->*callback)(vaddr);
                });
            });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2]);
    } else {
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(inst);
    }

    Xbyak::Label end;

    code.mov(code.ABI_RETURN, u32(1));
    code.cmp(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.je(end);
    code.mov(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.mov(code.ABI_PARAM1, r15);
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        code.CallLambda(
            [](AxxJitState& state, Axx::VAddr vaddr, T value) -> u32 {
                return CoreMonitor(state)->DoExclusiveOperation<T>(state.core_processor_id, vaddr,
                                                                    [&](T expected) -> bool {
                                                                        return (CoreCallbacks(state)->*callback)(vaddr, value, expected);
                                                                    })
                         ? 0
                         : 1;
            });
        code.mov(code.ABI_RETURN.cvt32(), code.ABI_RETURN.cvt32());  // the status is used as zero extended
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda(
            [](AxxJitState& state, Axx::VAddr vaddr, Vector& value) -> u32 {
                return CoreMonitor(state)->DoExclusiveOperation<Vector>(state.core_processor_id, vaddr,
                                                                         [&](Vector expected) -> bool {
                                                                             return (CoreCallbacks(state)->*callback)(vaddr, value, expected);
                                                                         })
                         ? 0
                         : 1;
            });
        code.mov(code.ABI_RETURN.cvt32(), code.ABI_RETURN.cvt32());  // the status is used as zero extended
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr();

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    code.mov(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(1));
    code.mov(tmp, qword[r15 + offsetof(AxxJitState, core_excl_addr_ptr)]);
    code.mov(qword[tmp], vaddr);

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();
        bool require_abort_handling = false;

        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        fastmem_patch_info.emplace(
            mcl::bit_cast<u64>(location),
            FastmemPatchInfo{
                mcl::bit_cast<u64>(code.getCurr()),
                mcl::bit_cast<u64>(wrapped_fn),
                *fastmem_marker,
                conf.recompile_on_exclusive_fastmem_failure,
            });

        code.L(*end);

        if (require_abort_handling) {
            ctx.deferred_emits.emplace_back([=, this] {
                code.L(*abort);
                code.call(wrapped_fn);
                code.jmp(*end, code.T_NEAR);
            });
        }
    } else {
        code.call(wrapped_fn);
    }

    code.mov(tmp, qword[r15 + offsetof(AxxJitState, core_excl_value_ptr)]);
    EmitWriteMemoryMov<bitsize>(code, tmp, value_idx, false);

    EmitExclusiveUnlock(code, conf, tmp, tmp2.cvt32());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();
    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    std::optional<Xbyak::Reg64> track_page, track_map;
    if (fastmem_marker && conf.write_track_map) {
        track_page = ctx.reg_alloc.ScratchGpr();
        if (!WriteTrackMapIsLow(conf)) {
            track_map = ctx.reg_alloc.ScratchGpr();
        }
    }

    const auto wrapped_fn = exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value.getIdx())];

    EmitExclusiveLock(code, conf, tmp, eax);

    SharedLabel end = GenSharedLabel();

    code.mov(tmp, qword[r15 + offsetof(AxxJitState, core_excl_addr_ptr)]);
    code.mov(status, u32(1));
    code.cmp(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.je(*end, code.T_NEAR);
    code.cmp(qword[tmp], vaddr);
    code.jne(*end, code.T_NEAR);

    EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);

    code.mov(code.byte[r15 + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.mov(tmp, qword[r15 + offsetof(AxxJitState, core_excl_value_ptr)]);

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[tmp + 0]);
        code.mov(rdx, qword[tmp + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), tmp, false);
    }

    if (fastmem_marker) {
        SharedLabel abort = GenSharedLabel();
        bool require_abort_handling = false;

        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, tmp);

        const auto location = code.getCurr();

        if constexpr (bitsize == 128) {
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
        } else {
            switch (bitsize) {
            case 8:
                code.lock();
                code.cmpxchg(code.byte[dest_ptr], value.cvt8());
                break;
            case 16:
                code.lock();
                code.cmpxchg(word[dest_ptr], value.cvt16());
                break;
            case 32:
                code.lock();
                code.cmpxchg(dword[dest_ptr], value.cvt32());
                break;
            case 64:
                code.lock();
                code.cmpxchg(qword[dest_ptr], value.cvt64());
                break;
            default:
                UNREACHABLE();
            }
        }

        code.setnz(status.cvt8());
        if (track_page) {
            EmitWriteTrackAccess<bitsize>(code, ctx, vaddr, *track_page, track_map);
        }

        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*abort);
            code.call(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_exclusive_fastmem_failure,
                });

            code.cmp(al, 0);
            code.setz(status.cvt8());
            code.movzx(status.cvt32(), status.cvt8());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        code.call(wrapped_fn);
        code.cmp(al, 0);
        code.setz(status.cvt8());
        code.movzx(status.cvt32(), status.cvt8());
    }

    code.L(*end);

    EmitExclusiveUnlock(code, conf, tmp, eax);

    ctx.reg_alloc.DefineValue(inst, status);

    EmitCheckMemoryAbort(ctx, inst);
}

#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
