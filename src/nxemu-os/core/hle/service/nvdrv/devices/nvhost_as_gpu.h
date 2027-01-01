// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <bit>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "yuzu_common/address_space.h"
#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>
#include "common/interface_pointer.h"
#include "common/scratch_buffer.h"
#include "common/swap.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/devices/nvdevice.h"
#include "common/state_archive.h"

namespace Tegra {
class MemoryManager;
} // namespace Tegra

namespace Service::Nvidia {
class Module;
}

namespace Service::Nvidia::NvCore {
class Container;
class NvMap;
} // namespace Service::Nvidia::NvCore

namespace Service::Nvidia::Devices {

enum class MappingFlags : uint32_t {
    None = 0,
    Fixed = 1 << 0,
    Sparse = 1 << 1,
    Remap = 1 << 8,
};
DECLARE_ENUM_FLAG_OPERATORS(MappingFlags);

class nvhost_as_gpu final : public nvdevice {
public:
    explicit nvhost_as_gpu(Core::System& system_, Module& module, NvCore::Container& core);
    ~nvhost_as_gpu() override;

    NvResult Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<uint8_t> output) override;
    NvResult Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<const uint8_t> inline_input, std::span<uint8_t> output) override;
    NvResult Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input, std::span<uint8_t> output,
                    std::span<uint8_t> inline_output) override;

    void OnOpen(NvCore::SessionId session_id, DeviceFD fd) override;
    void OnClose(DeviceFD fd) override;
    void Serialize(SaveState::Archive& ar) override;

    Kernel::KEvent* QueryEvent(uint32_t event_id) override;

    /// A pin that is already counted in the handle that a state loaded
    static std::shared_ptr<void> LoadedPin(NvCore::NvMap& nvmap, NvCore::NvMap::Handle::Id handle) {
        return std::make_shared<SparsePin>(nvmap, handle);
    }

    struct VaRegion {
        uint64_t offset;
        uint32_t page_size;
        uint32_t _pad0_;
        uint64_t pages;
    };
    static_assert(sizeof(VaRegion) == 0x18);

