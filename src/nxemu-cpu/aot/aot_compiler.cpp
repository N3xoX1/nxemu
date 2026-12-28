// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_compiler.h"
#include "../host_float_mode.h"
#include "aot_fp_helpers.h"
#include "aot_ir_types.h"
#include "nxemu-module-spec/cpu.h"

#include "dynarmic/interface/A64/a64.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>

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
    const uint32_t a = w[0] & 31, b = w[1] & 31;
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
thread_local uint32_t* g_active_fpsr = nullptr;

uint64_t NanOne(uint64_t a, uint64_t b, uint64_t c, uint64_t r, unsigned bits, bool three) {
    (void)r;
    return NxCpu::Aot::FpHelper::ProcessNaNsBits(a, b, c, bits, three, g_active_fpcr);
}

float NXEMU_AOT_CALLBACK HleMathSinf(float x) noexcept { return std::sin(x); }
float NXEMU_AOT_CALLBACK HleMathCosf(float x) noexcept { return std::cos(x); }
float NXEMU_AOT_CALLBACK HleMathTanf(float x) noexcept { return std::tan(x); }
float NXEMU_AOT_CALLBACK HleMathExpf(float x) noexcept { return std::exp(x); }
float NXEMU_AOT_CALLBACK HleMathLogf(float x) noexcept { return std::log(x); }
float NXEMU_AOT_CALLBACK HleMathAsinf(float x) noexcept { return std::asin(x); }
float NXEMU_AOT_CALLBACK HleMathAcosf(float x) noexcept { return std::acos(x); }
float NXEMU_AOT_CALLBACK HleMathAtanf(float x) noexcept { return std::atan(x); }
float NXEMU_AOT_CALLBACK HleMathAtan2f(float y, float x) noexcept { return std::atan2(y, x); }
float NXEMU_AOT_CALLBACK HleMathPowf(float x, float y) noexcept { return std::pow(x, y); }
float NXEMU_AOT_CALLBACK HleMathFmodf(float x, float y) noexcept { return std::fmod(x, y); }
double NXEMU_AOT_CALLBACK HleMathSin(double x) noexcept { return std::sin(x); }
double NXEMU_AOT_CALLBACK HleMathCos(double x) noexcept { return std::cos(x); }
double NXEMU_AOT_CALLBACK HleMathTan(double x) noexcept { return std::tan(x); }
double NXEMU_AOT_CALLBACK HleMathExp(double x) noexcept { return std::exp(x); }
double NXEMU_AOT_CALLBACK HleMathLog(double x) noexcept { return std::log(x); }
double NXEMU_AOT_CALLBACK HleMathAsin(double x) noexcept { return std::asin(x); }
double NXEMU_AOT_CALLBACK HleMathAcos(double x) noexcept { return std::acos(x); }
double NXEMU_AOT_CALLBACK HleMathAtan(double x) noexcept { return std::atan(x); }
double NXEMU_AOT_CALLBACK HleMathAtan2(double y, double x) noexcept { return std::atan2(y, x); }
double NXEMU_AOT_CALLBACK HleMathPow(double x, double y) noexcept { return std::pow(x, y); }
double NXEMU_AOT_CALLBACK HleMathFmod(double x, double y) noexcept { return std::fmod(x, y); }

struct Crc32IeeeSlice4 {
    alignas(64) uint32_t t[4][256]{};
    Crc32IeeeSlice4() noexcept {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
            }
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = t[0][i];
            for (int s = 1; s < 4; ++s) {
                c = t[0][c & 0xFFu] ^ (c >> 8);
                t[s][i] = c;
            }
        }
    }
};

}  // namespace

const uint32_t* AotCrc32IeeeTable() noexcept {
    static const Crc32IeeeSlice4 kTable;
    return &kTable.t[0][0];
}

