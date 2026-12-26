#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <nxemu-module-spec/cpu.h>
#include <cstdint>
#include "core/host_memory.h"

namespace Core::Memory {

struct GpuPageWatch {
    bool cached;
    bool read_cached;
    bool write_protected;
    // A CPU write opened the page, and the GPU caches learn of it at the next harvest
    bool written;
};

// A write fault on a page that only the GPU caches watch can open the page instead of calling
// the video module: pages holding GPU data not in guest memory need the exact path
constexpr bool OpensOnWrite(GpuPageWatch watch) {
    return watch.cached && !watch.read_cached && !watch.write_protected;
}

class GpuPageWatchCounts {
public:
    GpuPageWatch Watch(uint64_t page) const {
        const Counts* const counts = Find(page);
        if (counts == nullptr) {
            return {};
        }
        return {.cached = counts->cached != 0,
                .read_cached = counts->read_cached != 0,
                .write_protected = counts->write_protected != 0,
                .written = counts->written};
    }

    // A count stops at zero: a remapped page can be released by a cache that never watched it
    void Add(uint64_t page, GuestPageWatch watch, int32_t delta) {
        Counts* counts = Find(page);
        if (counts == nullptr) {
            if (delta < 0) {
                return;
            }
            counts = &Allocate(page);
        }
        uint32_t& count = watch == GuestPageWatch::Cached        ? counts->cached
                     : watch == GuestPageWatch::ReadCached ? counts->read_cached
                                                           : counts->write_protected;
        if (delta > 0) {
            count += static_cast<uint32_t>(delta);
        } else {
            count -= std::min(count, static_cast<uint32_t>(-static_cast<int64_t>(delta)));
        }
        // No cache holds the page any more: the next one to cache it reads guest memory after
        if (counts->cached == 0) {
            counts->written = false;
        }
    }

    // Only a cached page can be written: false if it is not
    bool MarkWritten(uint64_t page) {
        Counts* const counts = Find(page);
        if (counts == nullptr || counts->cached == 0) {
            return false;
        }
        counts->written = true;
        return true;
    }

    bool TakeWritten(uint64_t page) {
        Counts* const counts = Find(page);
        return counts != nullptr && std::exchange(counts->written, false);
    }

private:
    struct Counts {
        uint32_t cached;
        uint32_t read_cached;
        uint32_t write_protected;
        bool written;
    };
    static constexpr uint64_t ChunkBits = 12;
    static constexpr uint64_t ChunkMask = (uint64_t{1} << ChunkBits) - 1;
    using Chunk = std::array<Counts, ChunkMask + 1>;

    Counts* Find(uint64_t page) const {
        const uint64_t chunk = page >> ChunkBits;
        if (chunk >= chunks.size() || chunks[chunk] == nullptr) {
            return nullptr;
        }
        return &(*chunks[chunk])[page & ChunkMask];
    }

    Counts& Allocate(uint64_t page) {
        const uint64_t chunk = page >> ChunkBits;
        if (chunk >= chunks.size()) {
            chunks.resize(chunk + 1);
        }
        if (chunks[chunk] == nullptr) {
            chunks[chunk] = std::make_unique<Chunk>();
        }
        return (*chunks[chunk])[page & ChunkMask];
    }

    std::vector<std::unique_ptr<Chunk>> chunks;
};

struct HostProtectionMode {
    bool write_tracking;
    bool deny_cached_reads;
};

constexpr Common::MemoryPermission HostPagePermission(GpuPageWatch watch, HostProtectionMode mode,
                                                      Common::MemoryPermission guest) {
    // The GPU may hold data for the page that guest memory does not have yet
    if (watch.read_cached || (watch.cached && mode.deny_cached_reads)) {
        return {};
    }
    // The JIT's write map or the harvest of a written page sees CPU writes: only pages holding
    // GPU-written bytes need a write fault
    if (!watch.cached || ((mode.write_tracking || watch.written) && !watch.write_protected)) {
        return guest;
    }
    return guest & (Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
}

struct GuestPermissionRange {
    uint64_t begin;
    uint64_t end;
    Common::MemoryPermission permission;
};

class GuestPermissionCursor {
public:
    explicit constexpr GuestPermissionCursor(std::span<const GuestPermissionRange> ranges_)
        : ranges{ranges_} {}

    // Ranges and pages ascend: the cursor never moves back
    constexpr Common::MemoryPermission At(uint64_t page) {
        while (next < ranges.size() && ranges[next].end <= page) {
            ++next;
        }
        if (next < ranges.size() && ranges[next].begin <= page) {
            return ranges[next].permission;
        }
        return Common::MemoryPermission::ReadWrite;
    }

private:
    std::span<const GuestPermissionRange> ranges;
    size_t next{};
};

template <typename Protect>
class ProtectRuns {
public:
    explicit constexpr ProtectRuns(Protect protect_) : protect{protect_} {}

    constexpr void Add(uint64_t page, uint64_t page_size, Common::MemoryPermission permission) {
        if (begin != end && (end != page || run_permission != permission)) {
            Flush();
        }
        if (begin == end) {
            begin = page;
            run_permission = permission;
        }
        end = page + page_size;
    }

    constexpr void Flush() {
        if (begin != end) {
            protect(begin, end - begin, run_permission);
        }
        begin = end = 0;
    }

private:
    Protect protect;
    uint64_t begin{};
    uint64_t end{};
    Common::MemoryPermission run_permission{};
};

} // namespace Core::Memory
