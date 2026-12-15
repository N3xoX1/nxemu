// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_cache_store.h"

#ifdef NXEMU_AOT_HAS_ZSTD
#include <zstd.h>
#endif

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <limits>
#include <system_error>
#include <type_traits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace NxCpu::Aot {
namespace {

constexpr uint32_t kMaxEntriesPerModule = 1u << 20;
constexpr uint32_t kMaxCodeBytesPerEntry = 32u << 20;
constexpr uint32_t kMaxTableCount = 1u << 20;
constexpr uint32_t kEntryZstdFlag = 0x80000000u;
constexpr uint32_t kMaxEntryPayloadBytes = 64u << 20;

uint64_t Mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out) : m_out(out) {}

    template <typename T>
    void WritePod(const T& v) {
        const size_t pos = m_out.size();
        m_out.resize(pos + sizeof(T));
        std::memcpy(m_out.data() + pos, &v, sizeof(T));
    }

    template <typename T>
    void WriteTable(const std::vector<T>& table) {
        static_assert(std::is_trivially_copyable_v<T>);
        WriteBytes(table.data(), table.size() * sizeof(T));
    }

    void WriteBytes(const void* ptr, size_t n) {
        if (n == 0) return;
        const size_t pos = m_out.size();
        m_out.resize(pos + n);
        std::memcpy(m_out.data() + pos, ptr, n);
    }

private:
    std::vector<uint8_t>& m_out;
};

class Reader {
public:
    Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    size_t Remaining() const { return m_size - m_pos; }
    template <typename T>
    bool ReadPod(T& out) {
        if (Remaining() < sizeof(T)) return false;
        std::memcpy(&out, m_data + m_pos, sizeof(T));
        m_pos += sizeof(T);
        return true;
    }

    template <typename T>
    bool ReadTable(std::vector<T>& table, size_t count) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (count > Remaining() / sizeof(T)) return false;
        table.resize(count);
        return ReadBytes(table.data(), count * sizeof(T));
    }

    bool ReadBytes(void* dst, size_t n) {
        if (Remaining() < n) return false;
        if (n > 0) {
            std::memcpy(dst, m_data + m_pos, n);
            m_pos += n;
        }
        return true;
    }

    const uint8_t* ReadPayload(size_t n) {
        if (Remaining() < n) return nullptr;
        const uint8_t* ptr = m_data + m_pos;
        m_pos += n;
        return ptr;
    }

private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_pos = 0;
};

// One reusable payload buffer regardless of module size. Validate the header
// before reading code, including for caches written by an older compiler.
class FileReader {
public:
    explicit FileReader(const std::filesystem::path& path) : m_file(path, std::ios::binary) {}

    template <typename T>
    bool ReadPod(T& out) {
        return static_cast<bool>(m_file.read(reinterpret_cast<char*>(&out), sizeof(T)));
    }

    const uint8_t* ReadPayload(size_t n) {
        m_payload.resize(n);
        if (!m_file.read(reinterpret_cast<char*>(m_payload.data()), n)) return nullptr;
        return m_payload.data();
    }

private:
    std::ifstream m_file;
    std::vector<uint8_t> m_payload;
};

#pragma pack(push, 1)
struct RawFileHeader {
    char magic[8];
    uint32_t format_version;
    uint16_t host_arch;
    uint16_t codegen_id;
    uint16_t codegen_version;
    uint16_t abi_id;
    uint32_t host_isa_flags;
    uint32_t ir_options;
    uint8_t build_id[32];
    uint64_t nso_hash;
    uint32_t entry_count;
    uint32_t reserved;
    uint32_t reserved2;
    uint64_t header_checksum;
};
#pragma pack(pop)

static_assert(sizeof(RawFileHeader) == 88);

