// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(__APPLE__)

#include <algorithm>
#include <limits>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>

#include "common/alignment.h"
#include "core/nce_direct_map.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"

namespace Common {

namespace {

constexpr uint64_t GiB = 1ULL << 30;

// The Darwin kernel reserves [63 GiB, 448 GiB) for itself and maps nothing below 4 GiB.
constexpr uint64_t LowWindowFloor = 4 * GiB;
constexpr uint64_t LowWindowCeiling = 63 * GiB;
// Where the low window starts in each run, so that a save state finds the game at the same address.
// macOS puts the program, its libraries and its heap below, at addresses that change in each run.
constexpr uint64_t LowWindowStart = 32 * GiB;
constexpr uint64_t HighWindowStart = 448 * GiB;
constexpr uint64_t HighWindowEnd = 512 * GiB;
constexpr uint64_t WindowAlignment = 2ULL << 20;

// Host page state. Zero is the reservation left by Reserve.
constexpr uint64_t HostNone = 1;

bool ReserveRange(uint64_t start, uint64_t size) {
    mach_vm_address_t address = start;
    const kern_return_t kr =
        mach_vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0,
                    FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_NONE);
    return kr == KERN_SUCCESS && address == start;
}

template <typename T>
T* AllocateTable(size_t count) {
    void* table = mmap(nullptr, count * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                       -1, 0);
    return table == MAP_FAILED ? nullptr : static_cast<T*>(table);
}

// Page-table operations may cover the whole guest address space, including
// holes outside the native reservations. Visit only their intersections with
// the two windows; the original address is retained for relative backing offsets.
template <typename States, typename Func>
void ForEachWindowRange(States& states, uint64_t address, uint64_t size, Func&& visit) {
    if (size > std::numeric_limits<uint64_t>::max() - address) {
        LOG_ERROR(HW_Memory, "NCE: overflowing guest range at {:#x}, size {:#x}", address, size);
        return;
    }
    const uint64_t end = address + size;
    for (auto& state : states) {
        const uint64_t begin = std::max(address, state.window.start);
        const uint64_t clipped_end = std::min(end, state.window.end);
        if (begin < clipped_end) {
            visit(state, begin, clipped_end);
        }
    }
}

} // namespace

NceDirectMap::NceDirectMap(mach_port_t backing_entry, uint8_t* base)
    : backing_base(base), entry(backing_entry) {}

NceDirectMap::~NceDirectMap() {
    if (atomic_table) munmap(atomic_table, AtomicTableSize);
    for (const WindowState& state : states) {
        munmap(reinterpret_cast<void*>(state.window.start), state.window.end - state.window.start);
        munmap(state.guest, state.guest_count * sizeof(uint64_t));
        munmap(state.host, state.guest_count / 4 * sizeof(uint64_t));
    }
}

bool NceDirectMap::Reserve(uint64_t min_low_size) {
    Window low{};
    if (LowWindowCeiling - LowWindowStart >= min_low_size &&
        ReserveRange(LowWindowStart, LowWindowCeiling - LowWindowStart)) {
        low = {LowWindowStart, LowWindowCeiling};
    } else {
        LOG_WARNING(HW_Memory, "NCE: [{:#x}, {:#x}) is not free, save states of other runs will not load",
                    LowWindowStart, LowWindowCeiling);
    }
    // Otherwise the largest free range of the low window. Another thread may map into it between
    // the scan and the reservation, so retry a few times.
    for (int attempt = 0; attempt < 4 && low.end == 0; attempt++) {
        Window best{};
        mach_vm_address_t address = LowWindowFloor;
        while (address < LowWindowCeiling) {
            mach_vm_address_t region = address;
            mach_vm_size_t region_size = 0;
            vm_region_basic_info_data_64_t info{};
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            const kern_return_t kr =
                mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
                               reinterpret_cast<vm_region_info_t>(&info), &count, &object);
            const uint64_t hole_end = kr == KERN_SUCCESS ? std::min<uint64_t>(region, LowWindowCeiling)
                                                    : LowWindowCeiling;
            const uint64_t start = AlignUp(address, WindowAlignment);
            const uint64_t end = AlignDown(hole_end, WindowAlignment);
            if (end > start && end - start > best.end - best.start) {
                best = {start, end};
            }
            if (kr != KERN_SUCCESS) {
                break;
            }
            address = region + region_size;
        }
        if (best.end - best.start < min_low_size) {
            LOG_ERROR(HW_Memory, "NCE: largest free range below 63 GiB is {:#x} bytes",
                      best.end - best.start);
            return false;
        }
        if (ReserveRange(best.start, best.end - best.start)) {
            low = best;
        }
    }
    if (low.end == 0) {
        return false;
    }
    if (!ReserveRange(HighWindowStart, HighWindowEnd - HighWindowStart)) {
        LOG_ERROR(HW_Memory, "NCE: [448 GiB, 512 GiB) is not free");
        munmap(reinterpret_cast<void*>(low.start), low.end - low.start);
        return false;
    }

    for (const Window& window : {low, Window{HighWindowStart, HighWindowEnd}}) {
        WindowState state{};
        state.window = window;
        state.guest_count = (window.end - window.start) / GuestPageSize;
        state.guest = AllocateTable<std::atomic<uint64_t>>(state.guest_count);
        state.host = AllocateTable<uint64_t>(state.guest_count / 4);
        ASSERT(state.guest != nullptr && state.host != nullptr);
        windows.push_back(window);
        states.push_back(state);
    }
    if (backing_base) {
        mach_vm_address_t table = 0;
        const auto result = mach_vm_map(mach_task_self(), &table, AtomicTableSize,
            AtomicTableSize - 1, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0, FALSE,
            VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE);
        if (result != KERN_SUCCESS) return false;
        atomic_table = reinterpret_cast<std::atomic<uint64_t>*>(table);
    }
    LOG_INFO(HW_Memory, "NCE: guest windows [{:#x}, {:#x}) and [{:#x}, {:#x})", low.start, low.end,
             HighWindowStart, HighWindowEnd);
    return true;
}

