// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_compiler.h"
#include "aot_fp_helpers.h"
#include "aot_ir_types.h"
#include "nxemu-module-spec/cpu.h"

#include "dynarmic/interface/A64/a64.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace NxCpu::Aot {
namespace {

constexpr uint64_t kNanVec = 1u << 16;
constexpr uint64_t kNanThree = 1u << 17;

// Only skip iterations which must take the backedge. Match the IR header
// and its fallthrough against the same instructions hashed for invalidation.
// X0/X1 are the pointers (W1 for fill/find), X2 is the optional counter.
Internal::ByteLoop RecognizeByteLoop(const Internal::FunctionIR& fn, const std::array<uint32_t, 6>& w) {
    using Loop = Internal::ByteLoop;
    const auto block = [&](unsigned start, unsigned end) {
        return std::any_of(fn.blocks.begin(), fn.blocks.end(), [&](const auto& b) {
            return b.pc == fn.entry + start * 4 && b.end_pc == fn.entry + end * 4 &&
                   (b.kind == uint32_t(Internal::BlockKind::CheckBit) || b.kind == uint32_t(Internal::BlockKind::Cond));
        });
    };
    constexpr uint32_t dec = 0xf1000442; // subs x2,x2,#1
    if (w[0] == 0x38001401 && w[1] == dec && w[2] == 0x54ffffc1 && block(0, 3)) return Loop::Fill;
    if (w[0] == 0xf8008401 && w[1] == dec && w[2] == 0x54ffffc1 && block(0, 3)) return Loop::Fill64;
    if (w[0] == 0xf800841f && w[1] == dec && w[2] == 0x54ffffc1 && block(0, 3)) return Loop::Zero64;
    const auto a = w[0] & 31, b = w[1] & 31;
    if (a < 3 || a == 31) return Loop::None;
    if (w[2] == dec && w[3] == 0x54ffffa1 && block(0, 4)) {
        if (w[0] == 0x38401420 + a && w[1] == 0x38001400 + a) return Loop::Copy;
        if (w[0] == 0x385ffc20 + a && w[1] == 0x381ffc00 + a) return Loop::Reverse;
        if (w[0] == 0xf8408420 + a && w[1] == 0xf8008400 + a) return Loop::Copy64;
    }
    if (w[0] != 0x38401400 + a) return Loop::None;
    if (w[1] == 0x35ffffe0 + a && block(0, 2)) return Loop::Scan;
    if (w[1] == 0x6b01001f + (a << 5) && (w[2] & 0xff00001f) == 0x54000000 &&
        w[3] == 0x35ffffa0 + a && block(0, 3) && block(3, 4)) return Loop::Find;
    if (b < 3 || b == 31 || b == a || w[1] != 0x38401420 + b ||
        w[2] != 0x6b00001f + (b << 16) + (a << 5) || (w[3] & 0xff00001f) != 0x54000001 ||
        !block(0, 4)) return Loop::None;
    if (w[4] == 0x35ffff80 + a && block(4, 5)) return Loop::CompareString;
    if (w[4] == dec && w[5] == 0x54ffff61 && block(4, 6)) return Loop::Compare;
    return Loop::None;
}

thread_local uint32_t g_active_fpcr = 0;

uint64_t NanOne(uint64_t a, uint64_t b, uint64_t c, uint64_t r, unsigned bits, bool three) {
    (void)r;
    return NxCpu::Aot::FpHelper::ProcessNaNsBits(a, b, c, bits, three, g_active_fpcr);
}

}  // namespace

struct AotCompiler::AbiFactsCache {
    std::mutex mutex;
    std::map<uint64_t, std::unique_ptr<AbiScan::Scanner>> scanners;  // by module base
};

AotCompiler::AotCompiler(AotCompilerOptions opts) : m_opts(opts) {}