const void* const* AotHleMathTable() noexcept {
    static const void* const kTable[static_cast<size_t>(AotHleMathIndex::Count)] = {
        reinterpret_cast<const void*>(&HleMathSinf),
        reinterpret_cast<const void*>(&HleMathCosf),
        reinterpret_cast<const void*>(&HleMathTanf),
        reinterpret_cast<const void*>(&HleMathExpf),
        reinterpret_cast<const void*>(&HleMathLogf),
        reinterpret_cast<const void*>(&HleMathAsinf),
        reinterpret_cast<const void*>(&HleMathAcosf),
        reinterpret_cast<const void*>(&HleMathAtanf),
        reinterpret_cast<const void*>(&HleMathAtan2f),
        reinterpret_cast<const void*>(&HleMathPowf),
        reinterpret_cast<const void*>(&HleMathFmodf),
        reinterpret_cast<const void*>(&HleMathSin),
        reinterpret_cast<const void*>(&HleMathCos),
        reinterpret_cast<const void*>(&HleMathTan),
        reinterpret_cast<const void*>(&HleMathExp),
        reinterpret_cast<const void*>(&HleMathLog),
        reinterpret_cast<const void*>(&HleMathAsin),
        reinterpret_cast<const void*>(&HleMathAcos),
        reinterpret_cast<const void*>(&HleMathAtan),
        reinterpret_cast<const void*>(&HleMathAtan2),
        reinterpret_cast<const void*>(&HleMathPow),
        reinterpret_cast<const void*>(&HleMathFmod),
    };
    return kTable;
}

namespace {

int32_t Lz4DecompressSafeNative(const uint8_t* src, uint8_t* dst, int32_t src_size, int32_t dst_cap) noexcept {
    const uint8_t* ip = src;
    const uint8_t* const iend = src + src_size;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dst_cap;

    while (ip < iend) {
        const uint8_t token = *ip++;
        size_t lit_len = static_cast<size_t>(token >> 4);
        if (lit_len == 15u) {
            uint8_t s = 0;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                lit_len += s;
                if (lit_len > static_cast<size_t>(oend - op)) return -1;
            } while (s == 255u);
        }
        if (lit_len > static_cast<size_t>(iend - ip) || lit_len > static_cast<size_t>(oend - op)) {
            return -1;
        }
        if (lit_len != 0) {
            std::memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip == iend) {
            // Standard blocks end with literals. Leave non-standard tails to the guest.
            if (lit_len < 5 && op - lit_len != dst) return -1;
            return static_cast<int32_t>(op - dst);
        }
        if (iend - ip < 2) return -1;
        const size_t offset = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
        ip += 2;
        if (offset == 0 || offset > static_cast<size_t>(op - dst)) return -1;

        size_t match_len = static_cast<size_t>(token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t s = 0;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                match_len += s;
                if (match_len > static_cast<size_t>(oend - op)) return -1;
            } while (s == 255u);
        }
        if (match_len > static_cast<size_t>(oend - op)) return -1;

        const uint8_t* match = op - offset;
        if (offset >= match_len) {
            std::memcpy(op, match, match_len);
            op += match_len;
        } else if (offset == 1u) {
            std::memset(op, match[0], match_len);
            op += match_len;
        } else if (offset >= 8u) {
            while (match_len >= 8u) {
                std::memcpy(op, match, 8u);
                op += 8u;
                match += 8u;
                match_len -= 8u;
            }
            while (match_len-- > 0) {
                *op++ = *match++;
            }
        } else {
            for (size_t k = 0; k < match_len; ++k) {
                op[k] = match[k];
            }
            op += match_len;
        }
    }
    return -1;  // truncated block ending in a match
}

}  // namespace