bool WriteEntryPayload(const AotEntry& e, std::vector<uint8_t>& out) {
    const uint32_t code_size = e.CodeSize();
    if (code_size > kMaxCodeBytesPerEntry || e.entry_offset >= code_size || e.fast_entry_offset >= code_size ||
        e.guest_ranges.size() > kMaxTableCount || e.slots.size() > kMaxTableCount ||
        e.relocations.size() > kMaxTableCount || e.trap_sites.size() > kMaxTableCount ||
        e.resume_sites.size() > kMaxTableCount || e.exit_sites.size() > kMaxTableCount ||
        e.unwind.platform_data.size() > kMaxTableCount) {
        return false;
    }
    Writer w(out);
    w.WritePod(e.module_offset);
    w.WritePod(e.entry_offset);
    w.WritePod(e.fast_entry_offset);
    w.WritePod(e.guest_inst_count);
    w.WritePod(code_size);
    w.WritePod(static_cast<uint32_t>(e.guest_ranges.size()));
    w.WritePod(static_cast<uint32_t>(e.slots.size()));
    w.WritePod(static_cast<uint32_t>(e.relocations.size()));
    w.WritePod(static_cast<uint32_t>(e.trap_sites.size()));
    w.WritePod(static_cast<uint32_t>(e.resume_sites.size()));
    w.WritePod(static_cast<uint32_t>(e.exit_sites.size()));
    w.WritePod(e.unwind.prologue_size);
    w.WritePod(e.unwind.pushed_gpr_mask);
    w.WritePod(e.unwind.frame_size);
    w.WritePod(e.unwind.saved_xmm_mask);
    w.WritePod(static_cast<uint32_t>(e.unwind.platform_data.size()));

    if (!e.code.empty() || !e.placed_code || e.placed_code_size == 0) {
        w.WriteTable(e.code);
    } else {
        std::vector<uint8_t> code_buf(e.placed_code, e.placed_code + e.placed_code_size);
        static constexpr uint32_t kZeroDisp = 0;
        for (const AotRelocation& rel : e.relocations) {
            if (rel.kind == RelocKind::RipSlot && size_t(rel.code_offset) + sizeof(kZeroDisp) <= code_buf.size()) {
                std::memcpy(code_buf.data() + rel.code_offset, &kZeroDisp, sizeof(kZeroDisp));
            }
        }
        w.WriteTable(code_buf);
    }
    w.WriteTable(e.guest_ranges);
    w.WriteTable(e.slots);
    w.WriteTable(e.relocations);
    w.WriteTable(e.trap_sites);
    w.WriteTable(e.resume_sites);
    w.WriteTable(e.exit_sites);
    w.WriteTable(e.unwind.platform_data);
    return out.size() <= kMaxEntryPayloadBytes;
}

bool ReadEntryPayload(const uint8_t* data, size_t size, AotEntry& e) {
    Reader r(data, size);
    uint32_t code_sz = 0, nranges = 0, nslots = 0, nrelocs = 0, ntraps = 0, ncalls = 0, nexits = 0, nunwind = 0;
    if (!r.ReadPod(e.module_offset) || !r.ReadPod(e.entry_offset) || !r.ReadPod(e.fast_entry_offset) ||
        !r.ReadPod(e.guest_inst_count) ||
        !r.ReadPod(code_sz) || !r.ReadPod(nranges) || !r.ReadPod(nslots) || !r.ReadPod(nrelocs) ||
        !r.ReadPod(ntraps) || !r.ReadPod(ncalls) || !r.ReadPod(nexits) ||
        !r.ReadPod(e.unwind.prologue_size) || !r.ReadPod(e.unwind.pushed_gpr_mask) ||
        !r.ReadPod(e.unwind.frame_size) || !r.ReadPod(e.unwind.saved_xmm_mask) || !r.ReadPod(nunwind)) {
        return false;
    }
    if (code_sz > kMaxCodeBytesPerEntry || e.entry_offset >= code_sz || e.fast_entry_offset >= code_sz ||
        nranges > kMaxTableCount ||
        nslots > kMaxTableCount || nrelocs > kMaxTableCount || ntraps > kMaxTableCount ||
        ncalls > kMaxTableCount || nexits > kMaxTableCount || nunwind > kMaxTableCount) {
        return false;
    }
    const uint64_t expected_rem = uint64_t{code_sz} + uint64_t{nranges} * sizeof(AotCodeRange) +
                                  uint64_t{nslots} * sizeof(AotSlot) + uint64_t{nrelocs} * sizeof(AotRelocation) +
                                  uint64_t{ntraps} * sizeof(AotTrapSite) + uint64_t{ncalls} * sizeof(AotResumeSite) +
                                  uint64_t{nexits} * sizeof(AotExitSite) + uint64_t{nunwind};
    if (expected_rem != r.Remaining()) {
        return false;
    }
    return r.ReadTable(e.code, code_sz) && r.ReadTable(e.guest_ranges, nranges) &&
           r.ReadTable(e.slots, nslots) && r.ReadTable(e.relocations, nrelocs) &&
           r.ReadTable(e.trap_sites, ntraps) && r.ReadTable(e.resume_sites, ncalls) &&
           r.ReadTable(e.exit_sites, nexits) && r.ReadTable(e.unwind.platform_data, nunwind) &&
           r.Remaining() == 0;
}