bool AotCompiler::CompileFunction(const HotFunctionJob& job, const CodeReader& read, const StartPredicate& is_start,
                                  uint32_t fpcr, AotEntry& out_entry, std::string* out_error, AbiFactsCache* abi,
                                  const CodeBlockReader& read_block) const {
    Internal::SlotTable slots;
    const bool strict_regs = !m_opts.verified_abi && !m_opts.aapcs_abi;
    const auto boundary = [&](uint64_t pc) {
        const auto offset = pc - job.module_base;
        if (job.module_size && offset >= job.module_size) return true;
        if (is_start && is_start(pc)) return true;
        const auto word = offset >> 8;
        return job.targets && word < job.targets->size() &&
               ((*job.targets)[word] & (uint64_t{1} << ((offset >> 2) & 63))) != 0;
    };
    // Never stitch past this module or scan an unbounded branch graph on a worker.
    constexpr size_t page_bytes = 4096;
    std::array<uint32_t, page_bytes / 4> page;
    uint64_t cached_page = ~uint64_t{0};
    uint32_t budget = 65536;
    bool truncated = false;
    // Hash exactly what the translator saw. A patch can be applied after module
    // registration and thus never participate in the original module key.
    std::vector<AotCodeRange> ranges;
    std::vector<uint32_t> words;
    const auto finish_range = [&] {
        if (words.empty()) return;
        ranges.back().content_hash = HashBytes64(words.data(), ranges.back().size);
        words.clear();
    };
    std::array<uint32_t, 6> header{};
    const auto bounded_read = [&](uint64_t pc) -> std::optional<uint32_t> {
        const auto offset = pc - job.module_base;
        if (!budget || (pc & 3) || (job.module_size && (job.module_size < 4 || offset > job.module_size - 4))) {
            truncated = true;
            return std::nullopt;
        }
        --budget;
        const uint64_t base = pc & ~uint64_t{page_bytes - 1};
        if (read_block && cached_page != base && job.module_size >= page_bytes &&
            base - job.module_base <= job.module_size - page_bytes) {
            cached_page = read_block(base, page.data(), page_bytes) ? base : ~uint64_t{0};
        }
        std::optional<uint32_t> word;
        if (cached_page == base) word = page[(pc - base) / 4];
        else word = read(pc);
        if (!word) {
            truncated = true;
            return std::nullopt;
        }
        if (ranges.empty() || ranges.back().module_offset + ranges.back().size != offset) {
            finish_range();
            ranges.push_back({offset, 0, 0, 0});
        }
        if (m_opts.hle_mem && pc - job.guest_pc < sizeof(header))
            header[(pc - job.guest_pc) / 4] = *word;
        words.push_back(*word);
        ranges.back().size += 4;
        return word;
    };
    CodeReader peek;
    const bool imports = (m_opts.ToIrOptionFlags() & IrOptGroupImports) != 0;
    const bool groups = (m_opts.ToIrOptionFlags() & IrOptGroupLeaves) != 0;
    if (strict_regs && (m_opts.inline_leaves || groups || imports) && job.module_size >= 4) {
        peek = [&](uint64_t pc) -> std::optional<uint32_t> {
            if ((pc & 3) || pc - job.module_base > job.module_size - 4) return std::nullopt;
            if (pc - cached_page < page_bytes && cached_page != ~uint64_t{0})
                return page[(pc - cached_page) / 4];
            return read(pc);
        };
    }
    CodeBlockReader table_reader = read_block;
    if (!table_reader) {
        table_reader = [&](uint64_t addr, void* dst, size_t size) -> bool {
            uint8_t* out = static_cast<uint8_t*>(dst);
            for (size_t off = 0; off < size; ) {
                const uint64_t aligned = (addr + off) & ~uint64_t{3};
                const auto w = read(aligned);
                if (!w) return false;
                const size_t shift = static_cast<size_t>((addr + off) & 3u);
                const size_t take = std::min<size_t>(4u - shift, size - off);
                std::memcpy(out + off, reinterpret_cast<const uint8_t*>(&*w) + shift, take);
                off += take;
            }
            return true;
        };
    }
    Internal::FunctionIR fn = Internal::BuildFunction(job.guest_pc, fpcr, bounded_read, slots, boundary,
                                                       strict_regs && m_opts.integer_regions, peek,
                                                       strict_regs && m_opts.compact_regions ? 256u : 0u,
                                                       strict_regs ? job.linked : nullptr, strict_regs,
                                                       strict_regs && m_opts.join_suffixes, groups, imports, m_opts.inline_leaves,
                                                       (m_opts.ToIrOptionFlags() & IrOptLocalBranch) != 0,
                                                       table_reader);
    if (strict_regs && m_opts.hle_mem) fn.byte_loop = RecognizeByteLoop(fn, header);
    fn.needs_default_fpcr |= !strict_regs;
    if (truncated) fn.error = "function exceeds module or translation budget";
    if (!fn.error.empty()) {
        if (out_error) *out_error = fn.error;
        return false;
    }
    if (m_opts.verified_abi && job.allow_abi && abi && job.module_size >= 4) {
        std::lock_guard lock(abi->mutex);
        std::unique_ptr<AbiScan::Scanner>& scan = abi->scanners[job.module_base];
        if (!scan) {  // first function of this module: index its BL sites
            const uint64_t base = job.module_base, size = job.module_size & ~uint64_t{3};
            std::vector<uint8_t> code(size);
            // Never infer dead registers from a partial caller index.
            constexpr uint64_t chunk = 64 * 1024;
            for (uint64_t off = 0; off < size; off += chunk) {
                const auto bytes = std::min(chunk, size - off);
                if (read_block && read_block(base + off, code.data() + off, bytes)) continue;
                for (uint64_t i = off; i < off + bytes; i += 4) {
                    const auto w = read(base + i);
                    if (!w) return false;
                    std::memcpy(code.data() + i, &*w, 4);
                }
            }
            scan = std::make_unique<AbiScan::Scanner>(
                code.data(), base, size,
                [read, base, size](uint64_t pc, AbiScan::Block& out) {
                    return pc >= base && pc + 4 <= base + size && Internal::SummarizeBlock(pc, read, out);
                },
                [read, table_reader, base, size](uint64_t pc, uint32_t bound) {
                    return Internal::ResolveSwitchBlock(pc, bound, read, table_reader, base, size);
                });
        }
        AbiScan::Annotate<Internal::FunctionIR, Internal::BlockKind>(fn, *scan);
    }
    Internal::CompiledBlob blob;
    const auto guest_insts = fn.guest_insts;
    std::string err = Internal::CompileFunctionX64(std::move(fn), m_opts, blob);
    if (!err.empty()) {
        if (out_error) *out_error = std::move(err);
        return false;
    }

    out_entry = AotEntry{};
    out_entry.module_offset = job.module_offset;
    out_entry.entry_offset = blob.entry_offset;
    out_entry.guest_inst_count = guest_insts;
    out_entry.code = std::move(blob.code);
    for (auto& site : blob.resumes) site.guest_pc_offset -= job.module_base;
    out_entry.resume_sites = std::move(blob.resumes);

    finish_range();
    out_entry.guest_ranges = std::move(ranges);

    // Record slot table relative to module_base (bit 63 marks indirect call inline-cache pairs)
    out_entry.slots.reserve(slots.pcs.size());
    for (size_t i = 0; i < slots.pcs.size(); ++i) {
        const uint64_t raw = slots.pcs[i];
        if (raw >> 63) continue;  // BLR uses the shared immutable target table
        const bool is_rel = raw >= job.module_base && (!job.module_size || raw - job.module_base < job.module_size);
        const uint64_t target_off = is_rel ? (raw - job.module_base) : raw;
        out_entry.slots.push_back(
            AotSlot{static_cast<uint32_t>(i), SlotKind::DirectCall, static_cast<uint16_t>(is_rel ? 1 : 0), target_off});
    }
    out_entry.relocations.reserve(blob.relocs.size());
    for (const Internal::RelocRec& r : blob.relocs) {
        out_entry.relocations.push_back(
            AotRelocation{r.code_offset, RelocKind::RipSlot, 0, r.slot_index, r.addend});
    }
    out_entry.trap_sites.reserve(blob.traps.size());
    for (const Fault::Site& t : blob.traps) {
        out_entry.trap_sites.push_back(
            AotTrapSite{t.host_offset, t.resume_offset, t.kind, t.bytes, t.va_reg, t.data_reg, t.disp, t.imm});
    }
    return true;
}

