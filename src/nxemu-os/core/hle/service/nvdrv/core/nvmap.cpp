// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-FileCopyrightText: 2022 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>

#include "core/hle/kernel/k_process.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/heap_mapper.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/memory.h"
#include "core/save_state/archive.h"
#include "common/alignment.h"
#include "common/asserts.h"
#include "module_common/log.h"
#include <nxemu-module-spec/video.h>

using Core::Memory::YUZU_PAGESIZE;
constexpr size_t BIG_PAGE_SIZE = YUZU_PAGESIZE * 16;

namespace Service::Nvidia::NvCore
{
NvMap::Handle::Handle(uint64_t size_, Id id_) :
    size(size_), aligned_size(size), orig_size(size), id(id_)
{
    flags.raw = 0;
}

NvResult NvMap::Handle::Alloc(Flags pFlags, uint32_t pAlign, uint8_t pKind, uint64_t pAddress,
                              const std::shared_ptr<Session>& session)
{
    if (!session) return NvResult::InvalidState;
    std::scoped_lock session_lock(session->nvmap_mutex);
    if (!session->is_active.load(std::memory_order_acquire)) return NvResult::InvalidState;
    std::scoped_lock lock(mutex);
    // Handles cannot be allocated twice
    if (allocated)
    {
        return NvResult::AccessDenied;
    }

    if (!guest_refs.contains(session.get())) return NvResult::BadValue;
    const uint64_t allocation_size = Common::AlignUp(size, YUZU_PAGESIZE);
    bool is_out_io{};
    if (!session->process->GetKPageTable()
             .LockForMapDeviceAddressSpace(&is_out_io, pAddress, allocation_size,
                                           Kernel::KMemoryPermission::None, true, false)
             .IsSuccess()) {
        return NvResult::InsufficientMemory;
    }

    flags = pFlags;
    kind = pKind;
    align = pAlign < YUZU_PAGESIZE ? YUZU_PAGESIZE : pAlign;
    session_id = session->id;

    // This flag is only applicable for handles with an address passed
    if (pAddress)
    {
        flags.keep_uncached_after_free.Assign(0);
    }
    else
    {
        LOG_CRITICAL(Service_NVDRV,
                     "Mapping nvmap handles without a CPU side address is unimplemented!");
    }

    size = allocation_size;
    aligned_size = Common::AlignUp(size, align);
    address = pAddress;
    owner_session = session;
    owner_process = session->process;
    device_address_space_locked = true;
    allocated = true;

    return NvResult::Success;
}

NvResult NvMap::Handle::Duplicate(bool internal_session, const std::shared_ptr<Session>& session)
{
    std::unique_lock<std::mutex> session_lock;
    if (!internal_session) {
        if (!session) return NvResult::InvalidState;
        session_lock = std::unique_lock(session->nvmap_mutex);
        if (!session->is_active.load(std::memory_order_acquire)) return NvResult::InvalidState;
    }
    std::scoped_lock lock(mutex);
    // Unallocated handles cannot be duplicated as duplication requires memory accounting (in HOS)
    if (!allocated || (dupes == 0 && internal_dupes == 0)) [[unlikely]]
    {
        return NvResult::BadValue;
    }

    if (internal_session)
    {
        internal_dupes++;
    }
    else
    {
        ++guest_refs[session.get()];
        dupes++;
    }

    return NvResult::Success;
}

NvMap::NvMap(Container & core_, IVideo & video_) :
    video{video_},
    core{core_}
{
}

void NvMap::AddHandle(std::shared_ptr<Handle> handle_description)
{
    std::scoped_lock lock(handles_lock);

    handles.emplace(handle_description->id, std::move(handle_description));
}

void NvMap::UnmapHandle(Handle & handle_description)
{
    // Remove pending unmap queue entry if needed
    if (handle_description.unmap_queue_entry)
    {
        unmap_queue.erase(*handle_description.unmap_queue_entry);
        handle_description.unmap_queue_entry.reset();
    }

    // Free and unmap the handle from Host1x GMMU
    if (handle_description.pin_virt_address)
    {
        video.Host1xGMMUUnmap(static_cast<uint64_t>(handle_description.pin_virt_address), handle_description.aligned_size);
        video.Host1xAllocatorFree(handle_description.pin_virt_address, static_cast<uint32_t>(handle_description.aligned_size));
        handle_description.pin_virt_address = 0;
    }

    // Free and unmap the handle from the SMMU
    const size_t map_size = handle_description.aligned_size;
    if (!handle_description.in_heap)
    {
        size_t aligned_up = Common::AlignUp(map_size, BIG_PAGE_SIZE);
        video.Host1xMemoryUnmap(handle_description.d_address, map_size);
        video.Host1xFree(handle_description.d_address, static_cast<size_t>(aligned_up));
        handle_description.d_address = 0;
        return;
    }
    const uint64_t vaddress = handle_description.address;
    const auto& session = handle_description.owner_session;
    ASSERT(session != nullptr);
    session->mapper->Unmap(vaddress, map_size);
    handle_description.d_address = 0;
    handle_description.in_heap = false;
}

bool NvMap::TryRemoveHandle(const Handle & handle_description)
{
    // No dupes left, we can remove from handle map
    if (handle_description.dupes == 0 && handle_description.internal_dupes == 0)
    {
        std::scoped_lock lock(handles_lock);

        auto it{handles.find(handle_description.id)};
        if (it != handles.end())
        {
            handles.erase(it);
        }

        return true;
    }
    else
    {
        return false;
    }
}

bool NvMap::FinalizeHandleLocked(Handle& handle_description)
{
    if (handle_description.dupes != 0 || handle_description.internal_dupes != 0)
    {
        return false;
    }

    // Match nvmap free semantics: the final reference tears down any remaining pins/device
    // mapping. P2 deliberately deferred this while an emulator-internal duplicate was alive.
    if (handle_description.d_address)
    {
        std::scoped_lock queueLock(unmap_queue_lock);
        UnmapHandle(handle_description);
    }
    handle_description.pins = 0;

    // IocAlloc marks the CPU range DeviceShared. This used to be released only by the user-facing
    // IocFree path, so a final internal release (GraphicBuffer) could permanently leave the range
    // DeviceShared. Centralize the matching unlock here so it happens exactly once.
    if (handle_description.device_address_space_locked)
    {
        ASSERT(handle_description.owner_process != nullptr);
        ASSERT(handle_description.owner_process->GetKPageTable()
                   .UnlockForDeviceAddressSpace(handle_description.address,
                                                handle_description.size)
                   .IsSuccess());
        handle_description.device_address_space_locked = false;
        handle_description.owner_process = nullptr;
    }

    return TryRemoveHandle(handle_description);
}

NvResult NvMap::CreateHandle(uint64_t size, std::shared_ptr<NvMap::Handle> & result_out,
                              const std::shared_ptr<Session>& session)
{
    if (!size) [[unlikely]]
    {
        return NvResult::BadValue;
    }

    if (!session) return NvResult::InvalidState;
    std::scoped_lock session_lock(session->nvmap_mutex);
    if (!session->is_active.load(std::memory_order_acquire)) return NvResult::InvalidState;
    uint32_t id{next_handle_id.fetch_add(HandleIdIncrement, std::memory_order_relaxed)};
    auto handle_description{std::make_shared<Handle>(size, id)};
    handle_description->guest_refs.emplace(session.get(), 1);
    AddHandle(handle_description);

    result_out = handle_description;
    return NvResult::Success;
}

std::shared_ptr<NvMap::Handle> NvMap::GetHandle(Handle::Id handle)
{
    std::scoped_lock lock(handles_lock);
    HandleMap::const_iterator itr = handles.find(handle);
    return itr != handles.end() ? itr->second : nullptr;
}

uint64_t NvMap::GetHandleAddress(Handle::Id handle)
{
    const auto description = GetHandle(handle);
    if (!description) return 0;
    std::scoped_lock lock(description->mutex);
    return description->d_address;
}

uint64_t NvMap::PinHandle(NvMap::Handle::Id handle, bool low_area_pin)
{
    auto handle_description{GetHandle(handle)};
    if (!handle_description) [[unlikely]]
    {
        return 0;
    }

    std::scoped_lock lock(handle_description->mutex);
    if (!handle_description->allocated || !handle_description->owner_session ||
        (handle_description->dupes == 0 && handle_description->internal_dupes == 0)) {
        return 0;
    }
    const auto map_low_area = [&] {
        if (handle_description->pin_virt_address == 0)
        {
            uint32_t address = video.Host1xAllocatorAllocate(static_cast<uint32_t>(handle_description->aligned_size));
            video.Host1xGMMUMap(static_cast<uint64_t>(address), handle_description->d_address, handle_description->aligned_size);
            handle_description->pin_virt_address = address;
        }
    };
    if (!handle_description->pins)
    {
        // If we're in the unmap queue we can just remove ourselves and return since we're already
        // mapped
        {
            // Lock now to prevent our queue entry from being removed for allocation in-between the
            // following check and erase
            std::scoped_lock queueLock(unmap_queue_lock);
            if (handle_description->unmap_queue_entry)
            {
                unmap_queue.erase(*handle_description->unmap_queue_entry);
                handle_description->unmap_queue_entry.reset();

                if (low_area_pin)
                {
                    map_low_area();
                    handle_description->pins++;
                    return static_cast<uint64_t>(handle_description->pin_virt_address);
                }
                handle_description->pins++;
                return handle_description->d_address;
            }
        }

        using namespace std::placeholders;
        // If not then allocate some space and map it
        uint64_t address{};
        const auto& session = handle_description->owner_session;
        ASSERT(session != nullptr);
        const uint64_t vaddress = handle_description->address;
        const size_t map_size = handle_description->aligned_size;
        if (session->has_preallocated_area && session->mapper->IsInBounds(vaddress, map_size))
        {
            handle_description->d_address = session->mapper->Map(vaddress, map_size);
            handle_description->in_heap = true;
        }
        else
        {
            size_t aligned_up = Common::AlignUp(map_size, BIG_PAGE_SIZE);
            while ((address = video.Host1xMemoryAllocate(aligned_up)) == 0)
            {
                // Free unpinned handles until the allocation succeeds
                std::shared_ptr<Handle> freeHandleDesc;
                {
                    std::scoped_lock queueLock(unmap_queue_lock);
                    if (unmap_queue.empty())
                    {
                        LOG_CRITICAL(Service_NVDRV, "Ran out of SMMU address space!");
                        return 0;
                    }
                    freeHandleDesc = unmap_queue.front();
                }
                if (!freeHandleDesc || freeHandleDesc == handle_description)
                {
                    LOG_CRITICAL(Service_NVDRV, "Ran out of evictable SMMU handles!");
                    return 0;
                }
                // Lock the candidate handle before unmap_queue_lock to preserve lock order
                std::scoped_lock freeLock(freeHandleDesc->mutex);
                std::scoped_lock queueLock(unmap_queue_lock);
                if (!freeHandleDesc->unmap_queue_entry)
                {
                    // Pinned again meanwhile: the queue has another front now
                    continue;
                }
                if (freeHandleDesc->pins == 0 && freeHandleDesc->d_address)
                {
                    UnmapHandle(*freeHandleDesc);
                }
                else
                {
                    // Nothing to free there: drop the entry so the loop moves on
                    unmap_queue.erase(*freeHandleDesc->unmap_queue_entry);
                    freeHandleDesc->unmap_queue_entry.reset();
                }
            }

            handle_description->d_address = address;
            video.Host1xMemoryMap(address, vaddress, map_size, session->asid.id, true);
            handle_description->in_heap = false;
        }
    }

    if (low_area_pin)
    {
        map_low_area();
    }

    handle_description->pins++;
    if (low_area_pin)
    {
        return static_cast<uint64_t>(handle_description->pin_virt_address);
    }
    return handle_description->d_address;
}

void NvMap::UnpinHandle(Handle::Id handle)
{
    auto handle_description{GetHandle(handle)};
    if (!handle_description)
    {
        return;
    }

    std::scoped_lock lock(handle_description->mutex);
    if (--handle_description->pins < 0)
    {
        LOG_WARNING(Service_NVDRV, "Pin count imbalance detected!");
    }
    else if (!handle_description->pins)
    {
        std::scoped_lock queueLock(unmap_queue_lock);

        // Add to the unmap queue allowing this handle's memory to be freed if needed
        unmap_queue.push_back(handle_description);
        handle_description->unmap_queue_entry = std::prev(unmap_queue.end());
    }
}

void NvMap::DuplicateHandle(Handle::Id handle, bool internal_session)
{
    auto handle_description{GetHandle(handle)};
    if (!handle_description)
    {
        LOG_CRITICAL(Service_NVDRV, "Unregistered handle!");
        return;
    }

    auto result = handle_description->Duplicate(internal_session);
    if (result != NvResult::Success)
    {
        LOG_CRITICAL(Service_NVDRV, "Could not duplicate handle!");
    }
}

std::optional<NvMap::FreeInfo> NvMap::FreeHandle(Handle::Id handle, bool internal_session,
                                                const std::shared_ptr<Session>& session)
{
    auto handle_description{GetHandle(handle)};
    if (!handle_description)
    {
        return std::nullopt;
    }

    std::scoped_lock lock(handle_description->mutex);

    if (internal_session)
    {
        if (handle_description->internal_dupes == 0) return std::nullopt;
        --handle_description->internal_dupes;
    }
    else
    {
        if (!session) return std::nullopt;
        const auto it = handle_description->guest_refs.find(session.get());
        if (it == handle_description->guest_refs.end()) return std::nullopt;
        if (--it->second == 0) handle_description->guest_refs.erase(it);
        --handle_description->dupes;
    }

    const FreeInfo freeInfo = {
        .address = handle_description->address,
        .size = handle_description->size,
        .was_uncached = handle_description->flags.map_uncached.Value() != 0,
    };

    // User and emulator-internal references are equivalent owners of the nvmap allocation. The
    // last one to disappear must perform the same final cleanup.
    if (FinalizeHandleLocked(*handle_description))
    {
        LOG_DEBUG(Service_NVDRV, "Removed nvmap handle: {}", handle);
    }
    else
    {
        LOG_DEBUG(Service_NVDRV,
                  "Tried to free nvmap handle: {} but didn't as it still has references "
                  "(dupes={}, internal_dupes={}, pins={})",
                  handle, handle_description->dupes, handle_description->internal_dupes,
                  handle_description->pins);
        LOG_DEBUG(Service_NVDRV, "nvmap handle: {} wasn't freed as it is still in use", handle);
    }

    return freeInfo;
}

void NvMap::UnmapAllHandles(const std::shared_ptr<NvCore::Session>& session)
{
    auto handles_copy = [&] {
        std::scoped_lock lk{handles_lock};
        return handles;
    }();

    for (auto & [id, handle] : handles_copy)
    {
        std::scoped_lock lk{handle->mutex};
        const auto it = handle->guest_refs.find(session.get());
        if (it == handle->guest_refs.end()) continue;
        handle->dupes -= it->second;
        handle->guest_refs.erase(it);
        FinalizeHandleLocked(*handle);
    }
}

void NvMap::ResetToLoad()
{
    const HandleMap closing = [this] {
        std::scoped_lock lk{handles_lock};
        return handles;
    }();
    for (const auto & [id, handle] : closing)
    {
        std::scoped_lock lk{handle->mutex};
        handle->dupes = 0;
        handle->internal_dupes = 0;
        handle->guest_refs.clear();
        FinalizeHandleLocked(*handle);
    }
}

void NvMap::SerializeHandle(SaveState::Archive & ar, Handle & handle)
{
    ar(handle.align, handle.size, handle.aligned_size, handle.orig_size, handle.dupes, handle.internal_dupes);
    ar(handle.pins, handle.pin_virt_address, handle.flags.raw, handle.address, handle.is_shared_mem_mapped);
    ar(handle.kind, handle.allocated, handle.in_heap, handle.session_id.id, handle.device_address_space_locked);
    ar(handle.d_address);
    core.SerializeReference(ar, handle.owner_session);
    if (handle.allocated && !handle.owner_session)
    {
        ar.Refuse("The game uses GPU memory of a closed session");
    }
    if (ar.IsLoading() && handle.device_address_space_locked)
    {
        handle.owner_process = handle.owner_session->process;
    }

    std::vector<std::pair<std::shared_ptr<Session>, int32_t>> references;
    for (const auto & [session, count] : handle.guest_refs)
    {
        references.emplace_back(core.GetSessionReference(session->id), count);
    }
    references.resize(ar.Count(references.size()));
    for (auto & [session, count] : references)
    {
        core.SerializeReference(ar, session);
        ar(count);
        if (ar.IsLoading())
        {
            handle.guest_refs.emplace(session.get(), count);
        }
    }
}

void NvMap::Serialize(SaveState::Archive & ar)
{
    std::scoped_lock lk{handles_lock, unmap_queue_lock};
    std::set<Handle::Id> ids;
    for (const auto & [id, handle] : handles)
    {
        ids.insert(id);
    }
    ar(next_handle_id, ids);
    for (const Handle::Id id : ids)
    {
        std::shared_ptr<Handle> & handle = handles[id];
        if (ar.IsLoading())
        {
            handle = std::make_shared<Handle>(0, id);
        }
        SerializeHandle(ar, *handle);
    }

    std::vector<Handle::Id> unused;
    for (const std::shared_ptr<Handle> & handle : unmap_queue)
    {
        unused.push_back(handle->id);
    }
    ar(unused);
    if (ar.IsLoading())
    {
        for (const Handle::Id id : unused)
        {
            const std::shared_ptr<Handle> & handle = handles.at(id);
            unmap_queue.push_back(handle);
            handle->unmap_queue_entry = std::prev(unmap_queue.end());
        }
    }
}

} // namespace Service::Nvidia::NvCore