bool NceDirectMap::Contains(uint64_t address, uint64_t size) const {
    for (const Window& window : windows) {
        if (address >= window.start && address <= window.end && size <= window.end - address) {
            return true;
        }
    }
    return false;
}

std::atomic<uint64_t>* NceDirectMap::GuestEntry(uint64_t address) const {
    for (const WindowState& state : states) {
        if (address >= state.window.start && address < state.window.end) {
            return &state.guest[(address - state.window.start) / GuestPageSize];
        }
    }
    return nullptr;
}

void NceDirectMap::Map(uint64_t address, uint64_t backing_offset, uint64_t size, uint32_t perm) {
    std::scoped_lock lk{mutex};
    ForEachWindowRange(states, address, size, [&](WindowState& state, uint64_t begin, uint64_t end) {
        for (uint64_t page = begin; page < end; page += GuestPageSize) {
            auto& guest = state.guest[(page - state.window.start) / GuestPageSize];
            guest.store(Mapped | (backing_offset + page - address) | (perm & PermMask),
                        std::memory_order_relaxed);
        }
        Update(state, begin, end);
    });
}

void NceDirectMap::Unmap(uint64_t address, uint64_t size) {
    std::scoped_lock lk{mutex};
    ForEachWindowRange(states, address, size, [&](WindowState& state, uint64_t begin, uint64_t end) {
        for (uint64_t page = begin; page < end; page += GuestPageSize) {
            state.guest[(page - state.window.start) / GuestPageSize].store(
                0, std::memory_order_relaxed);
        }
        Update(state, begin, end);
    });
}

void NceDirectMap::Protect(uint64_t address, uint64_t size, uint32_t perm) {
    std::scoped_lock lk{mutex};
    ForEachWindowRange(states, address, size, [&](WindowState& state, uint64_t begin, uint64_t end) {
        for (uint64_t page = begin; page < end; page += GuestPageSize) {
            auto& guest = state.guest[(page - state.window.start) / GuestPageSize];
            const uint64_t value = guest.load(std::memory_order_relaxed);
            if ((value & Mapped) != 0) {
                guest.store((value & ~PermMask) | (perm & PermMask), std::memory_order_relaxed);
            }
        }
        Update(state, begin, end);
    });
}

void NceDirectMap::SetAccessMask(uint64_t address, uint64_t size, uint32_t allowed) {
    // Only reads and writes are ever denied: execution needs no tracking.
    const uint64_t denied = static_cast<uint64_t>(~allowed & (PermRead | PermWrite)) << DenyShift;
    std::scoped_lock lk{mutex};
    ForEachWindowRange(states, address, size, [&](WindowState& state, uint64_t begin, uint64_t end) {
        for (uint64_t page = begin; page < end; page += GuestPageSize) {
            auto& guest = state.guest[(page - state.window.start) / GuestPageSize];
            const uint64_t value = guest.load(std::memory_order_relaxed);
            if ((value & Mapped) != 0) {
                guest.store((value & ~(PermMask << DenyShift)) | denied,
                            std::memory_order_release);
            }
        }
        Update(state, begin, end);
    });
}

