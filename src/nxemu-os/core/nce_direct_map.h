// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#if defined(__APPLE__)

#include <atomic>
#include <cstddef>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include <mach/mach_types.h>

#include <cstdint>

namespace Common {

/**
 * Maps guest memory at the same address in the host for native code execution on hosts with
 * 16 KiB pages. Each host page holds four guest pages; it is mapped directly when the backing
 * of its mapped guest pages is one aligned 16 KiB block, with the union of their permissions,
 * minus write when it would be writable and executable, minus what the access mask of any of
 * them denies. Otherwise it is inaccessible. Accesses the host page refuses but the guest page
 * allows are emulated by the fault handler.
 */
class NceDirectMap {
public:
    static constexpr uint64_t GuestPageSize = 0x1000;
    static constexpr uint64_t HostPageSize = 0x4000;

    // Permission and access mask bits, as Common::MemoryPermission.
    static constexpr uint32_t PermRead = 1;
    static constexpr uint32_t PermWrite = 2;
    static constexpr uint32_t PermExecute = 4;

    struct Window {
        uint64_t start;
        uint64_t end;
    };

    explicit NceDirectMap(mach_port_t backing_entry, uint8_t* backing_base = nullptr);
    const void* AtomicTable() const { return atomic_table; }
    ~NceDirectMap();

    NceDirectMap(const NceDirectMap&) = delete;
    NceDirectMap& operator=(const NceDirectMap&) = delete;

    /// Reserves the host windows that hold guest memory: [32 GiB, 63 GiB), up to the kernel
    /// reservation, and [448 GiB, 512 GiB). When the first is in use or smaller than min_low_size,
    /// the largest free range below 63 GiB replaces it, at an address that changes in each run.
    /// Returns false if they are not available.
    bool Reserve(uint64_t min_low_size);

    /// Low window first, then high window.
    const std::vector<Window>& Windows() const {
        return windows;
    }

    bool Contains(uint64_t address, uint64_t size) const;

    /// Operations are clipped to the reserved windows. Ranges may span holes;
    /// wrapping ranges are rejected before any state changes.
    void Map(uint64_t address, uint64_t backing_offset, uint64_t size, uint32_t perm);
    void Unmap(uint64_t address, uint64_t size);
    void Protect(uint64_t address, uint64_t size, uint32_t perm);

    /// Limits host access to [address, address + size) to `allowed`, independently of the guest
    /// permission. Used for pages the GPU caches and debugger watchpoints.
    void SetAccessMask(uint64_t address, uint64_t size, uint32_t allowed);

    struct AccessMaskRange {
        uint64_t address{};
        uint64_t size{};
        uint32_t allowed{};
    };

    /// Applies multiple SetAccessMask updates under a single lock, deduplicating shared 16 KiB
    /// host pages and coalescing adjacent mach_vm_protect calls across the whole batch.
    void SetAccessMaskBatch(std::span<const AccessMaskRange> ranges);

    /// Whether the guest permission of the page holding `address` allows the access. Safe to
    /// call from a signal handler.
    bool AccessAllowed(uint64_t address, bool write) const;

    /// Guest permission AND GPU access mask of this 4 KiB page. Unlike the host
    /// permission, this is unaffected by a differently protected 4 KiB neighbor.
    bool TrackedAccessAllowed(uint64_t address, bool write) const;

    /// Whether the host page holding `address` allows the access, or is about to. Safe to call
    /// from a signal handler.
    bool HostAccessAllowed(uint64_t address, bool write) const;

private:
    // Guest page entry: backing offset (page aligned) | Mapped | perm | denied << DenyShift.
    static constexpr uint64_t Mapped = 1ULL << 63;
    static constexpr uint64_t PermMask = 7;
    static constexpr uint64_t DenyShift = 3;
    static constexpr uint64_t OffsetMask = 0x0000'FFFF'FFFF'F000ULL;

    struct WindowState {
        Window window;
        std::atomic<uint64_t>* guest{};  // one entry per guest page
        uint64_t* host{};                // current host page state, see HostState()
        size_t guest_count{};
    };

    std::atomic<uint64_t>* GuestEntry(uint64_t address) const;
    void Update(WindowState& state, uint64_t begin, uint64_t end);
    void UpdateWindow(WindowState& state, uint64_t begin, uint64_t end);

    // One canonical pointer/permission entry per guest page. Aligning the table to its size
    // permits index formation without borrowing a second register for its base address.
    static constexpr uint64_t AtomicTableSize = (1ULL << (39 - 12)) * sizeof(uint64_t);
    std::atomic<uint64_t>* atomic_table{};
    uint8_t* backing_base{};
    mach_port_t entry;
    std::vector<Window> windows;
    std::vector<WindowState> states;
    std::mutex mutex;
};

} // namespace Common

#endif