bool AtomicReplaceFile(const std::filesystem::path& tmp_path, const std::filesystem::path& dst_path) {
#ifdef _WIN32
    return MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(tmp_path, dst_path, ec);
    return !ec;
#endif
}

}  // namespace

uint64_t HashBytes64(const void* data, size_t size, uint64_t seed) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed ^ (size * 0x9E3779B97F4A7C15ull);
    size_t i = 0;
    while (i + 8 <= size) {
        uint64_t v = 0;
        std::memcpy(&v, p + i, 8);
        h = Mix64(h ^ v);
        i += 8;
    }
    if (i < size) {
        uint64_t tail = 0;
        std::memcpy(&tail, p + i, size - i);
        h = Mix64(h ^ tail);
    }
    return Mix64(h);
}

AotModuleKey MakeModuleKey(const uint8_t* text, size_t size, uint64_t base) {
    // Independent dependency chains allow the CPU to overlap the four mixers.
    const uint64_t len = size * 0x9E3779B97F4A7C15ull;
    uint64_t h[] = {len ^ 0x9E3779B97F4A7C15ull, len ^ 0xBF58476D1CE4E5B9ull,
                    len ^ 0x94D049BB133111EBull, len ^ 0xD6E8FEB86659FD93ull};
    size_t off = 0;
    // Stripe 32-byte chunks over four independent streams. Mix the
    // final partial stripe into all streams so the tail always participates.
    for (; off + sizeof(h) <= size; off += sizeof(h)) {
        uint64_t v[4];
        std::memcpy(v, text + off, sizeof(v));
        for (size_t j = 0; j < 4; ++j) h[j] = Mix64(h[j] ^ v[j]);
    }
    for (; off + 8 <= size; off += 8) {
        uint64_t v;
        std::memcpy(&v, text + off, 8);
        for (uint64_t& hash : h) hash = Mix64(hash ^ v);
    }
    if (off != size) {
        uint64_t tail = 0;
        std::memcpy(&tail, text + off, size - off);
        for (uint64_t& hash : h) hash = Mix64(hash ^ tail);
    }
    for (uint64_t& hash : h) hash = Mix64(hash);
    AotModuleKey key;
    std::memcpy(key.build_id.data(), h, sizeof(h));
    // ADRP, return PCs and exception exits embed absolute guest addresses.
    key.nso_hash = h[0] ^ (h[1] << 1) ^ size ^ base;
    return key;
}

HostArch DetectHostArch() {
#if defined(_M_X64) || defined(__x86_64__)
    return HostArch::X86_64;
#elif defined(_M_ARM64) || defined(__aarch64__)
    return HostArch::Arm64;
#else
    return HostArch::Unknown;
#endif
}

uint32_t DetectHostIsaFlags() {
    uint32_t flags = IsaNone;
#if defined(_M_X64) || defined(__x86_64__)
    int regs[4] = {};
    auto cpuid = [&](int leaf, int subleaf) {
#ifdef _WIN32
        __cpuidex(regs, leaf, subleaf);
#else
        __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
    };
    cpuid(0, 0);
    const int max_leaf = regs[0];
    uint32_t xcr0 = 0;
    if (max_leaf >= 1) {
        cpuid(1, 0);
        if (regs[2] & (1 << 25)) flags |= IsaAes;
        if (regs[2] & (1 << 20)) flags |= IsaSse42;
        if (regs[2] & (1 << 27)) { // OSXSAVE
#ifdef _WIN32
            xcr0 = static_cast<uint32_t>(_xgetbv(0));
#else
            uint32_t hi;
            __asm__ volatile("xgetbv" : "=a"(xcr0), "=d"(hi) : "c"(0));
#endif
        }
        if ((xcr0 & 6) == 6 && (regs[2] & (1 << 28))) {
            flags |= IsaAvx;
            if (regs[2] & (1 << 12)) flags |= IsaFma;
        }
    }
    if (max_leaf >= 7) {
        cpuid(7, 0);
        if ((flags & IsaAvx) && (regs[1] & (1 << 5))) flags |= IsaAvx2;
        if (regs[1] & (1 << 29)) flags |= IsaSha;
        if (regs[1] & (1 << 3)) flags |= IsaBmi1;
        if (regs[1] & (1 << 8)) flags |= IsaBmi2;
        if ((flags & IsaAvx) && (regs[2] & (1 << 8))) flags |= IsaGfni;
        if ((xcr0 & 0xE6) == 0xE6 && (regs[1] & (1 << 16))) flags |= IsaAvx512F;
    }
    cpuid(static_cast<int>(0x80000000u), 0);
    if (static_cast<uint32_t>(regs[0]) >= 0x80000001u) {
        cpuid(static_cast<int>(0x80000001u), 0);
        if (regs[2] & (1 << 5)) flags |= IsaLzcnt;
    }
#endif
    return flags;
}

