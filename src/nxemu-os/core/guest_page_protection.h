#pragma once

#include <cstddef>
#include <span>
#include "yuzu_common/common_types.h"
#include "yuzu_common/host_memory.h"

namespace Core::Memory {

struct GpuPageWatch {
    bool cached;
    bool read_cached;
    bool write_protected;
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
    // The JIT's write map sees CPU writes, so only pages holding GPU-written bytes need a write fault
    if (!watch.cached || (mode.write_tracking && !watch.write_protected)) {
        return guest;
    }
    return guest & (Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
}

struct GuestPermissionRange {
    u64 begin;
    u64 end;
    Common::MemoryPermission permission;
};

class GuestPermissionCursor {
public:
    explicit constexpr GuestPermissionCursor(std::span<const GuestPermissionRange> ranges_)
        : ranges{ranges_} {}

    // Ranges and pages ascend: the cursor never moves back
    constexpr Common::MemoryPermission At(u64 page) {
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

    constexpr void Add(u64 page, u64 page_size, Common::MemoryPermission permission) {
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
    u64 begin{};
    u64 end{};
    Common::MemoryPermission run_permission{};
};

} // namespace Core::Memory