int64_t NXEMU_AOT_CALLBACK AotHleLz4DecompressSafe(AotGuestState* st, uint8_t* membase,
                                                   const AotHleLz4Args* args) noexcept {
    if (!st || !args) return -1;
    const HostFloatMode float_mode(st->host_mxcsr);
    const int32_t src_size = args->src_size;
    const int32_t dst_cap = args->dst_cap;
    // Empty and malformed blocks have implementation-specific return codes.
    if (src_size <= 0 || dst_cap <= 0) return -1;
    constexpr int32_t kMaxSrc = 16 * 1024 * 1024;
    constexpr int32_t kMaxDst = 64 * 1024 * 1024;
    if (src_size > kMaxSrc || dst_cap > kMaxDst) return -1;

    const uint64_t src_va = args->src_va;
    const uint64_t dst_va = args->dst_va;
    const uint64_t src_u = static_cast<uint64_t>(src_size);
    const uint64_t dst_u = static_cast<uint64_t>(dst_cap);
    if (src_va + src_u < src_va || dst_va + dst_u < dst_va) return -1;
    // Overlap between source and destination falls back to exact guest routine.
    if (src_va < dst_va + dst_u && dst_va < src_va + src_u) return -1;

    // A custom fault handler owns mem_ctx. It need not be an IMemory.
    if (st->mem_fallback && st->mem_fallback != reinterpret_cast<uint64_t>(&AotCompiler::MemFallback)) return -1;
    IMemory* const mem = reinterpret_cast<IMemory*>(st->mem_ctx);
    if (!mem && !membase) return -1;
    if (mem && (!mem->IsValidVirtualAddressRange(src_va, src_u) ||
                !mem->IsValidVirtualAddressRange(dst_va, dst_u))) return -1;

    // Stage output until decoding succeeds. Avoid clearing the entire capacity
    // on every call, and release large allocations on every return path.
    struct Scratch {
        std::unique_ptr<uint8_t[]> data;
        size_t capacity = 0;

        uint8_t* Acquire(size_t size, std::unique_ptr<uint8_t[]>& temporary) noexcept {
            if (size > 1024 * 1024) {
                temporary.reset(new (std::nothrow) uint8_t[size]);
                return temporary.get();
            }
            if (size > capacity) {
                data.reset(new (std::nothrow) uint8_t[size]);
                capacity = data ? size : 0;
            }
            return data.get();
        }
    };
    thread_local Scratch src, dst;
    std::unique_ptr<uint8_t[]> large_src, large_dst;
    const uint8_t* src_ptr;
    if (mem) {
        uint8_t* input = src.Acquire(src_u, large_src);
        if (!input || !mem->ReadBlock(src_va, input, src_u)) return -1;
        src_ptr = input;
    } else {
        src_ptr = membase + src_va;
    }

    uint8_t* output = dst.Acquire(dst_u, large_dst);
    if (!output) return -1;
    const int32_t out_len = Lz4DecompressSafeNative(src_ptr, output, src_size, dst_cap);
    if (out_len <= 0) return out_len;
    if (mem) {
        if (!mem->WriteBlock(dst_va, output, static_cast<size_t>(out_len))) return -1;
    } else {
        std::memcpy(membase + dst_va, output, static_cast<size_t>(out_len));
    }
    if (st->write_track_map != 0) {
        const uint64_t last_pg = (dst_va + static_cast<uint64_t>(out_len) - 1u) >> 12;
        for (uint64_t pg = dst_va >> 12; pg <= last_pg; ++pg) {
            AotCompiler::MarkWriteTrackPage(st, pg);
        }
    }
    return static_cast<int64_t>(out_len);
}

AotCompiler::AotCompiler(AotCompilerOptions opts) : m_opts(opts) {}

