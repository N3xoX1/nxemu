// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <optional>
#include <span>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/multi_level_page_table.h"
#include "yuzu_video_core/range_map.h"
#include "common/scratch_buffer.h"
#include "common/state_archive.h"
#include "common/virtual_buffer.h"
#include "yuzu_video_core/cache_types.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/pte_kind.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace VideoCommon {
class InvalidationAccumulator;
}

namespace Tegra {

namespace Host1x
{
class Host1x;
}

struct MappingChange;
enum class MappingEffect;

class MemoryManager final {
public:
    explicit MemoryManager(Tegra::Host1x::Host1x & host1x, uint64_t address_space_bits_ = 40,
                           GPUVAddr split_address = 1ULL << 34, uint64_t big_page_bits_ = 16,
                           uint64_t page_bits_ = 12);
    explicit MemoryManager(MaxwellDeviceMemoryManager& memory_,
                           uint64_t address_space_bits_ = 40, GPUVAddr split_address = 1ULL << 34,
                           uint64_t big_page_bits_ = 16, uint64_t page_bits_ = 12);
    ~MemoryManager();

    size_t GetID() const {
        return unique_identifier;
    }

    /// Binds a renderer to the memory manager.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr) const;

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr, std::size_t size) const;

    template <typename T>
    [[nodiscard]] T Read(GPUVAddr addr) const;

    template <typename T>
    void Write(GPUVAddr addr, T data);

    [[nodiscard]] uint8_t* GetPointer(GPUVAddr addr);
    [[nodiscard]] const uint8_t* GetPointer(GPUVAddr addr) const;

    template <typename T>
    [[nodiscard]] T* GetPointer(GPUVAddr addr) {
        const std::optional<DAddr> address{GpuToCpuAddress(addr)};
        if (!address) {
            return {};
        }
        return memory.GetPointer<T>(*address);
    }

    template <typename T>
    [[nodiscard]] const T* GetPointer(GPUVAddr addr) const {
        return GetPointer<T*>(addr);
    }

    /**
     * ReadBlock and WriteBlock are full read and write operations over virtual
     * GPU Memory. It's important to use these when GPU memory may not be continuous
     * in the Host Memory counterpart. Note: This functions cause Host GPU Memory
     * Flushes and Invalidations, respectively to each operation.
     */
    void ReadBlock(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size,
                   VideoCommon::CacheType which = VideoCommon::CacheType::All) const;
    void WriteBlock(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size,
                    VideoCommon::CacheType which = VideoCommon::CacheType::All);
    void CopyBlock(GPUVAddr gpu_dest_addr, GPUVAddr gpu_src_addr, std::size_t size,
                   VideoCommon::CacheType which = VideoCommon::CacheType::All);

