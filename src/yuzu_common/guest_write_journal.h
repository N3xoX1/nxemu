// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Diagnostic journal of the host writes to guest memory (GPU, HLE services, kernel clears) and of
// the mapping changes. Every module of the process records into the same ring, so that a guest
// crash on corrupted memory can show which host write last touched the corrupted object.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <functional>
#include <thread>
#endif

namespace Common::GuestWriteJournal {

enum class Source : uint16_t {
    // nxemu-os: guest memory accessors used by HLE code (and the JIT slow path)
    MemWrite = 1,     // Memory::Write<T>, only suspicious values (zero or low 32 bits zero)
    MemWriteBlock,    // Memory::WriteBlock / WriteBlockUnsafe
    MemZeroBlock,     // Memory::ZeroBlock
    MemCopyBlock,     // Memory::CopyBlock
    // nxemu-os: kernel
    KernelClear,      // KPageTable / KMemoryManager clear of a physical range
    KernelSharedClear,// KSharedMemory clear
    HostClear,        // HostMemory::ClearBackingRegion (physical offset)
    HostReclaim,      // HostMemory::ReleaseFreeBackingRange zeroes free granules
    MapRegion,        // Memory::MapMemoryRegion (addr = VA, aux = physical)
    UnmapRegion,      // Memory::UnmapRegion
    ProtectRegion,    // Memory::ProtectRegion (value = permissions)
    // nxemu-os: nvdrv
    NvMapAlloc,       // nvmap handle backed by guest memory (addr = VA, value = handle)
    NvMapFree,        // nvmap handle freed (addr = VA, value = handle, extra = 1 if finalized)
    NvMapUnmap,       // nvmap handle unmapped from the SMMU (extra = device address)
    GpuMap,           // GPU MemoryManager::Map (extra = GPU VA, aux = device address)
    GpuUnmap,         // GPU MemoryManager::Unmap (extra = GPU VA)
    // nxemu-video: device memory
    DevMap = 40,      // DeviceMemoryManager::Map (addr = VA, extra = device address)
    DevUnmap,         // DeviceMemoryManager::Unmap (extra = device address)
    DevWrite,         // DeviceMemoryManager::Write<T>
    DevWriteBlock,    // DeviceMemoryManager::WriteBlock
    DevWriteBlockUnsafe,
    DevReadback,      // DeviceMemoryManager::WriteBlockForGpuReadback
    DevInPlaceReadback,
    // nxemu-video: raw pointer writes
    GpuWrite = 60,    // MemoryManager::Write<T> (semaphores, reports; extra = GPU VA)
    GpuWriteBlock,    // MemoryManager::WriteBlockImpl raw copy (extra = GPU VA)
    GpuWriteCached,   // MemoryManager::WriteBlockCached raw copy (extra = GPU VA)
    QueryWrite,       // query cache result write (extra = device address)
    QueryTimestamp,   // query cache timestamp write
    FastCopy,         // engines fast copy destination
    BufferRawWrite,   // buffer cache raw pointer write
};

struct Entry {
    uint64_t time_ns;   // steady clock
    uint64_t addr;      // guest VA when known
    uint64_t aux;       // host pointer into guest backing (or physical offset, see source)
    uint64_t value;     // first 8 bytes written
    uint64_t extra;     // GPU VA or device address
    uint32_t size;
    uint16_t source;
    uint16_t thread;
};
static_assert(sizeof(Entry) == 48);

constexpr uint64_t Magic = 0x314C4E524A57474EULL; // "NGWJRNL1"
constexpr size_t EntryCount = size_t{1} << 20;    // 48 MiB
// Lines of the full journal written by a dump; the focus sections scan the whole ring
constexpr size_t DumpedEntries = size_t{1} << 17;

struct alignas(64) Header {
    uint64_t magic;
    std::atomic<uint64_t> next;
    std::atomic<uint64_t> backing_base; // host address of the guest physical memory backing
    std::atomic<uint64_t> backing_size;
    std::atomic<uint32_t> dumps;
};

struct Ring {
    Header* header{};
    Entry* entries{};
};

inline Ring OpenRing() {
    constexpr size_t bytes = sizeof(Header) + sizeof(Entry) * EntryCount;
#ifdef _WIN32
    wchar_t name[64];
    std::swprintf(name, 64, L"Local\\nxemu-guest-write-journal-%lu", GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(bytes), name);
    if (mapping == nullptr) {
        return {};
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    if (view == nullptr) {
        CloseHandle(mapping);
        return {};
    }
    // The mapping stays open for the life of the process
    auto* header = static_cast<Header*>(view);
    uint64_t expected = 0;
    // Zero-filled pages: the first opener stamps the magic
    reinterpret_cast<std::atomic<uint64_t>*>(&header->magic)
        ->compare_exchange_strong(expected, Magic);
    return Ring{header, reinterpret_cast<Entry*>(static_cast<uint8_t*>(view) + sizeof(Header))};
#else
    // One ring per module outside Windows
    static std::vector<uint8_t> storage(bytes);
    auto* header = reinterpret_cast<Header*>(storage.data());
    header->magic = Magic;
    return Ring{header, reinterpret_cast<Entry*>(storage.data() + sizeof(Header))};
#endif
}

/// Diagnostic switches, set by the Diag menu of the status bar (read once per module load)
inline bool EnvFlag(const char* name, bool default_value) {
#ifdef _WIN32
    char buffer[16];
    const DWORD length = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    if (length == 0 || length >= sizeof(buffer)) {
        return default_value;
    }
    return buffer[0] != '0';
#else
    const char* const value = std::getenv(name);
    return value == nullptr ? default_value : value[0] != '0';
#endif
}

inline bool Enabled() {
    static const bool enabled = EnvFlag("NXEMU_DIAG_JOURNAL", true);
    return enabled;
}

/// Drop the delayed GPU writes whose guest mapping changed since they were queued
inline bool SkipStaleWrites() {
    static const bool skip = EnvFlag("NXEMU_DIAG_SKIP_STALE", false);
    return skip;
}

inline const Ring& GetRing() {
    static const Ring ring = Enabled() ? OpenRing() : Ring{};
    return ring;
}

inline uint16_t ThreadTag() {
#ifdef _WIN32
    return static_cast<uint16_t>(GetCurrentThreadId());
#else
    return static_cast<uint16_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}

inline uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

inline void Record(Source source, uint64_t addr, uint64_t aux, const void* data, uint64_t size,
                   uint64_t extra = 0) {
    const Ring& ring = GetRing();
    if (ring.header == nullptr) {
        return;
    }
    uint64_t value = 0;
    if (data != nullptr && size != 0) {
        std::memcpy(&value, data, size < 8 ? size : 8);
    }
    const uint64_t index = ring.header->next.fetch_add(1, std::memory_order_relaxed);
    Entry& entry = ring.entries[index & (EntryCount - 1)];
    entry.time_ns = NowNs();
    entry.addr = addr;
    entry.aux = aux;
    entry.value = value;
    entry.extra = extra;
    entry.size = static_cast<uint32_t>(size > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : size);
    entry.source = static_cast<uint16_t>(source);
    entry.thread = ThreadTag();
}

/// Records an event that carries a value instead of written data
inline void RecordEvent(Source source, uint64_t addr, uint64_t aux, uint64_t size, uint64_t value,
                        uint64_t extra = 0) {
    const Ring& ring = GetRing();
    if (ring.header == nullptr) {
        return;
    }
    const uint64_t index = ring.header->next.fetch_add(1, std::memory_order_relaxed);
    Entry& entry = ring.entries[index & (EntryCount - 1)];
    entry.time_ns = NowNs();
    entry.addr = addr;
    entry.aux = aux;
    entry.value = value;
    entry.extra = extra;
    entry.size = static_cast<uint32_t>(size > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : size);
    entry.source = static_cast<uint16_t>(source);
    entry.thread = ThreadTag();
}

/// A 4-byte zero or an 8-byte value whose low half is zero: what a pointer with its low half
/// overwritten looks like
inline bool IsSuspiciousValue(const void* data, uint64_t size) {
    if (size == 4) {
        uint32_t v;
        std::memcpy(&v, data, 4);
        return v == 0;
    }
    if (size == 8) {
        uint64_t v;
        std::memcpy(&v, data, 8);
        return static_cast<uint32_t>(v) == 0;
    }
    return false;
}

inline void SetBacking(const void* base, uint64_t size) {
    const Ring& ring = GetRing();
    if (ring.header != nullptr) {
        ring.header->backing_base.store(reinterpret_cast<uint64_t>(base));
        ring.header->backing_size.store(size);
    }
}

inline const char* SourceName(uint16_t source) {
    switch (static_cast<Source>(source)) {
    case Source::MemWrite: return "MemWrite";
    case Source::MemWriteBlock: return "MemWriteBlock";
    case Source::MemZeroBlock: return "MemZeroBlock";
    case Source::MemCopyBlock: return "MemCopyBlock";
    case Source::KernelClear: return "KernelClear";
    case Source::KernelSharedClear: return "KernelSharedClear";
    case Source::HostClear: return "HostClear";
    case Source::HostReclaim: return "HostReclaim";
    case Source::MapRegion: return "MapRegion";
    case Source::UnmapRegion: return "UnmapRegion";
    case Source::ProtectRegion: return "ProtectRegion";
    case Source::NvMapAlloc: return "NvMapAlloc";
    case Source::NvMapFree: return "NvMapFree";
    case Source::NvMapUnmap: return "NvMapUnmap";
    case Source::GpuMap: return "GpuMap";
    case Source::GpuUnmap: return "GpuUnmap";
    case Source::DevMap: return "DevMap";
    case Source::DevUnmap: return "DevUnmap";
    case Source::DevWrite: return "DevWrite";
    case Source::DevWriteBlock: return "DevWriteBlock";
    case Source::DevWriteBlockUnsafe: return "DevWriteBlockUnsafe";
    case Source::DevReadback: return "DevReadback";
    case Source::DevInPlaceReadback: return "DevInPlaceReadback";
    case Source::GpuWrite: return "GpuWrite";
    case Source::GpuWriteBlock: return "GpuWriteBlock";
    case Source::GpuWriteCached: return "GpuWriteCached";
    case Source::QueryWrite: return "QueryWrite";
    case Source::QueryTimestamp: return "QueryTimestamp";
    case Source::FastCopy: return "FastCopy";
    case Source::BufferRawWrite: return "BufferRawWrite";
    }
    return "?";
}

/// Address windows to look for: guest VAs and host pointers into the backing
struct Focus {
    uint64_t va;
    uint64_t host; // 0 when the VA is not mapped
};

inline void FormatEntry(std::string& out, const Entry& e, uint64_t index) {
    char line[320];
    std::snprintf(line, sizeof(line),
                  "#%llu t=%llu.%09llu %-18s tid=%04X va=%016llX host=%016llX size=%llX "
                  "value=%016llX extra=%016llX\n",
                  static_cast<unsigned long long>(index),
                  static_cast<unsigned long long>(e.time_ns / 1000000000ULL),
                  static_cast<unsigned long long>(e.time_ns % 1000000000ULL),
                  SourceName(e.source), e.thread, static_cast<unsigned long long>(e.addr),
                  static_cast<unsigned long long>(e.aux), static_cast<unsigned long long>(e.size),
                  static_cast<unsigned long long>(e.value),
                  static_cast<unsigned long long>(e.extra));
    out += line;
}

inline bool Overlaps(uint64_t start, uint64_t size, uint64_t point, uint64_t radius) {
    if (start == 0) {
        return false;
    }
    const uint64_t end = start + (size == 0 ? 1 : size);
    const uint64_t lo = point > radius ? point - radius : 0;
    const uint64_t hi = point + radius;
    return start < hi && end > lo;
}

/// Writes the ring to a file and returns the lines that touch the focus windows (at most
/// max_focus_lines). Returns an empty string when the dump budget is used up.
inline std::string Dump(const std::string& path, std::span<const Focus> focus, uint64_t radius,
                        size_t max_focus_lines, std::string& summary) {
    const Ring& ring = GetRing();
    if (ring.header == nullptr) {
        summary = "guest write journal unavailable";
        return {};
    }
    const uint64_t end = ring.header->next.load(std::memory_order_acquire);
    const uint64_t begin = end > EntryCount ? end - EntryCount : 0;
    // Copy first so the writers keep running while the file is written
    std::vector<Entry> copy(static_cast<size_t>(end - begin));
    for (uint64_t i = begin; i < end; ++i) {
        copy[static_cast<size_t>(i - begin)] = ring.entries[i & (EntryCount - 1)];
    }

    std::string focus_lines;
    std::string suspicious;
    size_t focus_count = 0;
    size_t suspicious_count = 0;
    std::vector<size_t> focus_hits;
    std::vector<size_t> suspicious_hits;
    std::string all;
    all.reserve(DumpedEntries * 150);
    for (size_t i = 0; i < copy.size(); ++i) {
        const Entry& e = copy[i];
        const uint64_t index = begin + i;
        if (copy.size() - i <= DumpedEntries) {
            FormatEntry(all, e, index);
        }
        bool hit = false;
        for (const Focus& f : focus) {
            if ((f.va != 0 && Overlaps(e.addr, e.size, f.va, radius)) ||
                (f.host != 0 && Overlaps(e.aux, e.size, f.host, radius))) {
                hit = true;
                break;
            }
        }
        if (hit) {
            focus_hits.push_back(i);
        }
        const bool small = e.size == 4 || e.size == 8;
        const bool data_write =
            e.source <= static_cast<uint16_t>(Source::MemCopyBlock) ||
            e.source >= static_cast<uint16_t>(Source::DevWrite);
        if (small && data_write && IsSuspiciousValue(&e.value, e.size)) {
            suspicious_hits.push_back(i);
        }
    }
    // Keep the most recent ones
    constexpr size_t MaxSuspiciousLines = 20000;
    focus_count = focus_hits.size();
    suspicious_count = suspicious_hits.size();
    for (size_t k = focus_hits.size() > max_focus_lines ? focus_hits.size() - max_focus_lines : 0;
         k < focus_hits.size(); ++k) {
        FormatEntry(focus_lines, copy[focus_hits[k]], begin + focus_hits[k]);
    }
    for (size_t k = suspicious_hits.size() > MaxSuspiciousLines
                        ? suspicious_hits.size() - MaxSuspiciousLines
                        : 0;
         k < suspicious_hits.size(); ++k) {
        FormatEntry(suspicious, copy[suspicious_hits[k]], begin + suspicious_hits[k]);
    }

    if (FILE* file = std::fopen(path.c_str(), "wb")) {
        std::string head;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "nxemu guest write journal: entries %llu..%llu, backing %016llX size %llX\n",
                      static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end),
                      static_cast<unsigned long long>(ring.header->backing_base.load()),
                      static_cast<unsigned long long>(ring.header->backing_size.load()));
        head += line;
        head += "focus windows (va / host):\n";
        for (const Focus& f : focus) {
            std::snprintf(line, sizeof(line), "  %016llX / %016llX\n",
                          static_cast<unsigned long long>(f.va),
                          static_cast<unsigned long long>(f.host));
            head += line;
        }
        head += "\n== entries touching the focus windows ==\n";
        std::fwrite(head.data(), 1, head.size(), file);
        std::fwrite(focus_lines.data(), 1, focus_lines.size(), file);
        static constexpr char s1[] = "\n== small writes of a zero / zero low half (most recent 20000) ==\n";
        std::fwrite(s1, 1, sizeof(s1) - 1, file);
        std::fwrite(suspicious.data(), 1, suspicious.size(), file);
        static constexpr char s2[] = "\n== last entries of the journal, oldest first ==\n";
        std::fwrite(s2, 1, sizeof(s2) - 1, file);
        std::fwrite(all.data(), 1, all.size(), file);
        std::fclose(file);
    }
    char text[256];
    std::snprintf(text, sizeof(text),
                  "guest write journal: %llu entries, %zu in focus, %zu suspicious small writes, "
                  "journal clock %llu.%09llu",
                  static_cast<unsigned long long>(end - begin), focus_count, suspicious_count,
                  static_cast<unsigned long long>(NowNs() / 1000000000ULL),
                  static_cast<unsigned long long>(NowNs() % 1000000000ULL));
    summary = text;
    return focus_lines;
}

/// Limits the dumps of a session
inline bool TakeDumpSlot(uint32_t max_dumps) {
    const Ring& ring = GetRing();
    if (ring.header == nullptr) {
        return false;
    }
    return ring.header->dumps.fetch_add(1) < max_dumps;
}

} // namespace Common::GuestWriteJournal