AotCacheConfig MakeDefaultHostConfig(CodegenId codegen_id, uint16_t codegen_version, AbiId abi_id, uint32_t ir_options) {
    AotCacheConfig cfg;
    cfg.host_arch = DetectHostArch();
    cfg.host_isa_flags = DetectHostIsaFlags();
    cfg.codegen_id = codegen_id;
    cfg.codegen_version = codegen_version;
    cfg.abi_id = abi_id;
    cfg.ir_options = ir_options;
    return cfg;
}

template<class GetEntry, class Flush>
static bool EncodeModule(const AotCacheConfig& cfg, const AotModuleKey& key, size_t count,
                         GetEntry get, std::vector<uint8_t>& buffer, Flush flush) {
    if (count > kMaxEntriesPerModule) return false;
    buffer.clear();
    RawFileHeader hdr{};
    std::memcpy(hdr.magic, kAotMagic.data(), sizeof(hdr.magic));
    hdr.format_version = kAotFormatVersion;
    hdr.host_arch = static_cast<uint16_t>(cfg.host_arch);
    hdr.codegen_id = static_cast<uint16_t>(cfg.codegen_id);
    hdr.codegen_version = cfg.codegen_version;
    hdr.abi_id = static_cast<uint16_t>(cfg.abi_id);
    hdr.host_isa_flags = cfg.host_isa_flags;
    hdr.ir_options = cfg.ir_options;
    std::memcpy(hdr.build_id, key.build_id.data(), sizeof(hdr.build_id));
    hdr.nso_hash = key.nso_hash;
    hdr.entry_count = static_cast<uint32_t>(count);
    hdr.reserved = 0;
    hdr.header_checksum = HashBytes64(&hdr, sizeof(hdr) - sizeof(hdr.header_checksum));

    Writer w(buffer);
    w.WritePod(hdr);

    std::vector<uint8_t> payload;
#ifdef NXEMU_AOT_HAS_ZSTD
    std::vector<uint8_t> compressed;
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
#endif
    for (size_t i = 0; i < count; ++i) {
        const AotEntry& e = get(i);
        payload.clear();
        if (!WriteEntryPayload(e, payload)) {
#ifdef NXEMU_AOT_HAS_ZSTD
            if (cctx) ZSTD_freeCCtx(cctx);
#endif
            return false;
        }
        const uint8_t* write_ptr = payload.data();
        uint32_t write_size = static_cast<uint32_t>(payload.size());
        uint32_t size_word = write_size;
#ifdef NXEMU_AOT_HAS_ZSTD
        if (cctx && payload.size() >= 128 && payload.size() <= kMaxEntryPayloadBytes) {
            const size_t bound = ZSTD_compressBound(payload.size());
            if (compressed.size() < bound) compressed.resize(bound);
            const size_t csz = ZSTD_compressCCtx(cctx, compressed.data(), compressed.size(),
                                                 payload.data(), payload.size(), 1);
            if (!ZSTD_isError(csz) && csz + 16 < payload.size() && csz <= kMaxEntryPayloadBytes) {
                write_ptr = compressed.data();
                write_size = static_cast<uint32_t>(csz);
                size_word = write_size | kEntryZstdFlag;
            }
        }
#endif
        const uint64_t checksum = HashBytes64(write_ptr, write_size);
        w.WritePod(size_word);
        w.WritePod(checksum);
        w.WriteBytes(write_ptr, write_size);
        if (buffer.size() >= (1u << 20) && !flush()) {
#ifdef NXEMU_AOT_HAS_ZSTD
            if (cctx) ZSTD_freeCCtx(cctx);
#endif
            return false;
        }
    }
#ifdef NXEMU_AOT_HAS_ZSTD
    if (cctx) ZSTD_freeCCtx(cctx);
#endif
    return flush();
}

