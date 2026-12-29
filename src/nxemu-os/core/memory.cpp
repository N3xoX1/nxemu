// SPDX-FileCopyrightText: 2015 Citra Emulator Project
// SPDX-FileCopyrightText: 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "core/core.h"
#include "core/device_memory.h"
#include "core/gpu_dirty_memory_manager.h"
#include "core/guest_page_protection.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "core/nce_write_streams.h"
#include "core/nce_written_ranges.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "nxemu-video/video_settings_identifiers.h"
#include "os_settings.h"
#include "core/atomic_ops.h"
#include "core/guest_write_diag.h"
#include "yuzu_common/guest_write_journal.h"
#include <cstdint>
#include "yuzu_common/hardware_properties.h"
#include "core/spin_then_block_mutex.h"
#include "core/heap_tracker.h"
#include "common/make_unique_for_overwrite.h"
#include "common/process_barrier.h"
#include "yuzu_common/page_table.h"
#include "common/scope_exit.h"
#include "common/swap.h"
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-module-spec/video.h>

extern IModuleSettings * g_settings;

namespace Core::Memory
{

namespace
{

bool AddressSpaceContains(const Common::PageTable & table, const Common::ProcessAddress addr,
                          const std::size_t size)
{
    const Common::ProcessAddress max_addr = 1ULL << table.GetAddressSpaceBits();
    return addr + size >= addr && addr + size <= max_addr;
}

} // namespace

// Implementation class used to keep the specifics of the memory subsystem hidden
namespace
{
// A fresh identifier for every Memory::Reset(), including when an Impl address is reused.
// Only touched when constructing the memory subsystem, never during guest reads.
std::atomic<uint64_t> next_rasterizer_readback_generation{1};
} // namespace

// from outside classes. This also allows modification to the internals of the memory
// subsystem without needing to rebuild all files that make use of the memory interface.
struct Memory::Impl
{
    explicit Impl(Core::System & system_) :
        system{system_},
        rasterizer_readback_generation{
            next_rasterizer_readback_generation.fetch_add(1, std::memory_order_relaxed)}
    {
    }

    void SetCurrentPageTable(Kernel::KProcess & process)
    {
        current_page_table = &process.GetKPageTable().GetImpl();
#if !defined(__APPLE__)
        // Read once per process: each game has its own settings, and page protections must not
        // change rules while it runs. Vulkan downloads images on a CPU read, never buffers.
        protect_only_read_cached_pages =
            osSettings.use_reactive_flushing &&
            g_settings->GetInt(NXVideoSetting::GraphicsAPI) == static_cast<int32_t>(RendererBackend::Vulkan);
#endif

        const bool fastmem = !g_settings->GetBool(NXCpuSetting::CpuDebugMode) ||
                             g_settings->GetBool(NXCpuSetting::CpuoptFastmem);
        if (std::addressof(process) == system.ApplicationProcess() && fastmem)
        {
            current_page_table->fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
            if (UseWriteTrackMap())
            {
                current_page_table->EnableWriteTracking();
            }
        }
        else
        {
            current_page_table->fastmem_arena = nullptr;
        }

#ifdef __linux__
        heap_tracker.emplace(system.DeviceMemory().buffer);
        buffer = std::addressof(*heap_tracker);
#else
        buffer = std::addressof(system.DeviceMemory().buffer);
#endif
    }

    bool ProtectOnlyReadCachedPages() const
    {
        return protect_only_read_cached_pages;
    }

    bool UseWriteTrackMap() const
    {
#if defined(_M_X64) || defined(__x86_64__)
        return ProtectOnlyReadCachedPages();
#else
        return false;
#endif
    }