    /**
     * ReadBlockUnsafe and WriteBlockUnsafe are special versions of ReadBlock and
     * WriteBlock respectively. In this versions, no flushing or invalidation is actually
     * done and their performance is similar to a memcpy. This functions can be used
     * on either of this 2 scenarios instead of their safe counterpart:
     * - Memory which is sure to never be represented in the Host GPU.
     * - Memory Managed by a Cache Manager. Example: Texture Flushing should use
     * WriteBlockUnsafe instead of WriteBlock since it shouldn't invalidate the texture
     * being flushed.
     */
    void ReadBlockUnsafe(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size) const;
    // Compare the same bytes as ReadBlockUnsafe, with no flush and no full-range copy.
    [[nodiscard]] bool MatchesBlockUnsafe(GPUVAddr gpu_addr, std::span<const uint8_t> expected) const;
    void WriteBlockUnsafe(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    void WriteBlockForGpuReadback(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    bool TryRunInPlaceGpuReadback(GPUVAddr gpu_dest_addr, std::size_t size,
                                  void (*fn)(uint8_t*, uint64_t, void*), void* user);
    void WriteBlockCached(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    /// Empty when the upload is not one contiguous device range
    std::optional<DAddr> WriteConstBufferCached(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                               std::size_t size);

    void PrepareEngineWrite(GPUVAddr gpu_addr, uint64_t size);

    /**
     * Checks if a gpu region can be simply read with a pointer.
     */
    [[nodiscard]] bool IsGranularRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped by a single range of device addresses.
     */
    [[nodiscard]] bool IsContinuousRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped entirely.
     */
    [[nodiscard]] bool IsFullyMappedRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Returns a vector with all the subranges of device addresses mapped beneath.
     * if the region is continuous, a single pair will be returned. If it's unmapped, an empty
     * vector will be returned;
     */
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> GetSubmappedRange(
        GPUVAddr gpu_addr, std::size_t size) const;

    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> GetSubmappedDeviceRange(
        GPUVAddr gpu_addr, std::size_t size) const;

    /// To call after Map, MapSparse and Unmap. One call can end several of them.
    void FinishChanges();

    [[nodiscard]] MappingEffect EffectOf(const MappingChange& change) const;

    GPUVAddr Map(GPUVAddr gpu_addr, DAddr dev_addr, std::size_t size,
                 PTEKind kind = PTEKind::INVALID, bool is_big_pages = true);
    GPUVAddr MapSparse(GPUVAddr gpu_addr, std::size_t size, bool is_big_pages = true);
    void Unmap(GPUVAddr gpu_addr, std::size_t size);

    /// Copies to guest memory the GPU writes that wait for an access of the guest
    void FetchDeferredReadbacks(GPUVAddr gpu_addr, size_t size) const;

    void FlushRegion(GPUVAddr gpu_addr, size_t size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    void InvalidateRegion(GPUVAddr gpu_addr, size_t size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    bool IsMemoryDirty(GPUVAddr gpu_addr, size_t size,
                       VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    size_t MaxContinuousRange(GPUVAddr gpu_addr, size_t size) const;

    /// Translates gpu_addr and clamps size to the range mapped linearly from it, in one pass
    /// when the range stays in a mapped big page. Size 0 means nothing usable is mapped.
    std::optional<DAddr> GpuToCpuAddressClamped(GPUVAddr gpu_addr, uint32_t& size) const;

    bool IsWithinGPUAddressRange(GPUVAddr gpu_addr) const {
        return gpu_addr < address_space_size;
    }

    PTEKind GetPageKind(GPUVAddr gpu_addr) const;

    /**
     * Returns the sparse allocation an address belongs to, if any.
     */
    [[nodiscard]] std::optional<std::pair<GPUVAddr, std::size_t>> GetSparseRegion(
        GPUVAddr gpu_addr) const;

    [[nodiscard]] bool DependencyMappingStable(uint64_t expected) const noexcept {
        return mapping_updates_in_progress.load(std::memory_order_acquire) == 0 &&
               mapping_generation.load(std::memory_order_acquire) == expected;
    }

    // Non-blocking shared lock paired with exclusive leaf lock around PTE mutations in
    // Map/MapSparse/Unmap. Prevents C++ data races on concurrent GMMU translation without
    // risking lock-order inversion with cache mutexes.
    [[nodiscard]] std::shared_lock<std::shared_mutex> TryLockDependencyMapping() const {
        return std::shared_lock<std::shared_mutex>{dependency_mapping_mutex, std::try_to_lock};
    }

    /// Changes every time the address space is mapped or unmapped
    [[nodiscard]] uint64_t MappingGeneration() const noexcept {
        return mapping_generation.load(std::memory_order_relaxed);
    }

    size_t GetMemoryLayoutSize(GPUVAddr gpu_addr,
                               size_t max_size = std::numeric_limits<size_t>::max()) const;

    void FlushCaching();

    void UnmapAll();
    /// Saves or loads the mappings. When loading there may be none yet, the device memory has to be
    /// loaded first, and a rasterizer bound.
    void Serialize(Common::StateArchive& ar);

    /// The size of the address space and of its pages
    struct Layout {
        uint64_t address_space_bits;
        GPUVAddr split_address;
        uint64_t big_page_bits;
        uint64_t page_bits;

        bool operator==(const Layout&) const = default;

        void Serialize(Common::StateArchive& ar) {
            ar(address_space_bits, split_address, big_page_bits, page_bits);
        }
    };
    [[nodiscard]] Layout GetLayout() const {
        return {address_space_bits, split_address, big_page_bits, page_bits};
    }

    const uint8_t* GetSpan(const GPUVAddr src_addr, const std::size_t size) const;
    uint8_t* GetSpan(const GPUVAddr src_addr, const std::size_t size);

private:
    template <bool is_big_pages, typename FuncMapped, typename FuncReserved, typename FuncUnmapped>
    inline void MemoryOperation(GPUVAddr gpu_src_addr, std::size_t size, FuncMapped&& func_mapped,
                                FuncReserved&& func_reserved, FuncUnmapped&& func_unmapped) const;

    template <bool is_safe>
    void ReadBlockImpl(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size,
                       VideoCommon::CacheType which) const;

    template <bool is_safe, bool record_range = false>
    std::optional<DAddr> WriteBlockImpl(GPUVAddr gpu_dest_addr, const void* src_buffer,
                                        std::size_t size, VideoCommon::CacheType which);

    template <bool is_big_page>
    [[nodiscard]] std::size_t PageEntryIndex(GPUVAddr gpu_addr) const {
        if constexpr (is_big_page) {
            return (gpu_addr >> big_page_bits) & big_page_table_mask;
        } else {
            return (gpu_addr >> page_bits) & page_table_mask;
        }
    }

    inline bool IsBigPageContinuous(size_t big_page_index) const;
    inline void SetBigPageContinuous(size_t big_page_index, bool value);
    /// Whether a big page of device memory is one piece of host memory
    bool IsHostContinuous(DAddr dev_addr) const;

    template <bool is_gpu_address>
    void GetSubmappedRangeImpl(
        GPUVAddr gpu_addr, std::size_t size,
        boost::container::small_vector<
            std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>, 32>&
            result) const;

    MaxwellDeviceMemoryManager& memory;

    const uint64_t address_space_bits;
    GPUVAddr split_address;
    const uint64_t page_bits;
    uint64_t address_space_size;
    uint64_t page_size;
    uint64_t page_mask;
    uint64_t page_table_mask;
    static constexpr uint64_t cpu_page_bits{12};

    const uint64_t big_page_bits;
    uint64_t big_page_size;
    uint64_t big_page_mask;
    uint64_t big_page_table_mask;

    VideoCore::RasterizerInterface* rasterizer = nullptr;

    enum class EntryType : uint64_t {
        Free = 0,
        Reserved = 1,
        Mapped = 2,
        // Big-table slot backed by small PTEs. Uses the spare value in the existing 2-bit tag.
        SmallPages = 3,
    };

    Common::VirtualBuffer<uint64_t> entries;
    Common::VirtualBuffer<uint64_t> big_entries;
    /// Pages next to each other with one entry type, mapped without a hole
    struct Run {
        GPUVAddr gpu_addr;
        DAddr dev_addr;
        uint64_t size;
        PTEKind kind;
        EntryType type;
        bool is_big_pages;

        void Serialize(Common::StateArchive& ar) {
            ar(gpu_addr, dev_addr, size, kind, type, is_big_pages);
        }
    };
    std::vector<Run> Runs() const;

    void PrepareSmallPageMapping(GPUVAddr gpu_addr, size_t size);

    void NotifyMappingChanged(GPUVAddr gpu_addr, DAddr dev_addr, size_t size,
                              EntryType entry_type, PTEKind kind, bool is_big_pages);

    template <EntryType entry_type>
    GPUVAddr PageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size,
                         PTEKind kind);

    template <EntryType entry_type>
    GPUVAddr BigPageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size,
                            PTEKind kind);

    template <bool is_big_page>
    inline EntryType GetEntry(size_t position) const;

    template <bool is_big_page>
    inline void SetEntry(size_t position, EntryType entry);

    Common::MultiLevelPageTable<uint32_t> page_table;
    Common::RangeMap<GPUVAddr, PTEKind> kind_map;
    /// Start and end of the sparse allocations, protected by guard
    std::map<GPUVAddr, GPUVAddr> sparse_regions;
    // Publish catalog emptiness under guard so empty lookups can avoid the mutex.
    std::atomic<bool> has_sparse_regions{};
    std::atomic<uint64_t> mapping_generation{};
    std::atomic<uint32_t> mapping_updates_in_progress{};
    Common::VirtualBuffer<uint32_t> big_page_table_dev;

    Common::VirtualBuffer<uint64_t> big_page_continuous;
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> page_stash{};
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> page_stash2{};

    mutable Common::NamedMutex guard{"GPU address space"};
    mutable std::shared_mutex dependency_mapping_mutex;

    static constexpr size_t continuous_bits = 64;

    const size_t unique_identifier;
    std::unique_ptr<VideoCommon::InvalidationAccumulator> accumulator;
    bool accumulated_other_than_const_buffers{};

    static std::atomic<size_t> unique_identifier_generator;

    Common::ScratchBuffer<uint8_t> tmp_buffer;
};

class MemoryManagerRegistry
{
    typedef std::unordered_map<uint32_t, std::shared_ptr<Tegra::MemoryManager>> MemoryManagers;

public:
    MemoryManagerRegistry();

    uint32_t AddMemoryManager(std::shared_ptr<Tegra::MemoryManager> & gmmu); 
    std::shared_ptr<Tegra::MemoryManager> GetMemoryManager(uint32_t id);

    // Only after producers and the GPU worker have stopped.
    void Clear() { m_memoryManagers.clear(); }

    // Removes every mapping, before a state is loaded. The address spaces stay, because the caches point to them.
    void UnmapAll();
    // Saves or loads every address space, under the same ids.
    void Serialize(Common::StateArchive & ar, MaxwellDeviceMemoryManager & memory, VideoCore::RasterizerInterface * rasterizer);
    uint32_t IdOf(const Tegra::MemoryManager * gmmu) const;

private:
    MemoryManagerRegistry(const MemoryManagerRegistry&) = delete;
    MemoryManagerRegistry& operator=(const MemoryManagerRegistry&) = delete;

    std::atomic<uint32_t> m_nextMemoryManager;
    MemoryManagers m_memoryManagers;
    // Replaced by a loaded one with other page sizes. The caches still point to them.
    std::vector<std::shared_ptr<Tegra::MemoryManager>> m_replaced;
};

} // namespace Tegra