private:
    struct IoctlAllocAsEx {
        u32_le flags{}; // usually passes 1
        s32_le as_fd{}; // ignored; passes 0
        u32_le big_page_size{};
        u32_le reserved{}; // ignored; passes 0
        u64_le va_range_start{};
        u64_le va_range_end{};
        u64_le va_range_split{};
    };
    static_assert(sizeof(IoctlAllocAsEx) == 40, "IoctlAllocAsEx is incorrect size");

    struct IoctlAllocSpace {
        u32_le pages{};
        u32_le page_size{};
        MappingFlags flags{};
        INSERT_PADDING_WORDS(1);
        union {
            u64_le offset;
            u64_le align;
        };
    };
    static_assert(sizeof(IoctlAllocSpace) == 24, "IoctlInitializeEx is incorrect size");

    struct IoctlFreeSpace {
        u64_le offset{};
        u32_le pages{};
        u32_le page_size{};
    };
    static_assert(sizeof(IoctlFreeSpace) == 16, "IoctlFreeSpace is incorrect size");

    struct IoctlRemapEntry {
        uint16_t flags;
        uint16_t kind;
        NvCore::NvMap::Handle::Id handle;
        uint32_t handle_offset_big_pages;
        uint32_t as_offset_big_pages;
        uint32_t big_pages;
    };
    static_assert(sizeof(IoctlRemapEntry) == 20, "IoctlRemapEntry is incorrect size");

    struct IoctlMapBufferEx {
        MappingFlags flags{}; // bit0: fixed_offset, bit2: cacheable
        u32_le kind{};        // -1 is default
        NvCore::NvMap::Handle::Id handle;
        u32_le page_size{}; // 0 means don't care
        u64_le buffer_offset{};
        u64_le mapping_size{};
        u64_le offset{};
    };
    static_assert(sizeof(IoctlMapBufferEx) == 40, "IoctlMapBufferEx is incorrect size");

    struct IoctlUnmapBuffer {
        u64_le offset{};
    };
    static_assert(sizeof(IoctlUnmapBuffer) == 8, "IoctlUnmapBuffer is incorrect size");

    struct IoctlBindChannel {
        s32_le fd{};
    };
    static_assert(sizeof(IoctlBindChannel) == 4, "IoctlBindChannel is incorrect size");

    struct IoctlGetVaRegions {
        u64_le buf_addr{}; // (contained output user ptr on linux, ignored)
        u32_le buf_size{}; // forced to 2*sizeof(struct va_region)
        u32_le reserved{};
        std::array<VaRegion, 2> regions{};
    };
    static_assert(sizeof(IoctlGetVaRegions) == 16 + sizeof(VaRegion) * 2,
                  "IoctlGetVaRegions is incorrect size");

    NvResult AllocAsEx(IoctlAllocAsEx& params);
    NvResult AllocateSpace(IoctlAllocSpace& params);
    NvResult Remap(std::span<IoctlRemapEntry> params);
    NvResult MapBufferEx(IoctlMapBufferEx& params);
    NvResult UnmapBuffer(IoctlUnmapBuffer& params);
    NvResult FreeSpace(IoctlFreeSpace& params);
    NvResult BindChannel(IoctlBindChannel& params);

    void GetVARegionsImpl(IoctlGetVaRegions& params);
    NvResult GetVARegions1(IoctlGetVaRegions& params);
    NvResult GetVARegions3(IoctlGetVaRegions& params, std::span<VaRegion> regions);

    bool FreeMappingLocked(uint64_t offset);

    void CreateAllocatorsLocked();
    void SerializeMappingsLocked(SaveState::Archive& ar);
    void SerializeAllocationsLocked(SaveState::Archive& ar);

    Module& module;

    NvCore::Container& container;
    NvCore::NvMap& nvmap;

    struct Mapping {
        NvCore::NvMap::Handle::Id handle{};
        uint64_t ptr{};
        uint64_t offset{};
        uint64_t size{};
        bool fixed{};
        bool big_page{}; // Effective page-table granularity used by this mapping
        bool sparse_alloc{};
        std::list<std::shared_ptr<Mapping>>::iterator allocation_entry{};

        Mapping() = default;
        Mapping(NvCore::NvMap::Handle::Id handle_, uint64_t ptr_, uint64_t offset_, uint64_t size_, bool fixed_,
                bool big_page_, bool sparse_alloc_)
            : handle(handle_), ptr(ptr_), offset(offset_), size(size_), fixed(fixed_),
              big_page(big_page_), sparse_alloc(sparse_alloc_) {}

        void Serialize(Common::StateArchive& ar) {
            ar(handle, ptr, offset, size, fixed, big_page, sparse_alloc);
        }
    };

    struct SparsePin {
        NvCore::NvMap* nvmap;
        NvCore::NvMap::Handle::Id handle;

        SparsePin(NvCore::NvMap& nvmap_, NvCore::NvMap::Handle::Id handle_)
            : nvmap(&nvmap_), handle(handle_) {}
        ~SparsePin() {
            if (nvmap && handle) {
                nvmap->UnpinHandle(handle);
            }
        }

        SparsePin(const SparsePin&) = delete;
        SparsePin& operator=(const SparsePin&) = delete;
    };

    struct SparseMapping {
        uint64_t size;
        std::shared_ptr<SparsePin> pin;
    };

    struct Allocation {
        uint64_t size;
        std::list<std::shared_ptr<Mapping>> mappings;
        std::map<uint64_t, SparseMapping> sparse_mappings;
        uint32_t page_size;
        bool sparse;
        bool big_pages;
    };

    std::size_t ReplaceSparseOwnershipLocked(Allocation& allocation, uint64_t start, uint64_t size,
                                             std::shared_ptr<SparsePin> new_pin);

    std::map<uint64_t, std::shared_ptr<Mapping>>
        mapping_map; //!< This maps the base addresses of mapped buffers to their total sizes and
                     //!< mapping type, this is needed as what was originally a single buffer may
                     //!< have been split into multiple GPU side buffers with the remap flag.
    std::map<uint64_t, Allocation> allocation_map; //!< Holds allocations created by AllocSpace from
                                              //!< which fixed buffers can be mapped into
    std::mutex mutex;                         //!< Locks all AS operations

    struct VM {
        static constexpr uint32_t YUZU_PAGESIZE{0x1000};
        static constexpr uint32_t PAGE_SIZE_BITS{std::countr_zero(YUZU_PAGESIZE)};

        static constexpr uint32_t SUPPORTED_BIG_PAGE_SIZES{0x30000};
        static constexpr uint32_t DEFAULT_BIG_PAGE_SIZE{0x20000};
        uint32_t big_page_size{DEFAULT_BIG_PAGE_SIZE};
        uint32_t big_page_size_bits{std::countr_zero(DEFAULT_BIG_PAGE_SIZE)};

        static constexpr uint32_t VA_START_SHIFT{10};
        static constexpr uint64_t DEFAULT_VA_SPLIT{1ULL << 34};
        static constexpr uint64_t DEFAULT_VA_RANGE{1ULL << 37};
        uint64_t va_range_start{DEFAULT_BIG_PAGE_SIZE << VA_START_SHIFT};
        uint64_t va_range_split{DEFAULT_VA_SPLIT};
        uint64_t va_range_end{DEFAULT_VA_RANGE};

        using Allocator = Common::FlatAllocator<uint32_t, 0, 32>;

        std::unique_ptr<Allocator> big_page_allocator;
        std::shared_ptr<Allocator>
            small_page_allocator; //! Shared as this is also used by nvhost::GpuChannel

        bool initialised{};
    } vm;
    uint32_t gmmu;
    bool has_bound_channels{};
};

} // namespace Service::Nvidia::Devices