    void MapMemoryRegion(Common::PageTable & page_table, Common::ProcessAddress base, uint64_t size,
                         Common::PhysicalAddress target, Common::MemoryPermission perms,
                         bool separate_heap)
    {
        ASSERT_MSG((size & YUZU_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((base & YUZU_PAGEMASK) == 0, "non-page aligned base: {:016X}", base.GetValue());
        ASSERT_MSG(target >= DramMemoryMap::Base, "Out of bounds target: {:016X}",
                   target.GetValue());
        MapPages(page_table, base / YUZU_PAGESIZE, size / YUZU_PAGESIZE, target,
                 Common::PageType::Memory);

        if (current_page_table->fastmem_arena)
        {
#if !defined(__APPLE__)
            RecordGuestPermission(base.GetValue(), size, perms);
#endif
            buffer->Map(base.GetValue(), target.GetValue() - DramMemoryMap::Base, size, perms,
                        separate_heap);
        }
    }

    void UnmapRegion(Common::PageTable & page_table, Common::ProcessAddress base, uint64_t size,
                     bool separate_heap)
    {
        ASSERT_MSG((size & YUZU_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((base & YUZU_PAGEMASK) == 0, "non-page aligned base: {:016X}", base.GetValue());
#if defined(__APPLE__)
        std::vector<std::pair<const uint8_t *, uint64_t>> unmap_written;
        {
            std::unique_lock lk{nce_write_mutex};
            if (size != 0)
            {
                const uint64_t begin = base.GetValue();
                const uint64_t end = begin + size;
                WaitForActiveGpuReadbacksForVAddrLocked(lk, begin, end);
                for (auto it = nce_written.lower_bound(begin);
                     it != nce_written.end() && it->first < end;)
                {
                    if (const uint8_t * const ptr = GetPointerFromRasterizerCachedMemory(it->first))
                    {
                        ForEachNceWrittenRange(
                            ptr, it->second.copy->data(), YUZU_PAGESIZE,
                            [&](uint64_t offset, uint64_t range_size) {
                                unmap_written.emplace_back(ptr + offset, range_size);
                            });
                    }
                    ErasePhysEntry(nce_written_by_phys, it->second.phys_page, it->first);
                    ReleasePageCopy(std::move(it->second.copy));
                    it = nce_written.erase(it);
                }
                if (nce_written.empty())
                {
                    has_nce_written.store(false, std::memory_order_release);
                }
                for (auto it = nce_flushing.lower_bound(begin);
                     it != nce_flushing.end() && it->first < end;)
                {
                    ErasePhysEntry(nce_flushing_by_phys, it->second.phys_page, it->first);
                    ReleasePageCopy(std::move(it->second.copy));
                    it = nce_flushing.erase(it);
                }
                if (nce_flushing.empty())
                {
                    has_nce_flushing.store(false, std::memory_order_release);
                }
                for (auto it = nce_open_read_pages.lower_bound(begin);
                     it != nce_open_read_pages.end() && *it < end;)
                {
                    it = nce_open_read_pages.erase(it);
                }
                if (nce_open_read_pages.empty())
                {
                    has_nce_open_read_pages.store(false, std::memory_order_release);
                }
                for (auto it = nce_read_cached.lower_bound(begin);
                     it != nce_read_cached.end() && it->first < end;)
                {
                    it = nce_read_cached.erase(it);
                }
                for (auto it = nce_ever_direct_read_pages.lower_bound(begin);
                     it != nce_ever_direct_read_pages.end() && *it < end;)
                {
                    it = nce_ever_direct_read_pages.erase(it);
                }
            }
            MapPages(page_table, base / YUZU_PAGESIZE, size / YUZU_PAGESIZE, 0,
                     Common::PageType::Unmapped);

            if (current_page_table->fastmem_arena)
            {
                buffer->Unmap(base.GetValue(), size, separate_heap);
            }
        }
        if (!unmap_written.empty())
        {
            const size_t host_thread = system.GetCurrentHostThreadID();
            RasterizerWriteCollectContext context{this, DirtyMemoryCore(host_thread)};
            for (const auto & [phys_ptr, range_size] : unmap_written)
            {
                system.GetVideo().HandleRasterizerWrite(
                    phys_ptr, range_size, &LastWrittenPage(host_thread),
                    HandleRasterizerWriteCollectExact, &context);
            }
        }
#else
        if (&page_table == current_page_table)
        {
            ReportWrittenPagesBeforeUnmap(base.GetValue(), size);
        }
        MapPages(page_table, base / YUZU_PAGESIZE, size / YUZU_PAGESIZE, 0,
                 Common::PageType::Unmapped);

        if (current_page_table->fastmem_arena)
        {
            RecordGuestPermission(base.GetValue(), size, Common::MemoryPermission::ReadWrite);
            buffer->Unmap(base.GetValue(), size, separate_heap);
        }
#endif
    }

    void ProtectRegion(Common::PageTable & page_table, uint64_t vaddr, uint64_t size,
                       Common::MemoryPermission perms)
    {
        const uint64_t first_page = vaddr >> YUZU_PAGEBITS;
        if (cheat_code_end_page != 0 && size != 0 &&
            first_page < cheat_code_end_page &&
            cheat_code_begin_page <= ((vaddr + size - 1) >> YUZU_PAGEBITS))
        {
            ++cheat_code_mapping_generation;
        }

        ASSERT_MSG((size & YUZU_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((vaddr & YUZU_PAGEMASK) == 0, "non-page aligned base: {:016X}", vaddr);

        if (!current_page_table->fastmem_arena)
        {
            return;
        }

#if defined(__APPLE__)
        // The GPU cache keeps its own access mask there, so the guest permission applies to
        // every page.
        buffer->Protect(vaddr, size, perms);
#else
        // Under the GPU caches' lock, so a cache or release of these pages sees the new guest permission
        std::scoped_lock read_cached_lock{read_cached_mutex};
        RecordGuestPermission(vaddr, size, perms);
        const HostProtectionMode mode = ProtectionMode();
        ProtectRuns runs{[this](uint64_t run_begin, uint64_t run_size, Common::MemoryPermission perm) {
            buffer->Protect(run_begin, run_size, perm);
        }};
        for (uint64_t page = vaddr; page < vaddr + size; page += YUZU_PAGESIZE)
        {
            const uint64_t index = page >> YUZU_PAGEBITS;
            if (current_page_table->pointers[index].Type() != Common::PageType::RasterizerCachedMemory)
            {
                runs.Add(page, YUZU_PAGESIZE, perms);
                continue;
            }
            runs.Add(page, YUZU_PAGESIZE, HostPagePermission(page_watches.Watch(index), mode, perms));
        }
        runs.Flush();
#endif
    }

    [[nodiscard]] uint8_t * GetPointerFromRasterizerCachedMemory(uint64_t vaddr) const
    {
        const Common::PhysicalAddress paddr{
            current_page_table->backing_addr[vaddr >> YUZU_PAGEBITS]};

        if (!paddr)
        {
            return {};
        }

        return system.DeviceMemory().GetPointer<uint8_t>(paddr + vaddr);
    }

    [[nodiscard]] uint8_t * GetPointerFromDebugMemory(uint64_t vaddr) const
    {
        const Common::PhysicalAddress paddr{
            current_page_table->backing_addr[vaddr >> YUZU_PAGEBITS]};

        if (paddr == 0)
        {
            return {};
        }

        return system.DeviceMemory().GetPointer<uint8_t>(paddr + vaddr);
    }

    uint8_t Read8(const Common::ProcessAddress addr)
    {
        return Read<uint8_t>(addr);
    }

    uint16_t Read16(const Common::ProcessAddress addr)
    {
        if ((addr & 1) == 0)
        {
            return Read<u16_le>(addr);
        }
        else
        {
            const uint32_t a{Read<uint8_t>(addr)};
            const uint32_t b{Read<uint8_t>(addr + sizeof(uint8_t))};
            return static_cast<uint16_t>((b << 8) | a);
        }
    }

    uint32_t Read32(const Common::ProcessAddress addr)
    {
        if ((addr & 3) == 0)
        {
            return Read<u32_le>(addr);
        }
        else
        {
            const uint32_t a{Read16(addr)};
            const uint32_t b{Read16(addr + sizeof(uint16_t))};
            return (b << 16) | a;
        }
    }

    uint64_t Read64(const Common::ProcessAddress addr)
    {
        if ((addr & 7) == 0)
        {
            return Read<u64_le>(addr);
        }
        else
        {
            const uint32_t a{Read32(addr)};
            const uint32_t b{Read32(addr + sizeof(uint32_t))};
            return (static_cast<uint64_t>(b) << 32) | a;
        }
    }

    void Write8(const Common::ProcessAddress addr, const uint8_t data)
    {
        Write<uint8_t>(addr, data);
    }

    void Write16(const Common::ProcessAddress addr, const uint16_t data)
    {
        if ((addr & 1) == 0)
        {
            Write<u16_le>(addr, data);
        }
        else
        {
            Write<uint8_t>(addr, static_cast<uint8_t>(data));
            Write<uint8_t>(addr + sizeof(uint8_t), static_cast<uint8_t>(data >> 8));
        }
    }

    void Write32(const Common::ProcessAddress addr, const uint32_t data)
    {
        if ((addr & 3) == 0)
        {
            Write<u32_le>(addr, data);
        }
        else
        {
            Write16(addr, static_cast<uint16_t>(data));
            Write16(addr + sizeof(uint16_t), static_cast<uint16_t>(data >> 16));
        }
    }

    void Write64(const Common::ProcessAddress addr, const uint64_t data)
    {
        if ((addr & 7) == 0)
        {
            Write<u64_le>(addr, data);
        }
        else
        {
            Write32(addr, static_cast<uint32_t>(data));
            Write32(addr + sizeof(uint32_t), static_cast<uint32_t>(data >> 32));
        }
    }

    bool WriteExclusive8(const Common::ProcessAddress addr, const uint8_t data, const uint8_t expected)
    {
        return WriteExclusive<uint8_t>(addr, data, expected);
    }

    bool WriteExclusive16(const Common::ProcessAddress addr, const uint16_t data, const uint16_t expected)
    {
        return WriteExclusive<u16_le>(addr, data, expected);
    }

    bool WriteExclusive32(const Common::ProcessAddress addr, const uint32_t data, const uint32_t expected)
    {
        return WriteExclusive<u32_le>(addr, data, expected);
    }

    bool WriteExclusive64(const Common::ProcessAddress addr, const uint64_t data, const uint64_t expected)
    {
        return WriteExclusive<u64_le>(addr, data, expected);
    }

    std::string ReadCString(Common::ProcessAddress vaddr, std::size_t max_length)
    {
        std::string string;
        string.reserve(max_length);
        for (std::size_t i = 0; i < max_length; ++i)
        {
            const char c = Read<int8_t>(vaddr);
            if (c == '\0')
            {
                break;
            }
            string.push_back(c);
            ++vaddr;
        }
        string.shrink_to_fit();
        return string;
    }

    bool WalkBlock(const Common::ProcessAddress addr, const std::size_t size, auto on_unmapped, auto on_memory, auto on_rasterizer, auto increment)
    {
        const auto & page_table = *current_page_table;
        std::size_t remaining_size = size;
        std::size_t page_index = addr >> YUZU_PAGEBITS;
        std::size_t page_offset = addr & YUZU_PAGEMASK;
        bool user_accessible = true;

        if (!AddressSpaceContains(page_table, addr, size)) [[unlikely]]
        {
            on_unmapped(size, addr);
            return false;
        }

        while (remaining_size)
        {
            const std::size_t copy_amount =
                std::min(static_cast<std::size_t>(YUZU_PAGESIZE) - page_offset, remaining_size);
            const auto current_vaddr =
                static_cast<uint64_t>((page_index << YUZU_PAGEBITS) + page_offset);

            const auto [pointer, type] = page_table.pointers[page_index].PointerType();
            switch (type)
            {
            case Common::PageType::Unmapped:
            {
                user_accessible = false;
                on_unmapped(copy_amount, current_vaddr);
                break;
            }
            case Common::PageType::Memory:
            {
                uint8_t * mem_ptr =
                    reinterpret_cast<uint8_t *>(pointer + page_offset + (page_index << YUZU_PAGEBITS));
                on_memory(copy_amount, mem_ptr);
                break;
            }
            case Common::PageType::DebugMemory:
            {
                uint8_t * const mem_ptr{GetPointerFromDebugMemory(current_vaddr)};
                on_memory(copy_amount, mem_ptr);
                break;
            }
            case Common::PageType::RasterizerCachedMemory:
            {
                uint8_t * const host_ptr{GetPointerFromRasterizerCachedMemory(current_vaddr)};
                on_rasterizer(current_vaddr, copy_amount, host_ptr);
                break;
            }
            default:
                UNREACHABLE();
            }

            page_index++;
            page_offset = 0;
            increment(copy_amount);
            remaining_size -= copy_amount;
        }

        return user_accessible;
    }

    template <bool UNSAFE>
    bool ReadBlockImpl(const Common::ProcessAddress src_addr, void * dest_buffer,
                       const std::size_t size)
    {
        return WalkBlock(
            src_addr, size,
            [src_addr, size, &dest_buffer](const std::size_t copy_amount,
                                           const Common::ProcessAddress current_vaddr) {
                LOG_ERROR(HW_Memory,
                          "Unmapped ReadBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})",
                          current_vaddr.GetValue(), src_addr.GetValue(), size);
                std::memset(dest_buffer, 0, copy_amount);
            },
            [&](const std::size_t copy_amount, const uint8_t * const src_ptr) {
                std::memcpy(dest_buffer, src_ptr, copy_amount);
            },
            [&](const Common::ProcessAddress current_vaddr, const std::size_t copy_amount,
                const uint8_t * const host_ptr) {
                if constexpr (!UNSAFE)
                {
                    HandleRasterizerDownload(current_vaddr.GetValue(), copy_amount);
                }
                std::memcpy(dest_buffer, host_ptr, copy_amount);
            },
            [&](const std::size_t copy_amount) {
                dest_buffer = static_cast<uint8_t *>(dest_buffer) + copy_amount;
            });
    }

    bool ReadBlock(const Common::ProcessAddress src_addr, void * dest_buffer, const std::size_t size)
    {
        return ReadBlockImpl<false>(src_addr, dest_buffer, size);
    }

    bool ReadBlockUnsafe(const Common::ProcessAddress src_addr, void * dest_buffer, const std::size_t size)
    {
        return ReadBlockImpl<true>(src_addr, dest_buffer, size);
    }

    uint8_t * GetSpan(const uint64_t src_addr, const std::size_t size) const
    {
        // Check the half-open range, including the zero-length case at the address-space limit.
        if (!AddressSpaceContains(*current_page_table, src_addr, size != 0 ? size : 1))
        {
            return nullptr;
        }
        uint8_t * const first = GetPointerSilent(src_addr);
        if (!first)
        {
            return nullptr;
        }
        const uint64_t first_page = src_addr >> YUZU_PAGEBITS;
        const uint64_t last_page = (src_addr + (size != 0 ? size - 1 : 0)) >> YUZU_PAGEBITS;
        const uintptr_t host_offset = reinterpret_cast<uintptr_t>(first) - src_addr;
        for (uint64_t page = first_page + 1; page <= last_page; ++page)
        {
            const uintptr_t offset = current_page_table->pointers[page].Pointer();
            if (offset != 0)
            {
                if (offset != host_offset)
                {
                    return nullptr;
                }
            }
            else
            {
                // Cached/debug pages may have no direct pointer in the page table.
                const uint64_t addr = page << YUZU_PAGEBITS;
                const uint8_t * const ptr = GetPointerSilent(addr);
                if (!ptr || reinterpret_cast<uintptr_t>(ptr) - addr != host_offset)
                {
                    return nullptr;
                }
            }
        }
        return first;
    }

    template <bool UNSAFE>
    bool WriteBlockImpl(const Common::ProcessAddress dest_addr, const void * src_buffer,
                        const std::size_t size)
    {
        Common::GuestWriteJournal::Record(Common::GuestWriteJournal::Source::MemWriteBlock, dest_addr.GetValue(),
                   reinterpret_cast<uint64_t>(GetPointerSilent(dest_addr)), src_buffer, size);
        return WalkBlock(
            dest_addr, size,
            [dest_addr, size](const std::size_t copy_amount,
                              const Common::ProcessAddress current_vaddr) {
                LOG_ERROR(HW_Memory,
                          "Unmapped WriteBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})",
                          current_vaddr.GetValue(), dest_addr.GetValue(), size);
            },
            [&](const std::size_t copy_amount, uint8_t * const dest_ptr) {
                std::memcpy(dest_ptr, src_buffer, copy_amount);
            },
            [&](const Common::ProcessAddress current_vaddr, const std::size_t copy_amount,
                uint8_t * const host_ptr) {
                if constexpr (!UNSAFE)
                {
                    HandleRasterizerWrite(current_vaddr.GetValue(), copy_amount);
                }
                std::memcpy(host_ptr, src_buffer, copy_amount);
            },
            [&](const std::size_t copy_amount) {
                src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
            });
    }

    bool WriteBlock(const Common::ProcessAddress dest_addr, const void * src_buffer,
                    const std::size_t size)
    {
        return WriteBlockImpl<false>(dest_addr, src_buffer, size);
    }

    bool WriteBlockUnsafe(const Common::ProcessAddress dest_addr, const void * src_buffer,
                          const std::size_t size)
    {
        return WriteBlockImpl<true>(dest_addr, src_buffer, size);
    }

    bool ZeroBlock(const Common::ProcessAddress dest_addr, const std::size_t size)
    {
        Common::GuestWriteJournal::RecordEvent(Common::GuestWriteJournal::Source::MemZeroBlock, dest_addr.GetValue(),
                        reinterpret_cast<uint64_t>(GetPointerSilent(dest_addr)), size, 0);
        return WalkBlock(
            dest_addr, size,
            [dest_addr, size](const std::size_t copy_amount,
                              const Common::ProcessAddress current_vaddr) {
                LOG_ERROR(HW_Memory,
                          "Unmapped ZeroBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})",
                          current_vaddr.GetValue(), dest_addr.GetValue(), size);
            },
            [](const std::size_t copy_amount, uint8_t * const dest_ptr) {
                std::memset(dest_ptr, 0, copy_amount);
            },
            [&](const Common::ProcessAddress current_vaddr, const std::size_t copy_amount,
                uint8_t * const host_ptr) {
                HandleRasterizerWrite(current_vaddr.GetValue(), copy_amount);
                std::memset(host_ptr, 0, copy_amount);
            },
            [](const std::size_t copy_amount) {});
    }

    bool CopyBlock(Common::ProcessAddress dest_addr, Common::ProcessAddress src_addr,
                   const std::size_t size)
    {
        return WalkBlock(
            dest_addr, size,
            [&](const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
                LOG_ERROR(HW_Memory,
                          "Unmapped CopyBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})",
                          current_vaddr.GetValue(), src_addr.GetValue(), size);
                ZeroBlock(dest_addr, copy_amount);
            },
            [&](const std::size_t copy_amount, const uint8_t * const src_ptr) {
                WriteBlockImpl<false>(dest_addr, src_ptr, copy_amount);
            },
            [&](const Common::ProcessAddress current_vaddr, const std::size_t copy_amount,
                uint8_t * const host_ptr) {
                HandleRasterizerDownload(current_vaddr.GetValue(), copy_amount);
                WriteBlockImpl<false>(dest_addr, host_ptr, copy_amount);
            },
            [&](const std::size_t copy_amount) {
                dest_addr += copy_amount;
                src_addr += copy_amount;
            });
    }

    template <typename Callback>
    Result PerformCacheOperation(Common::ProcessAddress dest_addr, std::size_t size,
                                 Callback && cb)
    {
        class InvalidMemoryException : public std::exception
        {
        };

        try
        {
            WalkBlock(
                dest_addr, size,
                [&](const std::size_t block_size, const Common::ProcessAddress current_vaddr) {
                    LOG_ERROR(HW_Memory, "Unmapped cache maintenance @ {:#018X}",
                              current_vaddr.GetValue());
                    throw InvalidMemoryException();
                },
                [&](const std::size_t block_size, uint8_t * const host_ptr) {},
                [&](const Common::ProcessAddress current_vaddr, const std::size_t block_size,
                    uint8_t * const host_ptr) { cb(current_vaddr, block_size); },
                [](const std::size_t block_size) {});
        }
        catch (InvalidMemoryException &)
        {
            return Kernel::ResultInvalidCurrentMemory;
        }

        return ResultSuccess;
    }

    Result InvalidateDataCache(Common::ProcessAddress dest_addr, std::size_t size)
    {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr,
                                 const std::size_t block_size) {
            // dc ivac: Invalidate to point of coherency
            // GPU flush -> CPU invalidate
            HandleRasterizerDownload(current_vaddr.GetValue(), block_size);
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    Result StoreDataCache(Common::ProcessAddress dest_addr, std::size_t size)
    {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr,
                                 const std::size_t block_size) {
            // dc cvac: Store to point of coherency
            // CPU flush -> GPU invalidate
            HandleRasterizerWrite(current_vaddr.GetValue(), block_size);
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    Result FlushDataCache(Common::ProcessAddress dest_addr, std::size_t size)
    {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr,
                                 const std::size_t block_size) {
            // dc civac: Store to point of coherency, and invalidate from cache
            // CPU flush -> GPU invalidate
            HandleRasterizerWrite(current_vaddr.GetValue(), block_size);
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    void MarkRegionDebug(uint64_t vaddr, uint64_t size, bool debug)
    {
        if (vaddr == 0 || !AddressSpaceContains(*current_page_table, vaddr, size))
        {
            return;
        }

        if (current_page_table->fastmem_arena)
        {
            const auto perm{debug ? Common::MemoryPermission{}
                                  : Common::MemoryPermission::ReadWrite};
#if defined(__APPLE__)
            buffer->ProtectAccess(vaddr, size, perm);
#else
            buffer->Protect(vaddr, size, perm);
#endif
        }

        // Iterate over a contiguous CPU address space, marking/unmarking the region.
        // The region is at a granularity of CPU pages.

        const uint64_t num_pages = ((vaddr + size - 1) >> YUZU_PAGEBITS) - (vaddr >> YUZU_PAGEBITS) + 1;
        for (uint64_t i = 0; i < num_pages; ++i, vaddr += YUZU_PAGESIZE)
        {
            const Common::PageType page_type{
                current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Type()};
            if (debug)
            {
                // Switch page type to debug if now debug
                switch (page_type)
                {
                case Common::PageType::Unmapped:
                    ASSERT_MSG(false, "Attempted to mark unmapped pages as debug");
                    break;
                case Common::PageType::RasterizerCachedMemory:
                case Common::PageType::DebugMemory:
                    // Page is already marked.
                    break;
                case Common::PageType::Memory:
                    current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(
                        0, Common::PageType::DebugMemory);
                    break;
                default:
                    UNREACHABLE();
                }
            }
            else
            {
                // Switch page type to non-debug if now non-debug
                switch (page_type)
                {
                case Common::PageType::Unmapped:
                    ASSERT_MSG(false, "Attempted to mark unmapped pages as non-debug");
                    break;
                case Common::PageType::RasterizerCachedMemory:
                case Common::PageType::Memory:
                    // Don't mess with already non-debug or rasterizer memory.
                    break;
                case Common::PageType::DebugMemory:
                {
                    uint8_t * const pointer{GetPointerFromDebugMemory(vaddr & ~YUZU_PAGEMASK)};
                    current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(
                        reinterpret_cast<uintptr_t>(pointer) - (vaddr & ~YUZU_PAGEMASK),
                        Common::PageType::Memory);
                    break;
                }
                default:
                    UNREACHABLE();
                }
            }
        }
    }

#if defined(__APPLE__)
    void RasterizerMarkRegionCached(uint64_t vaddr, uint64_t size, bool cached)
    {
        if (vaddr == 0 || size == 0 || !AddressSpaceContains(*current_page_table, vaddr, size))
        {
            return;
        }
        std::unique_lock nce_lock{nce_write_mutex};
        if (!cached)
        {
            WaitForActiveGpuReadbacksForVAddrLocked(
                nce_lock, Common::AlignDown(vaddr, YUZU_PAGESIZE),
                Common::AlignUp(vaddr + size, YUZU_PAGESIZE));
        }

        // When caching a region, mark page table entries as RasterizerCachedMemory
        // BEFORE tightening NCE page protections so concurrent software Memory::Write*
        // / InterpreterVisitor writes never see PageType::Memory and skip GPU invalidation.
        const uint64_t orig_vaddr = vaddr;
        const uint64_t num_pages = ((vaddr + size - 1) >> YUZU_PAGEBITS) - (vaddr >> YUZU_PAGEBITS) + 1;
        if (cached)
        {
            uint64_t page_vaddr = orig_vaddr;
            for (uint64_t i = 0; i < num_pages; ++i, page_vaddr += YUZU_PAGESIZE)
            {
                const Common::PageType page_type{
                    current_page_table->pointers[page_vaddr >> YUZU_PAGEBITS].Type()};
                switch (page_type)
                {
                case Common::PageType::Unmapped:
                case Common::PageType::RasterizerCachedMemory:
                    break;
                case Common::PageType::DebugMemory:
                case Common::PageType::Memory:
                    current_page_table->pointers[page_vaddr >> YUZU_PAGEBITS].Store(
                        0, Common::PageType::RasterizerCachedMemory);
                    break;
                default:
                    UNREACHABLE();
                }
            }
        }

        if (current_page_table->fastmem_arena)
        {
            Common::MemoryPermission perm{};
            // Buffer caches only need write tracking. Texture readback protection is applied
            // separately below, including when a texture overlaps an already cached buffer.
            const bool deny_reads = cached && osSettings.use_reactive_flushing && !buffer->UsesNce();
            if (!deny_reads)
            {
                perm |= Common::MemoryPermission::Read;
            }
            if (!cached)
            {
                perm |= Common::MemoryPermission::Write;
            }
            if (buffer->UsesNce())
            {
                if (cached)
                {
                    ProtectNceReadCached(vaddr, size);
                }
                else
                {
                    // Preserve read protection on pages still tracked in nce_read_cached
                    // (e.g. pending occlusion query results) and keep DebugMemory PROT_NONE.
                    const uint64_t range_begin = Common::AlignDown(vaddr, YUZU_PAGESIZE);
                    const uint64_t range_end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);
                    const bool reactive = osSettings.use_reactive_flushing;
                    uint64_t run_begin{}, run_end{};
                    Common::MemoryPermission run_perm{};
                    const auto flush_run = [&] {
                        if (run_begin != run_end)
                        {
                            buffer->ProtectAccess(run_begin, run_end - run_begin, run_perm);
                        }
                        run_begin = run_end = 0;
                    };
                    auto it = nce_read_cached.lower_bound(range_begin);
                    for (uint64_t page = range_begin; page < range_end; page += YUZU_PAGESIZE)
                    {
                        while (it != nce_read_cached.end() && it->first < page)
                        {
                            ++it;
                        }
                        const bool read_cached = it != nce_read_cached.end() && it->first == page;
                        const auto page_type =
                            current_page_table->pointers[page >> YUZU_PAGEBITS].Type();
                        Common::MemoryPermission page_perm = perm;
                        if (page_type == Common::PageType::DebugMemory ||
                            (read_cached && reactive))
                        {
                            page_perm = Common::MemoryPermission{};
                        }
                        if (run_begin != run_end && (run_end != page || run_perm != page_perm))
                        {
                            flush_run();
                        }
                        if (run_begin == run_end)
                        {
                            run_begin = page;
                            run_perm = page_perm;
                        }
                        run_end = page + YUZU_PAGESIZE;
                    }
                    flush_run();
                }
            }
            else
            {
                buffer->ProtectAccess(vaddr, size, perm);
            }
        }

        // Iterate over a contiguous CPU address space, which corresponds to the specified GPU
        // address space, marking the region as un/cached. The region is marked un/cached at a
        // granularity of CPU pages, hence why we iterate on a CPU page basis (note: GPU page size
        // is different). This assumes the specified GPU address region is contiguous as well.

        if (cached)
        {
            return;
        }
        for (uint64_t i = 0; i < num_pages; ++i, vaddr += YUZU_PAGESIZE)
        {
            const Common::PageType page_type{
                current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Type()};
            // Switch page type to uncached if now uncached
            switch (page_type)
            {
            case Common::PageType::Unmapped: // NOLINT(bugprone-branch-clone)
                // It is not necessary for a process to have this region mapped into its address
                // space, for example, a system module need not have a VRAM mapping.
                break;
            case Common::PageType::DebugMemory:
            case Common::PageType::Memory:
                // There can be more than one GPU region mapped per CPU region, so it's common
                // that this area is already unmarked as cached.
                break;
            case Common::PageType::RasterizerCachedMemory:
            {
                if (auto wit = nce_written.find(vaddr & ~YUZU_PAGEMASK);
                    wit != nce_written.end())
                {
                    ErasePhysEntry(nce_written_by_phys, wit->second.phys_page, wit->first);
                    ReleasePageCopy(std::move(wit->second.copy));
                    nce_written.erase(wit);
                    if (nce_written.empty())
                    {
                        has_nce_written.store(false, std::memory_order_release);
                    }
                }
                    uint8_t * const pointer{GetPointerFromRasterizerCachedMemory(vaddr & ~YUZU_PAGEMASK)};
                    if (pointer == nullptr)
                    {
                        // It's possible that this function has been called while updating the
                        // pagetable after unmapping a VMA. In that case the underlying VMA will no
                        // longer exist, and we should just leave the pagetable entry blank.
                        current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(
                            0, Common::PageType::Unmapped);
                    }
                    else
                    {
                        current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(
                            reinterpret_cast<uintptr_t>(pointer) - (vaddr & ~YUZU_PAGEMASK),
                            Common::PageType::Memory);
                    }
                    break;
                }
            default:
                UNREACHABLE();
            }
        }
    }
#endif

    uint64_t cheat_code_begin_page{};
    uint64_t cheat_code_end_page{};
    uint64_t cheat_code_mapping_generation{};

    /**
     * Maps a region of pages as a specific type.
     *
     * @param page_table The page table to use to perform the mapping.
     * @param base       The base address to begin mapping at.
     * @param size       The total size of the range in bytes.
     * @param target     The target address to begin mapping from.
     * @param type       The page type to map the memory as.
     */
    void MapPages(Common::PageTable & page_table, Common::ProcessAddress base_address, uint64_t size,
                  Common::PhysicalAddress target, Common::PageType type)
    {
        auto base = base_address.GetValue();

        LOG_DEBUG(HW_Memory, "Mapping {:016X} onto {:016X}-{:016X}", target.GetValue(),
                  base * YUZU_PAGESIZE, (base + size) * YUZU_PAGESIZE);

        const auto end = base + size;
        if (cheat_code_end_page != 0 && size != 0 && base < cheat_code_end_page && cheat_code_begin_page < end)
        {
            ++cheat_code_mapping_generation;
        }
        ASSERT_MSG(end <= page_table.pointers.size(), "out of range mapping at {:016X}",
                   base + page_table.pointers.size());

        if (!target)
        {
            ASSERT_MSG(type != Common::PageType::Memory,
                       "Mapping memory page without a pointer @ {:016x}", base * YUZU_PAGESIZE);

            while (base != end)
            {
                page_table.pointers[base].Store(0, type);
                page_table.backing_addr[base] = 0;
                page_table.blocks[base] = 0;
                base += 1;
            }
        }
        else
        {
            auto orig_base = base;
            while (base != end)
            {
                auto host_ptr =
                    reinterpret_cast<uintptr_t>(system.DeviceMemory().GetPointer<uint8_t>(target)) -
                    (base << YUZU_PAGEBITS);
                auto backing = target.GetValue() - (base << YUZU_PAGEBITS);
                page_table.pointers[base].Store(host_ptr, type);
                page_table.backing_addr[base] = backing;
                page_table.blocks[base] = orig_base << YUZU_PAGEBITS;

                ASSERT_MSG(page_table.pointers[base].Pointer(),
                           "memory mapping base yield a nullptr within the table");

                base += 1;
                target += YUZU_PAGESIZE;
            }
        }
    }

    template <typename OnUnmapped, typename OnRasterizer>
    [[nodiscard]] uint8_t * GetPointerImpl(uint64_t vaddr, OnUnmapped on_unmapped, OnRasterizer on_rasterizer) const
    {
        // AARCH64 masks the upper 16 bit of all memory accesses
        vaddr = vaddr & 0xffffffffffffULL;

        if (!AddressSpaceContains(*current_page_table, vaddr, 1)) [[unlikely]]
        {
            on_unmapped();
            return nullptr;
        }

        // Avoid adding any extra logic to this fast-path block
        const uintptr_t raw_pointer = current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Raw();
        if (const uintptr_t pointer = Common::PageTable::PageInfo::ExtractPointer(raw_pointer))
        {
            return reinterpret_cast<uint8_t *>(pointer + vaddr);
        }
        switch (Common::PageTable::PageInfo::ExtractType(raw_pointer))
        {
        case Common::PageType::Unmapped:
            on_unmapped();
            return nullptr;
        case Common::PageType::Memory:
            ASSERT_MSG(false, "Mapped memory page without a pointer @ 0x{:016X}", vaddr);
            return nullptr;
        case Common::PageType::DebugMemory:
            return GetPointerFromDebugMemory(vaddr);
        case Common::PageType::RasterizerCachedMemory:
        {
            uint8_t * const host_ptr{GetPointerFromRasterizerCachedMemory(vaddr)};
            on_rasterizer();
            return host_ptr;
        }
        default:
            UNREACHABLE();
        }
        return nullptr;
    }

    [[nodiscard]] uint8_t * GetPointer(const Common::ProcessAddress vaddr) const
    {
        return GetPointerImpl(
            vaddr.GetValue(),
            [vaddr]() {
                LOG_ERROR(HW_Memory, "Unmapped GetPointer @ 0x{:016X}", vaddr.GetValue());
            },
            []() {});
    }

    [[nodiscard]] uint8_t * GetPointerSilent(const Common::ProcessAddress vaddr) const
    {
        return GetPointerImpl(
            vaddr.GetValue(), []() {}, []() {});
    }

    /// The first unmapped accesses dump the guest write journal
    static void DiagUnmappedAccess(uint64_t vaddr)
    {
        static std::atomic<int> count{0};
        // A plain load first: games that keep hitting unmapped memory do not contend on it
        if (count.load(std::memory_order_relaxed) >= 2 || count.fetch_add(1) >= 2)
        {
            return;
        }
        const Common::GuestWriteJournal::Focus focus[] = {{vaddr, 0}, {vaddr & ~uint64_t{0xFFFFFFFF}, 0}};
        Core::DumpGuestWriteJournal("unmapped guest access", focus);
    }

    /**
     * Reads a particular data type out of memory at the given virtual address.
     *
     * @param vaddr The virtual address to read the data type from.
     *
     * @tparam T The data type to read out of memory. This type *must* be
     *           trivially copyable, otherwise the behavior of this function
     *           is undefined.
     *
     * @returns The instance of T read from the specified virtual address.
     */
    template <typename T>
    T Read(Common::ProcessAddress vaddr)
    {
        T result = 0;
        const uint8_t * const ptr = GetPointerImpl(
            vaddr.GetValue(),
            [vaddr]() {
                LOG_ERROR(HW_Memory, "Unmapped Read{} @ 0x{:016X}", sizeof(T) * 8,
                          vaddr.GetValue());
                DiagUnmappedAccess(vaddr.GetValue());
            },
            [&]() { HandleRasterizerDownload(vaddr.GetValue(), sizeof(T)); });
        if (ptr)
        {
            std::memcpy(&result, ptr, sizeof(T));
        }
        return result;
    }

    /**
     * Writes a particular data type to memory at the given virtual address.
     *
     * @param vaddr The virtual address to write the data type to.
     *
     * @tparam T The data type to write to memory. This type *must* be
     *           trivially copyable, otherwise the behavior of this function
     *           is undefined.
     */
    template <typename T>
    void Write(Common::ProcessAddress vaddr, const T data)
    {
        uint8_t * const ptr = GetPointerImpl(
            vaddr.GetValue(),
            [vaddr, data]() {
                LOG_ERROR(HW_Memory, "Unmapped Write{} @ 0x{:016X} = 0x{:016X}", sizeof(T) * 8,
                          vaddr.GetValue(), static_cast<uint64_t>(data));
                DiagUnmappedAccess(vaddr.GetValue());
            },
            [&]() { HandleRasterizerWrite(vaddr.GetValue(), sizeof(T)); });
        if (ptr)
        {
            std::memcpy(ptr, &data, sizeof(T));
            if (Common::GuestWriteJournal::IsSuspiciousValue(&data, sizeof(T)))
            {
                Common::GuestWriteJournal::Record(Common::GuestWriteJournal::Source::MemWrite, vaddr.GetValue(),
                           reinterpret_cast<uint64_t>(ptr), &data, sizeof(T));
            }
        }
    }

    template <typename T>
    bool WriteExclusive(Common::ProcessAddress vaddr, const T data, const T expected)
    {
        uint8_t * const ptr = GetPointerImpl(
            vaddr.GetValue(),
            [vaddr, data]() {
                LOG_ERROR(HW_Memory, "Unmapped WriteExclusive{} @ 0x{:016X} = 0x{:016X}",
                          sizeof(T) * 8, vaddr.GetValue(), static_cast<uint64_t>(data));
            },
            [&]() { HandleRasterizerWrite(vaddr.GetValue(), sizeof(T)); });
        if (ptr)
        {
            return Common::AtomicCompareAndSwap(reinterpret_cast<T *>(ptr), data, expected);
        }
        return true;
    }

    bool WriteExclusive128(Common::ProcessAddress vaddr, const std::array<uint64_t, 2> data, const std::array<uint64_t, 2> expected)
    {
        uint8_t * const ptr = GetPointerImpl(
            vaddr.GetValue(),
            [vaddr, data]() {
                LOG_ERROR(HW_Memory, "Unmapped WriteExclusive128 @ 0x{:016X} = 0x{:016X}{:016X}",
                          vaddr.GetValue(), static_cast<uint64_t>(data[1]), static_cast<uint64_t>(data[0]));
            },
            [&]() { HandleRasterizerWrite(vaddr.GetValue(), sizeof(data)); });
        if (ptr)
        {
            return Common::AtomicCompareAndSwap(reinterpret_cast<uint64_t *>(ptr), data, expected);
        }
        return true;
    }

    struct RasterizerWriteCollectContext
    {
        Impl * impl;
        size_t core;
    };

    static void HandleRasterizerWriteCollectExact(uint64_t address, uint64_t size, void * user_data)
    {
        auto & context = *static_cast<RasterizerWriteCollectContext *>(user_data);
        context.impl->gpu_dirty_managers[context.core].CollectExact(address, size);
    }

    static void HandleRasterizerWriteCollectCoarse(uint64_t address, uint64_t size, void * user_data)
    {
        auto & context = *static_cast<RasterizerWriteCollectContext *>(user_data);
        context.impl->gpu_dirty_managers[context.core].CollectCoarse(address, size);
    }

#if !defined(__APPLE__)
    // Pages holding GPU-written image data that was not downloaded yet
    struct FreeBits
    {
        void operator()(uint64_t * bits) const
        {
            std::free(bits);
        }
    };

    uint64_t * ReadCachedBits()
    {
        uint64_t * bits = read_cached_bits.load(std::memory_order_relaxed);
        if (bits == nullptr)
        {
            const size_t pages = current_page_table->pointers.size();
            // Pages denied to reads, then pages denied to writes
            bits = static_cast<uint64_t *>(std::calloc((pages + 63) / 64 * 2, sizeof(uint64_t)));
            if (bits == nullptr)
            {
                return nullptr;
            }
            read_cached_storage.reset(bits);
            read_cached_page_count = pages;
            read_cached_bits.store(bits, std::memory_order_release);
        }
        return bits;
    }

    bool IsReadCachedPage(uint64_t page) const
    {
        uint64_t * const bits = read_cached_bits.load(std::memory_order_acquire);
        if (bits == nullptr)
        {
            return false;
        }
        if (page >= read_cached_page_count)
        {
            return true;
        }
        return ((std::atomic_ref<uint64_t>(bits[page / 64]).load(std::memory_order_acquire) >> (page % 64)) & 1) != 0;
    }

    bool IsRegionReadCached(uint64_t vaddr, uint64_t size) const
    {
        if (read_cached_bits.load(std::memory_order_acquire) == nullptr)
        {
            return false;
        }
        const uint64_t end = (vaddr + std::max<uint64_t>(size, 1) - 1) >> YUZU_PAGEBITS;
        for (uint64_t page = vaddr >> YUZU_PAGEBITS; page <= end; ++page)
        {
            if (IsReadCachedPage(page))
            {
                return true;
            }
        }
        return false;
    }

    bool WriteTracking() const
    {
        return current_page_table->write_track_map != nullptr;
    }

    // The JIT only sets the summary levels when the page byte is clear, so an old mark would
    // hide the writes to a page that becomes cached. Returns true if there was one.
    bool ClearWriteMarks(uint64_t vaddr, uint64_t size)
    {
        bool cleared = false;
        uint8_t * const map = current_page_table->write_track_map;
        const uint64_t end = (vaddr + size + YUZU_PAGEMASK) >> YUZU_PAGEBITS;
        for (uint64_t page = vaddr >> YUZU_PAGEBITS; page < end; ++page)
        {
            std::atomic_ref<uint8_t> mark(map[page]);
            if (mark.load(std::memory_order_relaxed) != 0)
            {
                mark.store(0, std::memory_order_relaxed);
                cleared = true;
            }
        }
        return cleared;
    }

    // Native code reports its writes to GPU-cached pages only by faulting
    bool OpensWrittenPages() const
    {
#if defined(__linux__) && defined(__aarch64__)
        return current_page_table->fastmem_arena != nullptr && !WriteTracking();
#else
        return false;
#endif
    }

    HostProtectionMode ProtectionMode() const
    {
        return {.write_tracking = WriteTracking(),
                .deny_cached_reads = osSettings.use_reactive_flushing && !ProtectOnlyReadCachedPages()};
    }

    static bool DeniesWrites(GpuPageWatch watch)
    {
        return watch.read_cached || (watch.cached && watch.write_protected);
    }

    void SetHeldBit(uint64_t page, bool write, bool read_cached)
    {
        uint64_t * const bits = read_cached_bits.load(std::memory_order_relaxed);
        if (bits == nullptr || page >= read_cached_page_count)
        {
            return;
        }
        std::atomic_ref<uint64_t> word(bits[page / 64 + (write ? (read_cached_page_count + 63) / 64 : 0)]);
        const uint64_t bit = uint64_t{1} << (page % 64);
        if (read_cached)
        {
            word.fetch_or(bit, std::memory_order_release);
        }
        else
        {
            word.fetch_and(~bit, std::memory_order_release);
        }
    }

    // False when the page lost its backing
    bool SetPageWatched(uint64_t vaddr, bool watched)
    {
        if (watched)
        {
            current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(0, Common::PageType::RasterizerCachedMemory);
            return true;
        }
        uint8_t * const pointer{GetPointerFromRasterizerCachedMemory(vaddr)};
        if (pointer == nullptr)
        {
            // Released while the page table drops an unmapped VMA
            current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(0, Common::PageType::Unmapped);
            return false;
        }
        current_page_table->pointers[vaddr >> YUZU_PAGEBITS].Store(reinterpret_cast<uintptr_t>(pointer) - vaddr,
                                                                    Common::PageType::Memory);
        return true;
    }

    void UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta)
    {
        if (vaddr == 0 || size == 0 || delta == 0 || !AddressSpaceContains(*current_page_table, vaddr, size) ||
            (watch == GuestPageWatch::ReadCached && !ProtectOnlyReadCachedPages()) ||
            (watch == GuestPageWatch::WriteProtected && !WriteTracking() && !OpensWrittenPages()))
        {
            return;
        }
        std::scoped_lock lk{read_cached_mutex};
        const bool has_bits = watch == GuestPageWatch::Cached || ReadCachedBits() != nullptr;
        if (watch == GuestPageWatch::ReadCached && !has_bits)
        {
            return;
        }
        const bool protect = current_page_table->fastmem_arena != nullptr;
        const HostProtectionMode mode = ProtectionMode();
        const uint64_t begin = Common::AlignDown(vaddr, YUZU_PAGESIZE);
        const uint64_t end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);
        const std::vector<GuestPermissionRange> guest_ranges = NonWritableGuestRanges(begin, end);
        GuestPermissionCursor guest{guest_ranges};
        ProtectRuns runs{[this](uint64_t run_begin, uint64_t run_size, Common::MemoryPermission perm) {
            buffer->Protect(run_begin, run_size, perm);
        }};
        newly_watched_pages.clear();
        for (uint64_t page = begin; page < end; page += YUZU_PAGESIZE)
        {
            const uint64_t index = page >> YUZU_PAGEBITS;
            const GpuPageWatch before = page_watches.Watch(index);
            page_watches.Add(index, watch, delta);
            GpuPageWatch after = page_watches.Watch(index);
            if (after.read_cached != before.read_cached)
            {
                SetHeldBit(index, false, after.read_cached);
            }
            if (DeniesWrites(after) != DeniesWrites(before))
            {
                SetHeldBit(index, true, DeniesWrites(after));
            }
            const Common::PageType type = current_page_table->pointers[index].Type();
            const bool was_watched = type == Common::PageType::RasterizerCachedMemory;
            const bool watched = after.cached || after.read_cached;
            // The page type changes before the host permission tightens, so software writes never
            // see an unwatched page the GPU caches
            if (type == Common::PageType::Unmapped || (watched != was_watched && !SetPageWatched(page, watched)))
            {
                continue;
            }
            if (watched && !was_watched)
            {
                // The caller uploads the page after this, with the older writes in it
                page_watches.TakeWritten(index);
                after.written = false;
                if (mode.write_tracking)
                {
                    newly_watched_pages.push_back(page);
                }
            }
            const Common::MemoryPermission guest_permission = guest.At(page);
            const Common::MemoryPermission host_before =
                HostPagePermission(was_watched ? before : GpuPageWatch{}, mode, guest_permission);
            const Common::MemoryPermission host_after = HostPagePermission(after, mode, guest_permission);
            if (protect && host_after != host_before)
            {
                runs.Add(page, YUZU_PAGESIZE, host_after);
            }
        }
        runs.Flush();
        // After the pages are watched, so that a harvest keeps the marks of later writes. A write
        // in between loses its mark, but the caller uploads the region after this.
        bool cleared = false;
        for (const uint64_t page : newly_watched_pages)
        {
            cleared |= ClearWriteMarks(page, YUZU_PAGESIZE);
        }
        // Guest code that saw an old mark skips it, maybe before its write left the processor. As in
        // HarvestCpuWrites, wait until the upload can see every such write.
        if (cleared)
        {
            Common::ProcessMemoryBarrier();
        }
    }

    // Calls func for each set byte of bytes[begin, end) and clears the byte when it returns true
    template <typename Func>
    static void ScanMarks(uint8_t * bytes, uint64_t begin, uint64_t end, Func && func)
    {
        for (uint64_t word = begin & ~uint64_t{7}; word < end; word += 8)
        {
            if (std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(bytes + word)).load(std::memory_order_relaxed) == 0)
            {
                continue;
            }
            for (uint64_t index = std::max(word, begin); index < std::min(word + 8, end); ++index)
            {
                std::atomic_ref<uint8_t> mark(bytes[index]);
                if (mark.load(std::memory_order_relaxed) != 0 && func(index))
                {
                    mark.store(0, std::memory_order_relaxed);
                }
            }
        }
    }

    enum class WriteFault
    {
        CallVideo,
        Opened,
        // Another core's fault opened the page first, or the heap tracker unmapped it since
        AlreadyOpen,
    };

    // The caches learn of the write at the next harvest. Pages the GPU holds data for not in
    // guest memory need the video module now.
    WriteFault OpenWrittenPage(uint64_t vaddr)
    {
        if (!OpensWrittenPages())
        {
            return WriteFault::CallVideo;
        }
        std::scoped_lock lk{read_cached_mutex};
        const HostProtectionMode mode = ProtectionMode();
        const uint64_t index = vaddr >> YUZU_PAGEBITS;
        GpuPageWatch watch = page_watches.Watch(index);
        if (mode.deny_cached_reads ||
            current_page_table->pointers[index].Type() != Common::PageType::RasterizerCachedMemory ||
            !OpensOnWrite(watch))
        {
            return WriteFault::CallVideo;
        }
        if (watch.written)
        {
            return WriteFault::AlreadyOpen;
        }
        const std::vector<GuestPermissionRange> guest_ranges = NonWritableGuestRanges(vaddr, vaddr + YUZU_PAGESIZE);
        const Common::MemoryPermission guest_permission = GuestPermissionCursor{guest_ranges}.At(vaddr);
        if (False(guest_permission & Common::MemoryPermission::Write) || !page_watches.MarkWritten(index))
        {
            return WriteFault::CallVideo;
        }
        watch.written = true;
        written_pages.push_back(index);
        has_written_pages.store(true, std::memory_order_release);
        buffer->Protect(vaddr, YUZU_PAGESIZE, HostPagePermission(watch, mode, guest_permission));
        return WriteFault::Opened;
    }

    // Protected again before they are reported, so that a later write faults again
    void HarvestWrittenPages()
    {
        if (!has_written_pages.exchange(false, std::memory_order_acquire))
        {
            return;
        }
        std::scoped_lock lk{read_cached_mutex};
        harvesting_pages.swap(written_pages);
        std::sort(harvesting_pages.begin(), harvesting_pages.end());
        harvesting_pages.erase(std::unique(harvesting_pages.begin(), harvesting_pages.end()), harvesting_pages.end());
        const HostProtectionMode mode = ProtectionMode();
        const std::vector<GuestPermissionRange> guest_ranges =
            harvesting_pages.empty() ? std::vector<GuestPermissionRange>{}
                                     : NonWritableGuestRanges(harvesting_pages.front() << YUZU_PAGEBITS,
                                                              (harvesting_pages.back() + 1) << YUZU_PAGEBITS);
        GuestPermissionCursor guest{guest_ranges};
        ProtectRuns runs{[this](uint64_t run_begin, uint64_t run_size, Common::MemoryPermission perm) {
            buffer->Protect(run_begin, run_size, perm);
        }};
        for (const uint64_t index : harvesting_pages)
        {
            if (!page_watches.TakeWritten(index) ||
                current_page_table->pointers[index].Type() != Common::PageType::RasterizerCachedMemory)
            {
                continue;
            }
            const uint64_t page = index << YUZU_PAGEBITS;
            const Common::MemoryPermission guest_permission = guest.At(page);
            const GpuPageWatch watch = page_watches.Watch(index);
            GpuPageWatch open = watch;
            open.written = true;
            const Common::MemoryPermission permission = HostPagePermission(watch, mode, guest_permission);
            if (permission != HostPagePermission(open, mode, guest_permission))
            {
                runs.Add(page, YUZU_PAGESIZE, permission);
            }
            harvested_pages.push_back(index);
        }
        runs.Flush();
        harvesting_pages.clear();
    }

    // An unmapped page can no longer be harvested, and a harvest in progress reports by address
    void ReportWrittenPagesBeforeUnmap(uint64_t vaddr, uint64_t size)
    {
        if (!OpensWrittenPages())
        {
            return;
        }
        std::scoped_lock lk{harvest_mutex};
        std::vector<uint64_t> pages;
        {
            std::scoped_lock watch_lk{read_cached_mutex};
            const uint64_t first = vaddr >> YUZU_PAGEBITS;
            const uint64_t last = (vaddr + size) >> YUZU_PAGEBITS;
            for (const uint64_t index : written_pages)
            {
                if (index >= first && index < last && page_watches.TakeWritten(index))
                {
                    pages.push_back(index);
                }
            }
        }
        for (const uint64_t index : pages)
        {
            HandleRasterizerWrite(index << YUZU_PAGEBITS, YUZU_PAGESIZE, WriteReport::Coarse);
        }
    }

    void HarvestWriteMarks()
    {
        uint8_t * const map = current_page_table->write_track_map;
        uint8_t * const l2 = map + current_page_table->write_track_l2_offset;
        uint8_t * const l1 = map + current_page_table->write_track_l1_offset;
        const uint64_t pages = current_page_table->pointers.size();
        // A summary byte is cleared before the level below is read, so a write that sets it
        // again is found by the next harvest
        ScanMarks(l1, 0, (pages >> 18) + 1, [&](uint64_t l1_index) {
            std::atomic_ref<uint8_t>(l1[l1_index]).store(0, std::memory_order_seq_cst);
            ScanMarks(l2, l1_index << 9, std::min((l1_index + 1) << 9, (pages >> 9) + 1), [&](uint64_t l2_index) {
                std::atomic_ref<uint8_t>(l2[l2_index]).store(0, std::memory_order_seq_cst);
                ScanMarks(map, l2_index << 9, std::min((l2_index + 1) << 9, pages), [&](uint64_t page) {
                    // Pages that are not cached keep their mark, ClearWriteMarks clears it when they become cached
                    if (current_page_table->pointers[page].Type() != Common::PageType::RasterizerCachedMemory)
                    {
                        return false;
                    }
                    harvested_pages.push_back(page);
                    return true;
                });
                return false;
            });
            return false;
        });
    }

    // Another thread's harvest may still be reporting: wait for it, even with no pages left
    void HarvestCpuWrites()
    {
        std::scoped_lock lk{harvest_mutex};
        harvested_pages.clear();
        if (WriteTracking())
        {
            HarvestWriteMarks();
            // A write skips the mark when the page has one. Guest code may have seen the mark this
            // harvest took before its write left the processor: wait until every such write is
            // visible, since only the copy made after this report will hold it.
            if (!harvested_pages.empty())
            {
                Common::ProcessMemoryBarrier();
            }
        }
        HarvestWrittenPages();
        for (const uint64_t page : harvested_pages)
        {
            HandleRasterizerWrite(page << YUZU_PAGEBITS, YUZU_PAGESIZE, WriteReport::Coarse);
        }
    }

    void RecordGuestPermission(uint64_t vaddr, uint64_t size, Common::MemoryPermission perms)
    {
        const uint64_t end = vaddr + size;
        const bool writable = True(perms & Common::MemoryPermission::Write);
        std::scoped_lock lk{guest_permission_mutex};
        if (writable && non_writable_ranges.empty())
        {
            return;
        }
        auto it = non_writable_ranges.lower_bound(vaddr);
        if (it != non_writable_ranges.begin() && std::prev(it)->second.first > vaddr)
        {
            --it;
        }
        while (it != non_writable_ranges.end() && it->first < end)
        {
            const uint64_t range_begin = it->first;
            const auto [range_end, range_perms] = it->second;
            it = non_writable_ranges.erase(it);
            if (range_begin < vaddr)
            {
                non_writable_ranges.emplace(range_begin, std::pair{vaddr, range_perms});
            }
            if (range_end > end)
            {
                non_writable_ranges.emplace(end, std::pair{range_end, range_perms});
            }
        }
        if (!writable)
        {
            non_writable_ranges.emplace(vaddr, std::pair{end, perms});
        }
        has_non_writable_ranges.store(!non_writable_ranges.empty(), std::memory_order_release);
    }

    std::vector<GuestPermissionRange> NonWritableGuestRanges(uint64_t begin, uint64_t end)
    {
        std::vector<GuestPermissionRange> ranges;
        if (!has_non_writable_ranges.load(std::memory_order_acquire))
        {
            return ranges;
        }
        std::scoped_lock lk{guest_permission_mutex};
        std::map<uint64_t, std::pair<uint64_t, Common::MemoryPermission>>::iterator it = non_writable_ranges.upper_bound(begin);
        if (it != non_writable_ranges.begin() && std::prev(it)->second.first > begin)
        {
            --it;
        }
        for (; it != non_writable_ranges.end() && it->first < end; ++it)
        {
            ranges.push_back({it->first, it->second.first, it->second.second});
        }
        return ranges;
    }
#endif

#if defined(__APPLE__)
    // Caller holds nce_write_mutex. Collect permission runs into `out` for batched application,
    // never temporarily exposing GPU-dirty pages while changing buffer write tracking.
    void CollectProtectNceReadCached(uint64_t vaddr, uint64_t size,
                                     std::vector<Common::HostMemory::ProtectAccessRange> & out)
    {
        const uint64_t end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);
        uint64_t cursor = Common::AlignDown(vaddr, YUZU_PAGESIZE);
        if (!osSettings.use_reactive_flushing)
        {
            out.push_back({cursor, end - cursor, Common::MemoryPermission::Read});
            return;
        }
        if (PreciseNceReadTracking())
        {
            uint64_t begin = cursor;
            auto permission = [&](uint64_t page) {
                return nce_read_cached.contains(page) && !nce_open_read_pages.contains(page)
                           ? Common::MemoryPermission{}
                           : Common::MemoryPermission::Read;
            };
            auto current = permission(cursor);
            for (uint64_t page = cursor + YUZU_PAGESIZE; page < end; page += YUZU_PAGESIZE)
            {
                const auto next = permission(page);
                if (next != current)
                {
                    out.push_back({begin, page - begin, current});
                    begin = page;
                    current = next;
                }
            }
            if (begin < end) out.push_back({begin, end - begin, current});
            return;
        }
        auto it = nce_read_cached.lower_bound(cursor);
        while (it != nce_read_cached.end() && it->first < end)
        {
            const uint64_t begin = it->first;
            uint64_t run_end = begin;
            do
            {
                run_end += YUZU_PAGESIZE;
                ++it;
            } while (it != nce_read_cached.end() && it->first == run_end && it->first < end);
            if (cursor < begin)
                out.push_back({cursor, begin - cursor, Common::MemoryPermission::Read});
            out.push_back({begin, run_end - begin, Common::MemoryPermission{}});
            cursor = run_end;
        }
        if (cursor < end)
            out.push_back({cursor, end - cursor, Common::MemoryPermission::Read});
    }

    void ProtectNceReadCached(uint64_t vaddr, uint64_t size)
    {
        thread_local std::vector<Common::HostMemory::ProtectAccessRange> batch;
        batch.clear();
        CollectProtectNceReadCached(vaddr, size, batch);
        buffer->ProtectAccessBatch(batch);
    }

    void RasterizerMarkRegionReadCached(uint64_t vaddr, uint64_t size, int32_t delta)
    {
        if (!buffer->UsesNce() || size == 0 || !AddressSpaceContains(*current_page_table, vaddr, size))
            return;
        std::scoped_lock lk{nce_write_mutex};
        const bool reactive = osSettings.use_reactive_flushing;
        thread_local std::vector<Common::HostMemory::ProtectAccessRange> batch;
        batch.clear();
        uint64_t run_begin{}, run_end{};
        Common::MemoryPermission run_perm{};
        const auto flush = [&] {
            if (run_begin != run_end) batch.push_back({run_begin, run_end - run_begin, run_perm});
            run_begin = run_end = 0;
        };
        const uint64_t end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);
        for (uint64_t page = Common::AlignDown(vaddr, YUZU_PAGESIZE); page < end; page += YUZU_PAGESIZE)
        {
            auto it = nce_read_cached.find(page);
            bool skip_protect = false;
            if (delta > 0)
            {
                const bool was_present = it != nce_read_cached.end();
                const bool was_direct_read = was_present && it->second.direct_read;
                const bool was_open = nce_open_read_pages.erase(page) != 0;
                if (!was_present) it = nce_read_cached.emplace(page, NceReadCachedEntry{}).first;
                it->second.count += static_cast<uint32_t>(delta);
                ++it->second.generation;
                it->second.direct_read = false;
                it->second.neighbor_defer_until_ns = 0;
                // Already read-cached, not opened for native/direct reads or writes, and
                // confirmed read-denied in NceDirectMap: host protection is already PROT_NONE.
                if (reactive && was_present && !was_open && !was_direct_read &&
                    !nce_written.contains(page) && !buffer->NceTrackedAccessAllowed(page, false))
                {
                    skip_protect = true;
                }
            }
            else if (it != nce_read_cached.end())
            {
                if (it->second.count <= static_cast<uint32_t>(-delta))
                {
                    nce_read_cached.erase(it);
                    nce_open_read_pages.erase(page);
                    it = nce_read_cached.end();
                }
                else
                {
                    it->second.count -= static_cast<uint32_t>(-delta);
                    // Still read-cached: protection state did not change.
                    skip_protect = true;
                }
            }
            if (skip_protect)
            {
                flush();
                continue;
            }
            const auto page_type = current_page_table->pointers[page >> YUZU_PAGEBITS].Type();
            if (page_type == Common::PageType::RasterizerCachedMemory ||
                page_type == Common::PageType::Memory ||
                page_type == Common::PageType::DebugMemory)
            {
                const bool protect = it != nce_read_cached.end() && reactive;
                const auto default_perm =
                    page_type == Common::PageType::DebugMemory
                        ? Common::MemoryPermission{}
                        : (page_type == Common::PageType::RasterizerCachedMemory
                               ? Common::MemoryPermission::Read
                               : Common::MemoryPermission::ReadWrite);
                const auto perm = protect ? Common::MemoryPermission{} : default_perm;
                if (run_begin != run_end && (run_end != page || run_perm != perm)) flush();
                if (run_begin == run_end)
                {
                    run_begin = page;
                    run_perm = perm;
                }
                run_end = page + YUZU_PAGESIZE;
            }
            else
                flush();
        }
        flush();
        if (!batch.empty())
        {
            buffer->ProtectAccessBatch(batch);
        }
    }

    bool DemandNceReadback() const
    {
        static const bool enabled = std::getenv("NXEMU_NCE_DEMAND_READBACK") != nullptr;
        return enabled && buffer->UsesNce();
    }

    bool PreciseNceReadTracking() const
    {
        static const bool enabled = std::getenv("NXEMU_NCE_PRECISE_READ_TRACKING") != nullptr;
        return enabled && DemandNceReadback();
    }

    void SetNativeReadAccess(uint64_t vaddr, uint64_t size, bool readable)
    {
        if (!PreciseNceReadTracking() || size == 0 ||
            !AddressSpaceContains(*current_page_table, vaddr, size)) return;
        std::scoped_lock lk{nce_write_mutex};
        uint64_t run_begin{}, run_end{};
        Common::MemoryPermission run_perm{};
        const auto flush = [&] {
            if (run_begin != run_end)
            {
                buffer->ProtectAccess(run_begin, run_end - run_begin, run_perm);
            }
            run_begin = run_end = 0;
        };
        const uint64_t end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);
        for (uint64_t page = Common::AlignDown(vaddr, YUZU_PAGESIZE); page < end; page += YUZU_PAGESIZE)
        {
            const auto page_type = current_page_table->pointers[page >> YUZU_PAGEBITS].Type();
            const bool cached = page_type == Common::PageType::RasterizerCachedMemory;
            const bool tracked = cached && nce_read_cached.contains(page);
            if (readable)
            {
                if (tracked)
                {
                    nce_open_read_pages.insert(page);
                    has_nce_open_read_pages.store(true, std::memory_order_release);
                }
                const auto perm =
                    page_type == Common::PageType::DebugMemory
                        ? Common::MemoryPermission{}
                        : (cached ? Common::MemoryPermission::Read
                                  : Common::MemoryPermission::ReadWrite);
                if (run_begin != run_end && (run_end != page || run_perm != perm)) flush();
                if (run_begin == run_end)
                {
                    run_begin = page;
                    run_perm = perm;
                }
                run_end = page + YUZU_PAGESIZE;
            }
            else
            {
                nce_open_read_pages.erase(page);
                if (nce_open_read_pages.empty())
                {
                    has_nce_open_read_pages.store(false, std::memory_order_release);
                }
                if (tracked)
                {
                    const auto perm = Common::MemoryPermission{};
                    if (run_begin != run_end && (run_end != page || run_perm != perm)) flush();
                    if (run_begin == run_end)
                    {
                        run_begin = page;
                        run_perm = perm;
                    }
                    run_end = page + YUZU_PAGESIZE;
                }
                else
                {
                    flush();
                }
            }
        }
        flush();
    }

    void CollectRearmNceReads(std::vector<Common::HostMemory::ProtectAccessRange> & out)
    {
        if (nce_open_read_pages.empty()) return;
        if (!osSettings.use_reactive_flushing)
        {
            nce_open_read_pages.clear();
            return;
        }
        uint64_t begin{}, end{};
        const auto flush = [&] {
            if (begin != end) out.push_back({begin, end - begin, Common::MemoryPermission{}});
            begin = end = 0;
        };
        for (const uint64_t page : nce_open_read_pages)
        {
            const auto page_type = current_page_table->pointers[page >> YUZU_PAGEBITS].Type();
            if (!nce_read_cached.contains(page) || page_type == Common::PageType::Unmapped)
            {
                flush();
                continue;
            }
            if (begin != end && end != page) flush();
            if (begin == end) begin = page;
            end = page + YUZU_PAGESIZE;
        }
        flush();
        nce_open_read_pages.clear();
    }

    // Only the guest page the CPU reads is a guest read. A store, or a page that merely
    // shares the 16 KiB host page, needs current memory before the page opens, but must not
    // make its images readback targets: their later writebacks would overwrite memory the
    // guest has reused.
    static bool IsSharedNcePage(uint64_t begin, uint64_t end, [[maybe_unused]] uint64_t vaddr, [[maybe_unused]] bool read)
    {
#if defined(__APPLE__)
        return !(read && begin <= vaddr && vaddr < end);
#else
        return false;
#endif
    }

    void DownloadNceHostPage(uint64_t vaddr, bool read = true)
    {
        struct ReadCachedSnapshot
        {
            uint64_t page{};
            uint32_t generation{};
            bool direct_read{};
        };
        std::array<ReadCachedSnapshot, NceHostPageSize / YUZU_PAGESIZE> pages{};
        size_t count{};
        const uint64_t host_page = vaddr & ~(NceHostPageSize - 1);
        const uint64_t target_page = vaddr & ~YUZU_PAGEMASK;
        bool target_is_readback_page = false;
        const bool precise = PreciseNceReadTracking();
        const bool demand = DemandNceReadback();
        uint64_t now_ns = 0;
        const auto get_now_ns = [&]() -> uint64_t {
            if (now_ns == 0)
            {
                now_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
            }
            return now_ns;
        };
        {
            std::scoped_lock lk{nce_write_mutex};
            if (!osSettings.use_reactive_flushing) return;
            target_is_readback_page =
                read && (nce_read_cached.contains(target_page) ||
                         nce_ever_direct_read_pages.contains(target_page));
            for (auto it = nce_read_cached.lower_bound(host_page);
                 it != nce_read_cached.end() && it->first < host_page + NceHostPageSize; ++it)
            {
                const bool is_target_page = (it->first == target_page);
                // A 4 KiB page already readable in NceDirectMap needs no repeat download
                // unless it was previously opened only as a shared neighbor and is now being
                // directly read (so it promotes to a readback target once).
                const bool tracked_readable = buffer->NceTrackedAccessAllowed(it->first, false);
                if (tracked_readable && (!read || !is_target_page || it->second.direct_read))
                    continue;
                if (!is_target_page)
                {
                    if (target_is_readback_page && !precise && !demand && !it->second.direct_read)
                        continue;
                    if (read && it->second.neighbor_defer_until_ns != 0)
                    {
                        if (get_now_ns() < it->second.neighbor_defer_until_ns) continue;
                        it->second.neighbor_defer_until_ns = 0;
                    }
                }
                // A different 4 KiB neighbor may have trapped this 16 KiB host page.
                // Pages already synchronized remain readable until a real GPU write
                // revokes them on the producer; do not download them again here.
                if (!precise || !nce_open_read_pages.contains(it->first))
                    pages[count++] = {it->first, it->second.generation, it->second.direct_read};
            }
        }
        if (count == 0) return;
        // GPU readback may untrack textures and acquire nce_write_mutex. Do not hold it
        // while synchronizing. Read every protected neighbor before opening the host page.
        std::array<uint64_t, NceHostPageSize / YUZU_PAGESIZE> deferred{};
        size_t deferred_count{};
        std::array<uint64_t, NceHostPageSize / YUZU_PAGESIZE> neighbor_deferred{};
        size_t neighbor_deferred_count{};
        for (size_t i = 0; i < count;)
        {
            const auto & first = pages[i++];
            const uint64_t begin = first.page;
            uint64_t end = begin + YUZU_PAGESIZE;
            const auto pointer = reinterpret_cast<uintptr_t>(GetPointerFromRasterizerCachedMemory(begin));
            // Adjacent guest pages may map unrelated physical pages. Merge only when
            // their CPU backing is also contiguous.
            while (demand && i < count && pages[i].page == end && pointer != 0 &&
                   reinterpret_cast<uintptr_t>(GetPointerFromRasterizerCachedMemory(pages[i].page)) ==
                       pointer + end - begin)
            {
                end += YUZU_PAGESIZE;
                ++i;
            }
            const bool neighbor = !(begin <= vaddr && vaddr < end);
            bool defer = false;
            if (neighbor && target_is_readback_page && !precise && !demand && !first.direct_read)
            {
                // The CPU is actively reading a GPU readback page on this 16 KiB host page,
                // and a neighbouring 4 KiB page holds another GPU-modified target that has
                // never been directly read. Keep the neighbour closed so a subsequent read
                // of it faults directly and promotes it to normal async readback instead of
                // reading stale guest memory (e.g. double-buffered render targets spanning
                // a 4 KiB boundary inside one 16 KiB Apple Silicon host page).
                defer = true;
            }
            else
            {
                const bool shared = IsSharedNcePage(begin, end, vaddr, read) && !precise;
                // Opening the host page would expose data an asynchronous copy has not
                // published. The access is emulated instead until that copy completes.
                defer = HandleRasterizerDownload(begin, end - begin, shared, /*from_nce_fault=*/true);
                // An existing readback target may still have its asynchronous copy in flight,
                // and the guest can read the page before the fence that publishes it.
                if (!shared && !demand)
                    defer = HandleRasterizerDownload(begin, end - begin, true, /*from_nce_fault=*/true) || defer;
                if (defer && neighbor && read)
                {
                    for (uint64_t page = begin; page < end; page += YUZU_PAGESIZE)
                        neighbor_deferred[neighbor_deferred_count++] = page;
                }
            }
            for (uint64_t page = begin; defer && page < end; page += YUZU_PAGESIZE)
                deferred[deferred_count++] = page;
        }
        // Precise mode grants access and registers the observer on the GPU producer
        // before it resumes drawing. Reopening here could undo a subsequent GPU write.
        if (precise) return;
        const uint64_t neighbor_backoff_until_ns =
            neighbor_deferred_count != 0 ? (get_now_ns() + 2'000'000ULL) : 0;
        std::scoped_lock lk{nce_write_mutex};
        uint64_t run_begin{}, run_end{};
        Common::MemoryPermission run_perm{};
        const auto flush_protect = [&] {
            if (run_begin != run_end)
            {
                buffer->ProtectAccess(run_begin, run_end - run_begin, run_perm);
            }
            run_begin = run_end = 0;
        };
        for (size_t i = 0; i < count; ++i)
        {
            const uint64_t page = pages[i].page;
            const bool cached = current_page_table->pointers[page >> YUZU_PAGEBITS].Type() ==
                                Common::PageType::RasterizerCachedMemory;
            // A shared page closes again at the next flush, so that a later guest read of
            // it still downloads current data.
            const bool shared = IsSharedNcePage(page, page + YUZU_PAGESIZE, vaddr, read);
            if (std::find(deferred.begin(), deferred.begin() + deferred_count, page) !=
                deferred.begin() + deferred_count)
            {
                if (neighbor_backoff_until_ns != 0 &&
                    std::find(neighbor_deferred.begin(),
                              neighbor_deferred.begin() + neighbor_deferred_count,
                              page) != neighbor_deferred.begin() + neighbor_deferred_count)
                {
                    const auto cached_it = nce_read_cached.find(page);
                    if (cached_it != nce_read_cached.end() &&
                        cached_it->second.generation == pages[i].generation)
                    {
                        cached_it->second.neighbor_defer_until_ns = neighbor_backoff_until_ns;
                    }
                }
                flush_protect();
                continue;
            }
            if (read && page == target_page)
            {
                nce_ever_direct_read_pages.insert(page);
            }
            const auto cached_it = nce_read_cached.find(page);
            if (cached_it != nce_read_cached.end())
            {
                if (cached_it->second.generation != pages[i].generation)
                {
                    // A new GPU write entered this page while we synchronized; keep it protected.
                    flush_protect();
                    continue;
                }
                cached_it->second.neighbor_defer_until_ns = 0;
                if (read && page == target_page)
                {
                    cached_it->second.direct_read = true;
                }
                if (demand || shared)
                {
                    nce_open_read_pages.insert(page);
                    has_nce_open_read_pages.store(true, std::memory_order_release);
                }
            }
            const auto perm = cached ? Common::MemoryPermission::Read
                                     : Common::MemoryPermission::ReadWrite;
            if (run_begin != run_end && (run_end != page || run_perm != perm)) flush_protect();
            if (run_begin == run_end)
            {
                run_begin = page;
                run_perm = perm;
            }
            run_end = page + YUZU_PAGESIZE;
        }
        flush_protect();
    }

    bool NceTrackWrites(uint64_t vaddr, bool canonical = false)
    {
        std::unique_lock lk{nce_write_mutex};
        const uint64_t host_page = vaddr & ~(NceHostPageSize - 1);
        const uint64_t target_page = vaddr & ~YUZU_PAGEMASK;
        if (canonical)
        {
            if (!buffer->NceAccessAllowed(vaddr, true)) return false;
            WaitForActiveGpuReadbacksForVAddrLocked(lk, target_page, target_page + YUZU_PAGESIZE);
            const bool cached = current_page_table->pointers[target_page >> YUZU_PAGEBITS].Type() ==
                                Common::PageType::RasterizerCachedMemory;
            // A canonical store touches only this 4 KiB page. A dirty neighbour
            // cannot require another readback/snapshot for an already owned page.
            if (buffer->NceTrackedAccessAllowed(vaddr, false) &&
                buffer->NceTrackedAccessAllowed(vaddr, true) &&
                (!cached || nce_written.contains(target_page))) return true;
        }
        // A host page containing texture data must retain reactive read protection. Other
        // cached pages keep the snapshot path; opening them cannot expose a stale texture.
        // For canonical stores, only the single 4 KiB target_page is opened in atomic_table.
        if (osSettings.use_reactive_flushing)
        {
            const uint64_t check_begin = canonical ? target_page : host_page;
            const uint64_t check_end = canonical ? target_page + YUZU_PAGESIZE : host_page + NceHostPageSize;
            const auto it = nce_read_cached.lower_bound(check_begin);
            if (it != nce_read_cached.end() && it->first < check_end)
            {
                lk.unlock();
                DownloadNceHostPage(vaddr, false);
                lk.lock();
                if (!(canonical ? buffer->NceTrackedAccessAllowed(vaddr, false)
                                : buffer->NceHostAccessAllowed(vaddr, false))) return false;
            }
        }
        // The GPU cache may have released the page since the fault.
        const uint64_t begin = canonical ? target_page : host_page;
        const uint64_t end = canonical ? target_page + YUZU_PAGESIZE : host_page + NceHostPageSize;
        // Never snapshot or open a page while an unlocked GPU readback is writing to its
        // physical backing (on this VA or any alias).
        WaitForActiveGpuReadbacksForVAddrLocked(lk, begin, end);
        bool opened = canonical ? buffer->NceTrackedAccessAllowed(vaddr, true)
                                : buffer->NceHostAccessAllowed(vaddr, true);
        uint64_t protect_begin{}, protect_end{};
        const auto flush_rw = [&] {
            if (protect_begin != protect_end)
            {
                buffer->ProtectAccess(protect_begin, protect_end - protect_begin,
                                      Common::MemoryPermission::ReadWrite);
            }
            protect_begin = protect_end = 0;
        };
        for (uint64_t page = begin; page < end; page += YUZU_PAGESIZE)
        {
            if (current_page_table->pointers[page >> YUZU_PAGEBITS].Type() !=
                Common::PageType::RasterizerCachedMemory)
            {
                flush_rw();
                continue;
            }
            const uint8_t * const pointer = GetPointerFromRasterizerCachedMemory(page);
            if (pointer == nullptr)
            {
                flush_rw();
                continue;
            }
            auto [it, inserted] = nce_written.try_emplace(page);
            if (inserted)
            {
                // The snapshot is completely overwritten before the page becomes writable.
                const uintptr_t phys_page = PhysPageOf(pointer);
                it->second.copy = AcquirePageCopy();
                it->second.phys_page = phys_page;
                std::memcpy(it->second.copy->data(), pointer, YUZU_PAGESIZE);
                InsertPhysEntry(nce_written_by_phys, phys_page, page);
                has_nce_written.store(true, std::memory_order_release);
            }
            // Readback may have write-protected a page already in nce_written. Restore
            // access for existing snapshots too, otherwise retrying the store loops forever.
            const bool needs_rw =
                inserted || !(canonical ? buffer->NceTrackedAccessAllowed(page, true)
                                        : buffer->NceHostAccessAllowed(vaddr, true));
            if (needs_rw)
            {
                if (protect_begin != protect_end && protect_end != page) flush_rw();
                if (protect_begin == protect_end) protect_begin = page;
                protect_end = page + YUZU_PAGESIZE;
            }
            else
                flush_rw();
            opened = true;
        }
        flush_rw();
        // A fragmented or read-only guest mapping can still forbid a native store.
        // Such accesses must be interpreted rather than retried without progress.
        if (canonical)
        {
            return buffer->NceTrackedAccessAllowed(vaddr, false) &&
                   buffer->NceTrackedAccessAllowed(vaddr, true);
        }
        return opened && buffer->NceHostAccessAllowed(vaddr, true);
    }

    // Zero-copy fast path for GPU readbacks (e.g. block-linear texture swizzle): executes
    // fn(dst, size, user) in place without holding global nce_write_mutex across multi-MiB
    // swizzles, using active_gpu_readbacks to exclude only overlapping CPU write opens.
    bool TryRunInPlaceGpuReadback(uint64_t vaddr, uint8_t * dst, uint64_t size,
                                  void (*fn)(uint8_t *, uint64_t, void *), void * user)
    {
        if (size == 0)
        {
            return true;
        }
        if (!buffer->UsesNce())
        {
            fn(dst, size, user);
            return true;
        }
        if (vaddr + size < vaddr || !AddressSpaceContains(*current_page_table, vaddr, size))
        {
            return false;
        }
        const uintptr_t dst_begin = PhysPageOf(dst);
        const uintptr_t dst_byte_end = reinterpret_cast<uintptr_t>(dst) + size;
        const uintptr_t dst_end = Common::AlignUp(dst_byte_end, YUZU_PAGESIZE);
        const uint64_t page_begin = vaddr & ~YUZU_PAGEMASK;
        const uint64_t page_end = Common::AlignUp(vaddr + size, YUZU_PAGESIZE);

        std::unique_lock lk{nce_write_mutex};
        // Check physical-page maps so multi-VA aliases with pending CPU writes are caught too.
        if (has_nce_written.load(std::memory_order_relaxed))
        {
            const auto it = LowerBoundPhys(nce_written_by_phys, dst_begin);
            if (it != nce_written_by_phys.end() && it->first < dst_byte_end)
            {
                return false;
            }
        }
        if (has_nce_flushing.load(std::memory_order_relaxed))
        {
            const auto it = LowerBoundPhys(nce_flushing_by_phys, dst_begin);
            if (it != nce_flushing_by_phys.end() && it->first < dst_byte_end)
            {
                return false;
            }
        }
        // Verify every target page is currently write-protected (RasterizerCachedMemory & !W)
        // so live native CPU stores cannot race with the in-place swizzle.
        const auto * const atomic_table =
            static_cast<const std::atomic<uint64_t> *>(buffer->GetNceAtomicTable());
        const bool fast_atomic = atomic_table != nullptr && page_end <= (1ULL << 39);
        for (uint64_t page = page_begin; page < page_end; page += YUZU_PAGESIZE)
        {
            const size_t idx = page >> YUZU_PAGEBITS;
            if (current_page_table->pointers[idx].Type() !=
                Common::PageType::RasterizerCachedMemory)
            {
                return false;
            }
            const bool writable =
                fast_atomic
                    ? (atomic_table[idx].load(std::memory_order_acquire) & 2ULL) != 0
                    : buffer->NceTrackedAccessAllowed(page, true);
            if (writable)
            {
                return false;
            }
        }
        active_gpu_readbacks.emplace_back(dst_begin, dst_end);
        lk.unlock();

        fn(dst, size, user);

        lk.lock();
        RemoveActiveGpuReadbackLocked(dst_begin, dst_end);
        return true;
    }

    // A native store reaches guest memory before FlushNceWrites reports it to the GPU caches,
    // which only then cancel the downloads it overlaps. Until that report completes in
    // CompleteNceWriteFlush, a GPU readback must not overwrite the store, and its own bytes
    // must not look like CPU writes.
    bool WriteGpuReadback(uint64_t /*vaddr*/, uint8_t * dst, const uint8_t * src, uint64_t size,
                          void (*copy)(uint8_t *, const uint8_t *, uint64_t, void *), void * user)
    {
        if (!buffer->UsesNce()) return false;
        if (size == 0) return true;
        const uintptr_t base = reinterpret_cast<uintptr_t>(dst);
        const uintptr_t dst_begin = PhysPageOf(dst);
        const uintptr_t dst_byte_end = base + size;
        const uintptr_t dst_end = Common::AlignUp(dst_byte_end, YUZU_PAGESIZE);

        std::unique_lock lk{nce_write_mutex};
        const bool any_written = has_nce_written.load(std::memory_order_relaxed);
        const bool any_flushing = has_nce_flushing.load(std::memory_order_relaxed);
        auto it_w = any_written ? LowerBoundPhys(nce_written_by_phys, dst_begin)
                                : nce_written_by_phys.end();
        auto it_f = any_flushing ? LowerBoundPhys(nce_flushing_by_phys, dst_begin)
                                 : nce_flushing_by_phys.end();
        const bool hit_w = it_w != nce_written_by_phys.end() && it_w->first < dst_byte_end;
        const bool hit_f = it_f != nce_flushing_by_phys.end() && it_f->first < dst_byte_end;
        if (!hit_w && !hit_f)
        {
            // Fast path: no overlapping dirty pages (on any VA alias) -> run copy without
            // holding global nce_write_mutex across multi-MiB transfers.
            active_gpu_readbacks.emplace_back(dst_begin, dst_end);
            lk.unlock();

            copy(dst, src, size, user);

            lk.lock();
            RemoveActiveGpuReadbackLocked(dst_begin, dst_end);
            return true;
        }

        // Register the full physical range in active_gpu_readbacks so clean-gap copies can
        // release nce_write_mutex without allowing concurrent NCE write faults to open a
        // clean page inside [dst_begin, dst_end).
        active_gpu_readbacks.emplace_back(dst_begin, dst_end);
        SCOPE_EXIT {
            if (!lk.owns_lock())
            {
                lk.lock();
            }
            RemoveActiveGpuReadbackLocked(dst_begin, dst_end);
        };

        uintptr_t cursor = base;
        std::vector<uint8_t *> refs;
        std::vector<uint64_t> dirty_open_vaddrs;
        while (cursor < dst_byte_end)
        {
            while (it_w != nce_written_by_phys.end() && it_w->first + YUZU_PAGESIZE <= cursor)
                ++it_w;
            while (it_f != nce_flushing_by_phys.end() && it_f->first + YUZU_PAGESIZE <= cursor)
                ++it_f;

            const uintptr_t next_w = (it_w != nce_written_by_phys.end() && it_w->first < dst_byte_end)
                                         ? std::max(it_w->first, cursor)
                                         : dst_byte_end;
            const uintptr_t next_f = (it_f != nce_flushing_by_phys.end() && it_f->first < dst_byte_end)
                                         ? std::max(it_f->first, cursor)
                                         : dst_byte_end;
            const uintptr_t next = std::min(next_w, next_f);
            if (cursor < next)
            {
                const uint64_t gap_off = cursor - base;
                const uint64_t gap_size = next - cursor;
                if (gap_size >= YUZU_PAGESIZE)
                {
                    lk.unlock();
                    copy(dst + gap_off, src + gap_off, gap_size, user);
                    lk.lock();
                    it_w = has_nce_written.load(std::memory_order_relaxed)
                               ? LowerBoundPhys(nce_written_by_phys, next)
                               : nce_written_by_phys.end();
                    it_f = has_nce_flushing.load(std::memory_order_relaxed)
                               ? LowerBoundPhys(nce_flushing_by_phys, next)
                               : nce_flushing_by_phys.end();
                    cursor = next;
                    continue;
                }
                copy(dst + gap_off, src + gap_off, gap_size, user);
                cursor = next;
            }
            if (cursor == dst_byte_end) break;

            const uintptr_t phys_page = cursor & ~YUZU_PAGEMASK;
            const uintptr_t page_end = std::min<uintptr_t>(phys_page + YUZU_PAGESIZE, dst_byte_end);
            const uint64_t chunk_off = cursor - phys_page;
            const uint64_t chunk_size = page_end - cursor;

            refs.clear();
            dirty_open_vaddrs.clear();
            while (it_w != nce_written_by_phys.end() && it_w->first == phys_page)
            {
                const uint64_t va = it_w->second;
                if (buffer->NceTrackedAccessAllowed(va, true))
                {
                    buffer->ProtectAccess(va, YUZU_PAGESIZE, Common::MemoryPermission::Read);
                    dirty_open_vaddrs.push_back(va);
                }
                refs.push_back(nce_written.at(va).copy->data());
                ++it_w;
            }
            while (it_f != nce_flushing_by_phys.end() && it_f->first == phys_page)
            {
                refs.push_back(nce_flushing.at(it_f->second).copy->data());
                ++it_f;
            }
            uint8_t * const dst_chunk = dst + (cursor - base);
            uint8_t * const page_dst = dst_chunk - chunk_off;
            const uint8_t * const src_chunk = src + (cursor - base);
            if (refs.size() == 1)
            {
                Core::MergeNceReadbackWords(refs[0], page_dst, chunk_off, src_chunk, chunk_size);
            }
            else if (refs.size() > 1)
            {
                Core::MergeNceReadbackWordsMulti(refs.data(), refs.size(), page_dst, chunk_off,
                                                 src_chunk, chunk_size);
            }
            else
            {
                copy(dst_chunk, src_chunk, chunk_size, user);
            }
            for (const uint64_t va : dirty_open_vaddrs)
            {
                buffer->ProtectAccess(va, YUZU_PAGESIZE, Common::MemoryPermission::ReadWrite);
            }
            cursor = page_end;
        }
        return true;
    }

    void FlushNceWrites(bool rearm_native_reads = true, bool defer_release = false)
    {
        // Lock-free fast path when no pages have pending writes or open reads.
        if (!has_nce_written.load(std::memory_order_acquire) &&
            (!rearm_native_reads || !has_nce_open_read_pages.load(std::memory_order_acquire)))
        {
            return;
        }
        thread_local std::vector<std::pair<uint64_t, uint64_t>> written;
        written.clear();
        {
            std::scoped_lock lk{nce_write_mutex};
            // Pages unmapped since are not cached anymore.
            for (auto it = nce_written.begin(); it != nce_written.end();)
            {
                if (current_page_table->pointers[it->first >> YUZU_PAGEBITS].Type() !=
                    Common::PageType::RasterizerCachedMemory)
                {
                    ErasePhysEntry(nce_written_by_phys, it->second.phys_page, it->first);
                    ReleasePageCopy(std::move(it->second.copy));
                    it = nce_written.erase(it);
                }
                else
                    ++it;
            }
            // Collect all protection changes (open reads + written pages) into a single
            // batched SetAccessMask call to take NceDirectMap::mutex once, deduplicate shared
            // 16 KiB host pages, and coalesce adjacent mach_vm_protect syscalls.
            thread_local std::vector<Common::HostMemory::ProtectAccessRange> protect_batch;
            protect_batch.clear();
            // Only pages opened by a native read are rearmed; untouched image pages
            // retain their existing protection without a per-image walk.
            if (rearm_native_reads && !PreciseNceReadTracking())
            {
                CollectRearmNceReads(protect_batch);
                if (nce_open_read_pages.empty())
                {
                    has_nce_open_read_pages.store(false, std::memory_order_release);
                }
            }
            // Protect before comparing, so that later writes fault again.
            for (auto it = nce_written.begin(); it != nce_written.end();)
            {
                const uint64_t begin = it->first;
                uint64_t end = begin;
                while (it != nce_written.end() && it->first == end)
                {
                    end += YUZU_PAGESIZE;
                    ++it;
                }
                if (rearm_native_reads)
                    CollectProtectNceReadCached(begin, end - begin, protect_batch);
                else
                    protect_batch.push_back({begin, end - begin, Common::MemoryPermission::Read});
            }
            if (!protect_batch.empty())
            {
                buffer->ProtectAccessBatch(protect_batch);
            }
            // Report only the bytes the CPU changed in a single NEON-accelerated pass.
            // The rest of the page can hold GPU writes that are not downloaded yet,
            // invalidating it would upload stale guest memory.
            for (auto & [page, entry] : nce_written)
            {
                const size_t before = written.size();
                const uint8_t * const pointer = GetPointerFromRasterizerCachedMemory(page);
                if (pointer != nullptr)
                {
                    ForEachNceWrittenRange(pointer, entry.copy->data(), YUZU_PAGESIZE,
                                           [&](uint64_t offset, uint64_t size) {
                                               written.emplace_back(page + offset, size);
                                           });
                }
                if (defer_release && written.size() != before)
                {
                    // Keep the snapshot visible to concurrent GPUFencingThread readbacks
                    // until GatherGPUDirtyMemory finishes cancelling overlapping downloads.
                    // If already present in nce_flushing, preserve the earlier baseline snapshot.
                    auto [it, inserted] = nce_flushing.try_emplace(page);
                    if (inserted)
                    {
                        const uintptr_t phys_page = entry.phys_page;
                        it->second = std::move(entry);
                        InsertPhysEntry(nce_flushing_by_phys, phys_page, page);
                    }
                    else
                    {
                        ReleasePageCopy(std::move(entry.copy));
                    }
                }
                else
                {
                    ReleasePageCopy(std::move(entry.copy));
                }
            }
            nce_written.clear();
            nce_written_by_phys.clear();
            has_nce_written.store(false, std::memory_order_release);
            if (!nce_flushing.empty())
            {
                has_nce_flushing.store(true, std::memory_order_release);
            }
        }
        if (written.empty())
        {
            return;
        }
        const size_t host_thread = system.GetCurrentHostThreadID();
        struct FlushNceCollectContext
        {
            Impl * impl;
            size_t core;
        };
        const auto collect_exact = [](uint64_t address, uint64_t size, void * user_data) {
            auto & ctx = *static_cast<FlushNceCollectContext *>(user_data);
            ctx.impl->gpu_dirty_managers[ctx.core].CollectExact(address, size);
        };
        FlushNceCollectContext context{this, DirtyMemoryCore(host_thread)};
        // Report every contiguous run of CPU-written words without merging across unchanged
        // words: TextureCache::WriteMemory and BufferCache::IsRegionGpuModified are byte-granular,
        // so bridging across unchanged words can invalidate a GPU-modified image or buffer.
        for (const auto & [address, size] : written)
        {
            if (const auto * p = GetPointerImpl(address, []() {}, []() {}); p != nullptr)
            {
                system.GetVideo().HandleRasterizerWrite(
                    p, size, &LastWrittenPage(host_thread), collect_exact,
                    &context, /*wait_protected_downloads=*/!defer_release);
            }
        }
    }

    void CompleteNceWriteFlush()
    {
        if (!has_nce_flushing.load(std::memory_order_acquire))
        {
            return;
        }
        std::scoped_lock lk{nce_write_mutex};
        for (auto & [page, entry] : nce_flushing)
        {
            ReleasePageCopy(std::move(entry.copy));
        }
        nce_flushing.clear();
        nce_flushing_by_phys.clear();
        has_nce_flushing.store(false, std::memory_order_release);
    }
#endif

    // Returns true when a query result the read covers is not written yet. With kick, the
    // GPU work that writes it is submitted.
    bool AwaitPendingResult(uint64_t v_address, size_t size, bool kick)
    {
        const auto * p = GetPointerImpl(v_address, []() {}, []() {});
        if (p == nullptr) return false;
        RasterizerDownloadArea request{};
        request.pending_result = true;
        request.kick = kick;
        return system.GetVideo().HandleRasterizerDownload(p, size, request).deferred;
    }

    // Returns true when a shared page must stay inaccessible until an asynchronous copy
    // publishes it.
    bool HandleRasterizerDownload(uint64_t v_address, size_t size, [[maybe_unused]] bool shared_page = false,
                                  [[maybe_unused]] bool from_nce_fault = false)
    {
        const auto * p = GetPointerImpl(v_address, []() {}, []() {});
        if (p == nullptr)
        {
            return false;
        }
#if defined(__APPLE__)
        if (shared_page)
        {
            RasterizerDownloadArea request{};
            request.native_read = true;
            request.shared_page = true;
            return system.GetVideo().HandleRasterizerDownload(p, size, request).deferred;
        }
        if (DemandNceReadback())
        {
            // Do not reuse a whole-image range across GPU submissions. It carries no
            // generation and could otherwise suppress a required native readback.
            RasterizerDownloadArea request{};
            request.native_read = true;
            system.GetVideo().HandleRasterizerDownload(p, size, request);
            return false;
        }
        if (from_nce_fault)
        {
            // An NCE page fault only fires when a page was newly read-protected by the GPU
            // (for example, a second render target sharing the same 4 KiB page as an earlier
            // readback). Reusing rasterizer_read_areas[core] across submissions would suppress
            // OnCPURead and leave the new target un-downloaded and un-registered for preemptive
            // readback.
            RasterizerDownloadArea area{};
            (void)system.GetVideo().HandleRasterizerDownload(p, size, area);
            return false;
        }
#else
        if (ProtectOnlyReadCachedPages() && !IsRegionReadCached(v_address, size))
        {
            return false;
        }
#endif
        const size_t core = system.GetCurrentHostThreadID();
        if (core < Hardware::NUM_CPU_CORES) [[likely]]
        {
            RasterizerDownloadArea & area = rasterizer_read_areas[core];
            area = system.GetVideo().HandleRasterizerDownload(p, size, area);
        }
        else
        {
            // Auxiliary host threads have IDs outside the CPU-core range. Give each its
            // own cache, avoiding both out-of-bounds access and cross-thread contention.
            struct ThreadReadbackArea
            {
                uint64_t generation{};
                RasterizerDownloadArea area{};
            };
            static thread_local ThreadReadbackArea thread_readback{};
            if (thread_readback.generation != rasterizer_readback_generation)
            {
                thread_readback.area = {};
                thread_readback.generation = rasterizer_readback_generation;
            }
            thread_readback.area =
                system.GetVideo().HandleRasterizerDownload(p, size, thread_readback.area);
        }
        return false;
    }

    enum class WriteReport
    {
        Exact,
        Coarse,
    };

    // Exact even for small writes: a 64-byte block around one can hold GPU-written bytes, which
    // a widened report would replace with stale guest memory
    void HandleRasterizerWrite(uint64_t v_address, uint64_t size, WriteReport report = WriteReport::Exact)
    {
        const auto * p = GetPointerImpl(v_address, []() {}, []() {});
        if (p == nullptr)
        {
            return;
        }
        const size_t host_thread = system.GetCurrentHostThreadID();
        RasterizerWriteCollectContext context{this, DirtyMemoryCore(host_thread)};
        if (report == WriteReport::Coarse)
        {
            system.GetVideo().HandleRasterizerCoarseWrite(p, size, HandleRasterizerWriteCollectCoarse, &context);
            return;
        }
        system.GetVideo().HandleRasterizerWrite(p, size, &LastWrittenPage(host_thread),
                                                HandleRasterizerWriteCollectExact, &context);
    }

    struct GPUDirtyState
    {
        uint64_t last_address;
    };

    // Host threads that are not guest cores (the GPU thread, HLE services) collect their writes
    // with the last core, in dirty memory that takes its own lock
    static size_t DirtyMemoryCore(size_t host_thread)
    {
        return std::min<size_t>(host_thread, Hardware::NUM_CPU_CORES - 1);
    }

    // The page of the last write the calling thread reported. A guest core owns its slot, any
    // other host thread keeps its own: a write can wait for the GPU thread, which reports the CPU
    // writes it harvests, so no state shared with it may be locked meanwhile.
    uint64_t & LastWrittenPage(size_t host_thread)
    {
        if (host_thread < Hardware::NUM_CPU_CORES) [[likely]]
        {
            return rasterizer_write_areas[host_thread].last_address;
        }
        struct ThreadWriteArea
        {
            uint64_t generation{};
            GPUDirtyState state{};
        };
        static thread_local ThreadWriteArea thread_write{};
        if (thread_write.generation != rasterizer_readback_generation)
        {
            thread_write.state = {};
            thread_write.generation = rasterizer_readback_generation;
        }
        return thread_write.state.last_address;
    }

    void InvalidateGPUMemory(uint8_t * p, size_t size)
    {
        system.GetVideo().InvalidateMemory(p, size);
    }

    uint64_t InvalidateNceGPUMemory(uint8_t * p, size_t size, size_t max_coalesce_size)
    {
        return system.GetVideo().InvalidateNceMemory(p, size, max_coalesce_size);
    }

    Core::System & system;
    const uint64_t rasterizer_readback_generation;
    Common::PageTable * current_page_table = nullptr;
    std::array<RasterizerDownloadArea, Hardware::NUM_CPU_CORES> rasterizer_read_areas{};
    std::array<GPUDirtyState, Hardware::NUM_CPU_CORES> rasterizer_write_areas{};
    std::span<Core::GPUDirtyMemoryManager> gpu_dirty_managers;

#if !defined(__APPLE__)
    Common::SpinThenBlockMutex read_cached_mutex;
    GpuPageWatchCounts page_watches;
    std::vector<uint64_t> newly_watched_pages;
    // Fastmem ranges the guest mapped without write access, as [begin, end) -> permission, so a
    // released page gets the guest permission back. Few ranges: code and read-only data.
    std::mutex guest_permission_mutex;
    std::map<uint64_t, std::pair<uint64_t, Common::MemoryPermission>> non_writable_ranges;
    std::atomic<bool> has_non_writable_ranges{false};
    std::unique_ptr<uint64_t[], FreeBits> read_cached_storage;
    std::atomic<uint64_t *> read_cached_bits{};
    uint64_t read_cached_page_count{};
    std::mutex harvest_mutex;
    std::vector<uint64_t> harvested_pages;
    std::vector<uint64_t> written_pages;
    std::vector<uint64_t> harvesting_pages;
    std::atomic<bool> has_written_pages{false};
#endif

#if defined(__APPLE__)
    // Native code execution on 16 KiB pages: a write to a host page holding guest pages the GPU
    // caches makes them writable instead of invalidating the GPU cache, which would make it
    // reload them even when the write went to another guest page. Their contents are compared
    // with a copy at the next GPU synchronization, when the writes of the JIT are reported too.
    static constexpr uint64_t NceHostPageSize = 0x4000;
    static constexpr size_t MaxPooledPageCopies = 256;
    using PageCopy = std::array<uint8_t, YUZU_PAGESIZE>;
    struct NceWrittenEntry
    {
        std::unique_ptr<PageCopy> copy;
        uintptr_t phys_page{};
    };
    static uintptr_t PhysPageOf(const uint8_t * ptr) noexcept
    {
        return reinterpret_cast<uintptr_t>(ptr) & ~YUZU_PAGEMASK;
    }
    using PhysVAddrList = std::vector<std::pair<uintptr_t, uint64_t>>;
    static PhysVAddrList::iterator LowerBoundPhys(PhysVAddrList & list, uintptr_t phys_page) noexcept
    {
        return std::lower_bound(
            list.begin(), list.end(), phys_page,
            [](const std::pair<uintptr_t, uint64_t> & a, uintptr_t b) { return a.first < b; });
    }
    static void InsertPhysEntry(PhysVAddrList & list, uintptr_t phys_page, uint64_t page)
    {
        const std::pair<uintptr_t, uint64_t> entry{phys_page, page};
        const auto pos = std::lower_bound(list.begin(), list.end(), entry);
        list.insert(pos, entry);
    }
    static void ErasePhysEntry(PhysVAddrList & list, uintptr_t phys_page, uint64_t page)
    {
        const std::pair<uintptr_t, uint64_t> entry{phys_page, page};
        const auto it = std::lower_bound(list.begin(), list.end(), entry);
        if (it != list.end() && *it == entry)
        {
            list.erase(it);
        }
    }
    bool ActiveReadbackOverlapsVAddrLocked(uint64_t vaddr_begin, uint64_t vaddr_end) const
    {
        if (active_gpu_readbacks.empty()) [[likely]]
        {
            return false;
        }
        for (uint64_t page = vaddr_begin; page < vaddr_end; page += YUZU_PAGESIZE)
        {
            const uint8_t * const ptr = GetPointerImpl(page, []() {}, []() {});
            if (ptr == nullptr) continue;
            const uintptr_t phys = PhysPageOf(ptr);
            const uintptr_t phys_end = phys + YUZU_PAGESIZE;
            for (const auto & [rb_begin, rb_end] : active_gpu_readbacks)
            {
                if (rb_begin < phys_end && phys < rb_end)
                {
                    return true;
                }
            }
        }
        return false;
    }
    void WaitForActiveGpuReadbacksForVAddrLocked(std::unique_lock<std::mutex> & lk,
                                                 uint64_t vaddr_begin, uint64_t vaddr_end)
    {
        if (active_gpu_readbacks.empty()) [[likely]]
        {
            return;
        }
        if (!ActiveReadbackOverlapsVAddrLocked(vaddr_begin, vaddr_end)) [[likely]]
        {
            return;
        }
        ++active_readback_waiters;
        active_readback_cv.wait(lk, [&] {
            return !ActiveReadbackOverlapsVAddrLocked(vaddr_begin, vaddr_end);
        });
        --active_readback_waiters;
    }
    void RemoveActiveGpuReadbackLocked(uintptr_t phys_begin, uintptr_t phys_end)
    {
        for (auto it = active_gpu_readbacks.begin(); it != active_gpu_readbacks.end(); ++it)
        {
            if (it->first == phys_begin && it->second == phys_end)
            {
                active_gpu_readbacks.erase(it);
                break;
            }
        }
        if (active_readback_waiters > 0)
        {
            active_readback_cv.notify_all();
        }
    }
    std::unique_ptr<PageCopy> AcquirePageCopy()
    {
        if (!nce_page_pool.empty())
        {
            auto copy = std::move(nce_page_pool.back());
            nce_page_pool.pop_back();
            return copy;
        }
        return Common::make_unique_for_overwrite<PageCopy>();
    }
    void ReleasePageCopy(std::unique_ptr<PageCopy> copy)
    {
        if (copy && nce_page_pool.size() < MaxPooledPageCopies)
        {
            nce_page_pool.push_back(std::move(copy));
        }
    }
    std::mutex nce_write_mutex;
    std::condition_variable active_readback_cv;
    uint32_t active_readback_waiters{};
    std::vector<std::pair<uintptr_t, uintptr_t>> active_gpu_readbacks;
    std::atomic<bool> has_nce_written{false};
    std::atomic<bool> has_nce_flushing{false};
    std::atomic<bool> has_nce_open_read_pages{false};
    std::vector<std::unique_ptr<PageCopy>> nce_page_pool;
    std::map<uint64_t, NceWrittenEntry> nce_written;
    std::map<uint64_t, NceWrittenEntry> nce_flushing;
    PhysVAddrList nce_written_by_phys;
    PhysVAddrList nce_flushing_by_phys;
    struct NceReadCachedEntry
    {
        uint32_t count{};
        uint32_t generation{};
        bool direct_read{};
        uint64_t neighbor_defer_until_ns{};
    };
    std::map<uint64_t, NceReadCachedEntry> nce_read_cached;
    std::set<uint64_t> nce_open_read_pages;
    std::set<uint64_t> nce_ever_direct_read_pages;
#endif

    bool protect_only_read_cached_pages = false;
    std::optional<Common::HeapTracker> heap_tracker;
#ifdef __linux__
    Common::HeapTracker * buffer{};
#else
    Common::HostMemory * buffer{};
#endif
};

Memory::Memory(Core::System & system_) :
    system{system_}
{
    Reset();
}

Memory::~Memory() = default;

void Memory::Reset()
{
    impl = std::make_unique<Impl>(system);
}

void Memory::SetCurrentPageTable(Kernel::KProcess & process)
{
    static const bool logged = [] {
        namespace J = Common::GuestWriteJournal;
        LOG_INFO(HW_Memory, "[diag] guest write journal: {}, drop stale GPU writes: {}, free memory release: {}",
                 J::Enabled() ? "on" : "off", J::SkipStaleWrites() ? "on" : "off",
                 J::EnvFlag("NXEMU_FREE_RELEASE", true) ? "on" : "off");
        return true;
    }();
    (void)logged;
    impl->SetCurrentPageTable(process);
}

void Memory::MapMemoryRegion(Common::PageTable & page_table, Common::ProcessAddress base, uint64_t size, Common::PhysicalAddress target, Common::MemoryPermission perms, bool separate_heap)
{
    Common::GuestWriteJournal::RecordEvent(Common::GuestWriteJournal::Source::MapRegion, base.GetValue(), target.GetValue(), size,
                    static_cast<uint64_t>(perms), separate_heap ? 1 : 0);
    impl->MapMemoryRegion(page_table, base, size, target, perms, separate_heap);
}

void Memory::UnmapRegion(Common::PageTable & page_table, Common::ProcessAddress base, uint64_t size, bool separate_heap)
{
    Common::GuestWriteJournal::RecordEvent(Common::GuestWriteJournal::Source::UnmapRegion, base.GetValue(), 0, size, 0, separate_heap ? 1 : 0);
    impl->UnmapRegion(page_table, base, size, separate_heap);
}

void Memory::ProtectRegion(Common::PageTable & page_table, Common::ProcessAddress vaddr, uint64_t size, Common::MemoryPermission perms)
{
    Common::GuestWriteJournal::RecordEvent(Common::GuestWriteJournal::Source::ProtectRegion, vaddr.GetValue(), 0, size, static_cast<uint64_t>(perms));
    impl->ProtectRegion(page_table, vaddr.GetValue(), size, perms);
}

bool Memory::IsValidVirtualAddress(const Common::ProcessAddress vaddr) const
{
    const auto & page_table = *impl->current_page_table;
    const size_t page = vaddr >> YUZU_PAGEBITS;
    if (page >= page_table.pointers.size())
    {
        return false;
    }
    const auto [pointer, type] = page_table.pointers[page].PointerType();
    return pointer != 0 || type == Common::PageType::RasterizerCachedMemory ||
           type == Common::PageType::DebugMemory;
}

bool Memory::IsValidVirtualAddressRange(uint64_t base, uint64_t size) const
{
    if (size == 0)
    {
        return true;
    }
    if (size - 1 > std::numeric_limits<uint64_t>::max() - base)
    {
        return false;
    }

    const Common::ProcessAddress last_page = Common::AlignDown(base + size - 1, YUZU_PAGESIZE);
    Common::ProcessAddress page = Common::AlignDown(base, YUZU_PAGESIZE);

    for (;; page += YUZU_PAGESIZE)
    {
        if (!IsValidVirtualAddress(page))
        {
            return false;
        }
        if (page == last_page)
        {
            return true;
        }
    }
}

void Memory::WatchCheatCodeMappings(uint64_t base, uint64_t size)
{
    impl->cheat_code_begin_page = base >> YUZU_PAGEBITS;
    impl->cheat_code_end_page = size == 0 ? 0 : ((base + size - 1) >> YUZU_PAGEBITS) + 1;
    ++impl->cheat_code_mapping_generation;
}

uint64_t Memory::GetCheatCodeMappingGeneration() const
{
    return impl->cheat_code_mapping_generation;
}

uint8_t * Memory::TryGetPlainContiguousSpan(uint64_t base, uint64_t size)
{
    if (size == 0 || size - 1 > std::numeric_limits<uint64_t>::max() - base)
    {
        return nullptr;
    }
    const auto & page_table = *impl->current_page_table;
    const size_t first_page = base >> YUZU_PAGEBITS;
    const size_t last_page = (base + size - 1) >> YUZU_PAGEBITS;
    if (last_page >= page_table.pointers.size() || last_page >= page_table.blocks.size())
    {
        return nullptr;
    }
    if (page_table.blocks[first_page] != page_table.blocks[last_page])
    {
        return nullptr;
    }
    const auto [first_ptr, first_type] = page_table.pointers[first_page].PointerType();
    if (first_type != Common::PageType::Memory || first_ptr == 0)
    {
        return nullptr;
    }
    for (size_t page = first_page + 1; page <= last_page; ++page)
    {
        const auto [ptr, type] = page_table.pointers[page].PointerType();
        if (type != Common::PageType::Memory || ptr != first_ptr)
        {
            return nullptr;
        }
    }
    return reinterpret_cast<uint8_t *>(first_ptr + base);
}

uint8_t * Memory::GetPointer(Common::ProcessAddress vaddr)
{
    return impl->GetPointer(vaddr);
}

uint8_t * Memory::GetPointerSilent(uint64_t vaddr)
{
    return impl->GetPointerSilent(vaddr);
}

const uint8_t * Memory::GetPointer(Common::ProcessAddress vaddr) const
{
    return impl->GetPointer(vaddr);
}

uint8_t Memory::Read8(uint64_t addr)
{
    return impl->Read8(addr);
}

uint16_t Memory::Read16(uint64_t addr)
{
    return impl->Read16(addr);
}

uint32_t Memory::Read32(uint64_t addr)
{
    return impl->Read32(addr);
}

uint64_t Memory::Read64(uint64_t addr)
{
    return impl->Read64(addr);
}

void Memory::Write8(uint64_t addr, uint8_t data)
{
    impl->Write8(addr, data);
}

void Memory::Write16(uint64_t addr, uint16_t data)
{
    impl->Write16(addr, data);
}

void Memory::Write32(uint64_t addr, uint32_t data)
{
    impl->Write32(addr, data);
}

void Memory::Write64(uint64_t addr, uint64_t data)
{
    impl->Write64(addr, data);
}

bool Memory::WriteExclusive8(uint64_t addr, uint8_t data, uint8_t expected)
{
    return impl->WriteExclusive8(addr, data, expected);
}

bool Memory::WriteExclusive16(uint64_t addr, uint16_t data, uint16_t expected)
{
    return impl->WriteExclusive16(addr, data, expected);
}

bool Memory::WriteExclusive32(uint64_t addr, uint32_t data, uint32_t expected)
{
    return impl->WriteExclusive32(addr, data, expected);
}

bool Memory::WriteExclusive64(uint64_t addr, uint64_t data, uint64_t expected)
{
    return impl->WriteExclusive64(addr, data, expected);
}

bool Memory::WriteExclusive128(uint64_t addr, uint64_t dataHi, uint64_t dataLow, uint64_t expectedHi, uint64_t expectedLow)
{
    return impl->WriteExclusive128(addr, std::array<uint64_t, 2>{dataLow, dataHi}, std::array<uint64_t, 2>{expectedLow, expectedHi});
}

std::string Memory::ReadCString(Common::ProcessAddress vaddr, std::size_t max_length)
{
    return impl->ReadCString(vaddr, max_length);
}

bool Memory::ReadBlock(uint64_t src_addr, void * dest_buffer, uint64_t size)
{
    return impl->ReadBlock(src_addr, dest_buffer, size);
}

bool Memory::ReadBlockUnsafe(const Common::ProcessAddress src_addr, void * dest_buffer, uint64_t size)
{
    return impl->ReadBlockUnsafe(src_addr, dest_buffer, size);
}

bool Memory::ReadBlockUnsafe(uint64_t src_addr, void * dest_buffer, uint64_t size)
{
    return impl->ReadBlockUnsafe(src_addr, dest_buffer, size);
}

const uint8_t * Memory::GetSpan(uint64_t src_addr, uint64_t size) const
{
    return impl->GetSpan(src_addr, size);
}

uint8_t * Memory::GetSpan(uint64_t src_addr, uint64_t size)
{
    return impl->GetSpan(src_addr, size);
}

bool Memory::WriteBlock(const Common::ProcessAddress dest_addr, const void * src_buffer, const std::size_t size)
{
    return impl->WriteBlock(dest_addr, src_buffer, size);
}

bool Memory::WriteBlock(uint64_t dest_addr, const void * src_buffer, uint64_t size)
{
    return WriteBlock(Common::ProcessAddress{dest_addr}, src_buffer, (std::size_t)size);
}

bool Memory::WriteBlockUnsafe(const Common::ProcessAddress dest_addr, const void * src_buffer, uint64_t size)
{
    return impl->WriteBlockUnsafe(dest_addr, src_buffer, size);
}

bool Memory::WriteBlockUnsafe(uint64_t dest_addr, const void * src_buffer, uint64_t size)
{
    return impl->WriteBlockUnsafe(dest_addr, src_buffer, size);
}

bool Memory::CopyBlock(Common::ProcessAddress dest_addr, Common::ProcessAddress src_addr,
                       const std::size_t size)
{
    return impl->CopyBlock(dest_addr, src_addr, size);
}

bool Memory::ZeroBlock(Common::ProcessAddress dest_addr, const std::size_t size)
{
    return impl->ZeroBlock(dest_addr, size);
}

void Memory::SetGPUDirtyManagers(std::span<Core::GPUDirtyMemoryManager> managers)
{
    impl->gpu_dirty_managers = managers;
}

Result Memory::InvalidateDataCache(Common::ProcessAddress dest_addr, const std::size_t size)
{
    return impl->InvalidateDataCache(dest_addr, size);
}

Result Memory::StoreDataCache(Common::ProcessAddress dest_addr, const std::size_t size)
{
    return impl->StoreDataCache(dest_addr, size);
}

Result Memory::FlushDataCache(Common::ProcessAddress dest_addr, const std::size_t size)
{
    return impl->FlushDataCache(dest_addr, size);
}

void Memory::UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta)
{
#if defined(__APPLE__)
    switch (watch)
    {
    case GuestPageWatch::Cached:
        impl->RasterizerMarkRegionCached(vaddr, size, delta > 0);
        break;
    case GuestPageWatch::ReadCached:
        impl->RasterizerMarkRegionReadCached(vaddr, size, delta);
        break;
    case GuestPageWatch::WriteProtected:
        break;
    }
#else
    impl->UpdateGuestPageWatch(vaddr, size, watch, delta);
#endif
}

std::string Memory::DiagFastmemView(uint64_t vaddr)
{
    const uint64_t page = vaddr & ~uint64_t{YUZU_PAGEMASK};
    uint8_t * const arena = impl->current_page_table ? impl->current_page_table->fastmem_arena : nullptr;
    const uint8_t * const table = GetPointerSilent(page);
    if (arena == nullptr)
    {
        return fmt::format("page {:#x}: no fastmem arena, page table {:#x}", page, reinterpret_cast<uint64_t>(table));
    }
    uint8_t * const view = arena + page;
    if (!impl->system.DeviceMemory().buffer.IsInVirtualRange(view))
    {
        return fmt::format("page {:#x}: outside the fastmem arena, page table {:#x}", page, reinterpret_cast<uint64_t>(table));
    }
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(view, &info, sizeof(info)) == 0)
    {
        return fmt::format("page {:#x}: VirtualQuery failed", page);
    }
    const DWORD readable_mask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    const bool readable = info.State == MEM_COMMIT && (info.Protect & readable_mask) != 0 && (info.Protect & PAGE_GUARD) == 0;
    const std::string state = fmt::format("arena {:#x} state={:#x} protect={:#x} type={:#x}", reinterpret_cast<uint64_t>(view), info.State,
                                          info.Protect, info.Type);
    if (table == nullptr)
    {
        return fmt::format("page {:#x}: unmapped in the page table, {} ({})", page, state,
                           readable ? "ARENA STILL READABLE" : "arena not readable");
    }
    if (!readable)
    {
        return fmt::format("page {:#x}: page table {:#x}, {} (arena not readable: protected or unmapped)", page,
                           reinterpret_cast<uint64_t>(table), state);
    }
    size_t differing = 0;
    size_t first = 0;
    for (size_t i = 0; i < YUZU_PAGESIZE; ++i)
    {
        if (view[i] != table[i])
        {
            first = differing == 0 ? i : first;
            ++differing;
        }
    }
    if (differing == 0)
    {
        return fmt::format("page {:#x}: page table {:#x}, {}, same contents", page, reinterpret_cast<uint64_t>(table), state);
    }
    return fmt::format("page {:#x}: page table {:#x}, {}, CONTENTS DIFFER in {} bytes, first at +{:#x} (arena {:02X}, table {:02X})",
                       page, reinterpret_cast<uint64_t>(table), state, differing, first, view[first], table[first]);
#else
    return fmt::format("page {:#x}: page table {:#x}, arena {:#x} (contents only compared on Windows)", page,
                       reinterpret_cast<uint64_t>(table), reinterpret_cast<uint64_t>(view));
#endif
}

bool Memory::ProtectsReadCachedRegions()
{
    if (!osSettings.background_gpu_readbacks.load(std::memory_order_relaxed))
    {
        return false;
    }
#if defined(__APPLE__)
    return impl->buffer->UsesNce() && osSettings.use_reactive_flushing;
#elif defined(_M_X64) || defined(__x86_64__)
    return impl->ProtectOnlyReadCachedPages() && impl->current_page_table &&
           impl->current_page_table->fastmem_arena;
#else
    return false;
#endif
}

const uint64_t * Memory::GpuHeldPages(bool write, uint64_t & page_count) const
{
#if defined(__APPLE__)
    // No read-cached page map on Apple: nothing is held.
    (void)write;
    page_count = 0;
    return nullptr;
#else
    const uint64_t * const bits = impl->read_cached_bits.load(std::memory_order_acquire);
    page_count = bits != nullptr ? impl->read_cached_page_count : 0;
    return bits != nullptr && write ? bits + (page_count + 63) / 64 : bits;
#endif
}

bool Memory::ProtectsQueryResults()
{
#if defined(__APPLE__)
    // Not tied to background readbacks: that setting only lets fences skip download waits.
    // Protected results are exact and cheap, and unprotected ones can be read stale.
    return impl->buffer->UsesNce() && osSettings.use_reactive_flushing;
#elif defined(_M_X64) || defined(__x86_64__)
    // Not tied to background readbacks: that setting only lets fences skip download waits.
    // Protected results are exact and cheap, and unprotected ones can be read stale.
    // Matches where a ReadCached watch denies access
    return impl->ProtectOnlyReadCachedPages() && impl->current_page_table &&
           impl->current_page_table->fastmem_arena;
#else
    // An NCE fault invalidates the page without waiting for the result
    return false;
#endif
}

void Memory::MarkRegionDebug(Common::ProcessAddress vaddr, uint64_t size, bool debug)
{
    impl->MarkRegionDebug(vaddr.GetValue(), size, debug);
}

bool Memory::InvalidateNCE(uint64_t vaddr, uint64_t size)
{
    return InvalidateNCE(Common::ProcessAddress(vaddr), static_cast<size_t>(size));
}

bool Memory::InvalidateNCE(Common::ProcessAddress vaddr, size_t size)
{
    [[maybe_unused]] bool mapped = true;
    [[maybe_unused]] bool rasterizer = false;

    uint8_t * const ptr = impl->GetPointerImpl(
        vaddr.GetValue(),
        [&] {
            LOG_ERROR(HW_Memory, "Unmapped InvalidateNCE for {} bytes @ {:#x}", size,
                      vaddr.GetValue());
            mapped = false;
        },
        [&] { rasterizer = true; });
    if (rasterizer)
    {
#if defined(__linux__)
        // On Linux/Android NCE, sequential CPU writes to dynamic GPU-cached buffers fault
        // page-by-page via SIGSEGV. Escalate the unprotect window (16 KiB -> 64 KiB) across
        // contiguous RasterizerCachedMemory pages to cut SIGSEGV/mprotect churn. Only the buffer
        // cache drops these pages: other caches keep them protected.
        constinit thread_local Core::NceWriteStreams<> nce_streams{};
        const uint64_t page_addr = vaddr.GetValue();
        const auto fault = nce_streams.Begin(page_addr);
        // A write stream keeps the path below, which drops only the buffer cache's copy of the
        // pages it guesses are written next
        const Impl::WriteFault opened = size == YUZU_PAGESIZE && fault.window_pages == 1
                                            ? impl->OpenWrittenPage(page_addr)
                                            : Impl::WriteFault::CallVideo;
        if (opened == Impl::WriteFault::AlreadyOpen)
        {
            impl->buffer->DeferredMapSeparateHeap(page_addr);
        }
        uint64_t invalidated = size;
        if (opened == Impl::WriteFault::CallVideo)
        {
            // A read-cached page faults on reads too: that says nothing about the next writes
            const bool write_fault_only = !impl->IsReadCachedPage(page_addr >> YUZU_PAGEBITS);
            const uint64_t window_pages =
                size == YUZU_PAGESIZE && write_fault_only ? fault.window_pages : 1;
            size_t max_coalesce = size;
            for (uint64_t p = 1; p < window_pages; ++p) {
                const uint64_t next_vaddr = page_addr + p * YUZU_PAGESIZE;
                if (!AddressSpaceContains(*impl->current_page_table, next_vaddr, YUZU_PAGESIZE)) {
                    break;
                }
                const uint64_t next_idx = next_vaddr >> YUZU_PAGEBITS;
                if (impl->current_page_table->pointers[next_idx].Type() != Common::PageType::RasterizerCachedMemory ||
                    impl->IsReadCachedPage(next_idx)) {
                    break;
                }
                bool next_mapped = true;
                uint8_t* const next_ptr = impl->GetPointerImpl(next_vaddr, [&] { next_mapped = false; }, [] {});
                if (!next_mapped || next_ptr != ptr + p * YUZU_PAGESIZE) {
                    break;
                }
                max_coalesce += YUZU_PAGESIZE;
            }
            invalidated = impl->InvalidateNceGPUMemory(ptr, size, max_coalesce);
        }
        // A page another cache holds stays protected among the invalidated ones, and pages
        // already writable after them do not fault: expect the next fault at the first page
        // still protected, so neither case restarts the stream
        const uint64_t scan_end =
            page_addr + invalidated + Core::NceWriteStreams<>::MaxWritablePages * YUZU_PAGESIZE;
        const uint64_t next_page =
            Core::NextProtectedPage(page_addr + size, scan_end, YUZU_PAGESIZE, [&](uint64_t page) {
                return !AddressSpaceContains(*impl->current_page_table, page, YUZU_PAGESIZE) ||
                       impl->current_page_table->pointers[page >> YUZU_PAGEBITS].Type() ==
                           Common::PageType::RasterizerCachedMemory;
            });
        nce_streams.End(fault, next_page);
#else
        impl->InvalidateGPUMemory(ptr, size);
#endif
    }

#ifdef __linux__
    if (!rasterizer && mapped)
    {
        impl->buffer->DeferredMapSeparateHeap(vaddr.GetValue());
    }
#endif

#if defined(__APPLE__)
    // Retrying only helps when the GPU cache denied the access AND the 16 KiB host page
    // is actually openable for writes; unopenable host pages (RX neighbor / non-contiguous)
    // must fall through to single-instruction emulation instead of spinning forever.
    return rasterizer && impl->buffer->NceHostAccessAllowed(vaddr.GetValue(), true);
#else
    return mapped && ptr != nullptr;
#endif
}

void Memory::RasterizerSetNativeReadAccess(uint64_t vaddr, uint64_t size, bool readable)
{
#if defined(__APPLE__)
    impl->SetNativeReadAccess(vaddr, size, readable);
#endif
}

bool Memory::NceTrackReads(uint64_t vaddr)
{
#if defined(__APPLE__)
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    const bool ready = impl->buffer->NceTrackedAccessAllowed(vaddr, false);
    // A native load can fault because a different 4 KiB page denies access to
    // their shared 16 KiB host page. Synchronize those neighbours too, as stores do:
    // otherwise every later load of this page is interpreted. Return false if the
    // load must still be interpreted through its backing.
    if (!ready || !impl->buffer->NceHostAccessAllowed(vaddr, false)) impl->DownloadNceHostPage(vaddr);
    bool host_ready = impl->buffer->NceHostAccessAllowed(vaddr, false);
    // Fast readback publishes GPU signals before the results of earlier queries are written,
    // and an emulated load reads guest memory directly. Wait for a result the load reads.
    if (!host_ready)
    {
        const auto started = std::chrono::steady_clock::now();
        if (impl->AwaitPendingResult(vaddr, sizeof(uint64_t), true))
        {
            while (std::chrono::steady_clock::now() - started < std::chrono::milliseconds(100))
            {
                std::this_thread::yield();
                if (!impl->AwaitPendingResult(vaddr, sizeof(uint64_t), false))
                {
                    break;
                }
            }
            impl->DownloadNceHostPage(vaddr);
        }
        host_ready = impl->buffer->NceHostAccessAllowed(vaddr, false);
    }
    if (profile)
    {
        using Clock = std::chrono::steady_clock;
        static thread_local uint64_t reads{}, ready_reads{}, emulated{};
        static thread_local auto reported = Clock::now();
        ++reads;
        ready_reads += ready;
        emulated += !host_ready;
        const auto now = Clock::now();
        if (now - reported >= std::chrono::seconds(5))
        {
            std::fprintf(stderr, "[NCE-PAGE-FAULT] interval=%.3f reads=%llu target_ready=%llu host_blocked=%llu\n",
                         std::chrono::duration<double>(now - reported).count(),
                         (unsigned long long)reads, (unsigned long long)ready_reads,
                         (unsigned long long)emulated);
            reads = ready_reads = emulated = 0;
            reported = now;
        }
    }
    return host_ready;
#elif defined(__linux__)
    const uint64_t page = vaddr >> YUZU_PAGEBITS;
    if (!impl->ProtectOnlyReadCachedPages() || !impl->IsReadCachedPage(page))
    {
        return false;
    }
    const uint8_t * const pointer = impl->GetPointerImpl(vaddr & ~YUZU_PAGEMASK, []() {}, []() {});
    if (pointer == nullptr)
    {
        return false;
    }
    // A new area each time: the ones kept per core do not tell when the GPU writes them again
    RasterizerDownloadArea request{};
    request.release = true;
    (void)impl->system.GetVideo().HandleRasterizerDownload(pointer, YUZU_PAGESIZE, request);
    // Something that is never downloaded can still hold the page
    if (impl->IsReadCachedPage(page))
    {
        return false;
    }
    impl->buffer->DeferredMapSeparateHeap(vaddr);
    return true;
#else
    return false;
#endif
}

bool Memory::NceTrackWrites(uint64_t vaddr)
{
#if defined(__APPLE__)
    return impl->NceTrackWrites(vaddr);
#else
    return false;
#endif
}

bool Memory::NcePrepareCanonicalWrite(uint64_t vaddr)
{
#if defined(__APPLE__)
    return impl->NceTrackWrites(vaddr, true);
#else
    return false;
#endif
}

bool Memory::WriteGpuReadback(uint64_t vaddr, uint8_t * dst, const uint8_t * src, uint64_t size,
                              void (*copy)(uint8_t *, const uint8_t *, uint64_t, void *), void * user)
{
#if defined(__APPLE__)
    return impl->WriteGpuReadback(vaddr, dst, src, size, copy, user);
#else
    return false;
#endif
}

void Memory::HarvestCpuWrites()
{
#if !defined(__APPLE__)
    impl->HarvestCpuWrites();
#endif
}

bool Memory::TryRunInPlaceGpuReadback(uint64_t vaddr, uint8_t * dst, uint64_t size,
                                      void (*fn)(uint8_t *, uint64_t, void *), void * user)
{
#if defined(__APPLE__)
    return impl->TryRunInPlaceGpuReadback(vaddr, dst, size, fn, user);
#else
    fn(dst, size, user);
    return true;
#endif
}

void Memory::FlushNceWrites(bool rearm_native_reads, bool defer_release)
{
#if defined(__APPLE__)
    impl->FlushNceWrites(rearm_native_reads, defer_release);
#endif
}

void Memory::CompleteNceWriteFlush()
{
#if defined(__APPLE__)
    impl->CompleteNceWriteFlush();
#endif
}

bool Memory::NceAccessAllowed(uint64_t vaddr, bool write)
{
    return system.DeviceMemory().buffer.NceAccessAllowed(vaddr, write);
}

bool Memory::InvalidateSeparateHeap(void * fault_address)
{
#ifdef __linux__
    return impl->buffer->DeferredMapSeparateHeap(static_cast<uint8_t *>(fault_address));
#else
    return false;
#endif
}

} // namespace Core::Memory