CompileCallback AotCompiler::MakeCompileCallback(CodeReader read, StartPredicate is_start, uint32_t fpcr,
                                                   CodeBlockReader read_block) const {
    const AotCompilerOptions opts = m_opts;
    std::shared_ptr<AbiFactsCache> abi = opts.verified_abi ? std::make_shared<AbiFactsCache>() : nullptr;
    return [opts, abi, read = std::move(read), is_start = std::move(is_start), fpcr,
            read_block = std::move(read_block)](const HotFunctionJob& job, AotEntry& out_entry) {
        AotCompiler compiler(opts);
        return compiler.CompileFunction(job, read, is_start, fpcr, out_entry, nullptr, abi.get(), read_block);
    };
}

uint64_t AotCompiler::NanFixup(uint64_t a, uint64_t b, uint64_t c, uint64_t r, uint64_t info) {
    if (FpHelper::OpOf(info) != 0) {
        FpHelper::Run(reinterpret_cast<uint8_t*>(a), info, g_active_fpcr);
        return 0;
    }
    const unsigned bits = static_cast<unsigned>(info & 0xFF);
    const bool three = (info & kNanThree) != 0;
    if ((info & kNanVec) == 0) {
        return NanOne(a, b, c, r, bits, three);
    }
    uint8_t* p = reinterpret_cast<uint8_t*>(a);
    const size_t lanes = 16 / (bits / 8);
    for (size_t i = 0; i < lanes; ++i) {
        uint64_t v[4] = {};
        for (int k = 0; k < 4; ++k) {
            std::memcpy(&v[k], p + 16 * k + i * (bits / 8), bits / 8);
        }
        const uint64_t exp = bits == 32 ? 0x7F800000ull : 0x7FF0000000000000ull;
        const uint64_t frac = bits == 32 ? 0x007FFFFFull : 0x000FFFFFFFFFFFFFull;
        if ((v[3] & exp) == exp && (v[3] & frac) != 0) {
            const uint64_t fixed = NanOne(v[0], v[1], v[2], v[3], bits, three);
            std::memcpy(p + 48 + i * (bits / 8), &fixed, bits / 8);
        }
    }
    return 0;
}

