// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <optional>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/virtual_buffer.h"

namespace Common {

enum class MemoryPermission : uint32_t {
    Read = 1 << 0,
    Write = 1 << 1,
    ReadWrite = Read | Write,
    Execute = 1 << 2,
};
DECLARE_ENUM_FLAG_OPERATORS(MemoryPermission)

/**
 * A low level linear memory buffer, which supports multiple mappings
 * Its purpose is to rebuild a given sparse memory layout, including mirrors.
 */
class HostMemory {
public:
    explicit HostMemory(size_t backing_size_, size_t virtual_size_);
    ~HostMemory();

    /**
     * Copy constructors. They shall return a copy of the buffer without the mappings.
     * TODO: Implement them with COW if needed.
     */
    HostMemory(const HostMemory& other) = delete;
    HostMemory& operator=(const HostMemory& other) = delete;

    /**
     * Move constructors. They will move the buffer and the mappings to the new object.
     */
    HostMemory(HostMemory&& other) noexcept;
    HostMemory& operator=(HostMemory&& other) noexcept;

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms,
             bool separate_heap);

    void Unmap(size_t virtual_offset, size_t length, bool separate_heap);

    void Protect(size_t virtual_offset, size_t length, MemoryPermission perms);

    void EnableDirectMappedAddress();

    /// Limits host access to guest pages the GPU caches or the debugger watches, independently
    /// of their guest permission. Same as Protect when guest permissions are host permissions.
    void ProtectAccess(size_t virtual_offset, size_t length, MemoryPermission allowed);

    struct ProtectAccessRange {
        size_t virtual_offset{};
        size_t length{};
        MemoryPermission allowed{};
    };

    /// Applies multiple ProtectAccess operations in a single batch.
    void ProtectAccessBatch(std::span<const ProtectAccessRange> ranges);

    /// Whether guest memory is mapped for native code execution on 16 KiB pages.
    bool UsesNce() const;

    /// Native code execution on 16 KiB pages: whether the guest permission of the page holding
    /// `address` allows the access, so that the fault handler can emulate it.
    bool NceAccessAllowed(uint64_t address, bool write) const;

    /// Native code execution on 16 KiB pages: whether the host page holding `address` allows
    /// the access, or is about to.
    bool NceHostAccessAllowed(uint64_t address, bool write) const;

    /// Permission after GPU tracking of the individual 4 KiB guest page.
    bool NceTrackedAccessAllowed(uint64_t address, bool write) const;

    /// Native code execution on 16 KiB pages: host ranges holding guest memory.
    size_t GetNceWindows(uint64_t* starts, uint64_t* ends, size_t max) const;
    const void* GetNceAtomicTable() const;

    void ClearBackingRegion(size_t physical_offset, size_t length, uint32_t fill_value);

    /// Zero-fill tracking: backing memory starts zero and gets RAM only once touched, so a
    /// zero clear skips 64 KiB granules that cannot hold data. The kernel marks pages used when
    /// it allocates them and dirty when it frees them.
    void MarkBackingUsed(size_t physical_offset, size_t length);
    void MarkBackingDirty(size_t physical_offset, size_t length);
    /// Every used granule may hold data again (new kernel over the same memory).
    void ForgetBackingContents();

    /// Whether the 64 KiB granule at `physical_offset` may hold data.
    [[nodiscard]] bool IsBackingDirty(size_t physical_offset) const;
    /// Marks a backing range as pinned by an external consumer (such as a Vulkan host-memory
    /// import on drivers without MMU notifiers) so hole punching (MADV_REMOVE / fallocate)
    /// never detaches its physical pages. On Linux this waits for any in-flight hole punch
    /// to complete before returning.
    void MarkBackingPinned(size_t physical_offset, size_t length) const;
    /// Releases a backing range previously marked pinned once the external consumer has
    /// destroyed its import.
    void UnmarkBackingPinned(size_t physical_offset, size_t length) const;
    /// Whether the 64 KiB granule at `physical_offset` is pinned against hole punching.
    [[nodiscard]] bool IsBackingPinned(size_t physical_offset) const noexcept;
    /// Gives the host memory of dirty 64 KiB granules that the kernel holds free back to the
    /// host, leaving them zero and clean. The caller guarantees nobody uses them meanwhile.
    /// Returns false where the platform cannot do it without a cost (then nothing changed).
    bool ReleaseFreeBacking(size_t physical_offset);
    bool ReleaseFreeBackingRange(size_t physical_offset, size_t length);
    /// Whether the host knows, without a read, that this range was never written and so is zero. A
    /// read would give RAM to it.
    [[nodiscard]] bool IsUntouched(size_t physical_offset, size_t length) const;

    /// Ensure physical backing is accessible before a kernel allocation is used.
    /// On Windows with lazy guest commitment this commits the corresponding section pages;
    /// on other configurations it is a no-op.
    void CommitBackingRegion(size_t physical_offset, size_t length);

    /// Bytes of guest memory the process working set counts more than once, because they are
    /// resident at several addresses (backing view and fastmem views). Scans every guest page:
    /// call it from a background thread. 0 where it is not measured.
    [[nodiscard]] size_t DuplicateResidentBytes();
    /// Lichii #961: removes resident all-zero guest pages from the working set (Windows), so
    /// they stop costing RAM until touched again. Returns {resident bytes scanned, zero bytes},
    /// or nothing when its scratch memory could not be allocated.
    [[nodiscard]] std::optional<std::pair<size_t, size_t>> TrimZeroPages() const;
    /// Bytes mapped, unmapped or reprotected so far, to wait for bulk changes to settle.
    [[nodiscard]] uint64_t MappedBytes() const noexcept;
    /// Called after every 64 MiB of guest memory changes.
    void SetTrimActivityCallback(std::function<void()> callback);

    [[nodiscard]] uint8_t* BackingBasePointer() noexcept {
        return backing_base;
    }
    [[nodiscard]] const uint8_t* BackingBasePointer() const noexcept {
        return backing_base;
    }
    [[nodiscard]] size_t BackingSize() const noexcept {
        return backing_size;
    }

    [[nodiscard]] uint8_t* VirtualBasePointer() noexcept {
        return virtual_base;
    }
    [[nodiscard]] const uint8_t* VirtualBasePointer() const noexcept {
        return virtual_base;
    }

    bool IsInVirtualRange(void* address) const noexcept {
        return virtual_base != nullptr && address >= virtual_base &&
               address < virtual_base + virtual_size;
    }

private:
    size_t backing_size{};
    size_t virtual_size{};

    // Low level handler for the platform dependent memory routines
    class Impl;
    std::unique_ptr<Impl> impl;
    uint8_t* backing_base{};
    uint8_t* virtual_base{};
    size_t virtual_base_offset{};

    // Fallback if fastmem is not supported on this platform
    std::unique_ptr<Common::VirtualBuffer<uint8_t>> fallback_buffer;

    [[nodiscard]] bool HasPinnedGranule(size_t physical_offset, size_t length) const noexcept;

    static constexpr size_t GranuleShift = 16;
    static constexpr uint8_t GranuleUsed = 1;
    static constexpr uint8_t GranuleDirty = 2;
    static constexpr uint8_t GranulePinned = 4;
    size_t num_granules{};
    std::unique_ptr<std::atomic<uint8_t>[]> granules;
};

} // namespace Common