void NceDirectMap::SetAccessMaskBatch(std::span<const AccessMaskRange> ranges) {
    if (ranges.empty()) {
        return;
    }
    if (ranges.size() == 1) {
        SetAccessMask(ranges[0].address, ranges[0].size, ranges[0].allowed);
        return;
    }

    struct DirtyHostRange {
        size_t state_index;
        uint64_t begin;
        uint64_t end;
    };
    thread_local std::vector<DirtyHostRange> dirty;
    dirty.clear();
    dirty.reserve(ranges.size());

    std::scoped_lock lk{mutex};
    for (const AccessMaskRange& range : ranges) {
        if (range.size == 0) {
            continue;
        }
        if (range.size > std::numeric_limits<uint64_t>::max() - range.address) {
            LOG_ERROR(HW_Memory, "NCE: overflowing guest range at {:#x}, size {:#x}", range.address,
                      range.size);
            continue;
        }
        const uint64_t denied = static_cast<uint64_t>(~range.allowed & (PermRead | PermWrite)) << DenyShift;
        const uint64_t range_end = range.address + range.size;
        for (size_t state_index = 0; state_index < states.size(); ++state_index) {
            WindowState& state = states[state_index];
            const uint64_t begin = std::max(range.address, state.window.start);
            const uint64_t end = std::min(range_end, state.window.end);
            if (begin >= end) {
                continue;
            }
            for (uint64_t page = begin; page < end; page += GuestPageSize) {
                auto& guest = state.guest[(page - state.window.start) / GuestPageSize];
                const uint64_t value = guest.load(std::memory_order_relaxed);
                if ((value & Mapped) != 0) {
                    const uint64_t updated = (value & ~(PermMask << DenyShift)) | denied;
                    guest.store(updated, std::memory_order_release);
                    if (atomic_table) {
                        const uint64_t permissions =
                            (updated & PermMask) & ~((updated >> DenyShift) & PermMask);
                        const uint64_t translated =
                            (reinterpret_cast<uint64_t>(backing_base) + (updated & OffsetMask) - page) |
                            (permissions & (PermRead | PermWrite));
                        atomic_table[page / GuestPageSize].store(translated,
                                                                 std::memory_order_release);
                    }
                }
            }
            dirty.push_back(
                {state_index, AlignDown(begin, HostPageSize), AlignUp(end, HostPageSize)});
        }
    }

    if (dirty.empty()) {
        return;
    }

    std::sort(dirty.begin(), dirty.end(), [](const DirtyHostRange& a, const DirtyHostRange& b) {
        if (a.state_index != b.state_index) {
            return a.state_index < b.state_index;
        }
        return a.begin < b.begin;
    });

    DirtyHostRange cur = dirty[0];
    for (size_t i = 1; i < dirty.size(); ++i) {
        const DirtyHostRange& next = dirty[i];
        if (next.state_index == cur.state_index && next.begin <= cur.end) {
            cur.end = std::max(cur.end, next.end);
        } else {
            UpdateWindow(states[cur.state_index], cur.begin, cur.end);
            cur = next;
        }
    }
    UpdateWindow(states[cur.state_index], cur.begin, cur.end);
}

bool NceDirectMap::AccessAllowed(uint64_t address, bool write) const {
    const std::atomic<uint64_t>* guest = GuestEntry(address);
    if (guest == nullptr) {
        return false;
    }
    const uint64_t value = guest->load(std::memory_order_relaxed);
    return (value & Mapped) != 0 && (value & (write ? PermWrite : PermRead)) != 0;
}

bool NceDirectMap::TrackedAccessAllowed(uint64_t address, bool write) const {
    const auto* guest = GuestEntry(address);
    if (!guest) return false;
    const uint64_t value = guest->load(std::memory_order_acquire);
    const uint64_t permission = write ? PermWrite : PermRead;
    return (value & Mapped) != 0 && (value & permission) != 0 &&
           ((value >> DenyShift) & permission) == 0;
}

bool NceDirectMap::HostAccessAllowed(uint64_t address, bool write) const {
    for (const WindowState& state : states) {
        if (address >= state.window.start && address < state.window.end) {
            const uint64_t value = std::atomic_ref<uint64_t>{
                state.host[(address - state.window.start) / HostPageSize]}
                                  .load(std::memory_order_relaxed);
            return (value & Mapped) != 0 && (value & (write ? PermWrite : PermRead)) != 0;
        }
    }
    return false;
}