void AotCompiler::MarkWriteTrackPage(AotGuestState* st, uint64_t page) {
    if (!st || !st->write_track_map) return;
    uint8_t* map = reinterpret_cast<uint8_t*>(st->write_track_map);
    std::atomic_ref<uint8_t>(map[page]).store(1, std::memory_order_release);
    if (st->wt_l2_offset != 0) {
        std::atomic_ref<uint8_t>(map[st->wt_l2_offset + (page >> 9)]).store(1, std::memory_order_release);
    }
    if (st->wt_l1_offset != 0) {
        std::atomic_ref<uint8_t>(map[st->wt_l1_offset + (page >> 18)]).store(1, std::memory_order_release);
    }
}

uint32_t AotCompiler::MemFallback(AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf) {
    if (!st || !buf) return 1;
    IMemory* mem = reinterpret_cast<IMemory*>(st->mem_ctx);
    if (!mem) return 1;
    const uint32_t bytes = static_cast<uint32_t>(info & 0xFFu);
    const bool is_write = (info & 0x100u) != 0;
    if ((info & 0x200u) != 0) {
        // Exclusive store: buf[0] = new value, buf[1] = expected; buf[1] = 1 when stored
        const uint64_t value = buf[0];
        const uint64_t expected = buf[1];
        bool stored = false;
        if (mem->IsValidVirtualAddressRange(vaddr, bytes)) {
            switch (bytes) {
            case 1: stored = mem->WriteExclusive8(vaddr, static_cast<uint8_t>(value), static_cast<uint8_t>(expected)); break;
            case 2: stored = mem->WriteExclusive16(vaddr, static_cast<uint16_t>(value), static_cast<uint16_t>(expected)); break;
            case 4: stored = mem->WriteExclusive32(vaddr, static_cast<uint32_t>(value), static_cast<uint32_t>(expected)); break;
            case 8: stored = mem->WriteExclusive64(vaddr, value, expected); break;
            default: break;
            }
        }
        buf[1] = stored ? 1 : 0;
        return 0;
    }
    if (!mem->IsValidVirtualAddressRange(vaddr, bytes)) {
        if (!is_write) {
            buf[0] = 0;
            buf[1] = 0;
        }
        return 0;
    }
    if (!is_write) {
        buf[0] = 0;
        buf[1] = 0;
        switch (bytes) {
        case 1: buf[0] = mem->Read8(vaddr); break;
        case 2: buf[0] = mem->Read16(vaddr); break;
        case 4: buf[0] = mem->Read32(vaddr); break;
        case 8: buf[0] = mem->Read64(vaddr); break;
        case 16:
            buf[0] = mem->Read64(vaddr);
            buf[1] = mem->Read64(vaddr + 8);
            break;
        default: return 1;
        }
    } else {
        switch (bytes) {
        case 1: mem->Write8(vaddr, static_cast<uint8_t>(buf[0])); break;
        case 2: mem->Write16(vaddr, static_cast<uint16_t>(buf[0])); break;
        case 4: mem->Write32(vaddr, static_cast<uint32_t>(buf[0])); break;
        case 8: mem->Write64(vaddr, buf[0]); break;
        case 16:
            mem->Write64(vaddr, buf[0]);
            mem->Write64(vaddr + 8, buf[1]);
            break;
        default: return 1;
        }
    }
    return 0;
}