bool SerializeModule(const AotCacheConfig& cfg, const AotModuleKey& key, const std::vector<AotEntry>& entries,
                     std::vector<uint8_t>& out_bytes) {
    return EncodeModule(cfg, key, entries.size(), [&](size_t i) -> const AotEntry& { return entries[i]; },
                        out_bytes, [] { return true; });
}

template <typename Source, typename Visitor>
static bool DecodeModule(Source& r, const AotCacheConfig& expected_cfg, const AotModuleKey& expected_key,
                         Visitor&& visit, LoadModuleStats* stats) {
    LoadModuleStats local_stats{};
    const auto finish = [&](bool ok) {
        if (stats) *stats = local_stats;
        return ok;
    };
    RawFileHeader hdr{};
    if (!r.ReadPod(hdr)) {
        return finish(false);
    }
    if (std::memcmp(hdr.magic, kAotMagic.data(), sizeof(hdr.magic)) != 0 || hdr.format_version != kAotFormatVersion) {
        return finish(false);
    }
    const uint64_t expected_hdr_sum = HashBytes64(&hdr, sizeof(hdr) - sizeof(hdr.header_checksum));
    if (hdr.header_checksum != expected_hdr_sum || hdr.entry_count > kMaxEntriesPerModule) {
        return finish(false);
    }
    local_stats.header_valid = true;

    // Validate compatibility: exact host arch, ISA subset check (cached ISA must be supported by current host),
    // codegen id/version, ABI, IR options, build_id, and NSO hash.
    const bool isa_ok = (hdr.host_isa_flags & ~expected_cfg.host_isa_flags) == 0;
    const bool cfg_ok = hdr.host_arch == static_cast<uint16_t>(expected_cfg.host_arch) && isa_ok &&
                        hdr.codegen_id == static_cast<uint16_t>(expected_cfg.codegen_id) &&
                        hdr.codegen_version == expected_cfg.codegen_version &&
                        hdr.abi_id == static_cast<uint16_t>(expected_cfg.abi_id) &&
                        hdr.ir_options == expected_cfg.ir_options &&
                        std::memcmp(hdr.build_id, expected_key.build_id.data(), sizeof(hdr.build_id)) == 0 &&
                        hdr.nso_hash == expected_key.nso_hash;
    if (!cfg_ok) {
        return finish(false);
    }
    local_stats.config_matched = true;

#ifdef NXEMU_AOT_HAS_ZSTD
    std::vector<uint8_t> decompressed;
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx(nullptr, &ZSTD_freeDCtx);
#endif
    for (uint32_t idx = 0; idx < hdr.entry_count; ++idx) {
        uint32_t size_word = 0;
        uint64_t checksum = 0;
        if (!r.ReadPod(size_word) || !r.ReadPod(checksum)) {
            ++local_stats.entries_corrupt;
            break;
        }
        const bool is_zstd = (size_word & kEntryZstdFlag) != 0;
        const uint32_t payload_size = size_word & ~kEntryZstdFlag;
        if (!payload_size || payload_size > kMaxEntryPayloadBytes) {
            ++local_stats.entries_corrupt;
            break;
        }
        const uint8_t* payload_ptr = r.ReadPayload(payload_size);
        if (!payload_ptr) {
            ++local_stats.entries_corrupt;
            break;
        }
        if (HashBytes64(payload_ptr, payload_size) != checksum) {
            ++local_stats.entries_corrupt;
            continue;  // skip corrupt entry, keep scanning remaining intact entries
        }
        const uint8_t* raw_ptr = payload_ptr;
        size_t raw_size = payload_size;
        if (is_zstd) {
#ifdef NXEMU_AOT_HAS_ZSTD
            const unsigned long long fsz = ZSTD_getFrameContentSize(payload_ptr, payload_size);
            if (fsz == ZSTD_CONTENTSIZE_ERROR || fsz == ZSTD_CONTENTSIZE_UNKNOWN || fsz > kMaxEntryPayloadBytes) {
                ++local_stats.entries_corrupt;
                continue;
            }
            if (!dctx) dctx.reset(ZSTD_createDCtx());
            if (!dctx) {
                ++local_stats.entries_corrupt;
                continue;
            }
            decompressed.resize(static_cast<size_t>(fsz));
            const size_t dsz = ZSTD_decompressDCtx(dctx.get(), decompressed.data(), decompressed.size(),
                                                   payload_ptr, payload_size);
            if (ZSTD_isError(dsz) || dsz != decompressed.size()) {
                ++local_stats.entries_corrupt;
                continue;
            }
            raw_ptr = decompressed.data();
            raw_size = decompressed.size();
#else
            ++local_stats.entries_corrupt;
            continue;
#endif
        }
        AotEntry entry;
        if (!ReadEntryPayload(raw_ptr, raw_size, entry)) {
            ++local_stats.entries_corrupt;
            continue;
        }
        visit(std::move(entry));
        ++local_stats.entries_loaded;
    }
    return finish(true);
}

