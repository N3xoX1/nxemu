// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-FileCopyrightText: 2022 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <assert.h>

#include "common/bit_field.h"
#include <cstdint>
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/nvdata.h"

namespace SaveState {
class Archive;
}

namespace Tegra {

namespace Host1x {
class Host1x;
} // namespace Host1x

} // namespace Tegra

namespace Service::Nvidia::NvCore {

class Container;
/**
 * @brief The nvmap core class holds the global state for nvmap and provides methods to manage
 * handles
 */
class NvMap {
public:
    /**
     * @brief A handle to a contiguous block of memory in an application's address space
     */
    struct Handle {
        std::mutex mutex;

        uint64_t align{};      //!< The alignment to use when pinning the handle onto the SMMU
        uint64_t size;         //!< Page-aligned size of the memory the handle refers to
        uint64_t aligned_size; //!< `align`-aligned size of the memory the handle refers to
        uint64_t orig_size;    //!< Original unaligned size of the memory this handle refers to

        int32_t dupes{1};          //!< How many guest references there are to this handle
        int32_t internal_dupes{0}; //!< How many emulator-internal references there are to this handle
        // Non-owning keys; session closure removes all matching guest references.
        std::unordered_map<const Session*, int32_t> guest_refs;

        using Id = uint32_t;
        Id id; //!< A globally unique identifier for this handle

        int64_t pins{};
        uint32_t pin_virt_address{};
        std::optional<typename std::list<std::shared_ptr<Handle>>::iterator> unmap_queue_entry{};

        union Flags {
            uint32_t raw;
            BitField<0, 1, uint32_t> map_uncached; //!< If the handle should be mapped as uncached
            BitField<2, 1, uint32_t> keep_uncached_after_free; //!< Only applicable when the handle was
                                                          //!< allocated with a fixed address
            BitField<4, 1, uint32_t> _unk0_;                   //!< Passed to IOVMM for pins
        } flags{};
        static_assert(sizeof(Flags) == sizeof(uint32_t));

        uint64_t address{}; //!< The memory location in the guest's AS that this handle corresponds to,
                         //!< this can also be in the nvdrv tmem
        bool is_shared_mem_mapped{}; //!< If this nvmap has been mapped with the MapSharedMem IPC
                                     //!< call

        uint8_t kind{};        //!< Used for memory compression
        bool allocated{}; //!< If the handle has been allocated with `Alloc`
        bool in_heap{};
        NvCore::SessionId session_id{};
        std::shared_ptr<NvCore::Session> owner_session;
        Kernel::KProcess* owner_process{}; //!< Process whose page table owns the CPU-side lock
        bool device_address_space_locked{}; //!< Whether IocAlloc marked the range DeviceShared

        uint64_t d_address{}; //!< The memory location in the device's AS that this handle corresponds
                           //!< to, this can also be in the nvdrv tmem

        Handle(uint64_t size, Id id);

        /**
         * @brief Sets up the handle with the given memory config, can allocate memory from the tmem
         * if a 0 address is passed
         */
        [[nodiscard]] NvResult Alloc(Flags pFlags, uint32_t pAlign, uint8_t pKind, uint64_t pAddress,
                                     const std::shared_ptr<Session>& session);

        /**
         * @brief Increases the dupe counter of the handle for the given session
         */
        [[nodiscard]] NvResult Duplicate(bool internal_session,
                                         const std::shared_ptr<Session>& session = {});

        /**
         * @brief Obtains a pointer to the handle's memory and marks the handle it as having been
         * mapped
         */
        uint8_t* GetPointer() {
            if (!address) {
                return nullptr;
            }

            is_shared_mem_mapped = true;
            return reinterpret_cast<uint8_t*>(address);
        }
    };

    /**
     * @brief Encapsulates the result of a FreeHandle operation
     */
    struct FreeInfo {
        uint64_t address;       //!< Address the handle referred to before deletion
        uint64_t size;          //!< Page-aligned handle size
        bool was_uncached; //!< If the handle was allocated as uncached
    };

    explicit NvMap(Container& core, IVideo & video);

    /**
     * @brief Creates an unallocated handle of the given size
     */
    [[nodiscard]] NvResult CreateHandle(uint64_t size, std::shared_ptr<NvMap::Handle>& result_out,
                                        const std::shared_ptr<Session>& session);

    std::shared_ptr<Handle> GetHandle(Handle::Id handle);

    uint64_t GetHandleAddress(Handle::Id handle);

    /**
     * @brief Maps a handle into the SMMU address space
     * @note This operation is refcounted, the number of calls to this must eventually match the
     * number of calls to `UnpinHandle`
     * @return The SMMU virtual address that the handle has been mapped to
     */
    uint64_t PinHandle(Handle::Id handle, bool low_area_pin);

    /**
     * @brief When this has been called an equal number of times to `PinHandle` for the supplied
     * handle it will be added to a list of handles to be freed when necessary
     */
    void UnpinHandle(Handle::Id handle);

    /**
     * @brief Tries to duplicate a handle
     */
    void DuplicateHandle(Handle::Id handle, bool internal_session = false);

    /**
     * @brief Tries to free a handle and remove a single dupe
     * @note If a handle has no dupes left and has no other users a FreeInfo struct will be returned
     * describing the prior state of the handle
     */
    std::optional<FreeInfo> FreeHandle(Handle::Id handle, bool internal_session,
                                      const std::shared_ptr<Session>& session = {});

    void UnmapAllHandles(const std::shared_ptr<NvCore::Session>& session);

    /// Closes every handle, also those that a device still uses, before a state is loaded.
    void ResetToLoad();
    /// Saves or loads the handles. Those who use one restore only their number: how often it is
    /// used is loaded here.
    void Serialize(SaveState::Archive& ar);

private:
    typedef std::unordered_map<Handle::Id, std::shared_ptr<Handle>> HandleMap;

    std::list<std::shared_ptr<Handle>> unmap_queue{};
    std::mutex unmap_queue_lock{}; //!< Protects access to `unmap_queue`

    HandleMap handles{};     //!< Main owning map of handles
    std::mutex handles_lock; //!< Protects access to `handles`

    static constexpr uint32_t HandleIdIncrement{
        4}; //!< Each new handle ID is an increment of 4 from the previous
    std::atomic<uint32_t> next_handle_id{HandleIdIncrement};
    IVideo& video;

    void SerializeHandle(SaveState::Archive& ar, Handle& handle);

    void AddHandle(std::shared_ptr<Handle> handle);

    /**
     * @brief Unmaps and frees the SMMU memory region a handle is mapped to
     * @note Both `unmap_queue_lock` and `handle_description.mutex` MUST be locked when calling this
     */
    void UnmapHandle(Handle& handle_description);

    /**
     * @brief Removes a handle from the map taking its dupes into account
     * @note handle_description.mutex MUST be locked when calling this
     * @return If the handle was removed from the map
     */
    bool TryRemoveHandle(const Handle& handle_description);

    /**
     * @brief Releases the device mapping/CPU DeviceShared lock when the final reference is gone.
     * @note handle_description.mutex MUST be locked when calling this.
     */
    bool FinalizeHandleLocked(Handle& handle_description);

    Container& core;
};
} // namespace Service::Nvidia::NvCore