bool AotCompiler::InstallTrampoline(AotBackgroundTier& tier) {
    std::vector<uint8_t> code;
    if (!Internal::EmitHostEntryTrampoline(code, tier.RunUntilExit(), tier.PinX8()) || code.empty()) {
        return false;
    }
    return tier.InstallTrampoline(code.data(), code.size());
}

uint64_t AotCompiler::Execute(AotBackgroundTier& tier, AotGuestState& st, uint8_t* membase, const uint8_t* host_entry,
                              uint32_t max_chain) {
    st.exit = AotExitNone;
    st.fast_table = tier.FastTable();
    if (const auto* fv = tier.FlatView()) {
        st.flat_disp = fv->disp;
        st.flat_lo = fv->lo;
        st.flat_span = fv->span;
        st.arena_base = fv->arena_base;
    } else {
        st.flat_disp = nullptr;
        st.flat_lo = 0;
        st.flat_span = 0;
        st.arena_base = 0;
    }
    st.chain_left = max_chain ? max_chain : 1;
    st.slots = reinterpret_cast<uint64_t>(tier.SlotTableBase());
    st.lookup = reinterpret_cast<uint64_t>(&AotBackgroundTier::LookupCallback);
    st.mark_page = reinterpret_cast<uint64_t>(&AotCompiler::MarkWriteTrackPage);
    st.nan_fixup = reinterpret_cast<uint64_t>(&AotCompiler::NanFixup);
    if (st.mem_fallback == 0) {
        st.mem_fallback = reinterpret_cast<uint64_t>(&AotCompiler::MemFallback);
    }
    const uint32_t prev_fpcr = g_active_fpcr;
    g_active_fpcr = st.fpcr;
    const uint64_t ret = tier.ExecuteRaw(&st, membase, host_entry);
    g_active_fpcr = prev_fpcr;
    return ret;
}

void AotCompiler::SyncFromDynarmic(Dynarmic::A64::Jit& jit, uint64_t tpidrro, AotGuestState& st) {
    const auto gpr = jit.GetRegisters();
    for (size_t i = 0; i < 31; ++i) {
        st.x[i] = gpr[i];
    }
    st.sp = jit.GetSP();
    st.pc = jit.GetPC();
    st.nzcv = jit.GetPstate() & 0xF0000000u;
    st.exit = AotExitNone;
    st.tpidrro = tpidrro;
    st.nan_fixup = reinterpret_cast<uint64_t>(&NanFixup);
    std::memcpy(st.v, jit.GetVectorData(), sizeof(st.v));
    st.fpcr = jit.GetFpcr();
    st.fpsr = jit.GetFpsr();
}

void AotCompiler::SyncToDynarmic(const AotGuestState& st, Dynarmic::A64::Jit& jit) {
    std::array<uint64_t, 31> gpr{};
    for (size_t i = 0; i < 31; ++i) {
        gpr[i] = st.x[i];
    }
    jit.SetRegisters(gpr);
    jit.SetSP(st.sp);
    jit.SetPC(st.pc);
    jit.SetPstate((jit.GetPstate() & ~0xF0000000u) | (st.nzcv & 0xF0000000u));
    std::memcpy(jit.GetVectorData(), st.v, sizeof(st.v));
    jit.SetFpcr(st.fpcr);
    jit.SetFpsr(st.fpsr);
}

}  // namespace NxCpu::Aot