bool DeserializeModule(const uint8_t* data, size_t size, const AotCacheConfig& expected_cfg,
                       const AotModuleKey& expected_key, std::vector<AotEntry>& out_entries,
                       LoadModuleStats* stats) {
    out_entries.clear();
    Reader reader(data, data ? size : 0);
    return DecodeModule(reader, expected_cfg, expected_key,
                        [&](AotEntry&& entry) { out_entries.push_back(std::move(entry)); }, stats);
}

// ---- AotCacheStore ---------------------------------------------------------------------------

AotCacheStore::AotCacheStore(std::filesystem::path cache_dir, AotCacheConfig config, size_t max_ram_bytes)
    : m_cache_dir(std::move(cache_dir)), m_config(config), m_max_ram_bytes(max_ram_bytes) {}

std::filesystem::path AotCacheStore::ModulePath(const AotModuleKey& key) const {
    char hex[65];
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < key.build_id.size(); ++i) {
        hex[2 * i] = kHex[key.build_id[i] >> 4];
        hex[2 * i + 1] = kHex[key.build_id[i] & 0xF];
    }
    hex[64] = '\0';
    // Strict and HLE share the register ABI. Keep both caches when switching modes.
    char suffix[64];
    std::snprintf(suffix, sizeof(suffix), "_%016llx_g%u_a%u%s.nxaot",
                  static_cast<unsigned long long>(key.nso_hash),
                  static_cast<unsigned>(m_config.codegen_id),
                  static_cast<unsigned>(m_config.abi_id),
                  (m_config.ir_options & IrOptHleMem) ? "_hle" : "");
    return m_cache_dir / (std::string(hex) + suffix);
}

bool AotCacheStore::ReadModule(const AotModuleKey& key, const std::function<void(AotEntry&&)>& visit,
                               LoadModuleStats* stats) const {
    FileReader reader(ModulePath(key));
    return DecodeModule(reader, m_config, key, visit, stats);
}

bool AotCacheStore::LoadModule(const AotModuleKey& key, LoadModuleStats* stats) {
    return ReadModule(key, [&](AotEntry&& entry) { Put(key, std::move(entry)); }, stats);
}