void NceDirectMap::Update(WindowState& state, uint64_t begin, uint64_t end) {
    if (atomic_table) {
        for (uint64_t page = begin; page < end; page += GuestPageSize) {
            const uint64_t value = state.guest[(page - state.window.start) / GuestPageSize].load(
                std::memory_order_relaxed);
            uint64_t translated = 0;
            if (value & Mapped) {
                const uint64_t permissions = (value & PermMask) & ~((value >> DenyShift) & PermMask);
                translated = (reinterpret_cast<uint64_t>(backing_base) + (value & OffsetMask) - page)
                             | (permissions & (PermRead | PermWrite));
            }
            atomic_table[page / GuestPageSize].store(translated, std::memory_order_release);
        }
    }
    UpdateWindow(state, begin, end);
}

void NceDirectMap::UpdateWindow(WindowState& state, uint64_t begin, uint64_t end) {
    enum class Action { None, Clear, Remap, Protect };
    struct Run {
        Action action{Action::None};
        uint64_t address{};
        uint64_t size{};
        uint64_t offset{};
        uint32_t prot{};
    } run;

    const auto flush = [&] {
        if (run.action == Action::None) {
            return;
        }
        mach_vm_address_t address = run.address;
        kern_return_t kr = KERN_SUCCESS;
        switch (run.action) {
        case Action::Clear:
            kr = mach_vm_map(mach_task_self(), &address, run.size, 0,
                             VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MEMORY_OBJECT_NULL, 0, FALSE,
                             VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_NONE);
            break;
        case Action::Remap:
            kr = mach_vm_map(mach_task_self(), &address, run.size, 0,
                             VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, run.offset, FALSE,
                             static_cast<vm_prot_t>(run.prot), VM_PROT_ALL, VM_INHERIT_NONE);
            break;
        case Action::Protect:
            kr = mach_vm_protect(mach_task_self(), address, run.size, FALSE,
                                 static_cast<vm_prot_t>(run.prot));
            break;
        case Action::None:
            break;
        }
        ASSERT_MSG(kr == KERN_SUCCESS, "NCE: host mapping of {:#x} bytes at {:#x} failed: {}",
                   run.size, run.address, kr);
        run = {};
    };

    const uint64_t first = AlignDown(begin, HostPageSize);
    const uint64_t last = AlignUp(end, HostPageSize);
    for (uint64_t host_page = first; host_page < last; host_page += HostPageSize) {
        const size_t index = (host_page - state.window.start) / HostPageSize;
        const std::atomic<uint64_t>* guest = &state.guest[index * 4];

        // Desired state of the host page.
        uint64_t desired = HostNone;
        uint64_t base = ~0ULL;
        uint32_t perm = 0;
        uint32_t denied = 0;
        bool direct = true;
        for (uint64_t i = 0; i < 4; i++) {
            const uint64_t value = guest[i].load(std::memory_order_relaxed);
            if ((value & Mapped) == 0) {
                continue;
            }
            const uint64_t page_base = (value & OffsetMask) - i * GuestPageSize;
            if (base == ~0ULL) {
                base = page_base;
            }
            direct &= page_base == base && (base % HostPageSize) == 0;
            perm |= static_cast<uint32_t>(value & PermMask);
            denied |= static_cast<uint32_t>((value >> DenyShift) & PermMask);
        }
        if (base != ~0ULL && direct) {
            uint32_t prot = perm & ~denied;
            if ((prot & PermWrite) != 0 && (prot & PermExecute) != 0) {
                prot &= ~PermWrite;
            }
            // The host has no execute-only pages; ask for read explicitly so that both mapping
            // paths give the same protection.
            if ((prot & PermExecute) != 0) {
                prot |= PermRead;
            }
            desired = Mapped | base | prot;
        }

        const uint64_t current = std::atomic_ref<uint64_t>{state.host[index]}.load(std::memory_order_relaxed);
        const uint64_t effective_current = current == 0 ? HostNone : current;
        Action action = Action::None;
        if (desired != effective_current) {
            if (desired == HostNone) {
                action = Action::Clear;
            } else if (effective_current != HostNone &&
                       (effective_current & OffsetMask) == (desired & OffsetMask)) {
                action = Action::Protect;
            } else {
                action = Action::Remap;
            }
        }
        std::atomic_ref<uint64_t>{state.host[index]}.store(desired, std::memory_order_release);

        const uint32_t prot = static_cast<uint32_t>(desired & PermMask);
        const uint64_t offset = desired & OffsetMask;
        const bool extends = action == run.action && run.address + run.size == host_page &&
                             (action == Action::Clear ||
                              (prot == run.prot &&
                               (action == Action::Protect || offset == run.offset + run.size)));
        if (!extends) {
            flush();
            if (action != Action::None) {
                run = {action, host_page, 0, offset, prot};
            }
        }
        if (action != Action::None) {
            run.size += HostPageSize;
        }
    }
    flush();
}

} // namespace Common

#endif