bool AotCompiler::CompileFunction(const HotFunctionJob& job, const CodeReader& read, const StartPredicate& is_start,
                                  uint32_t fpcr, AotEntry& out_entry, std::string* out_error,
                                  const CodeBlockReader& read_block) const {
    Internal::SlotTable slots;
    const bool strict_regs = !m_opts.aapcs_abi;
    // The module of an address, for the functions copied from another one
    const auto module_at = [&](uint64_t pc) -> const RegisteredModule* {
        for (const RegisteredModule& m : job.modules) {
            if (pc - m.base_addr < m.size && m.size - (pc - m.base_addr) >= 4) return &m;
        }
        return nullptr;
    };
    const auto is_target = [&](const CallTargets& targets, uint64_t offset) {
        const uint64_t word = offset >> 8;
        return targets && word < targets->size() && ((*targets)[word] & (uint64_t{1} << ((offset >> 2) & 63))) != 0;
    };
    const auto boundary = [&](uint64_t pc) {
        const uint64_t offset = pc - job.module_base;
        if (job.module_size && offset >= job.module_size) return true;
        if (is_start && is_start(pc)) return true;
        return is_target(job.targets, offset);
    };
    // The same without the module: a copied function can be in another one
    const auto starts = [&](uint64_t pc) {
        if (pc - job.module_base < job.module_size) return boundary(pc);
        const RegisteredModule* m = module_at(pc);
        return !m || is_target(m->targets, pc - m->base_addr) || (is_start && is_start(pc));
    };
    // Never stitch past this module or scan an unbounded branch graph on a worker.
    constexpr size_t page_bytes = 4096;
    std::array<uint32_t, page_bytes / 4> page;
    uint64_t cached_page = ~uint64_t{0};
    uint32_t budget = 65536;
    bool truncated = false;
    const char* truncated_why = "";
    uint64_t truncated_pc = 0;
    // Hash exactly what the translator saw. A patch can be applied after module
    // registration and thus never participate in the original module key.
    // Every word read, by module offset. The ranges are built from them once translation is done:
    // contiguous words share one range, so a function has a few ranges instead of one per jump.
    std::vector<std::pair<uint64_t, uint32_t>> reads;
    std::vector<AotCodeRange> ranges;
    const auto finish_ranges = [&]() -> bool {
        std::sort(reads.begin(), reads.end());
        std::vector<uint32_t> words;
        for (size_t i = 0; i < reads.size(); ++i) {
            if (i > 0 && reads[i].first == reads[i - 1].first) {
                if (reads[i].second != reads[i - 1].second) return false;  // the code changed while read
                continue;
            }
            if (ranges.empty() || ranges.back().module_offset + ranges.back().size != reads[i].first) {
                if (!words.empty()) ranges.back().content_hash = HashBytes64(words.data(), ranges.back().size);
                words.clear();
                ranges.push_back({reads[i].first, 0, 0, 0});
            }
            words.push_back(reads[i].second);
            ranges.back().size += 4;
        }
        if (!words.empty()) ranges.back().content_hash = HashBytes64(words.data(), ranges.back().size);
        return true;
    };
    std::array<uint32_t, 6> header{};
    const auto bounded_read = [&](uint64_t pc) -> std::optional<uint32_t> {
        const uint64_t offset = pc - job.module_base;
        const bool outside = job.module_size && (job.module_size < 4 || offset > job.module_size - 4);
        if (!budget || (pc & 3) || (outside && !module_at(pc))) {
            if (!truncated) {
                truncated_why = !budget ? "instruction budget" : (pc & 3) ? "unaligned pc" : "outside module";
                truncated_pc = pc;
            }
            truncated = true;
            return std::nullopt;
        }
        --budget;
        const uint64_t base = pc & ~uint64_t{page_bytes - 1};
        if (read_block && !outside && cached_page != base && job.module_size >= page_bytes &&
            base - job.module_base <= job.module_size - page_bytes) {
            cached_page = read_block(base, page.data(), page_bytes) ? base : ~uint64_t{0};
        }
        std::optional<uint32_t> word;
        if (cached_page == base) word = page[(pc - base) / 4];
        else word = read(pc);
        if (!word) {
            if (!truncated) {
                truncated_why = "unreadable code";
                truncated_pc = pc;
            }
            truncated = true;
            return std::nullopt;
        }
        if (m_opts.hle_mem && pc - job.guest_pc < sizeof(header))
            header[(pc - job.guest_pc) / 4] = *word;
        reads.emplace_back(offset, *word);
        return word;
    };
    CodeReader peek;
    const bool imports = (m_opts.ToIrOptionFlags() & IrOptGroupImports) != 0;
    const bool groups = (m_opts.ToIrOptionFlags() & IrOptGroupLeaves) != 0;
    if (strict_regs && (m_opts.inline_leaves || groups || imports) && job.module_size >= 4) {
        peek = [&](uint64_t pc) -> std::optional<uint32_t> {
            if ((pc & 3) || (pc - job.module_base > job.module_size - 4 && !module_at(pc))) return std::nullopt;
            if (pc - cached_page < page_bytes && cached_page != ~uint64_t{0})
                return page[(pc - cached_page) / 4];
            return read(pc);
        };
    }
    CodeBlockReader table_reader = read_block;
    if (!table_reader) {
        table_reader = [read](uint64_t addr, void* dst, size_t size) -> bool {
            uint8_t* out = static_cast<uint8_t*>(dst);
            for (size_t off = 0; off < size; ) {
                const uint64_t aligned = (addr + off) & ~uint64_t{3};
                const std::optional<uint32_t> w = read(aligned);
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
                                                       table_reader, starts, job.profile.get(),
                                                       (m_opts.ToIrOptionFlags() & IrOptLearnTargets) != 0,
                                                       job.hot_pgo, m_opts.guest);
    if (strict_regs && m_opts.hle_mem) fn.byte_loop = RecognizeByteLoop(fn, header);
    fn.needs_default_fpcr |= !strict_regs;
    fn.fpcr_zero_only = strict_regs && job.hot_pgo && job.fpcr_zero_only;
    if (truncated) {
        char why[96];
        std::snprintf(why, sizeof(why), "function exceeds module or translation budget (%s at %llx)", truncated_why,
                      static_cast<unsigned long long>(truncated_pc));
        fn.error = why;
    }
    if (!fn.error.empty()) {
        if (out_error) *out_error = fn.error;
        return false;
    }
    Internal::CompiledBlob blob;
    const uint32_t guest_insts = fn.guest_insts;
    // CRC tables and FP constants observed by the recognizer are dependencies
    // of the emitted HLE, even when they live outside the translated blocks.
    // Read each module page once and keep its snapshot for cache invalidation.
    struct LiteralPage {
        uint64_t offset;
        std::vector<uint8_t> data;
    };
    std::vector<LiteralPage> literals;
    CodeBlockReader read_literal;
    if (m_opts.hle_mem) {
        read_literal = [&](uint64_t addr, void* dst, size_t size) {
            const uint64_t offset = addr - job.module_base;
            if (!size || size > job.module_size || offset > job.module_size - size) return false;
            const uint64_t base = offset & ~uint64_t{page_bytes - 1};
            if (size > page_bytes - (offset - base)) return false;
            std::vector<LiteralPage>::iterator it = std::find_if(literals.begin(), literals.end(), [base](const LiteralPage& p) {
                return p.offset == base;
            });
            if (it == literals.end()) {
                if (literals.size() >= 16) return false;  // bound speculative probe work
                const size_t n = std::min<uint64_t>(page_bytes, job.module_size - base);
                LiteralPage literal{base, std::vector<uint8_t>(n)};
                if (!table_reader(job.module_base + base, literal.data.data(), n)) return false;
                literals.push_back(std::move(literal));
                it = literals.end() - 1;
            }
            std::memcpy(dst, it->data.data() + (offset - base), size);
            return true;
        };
    }
    const Internal::AccessChecks checks{job.module_base, job.checked_sites, false};
    std::string err = Internal::CompileFunctionX64(std::move(fn), m_opts, blob, false, read_literal, &checks,
                                                   job.summary_of ? &job.summary_of : nullptr);
    if (!err.empty()) {
        if (out_error) *out_error = std::move(err);
        return false;
    }
    if (!finish_ranges()) {
        if (out_error) *out_error = "guest code changed during translation";
        return false;
    }
    if (blob.hle_kind != 0) {
        for (const LiteralPage& literal : literals) {
            ranges.push_back({literal.offset, static_cast<uint32_t>(literal.data.size()), 0,
                              HashBytes64(literal.data.data(), literal.data.size())});
        }
        static const char* const hle_log_env = std::getenv("NXEMU_AOT_HLE_LOG");
        if (hle_log_env && hle_log_env[0] != '\0' && hle_log_env[0] != '0') {
            static std::mutex hle_log_mtx;
            std::lock_guard<std::mutex> lock(hle_log_mtx);
            std::FILE* out = (std::strcmp(hle_log_env, "1") == 0) ? stderr : std::fopen(hle_log_env, "a");
            if (out) {
                std::fprintf(out, "[AOT-HLE] pc=0x%llx off=0x%llx kind=%u guest_insts=%u bytes=%zu\n",
                             static_cast<unsigned long long>(job.module_base + job.module_offset),
                             static_cast<unsigned long long>(job.module_offset),
                             static_cast<unsigned>(blob.hle_kind),
                             static_cast<unsigned>(guest_insts),
                             blob.code.size());
                if (out != stderr) std::fclose(out);
            }
        }
    }

    out_entry = AotEntry{};
    out_entry.module_offset = job.module_offset;
    out_entry.entry_offset = blob.entry_offset;
    out_entry.fast_entry_offset = blob.fast_entry_offset;
    out_entry.guest_inst_count = guest_insts;
    out_entry.summary = blob.summary;
    if (job.hot_pgo) out_entry.summary.flags |= AotCalleeSummary::kHotPgo;
    out_entry.summary_deps = std::move(blob.summary_deps);
    out_entry.missing_summary_callees = std::move(blob.missing_summary_callees);
    out_entry.code = std::move(blob.code);
    for (AotResumeSite& site : blob.resumes) site.guest_pc_offset -= job.module_base;
    out_entry.resume_sites = std::move(blob.resumes);

    out_entry.guest_ranges = std::move(ranges);

    // Record slot table relative to module_base
    out_entry.slots.reserve(slots.pcs.size());
    for (size_t i = 0; i < slots.pcs.size(); ++i) {
        const bool cell = slots.pcs[i] & 1;
        const uint64_t raw = slots.pcs[i] & ~uint64_t{1};
        const bool is_rel = raw >= job.module_base && (!job.module_size || raw - job.module_base < job.module_size);
        const uint64_t target_off = is_rel ? (raw - job.module_base) : raw;
        out_entry.slots.push_back(
            AotSlot{static_cast<uint32_t>(i), cell ? SlotKind::TargetCell : SlotKind::DirectCall, static_cast<uint16_t>(is_rel ? 1 : 0), target_off});
    }
    out_entry.relocations.reserve(blob.relocs.size());
    for (const Internal::RelocRec& r : blob.relocs) {
        out_entry.relocations.push_back(
            AotRelocation{r.code_offset, RelocKind::RipSlot, 0, r.slot_index, r.addend});
    }
    out_entry.trap_sites.reserve(blob.traps.size());
    for (const Fault::Site& t : blob.traps) {
        out_entry.trap_sites.push_back(
            AotTrapSite{t.host_offset, t.resume_offset, t.kind, t.bytes, t.va_reg, t.data_reg, t.disp, t.imm, t.id});
    }
    return true;
}

CompileCallback AotCompiler::MakeCompileCallback(CodeReader read, StartPredicate is_start, uint32_t fpcr,
                                                   CodeBlockReader read_block) const {
    const AotCompilerOptions opts = m_opts;
    return [opts, read = std::move(read), is_start = std::move(is_start), fpcr,
            read_block = std::move(read_block)](const HotFunctionJob& job, AotEntry& out_entry) {
        AotCompiler compiler(opts);
        // NXEMU_AOT_FAIL_LOG=<file>: one line per failed function, "pc|reason|module base"
        static const char* const fail_log = std::getenv("NXEMU_AOT_FAIL_LOG");
        std::string error;
        const bool ok = compiler.CompileFunction(job, read, is_start, fpcr, out_entry, fail_log ? &error : nullptr,
                                                 read_block);
        if (!ok && fail_log) {
            static std::mutex log_mutex;
            std::lock_guard lock(log_mutex);
            if (std::FILE* out = std::fopen(fail_log, "a")) {
                std::fprintf(out, "%llx|%s|%llx\n", static_cast<unsigned long long>(job.guest_pc),
                             error.empty() ? "no reason" : error.c_str(),
                             static_cast<unsigned long long>(job.module_base));
                std::fclose(out);
            }
        }
        return ok;
    };
}

uint64_t NXEMU_AOT_CALLBACK AotCompiler::NanFixup(uint64_t a, uint64_t b, uint64_t c, uint64_t r, uint64_t info) {
    if (FpHelper::OpOf(info) != 0) {
        FpHelper::Run(reinterpret_cast<uint8_t*>(a), info, g_active_fpcr, g_active_fpsr);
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

void NXEMU_AOT_CALLBACK AotCompiler::MarkWriteTrackPage(AotGuestState* st, uint64_t page) {
    if (!st || !st->write_track_map) return;
    const uint64_t max_pages = (st->wt_pages != ~uint64_t{0}) ? st->wt_pages : static_cast<uint64_t>(st->wt_l2_offset);
    if ((st->wt_pages != ~uint64_t{0} || max_pages != 0) && page >= max_pages) return;
    uint8_t* map = reinterpret_cast<uint8_t*>(st->write_track_map);
    std::atomic_ref<uint8_t>(map[page]).store(1, std::memory_order_release);
    if (st->wt_l2_offset != 0) {
        std::atomic_ref<uint8_t>(map[st->wt_l2_offset + (page >> 9)]).store(1, std::memory_order_release);
    }
    if (st->wt_l1_offset != 0) {
        std::atomic_ref<uint8_t>(map[st->wt_l1_offset + (page >> 18)]).store(1, std::memory_order_release);
    }
}

// The rest of a native memcpy or memset that met a page the GPU holds: one call for the whole
// block, where the scalar guest routine would go through the memory system for every access.
// Nonzero sends the caller to that routine.
static uint32_t HleBlock(AotGuestState* st, IMemory& mem, uint64_t dst, uint64_t info, uint64_t src, uint64_t size) {
    constexpr uint64_t kMaxBytes = 262144;  // bounds the time until the next cooperative poll
    if (size == 0 || size > kMaxBytes || !mem.IsValidVirtualAddressRange(dst, size)) return 1;
    alignas(64) uint8_t block[4096];
    const bool copy = (info & Fault::kInfoCopy) != 0;
    if (copy) {
        // Part of the destination may be written already, which an overlap would read back
        if (dst - src < size || src - dst < size || !mem.IsValidVirtualAddressRange(src, size)) return 1;
    } else {
        std::memset(block, static_cast<int>(src & 0xFF), sizeof(block));
    }
    for (uint64_t done = 0; done < size;) {
        const uint64_t part = std::min<uint64_t>(size - done, sizeof(block));
        if (copy && !mem.ReadBlock(src + done, block, part)) return 1;
        if (!mem.WriteBlock(dst + done, block, part)) return 1;
        done += part;
    }
    return 0;
}

uint32_t AotCompiler::MemFallback(AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf) {
    if (!st || !buf) return 1;
    const HostFloatMode float_mode(st->host_mxcsr);
    // A tagged pointer: the memory system ignores the upper 16 bits on its scalar path, so this one does too
    vaddr &= 0x0000FFFFFFFFFFFFull;
    IMemory* mem = reinterpret_cast<IMemory*>(st->mem_ctx);
    if (!mem) return 1;
    if ((info & (Fault::kInfoCopy | Fault::kInfoFill)) != 0) {
        return HleBlock(st, *mem, vaddr, info, buf[0], buf[1]);
    }
    const uint32_t bytes = static_cast<uint32_t>(info & 0xFFu);
    const bool is_write = (info & 0x100u) != 0;
    if ((info & 0x200u) != 0) {
        // Exclusive store: buf[0] = new value, buf[1] = expected; buf[1] = 1 when stored.
        // 16 bytes: buf[2] and buf[3] are the high halves of the value and of the expected one.
        const uint64_t value = buf[0];
        const uint64_t expected = buf[1];
        bool stored = false;
        if (mem->IsValidVirtualAddressRange(vaddr, bytes)) {
            switch (bytes) {
            case 1: stored = mem->WriteExclusive8(vaddr, static_cast<uint8_t>(value), static_cast<uint8_t>(expected)); break;
            case 2: stored = mem->WriteExclusive16(vaddr, static_cast<uint16_t>(value), static_cast<uint16_t>(expected)); break;
            case 4: stored = mem->WriteExclusive32(vaddr, static_cast<uint32_t>(value), static_cast<uint32_t>(expected)); break;
            case 8: stored = mem->WriteExclusive64(vaddr, value, expected); break;
            case 16: stored = mem->WriteExclusive128(vaddr, buf[2], value, buf[3], expected); break;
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
    if (!Internal::EmitHostEntryTrampoline(code, tier.RunUntilExit(), tier.PinX8(), tier.FloatTraps()) || code.empty()) {
        return false;
    }
    std::vector<uint8_t> access;
    if (!Internal::EmitCheckedAccessThunk(access, &AotBackgroundTier::CheckedAccess)) {
        return false;
    }
    return tier.InstallTrampoline(code.data(), code.size(), access);
}

void UsePrivateReservations(AotGuestState& st) {
    static thread_local uint64_t slots[kExclusiveSlots];
    static thread_local volatile int lock = 0;
    st.excl_slots = st.excl_own = slots;
    st.excl_lock = &lock;
}

uint64_t AotCompiler::Execute(AotBackgroundTier& tier, AotGuestState& st, uint8_t* membase, const uint8_t* host_entry,
                              uint32_t max_chain) {
    st.exit = AotExitNone;
    st.fast_table = tier.FastTable();
    st.chain_left = max_chain ? max_chain : 1;
    st.mark_page = &AotCompiler::MarkWriteTrackPage;
    st.checked_access = tier.CheckedAccessThunk();
    st.nan_fixup = &AotCompiler::NanFixup;
    if (!st.excl_slots) UsePrivateReservations(st);
    if (!st.hle_math_table) st.hle_math_table = AotHleMathTable();
    if (!st.hle_lz4_decompress) st.hle_lz4_decompress = &AotHleLz4DecompressSafe;
    if (!st.crc32_ieee_table) {
        st.crc32_ieee_table = AotCrc32IeeeTable();
    }
    if (st.mem_fallback == 0) {
        st.mem_fallback = reinterpret_cast<uint64_t>(&AotCompiler::MemFallback);
    }
    const uint64_t saved_pages = st.wt_pages;
    if (!st.write_track_map) {
        st.wt_pages = 0;
    } else if (st.wt_pages == ~uint64_t{0} && st.wt_l2_offset != 0) {
        st.wt_pages = st.wt_l2_offset;
    }
    const uint32_t prev_fpcr = g_active_fpcr;
    uint32_t* const prev_fpsr = g_active_fpsr;
    g_active_fpcr = st.fpcr;
    g_active_fpsr = &st.fpsr;
    if (st.fpcr & 0x01000000u) tier.NoteFpcrFz();
    const uint64_t ret = tier.ExecuteRaw(&st, membase, host_entry);
    if (ret == 0 && st.exit == AotExitFpcr && (st.fpcr & 0x01000000u) != 0) {
        tier.NoteFpcrFz(st.pc);
    }
    st.nzcv = ArmFlags(st.nzcv);
    st.wt_pages = saved_pages;
    g_active_fpcr = prev_fpcr;
    g_active_fpsr = prev_fpsr;
    return ret;
}

void AotCompiler::SyncFromDynarmic(Dynarmic::A64::Jit& jit, uint64_t tpidrro, AotGuestState& st) {
    const std::array<uint64_t, 31> gpr = jit.GetRegisters();
    for (size_t i = 0; i < 31; ++i) {
        st.x[i] = gpr[i];
    }
    st.sp = jit.GetSP();
    st.pc = jit.GetPC();
    st.nzcv = jit.GetPstate() & 0xF0000000u;
    st.exit = AotExitNone;
    st.tpidrro = tpidrro;
    st.nan_fixup = &NanFixup;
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