bool AotCacheStore::SaveModule(const AotModuleKey& key) const {
    // Pin immutable entries while writing. Concurrent evictions can proceed
    // without duplicating hundreds of MiB of code and fault tables.
    std::vector<std::shared_ptr<const AotEntry>> entries;
    {
        std::lock_guard lock(m_mutex);
        for (const LruNode& node : m_lru) {
            if (node.key.mod == key) {
                entries.push_back(node.entry);
            }
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(m_cache_dir, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path dst = ModulePath(key);
#ifdef _WIN32
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    std::filesystem::path tmp = dst;
    tmp += ".tmp." + std::to_string(pid);
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        std::vector<uint8_t> bytes;
        bytes.reserve(2u << 20);
        const auto flush = [&] {
            ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            bytes.clear();
            return ofs.good();
        };
        const bool ok = EncodeModule(m_config, key, entries.size(),
            [&](size_t i) -> const AotEntry& { return *entries[i]; }, bytes, flush);
        ofs.close();
        if (!ok || !ofs) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!AtomicReplaceFile(tmp, dst)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

void AotCacheStore::Put(const AotModuleKey& key, AotEntry entry) {
    PutShared(key, std::make_shared<const AotEntry>(std::move(entry)));
}

void AotCacheStore::PutShared(const AotModuleKey& key, std::shared_ptr<const AotEntry> shared) {
    if (!shared) return;
    const AotEntry& entry = *shared;
    std::lock_guard lock(m_mutex);
    const EntryKey ek{key, entry.module_offset};
    const size_t bytes = entry.ApproxBytes();
    if (const std::unordered_map<EntryKey, std::list<LruNode>::iterator, EntryKeyHash>::iterator it = m_index.find(ek); it != m_index.end()) {
        m_resident_bytes -= it->second->bytes;
        m_lru.erase(it->second);
        m_index.erase(it);
    }
    m_lru.push_front(LruNode{ek, std::move(shared), bytes});
    m_index.emplace(ek, m_lru.begin());
    m_resident_bytes += bytes;
    EvictIfNeededLocked();
}

std::shared_ptr<const AotEntry> AotCacheStore::Get(const AotModuleKey& key, uint64_t module_offset) {
    std::lock_guard lock(m_mutex);
    const EntryKey ek{key, module_offset};
    const std::unordered_map<EntryKey, std::list<LruNode>::iterator, EntryKeyHash>::iterator it = m_index.find(ek);
    if (it == m_index.end()) {
        ++m_misses;
        return nullptr;
    }
    ++m_hits;
    m_lru.splice(m_lru.begin(), m_lru, it->second);
    return it->second->entry;
}

size_t AotCacheStore::InvalidateRange(const AotModuleKey& key, uint64_t module_offset, uint64_t size) {
    if (size == 0) return 0;
    const uint64_t q_end = (module_offset > std::numeric_limits<uint64_t>::max() - size)
                               ? std::numeric_limits<uint64_t>::max()
                               : module_offset + size;
    std::lock_guard lock(m_mutex);
    size_t removed = 0;
    for (std::list<LruNode>::iterator it = m_lru.begin(); it != m_lru.end();) {
        bool hit = false;
        if (it->key.mod == key) {
            if (it->entry->guest_ranges.empty()) {
                hit = it->key.offset >= module_offset && it->key.offset < q_end;
            } else {
                for (const AotCodeRange& r : it->entry->guest_ranges) {
                    const uint64_t r_end = r.module_offset + r.size;
                    if (r.module_offset < q_end && r_end > module_offset) {
                        hit = true;
                        break;
                    }
                }
            }
        }
        if (hit) {
            m_resident_bytes -= it->bytes;
            m_index.erase(it->key);
            it = m_lru.erase(it);
            ++removed;
            ++m_invalidations;
        } else {
            ++it;
        }
    }
    return removed;
}

void AotCacheStore::Erase(const AotModuleKey& key, uint64_t module_offset) {
    std::lock_guard lock(m_mutex);
    const std::unordered_map<EntryKey, std::list<LruNode>::iterator, EntryKeyHash>::iterator it = m_index.find(EntryKey{key, module_offset});
    if (it == m_index.end()) return;
    m_resident_bytes -= it->second->bytes;
    m_lru.erase(it->second);
    m_index.erase(it);
    ++m_invalidations;
}

void AotCacheStore::ClearModule(const AotModuleKey& key) {
    std::lock_guard lock(m_mutex);
    for (std::list<LruNode>::iterator it = m_lru.begin(); it != m_lru.end();) {
        if (it->key.mod == key) {
            m_resident_bytes -= it->bytes;
            m_index.erase(it->key);
            it = m_lru.erase(it);
        } else {
            ++it;
        }
    }
}

void AotCacheStore::ClearAll() {
    std::lock_guard lock(m_mutex);
    m_lru.clear();
    m_index.clear();
    m_resident_bytes = 0;
}

AotStoreStats AotCacheStore::GetStats() const {
    std::lock_guard lock(m_mutex);
    return AotStoreStats{
        m_lru.size(),
        m_resident_bytes,
        m_max_ram_bytes,
        m_hits,
        m_misses,
        m_evictions,
        m_invalidations,
    };
}

void AotCacheStore::EvictIfNeededLocked() {
    while (m_max_ram_bytes > 0 && m_resident_bytes > m_max_ram_bytes && !m_lru.empty()) {
        const LruNode& victim = m_lru.back();
        m_resident_bytes -= victim.bytes;
        m_index.erase(victim.key);
        m_lru.pop_back();
        ++m_evictions;
    }
}

}  // namespace NxCpu::Aot
