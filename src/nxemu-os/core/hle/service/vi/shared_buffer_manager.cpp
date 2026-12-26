// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <random>

#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvnflinger/buffer_queue_producer.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "core/hle/service/vi/container.h"
#include "core/hle/service/vi/shared_buffer_manager.h"
#include "core/hle/service/vi/vi_results.h"
#include "yuzu_common/logging/log.h"

namespace Service::VI {

namespace {

Result AllocateSharedBufferMemory(std::unique_ptr<Kernel::KPageGroup>* out_page_group,
                                  Core::System& system, uint32_t size) {
    using Core::Memory::YUZU_PAGESIZE;

    // Allocate memory for the system shared buffer.
    auto& kernel = system.Kernel();

    // Hold a temporary page group reference while we try to map it.
    auto pg = std::make_unique<Kernel::KPageGroup>(
        kernel, std::addressof(kernel.GetSystemSystemResource().GetBlockInfoManager()));

    // Allocate memory from secure pool.
    R_TRY(kernel.MemoryManager().AllocateAndOpen(
        pg.get(), size / YUZU_PAGESIZE,
        Kernel::KMemoryManager::EncodeOption(Kernel::KMemoryManager::Pool::Secure,
                                             Kernel::KMemoryManager::Direction::FromBack)));

    // Initialize the shared buffer to transparent black.
    for (auto& block : *pg) {
        uint32_t* start = system.DeviceMemory().GetPointer<uint32_t>(block.GetAddress());
        uint32_t* end = system.DeviceMemory().GetPointer<uint32_t>(block.GetAddress() + block.GetSize());

        for (; start < end; start++) {
            *start = 0x00000000;
        }
    }

    // Return the mapped page group.
    *out_page_group = std::move(pg);

    // We succeeded.
    R_SUCCEED();
}

Result MapSharedBufferIntoProcessAddressSpace(Common::ProcessAddress* out_map_address,
                                              std::unique_ptr<Kernel::KPageGroup>& pg,
                                              Kernel::KProcess* process, Core::System& system) {
    using Core::Memory::YUZU_PAGESIZE;

    auto& page_table = process->GetKPageTable();

    // Get bounds of where mapping is possible.
    const uint64_t alias_code_begin = page_table.GetAliasCodeRegionStart().GetValue();
    const uint64_t alias_code_size = page_table.GetAliasCodeRegionSize() / YUZU_PAGESIZE;
    const auto state = Kernel::KMemoryState::IoMemory;
    const auto perm = Kernel::KMemoryPermission::UserReadWrite;
    std::mt19937_64 rng{process->GetRandomEntropy(0)};

    // Retry up to 64 times to map into alias code range.
    Result res = ResultSuccess;
    int i;
    for (i = 0; i < 64; i++) {
        *out_map_address = alias_code_begin + ((rng() % alias_code_size) * YUZU_PAGESIZE);
        res = page_table.MapPageGroup(*out_map_address, *pg, state, perm);
        if (R_SUCCEEDED(res)) {
            break;
        }
    }

    // Return failure, if necessary
    R_UNLESS(i < 64, res);

    // We succeeded.
    R_SUCCEED();
}

Result CreateNvMapHandle(uint32_t* out_nv_map_handle, Nvidia::Devices::nvmap& nvmap, uint32_t size,
                         Nvidia::DeviceFD nvmap_fd) {
    // Create a handle.
    Nvidia::Devices::nvmap::IocCreateParams create_params{
        .size = size,
        .handle = 0,
    };
    R_UNLESS(nvmap.IocCreate(create_params, nvmap_fd) == Nvidia::NvResult::Success,
             VI::ResultOperationFailed);

    // Assign the output handle.
    *out_nv_map_handle = create_params.handle;

    // We succeeded.
    R_SUCCEED();
}

Result FreeNvMapHandle(Nvidia::Devices::nvmap& nvmap, uint32_t handle, Nvidia::DeviceFD nvmap_fd) {
    // Free the handle.
    Nvidia::Devices::nvmap::IocFreeParams free_params{
        .handle = handle,
    };
    R_UNLESS(nvmap.IocFree(free_params, nvmap_fd) == Nvidia::NvResult::Success,
             VI::ResultOperationFailed);

    // We succeeded.
    R_SUCCEED();
}

Result AllocNvMapHandle(Nvidia::Devices::nvmap& nvmap, uint32_t handle, Common::ProcessAddress buffer,
                        uint32_t size, Nvidia::DeviceFD nvmap_fd) {
    // Assign the allocated memory to the handle.
    Nvidia::Devices::nvmap::IocAllocParams alloc_params{
        .handle = handle,
        .heap_mask = 0,
        .flags = {},
        .align = 0,
        .kind = 0,
        .address = buffer.GetValue(),
    };
    R_UNLESS(nvmap.IocAlloc(alloc_params, nvmap_fd) == Nvidia::NvResult::Success,
             VI::ResultOperationFailed);

    // We succeeded.
    R_SUCCEED();
}

Result AllocateHandleForBuffer(uint32_t* out_handle, Nvidia::Module& nvdrv, Nvidia::DeviceFD nvmap_fd,
                               Common::ProcessAddress buffer, uint32_t size) {
    // Get the nvmap device.
    auto nvmap = nvdrv.GetDevice<Nvidia::Devices::nvmap>(nvmap_fd);
    ASSERT(nvmap != nullptr);

    // Create a handle.
    R_TRY(CreateNvMapHandle(out_handle, *nvmap, size, nvmap_fd));

    // Ensure we maintain a clean state on failure.
    ON_RESULT_FAILURE {
        R_ASSERT(FreeNvMapHandle(*nvmap, *out_handle, nvmap_fd));
    };

    // Assign the allocated memory to the handle.
    R_RETURN(AllocNvMapHandle(*nvmap, *out_handle, buffer, size, nvmap_fd));
}

void FreeHandle(uint32_t handle, Nvidia::Module& nvdrv, Nvidia::DeviceFD nvmap_fd) {
    auto nvmap = nvdrv.GetDevice<Nvidia::Devices::nvmap>(nvmap_fd);
    ASSERT(nvmap != nullptr);

    R_ASSERT(FreeNvMapHandle(*nvmap, handle, nvmap_fd));
}

constexpr auto SharedBufferBlockLinearFormat = android::PixelFormat::Rgba8888;
constexpr uint32_t SharedBufferBlockLinearBpp = 4;

constexpr uint32_t SharedBufferBlockLinearWidth = 1280;
constexpr uint32_t SharedBufferBlockLinearHeight = 768;
constexpr uint32_t SharedBufferBlockLinearStride =
    SharedBufferBlockLinearWidth * SharedBufferBlockLinearBpp;

constexpr uint32_t SharedBufferNumCaptureSlots = 3;
constexpr uint32_t SharedBufferSlotsPerSession = 2;
constexpr uint32_t SharedBufferNumSlots = 7;

constexpr uint32_t SharedBufferWidth = 1280;
constexpr uint32_t SharedBufferHeight = 720;
constexpr uint32_t SharedBufferAsync = false;

constexpr uint32_t SharedBufferSlotSize =
    SharedBufferBlockLinearWidth * SharedBufferBlockLinearHeight * SharedBufferBlockLinearBpp;
constexpr uint32_t SharedBufferSize = SharedBufferSlotSize * SharedBufferNumSlots;

constexpr SharedMemoryPoolLayout SharedBufferPoolLayout = [] {
    SharedMemoryPoolLayout layout{};
    layout.num_slots = SharedBufferNumSlots;

    for (uint32_t i = 0; i < SharedBufferNumSlots; i++) {
        layout.slots[i].buffer_offset = i * SharedBufferSlotSize;
        layout.slots[i].size = SharedBufferSlotSize;
        layout.slots[i].width = SharedBufferWidth;
        layout.slots[i].height = SharedBufferHeight;
    }

    return layout;
}();

constexpr uint32_t GetCaptureSlot(CaptureKind kind) {
    return static_cast<uint32_t>(kind);
}
static_assert(static_cast<uint32_t>(CaptureKind::CallerApplet) + 1 == SharedBufferNumCaptureSlots);

constexpr uint32_t GetPresentationSlot(uint32_t producer_slot) {
    return SharedBufferNumCaptureSlots + producer_slot;
}

constexpr uint32_t ColorOpaqueBlackRgba32 = 0xFF000000;

template <typename F>
void ForEachPoolChunk(Core::System& system, Kernel::KPageGroup& page_group, uint64_t offset, uint64_t size,
                      F&& writer) {
    const uint64_t range_end = offset + size;
    uint64_t pool_pos = 0;

    for (auto& block : page_group) {
        const uint64_t block_begin = pool_pos;
        const uint64_t block_end = block_begin + block.GetSize();
        pool_pos = block_end;

        if (block_end <= offset) {
            continue;
        }
        if (block_begin >= range_end) {
            break;
        }

        const uint64_t chunk_begin = (std::max)(block_begin, offset);
        const uint64_t chunk_end = (std::min)(block_end, range_end);
        const uint64_t chunk_size = chunk_end - chunk_begin;
        uint8_t* const dst = system.DeviceMemory().GetPointer<uint8_t>(block.GetAddress()) +
                        (chunk_begin - block_begin);

        writer(dst, chunk_begin - offset, chunk_size);
        system.GetVideo().InvalidateMemory(dst, chunk_size);
    }
}

void MakeGraphicBuffer(android::BufferQueueProducer& producer, uint32_t producer_slot, uint32_t pool_slot,
                       uint32_t handle) {
    auto buffer = std::make_shared<android::NvGraphicBuffer>();
    buffer->width = SharedBufferWidth;
    buffer->height = SharedBufferHeight;
    buffer->stride = SharedBufferBlockLinearStride;
    buffer->format = SharedBufferBlockLinearFormat;
    buffer->external_format = SharedBufferBlockLinearFormat;
    buffer->buffer_id = handle;
    buffer->offset = pool_slot * SharedBufferSlotSize;
    ASSERT(producer.SetPreallocatedBuffer(producer_slot, buffer) == android::Status::NoError);
}

} // namespace

SharedBufferManager::SharedBufferManager(Core::System& system, Container& container,
                                         std::shared_ptr<Nvidia::Module> nvdrv)
    : m_system(system), m_container(container), m_nvdrv(std::move(nvdrv)) {}

SharedBufferManager::~SharedBufferManager() = default;

Result SharedBufferManager::CreateSession(Kernel::KProcess* owner_process, uint64_t* out_buffer_id,
                                          uint64_t* out_layer_handle, uint64_t display_id,
                                          bool enable_blending) {
    std::scoped_lock lk{m_guard};

    // Ensure we haven't already created.
    const uint64_t aruid = owner_process->GetProcessId();
    R_UNLESS(!m_sessions.contains(aruid), VI::ResultPermissionDenied);

    // Allocate memory for the shared buffer if needed.
    if (!m_buffer_page_group) {
        R_TRY(AllocateSharedBufferMemory(std::addressof(m_buffer_page_group), m_system,
                                         SharedBufferSize));

        // Record buffer id.
        m_buffer_id = m_next_buffer_id++;

        // Record display id.
        m_display_id = display_id;

        // Capture slots start as opaque black, matching Eden/Horizon transition-buffer behavior.
        for (uint32_t slot = 0; slot < SharedBufferNumCaptureSlots; slot++) {
            ForEachPoolChunk(m_system, *m_buffer_page_group, uint64_t{slot} * SharedBufferSlotSize,
                             SharedBufferSlotSize, [](uint8_t* dst, uint64_t, uint64_t length) {
                                 std::fill_n(reinterpret_cast<uint32_t*>(dst), length / sizeof(uint32_t),
                                             ColorOpaqueBlackRgba32);
                             });
        }
    }

    // Map into process.
    Common::ProcessAddress map_address{};
    R_TRY(MapSharedBufferIntoProcessAddressSpace(std::addressof(map_address), m_buffer_page_group,
                                                 owner_process, m_system));

    // Create new session.
    auto [it, was_emplaced] = m_sessions.emplace(aruid, SharedBufferSession{});
    auto& session = it->second;

    auto& container = m_nvdrv->GetContainer();
    session.session_id = container.OpenSession(owner_process);
    session.nvmap_fd = m_nvdrv->Open("/dev/nvmap", session.session_id);

    // Create an nvmap handle for the buffer and assign the memory to it.
    R_TRY(AllocateHandleForBuffer(std::addressof(session.buffer_nvmap_handle), *m_nvdrv,
                                  session.nvmap_fd, map_address, SharedBufferSize));

    // Create and open a layer for the display.
    int32_t producer_binder_id;
    R_TRY(m_container.CreateStrayLayer(std::addressof(producer_binder_id),
                                       std::addressof(session.layer_id), display_id));

    // Configure blending.
    R_ASSERT(m_container.SetLayerBlending(session.layer_id, enable_blending));

    // Get the producer and set preallocated buffers.
    std::shared_ptr<android::BufferQueueProducer> producer;
    R_TRY(m_container.GetLayerProducerHandle(std::addressof(producer), session.layer_id));
    for (uint32_t i = 0; i < SharedBufferSlotsPerSession; i++) {
        MakeGraphicBuffer(*producer, i, GetPresentationSlot(i), session.buffer_nvmap_handle);
    }

    // Assign outputs.
    *out_buffer_id = m_buffer_id;
    *out_layer_handle = session.layer_id;

    // We succeeded.
    R_SUCCEED();
}

void SharedBufferManager::DestroySession(Kernel::KProcess* owner_process) {
    std::scoped_lock lk{m_guard};

    if (m_buffer_id == 0) {
        return;
    }

    const uint64_t aruid = owner_process->GetProcessId();
    const auto it = m_sessions.find(aruid);
    if (it == m_sessions.end()) {
        return;
    }

    auto& session = it->second;

    // Destroy the layer.
    m_container.DestroyStrayLayer(session.layer_id);

    // Close nvmap handle.
    FreeHandle(session.buffer_nvmap_handle, *m_nvdrv, session.nvmap_fd);

    // Close nvmap device.
    m_nvdrv->Close(session.nvmap_fd);

    // Close session.
    auto& container = m_nvdrv->GetContainer();
    container.CloseSession(session.session_id);

    // Erase.
    m_sessions.erase(it);
}

Result SharedBufferManager::GetSharedBufferMemoryHandleId(uint64_t* out_buffer_size,
                                                          int32_t* out_nvmap_handle,
                                                          SharedMemoryPoolLayout* out_pool_layout,
                                                          uint64_t buffer_id,
                                                          uint64_t applet_resource_user_id) {
    std::scoped_lock lk{m_guard};

    R_UNLESS(m_buffer_id > 0, VI::ResultNotFound);
    R_UNLESS(buffer_id == m_buffer_id, VI::ResultNotFound);
    R_UNLESS(m_sessions.contains(applet_resource_user_id), VI::ResultNotFound);

    *out_pool_layout = SharedBufferPoolLayout;
    *out_buffer_size = SharedBufferSize;
    *out_nvmap_handle = m_sessions[applet_resource_user_id].buffer_nvmap_handle;

    R_SUCCEED();
}

Result SharedBufferManager::AcquireSharedFrameBuffer(android::Fence* out_fence,
                                                     std::array<int32_t, 4>& out_slot_indexes,
                                                     int64_t* out_target_slot, uint64_t layer_id) {
    // Get the producer.
    std::shared_ptr<android::BufferQueueProducer> producer;
    R_TRY(m_container.GetLayerProducerHandle(std::addressof(producer), layer_id));

    // Get the next buffer from the producer.
    int32_t slot;
    R_UNLESS(producer->DequeueBuffer(std::addressof(slot), out_fence, SharedBufferAsync != 0,
                                     SharedBufferWidth, SharedBufferHeight,
                                     SharedBufferBlockLinearFormat, 0) == android::Status::NoError,
             VI::ResultOperationFailed);

    // Assign remaining outputs.
    *out_target_slot = static_cast<int64_t>(GetPresentationSlot(static_cast<uint32_t>(slot)));
    out_slot_indexes = {static_cast<int32_t>(GetPresentationSlot(0)),
                        static_cast<int32_t>(GetPresentationSlot(1)), -1, -1};

    // We succeeded.
    R_SUCCEED();
}

Result SharedBufferManager::PresentSharedFrameBuffer(android::Fence fence,
                                                     Common::Rectangle<int32_t> crop_region,
                                                     uint32_t transform, int32_t swap_interval, uint64_t layer_id,
                                                     int64_t slot) {
    // Get the producer.
    std::shared_ptr<android::BufferQueueProducer> producer;
    R_TRY(m_container.GetLayerProducerHandle(std::addressof(producer), layer_id));

    const int64_t producer_slot = slot - static_cast<int64_t>(SharedBufferNumCaptureSlots);
    R_UNLESS(producer_slot >= 0 && producer_slot < SharedBufferSlotsPerSession,
             VI::ResultOperationFailed);

    // Request to queue the buffer.
    std::shared_ptr<android::GraphicBuffer> buffer;
    R_UNLESS(producer->RequestBuffer(static_cast<int32_t>(producer_slot), std::addressof(buffer)) ==
                 android::Status::NoError,
             VI::ResultOperationFailed);

    ON_RESULT_FAILURE {
        producer->CancelBuffer(static_cast<int32_t>(producer_slot), fence);
    };

    // Queue the buffer to the producer.
    android::QueueBufferInput input{};
    android::QueueBufferOutput output{};
    input.crop = crop_region;
    input.fence = fence;
    input.transform = static_cast<android::NativeWindowTransform>(transform);
    input.swap_interval = swap_interval;
    R_UNLESS(producer->QueueBuffer(static_cast<int32_t>(producer_slot), input, std::addressof(output)) ==
                 android::Status::NoError,
             VI::ResultOperationFailed);

    // We succeeded.
    R_SUCCEED();
}

Result SharedBufferManager::CancelSharedFrameBuffer(uint64_t layer_id, int64_t slot) {
    // Get the producer.
    std::shared_ptr<android::BufferQueueProducer> producer;
    R_TRY(m_container.GetLayerProducerHandle(std::addressof(producer), layer_id));

    const int64_t producer_slot = slot - static_cast<int64_t>(SharedBufferNumCaptureSlots);
    R_UNLESS(producer_slot >= 0 && producer_slot < SharedBufferSlotsPerSession,
             VI::ResultOperationFailed);

    // Cancel.
    producer->CancelBuffer(static_cast<int32_t>(producer_slot), android::Fence::NoFence());

    // We succeeded.
    R_SUCCEED();
}

Result SharedBufferManager::GetSharedFrameBufferAcquirableEvent(Kernel::KReadableEvent** out_event,
                                                                uint64_t layer_id) {
    // Get the producer.
    std::shared_ptr<android::BufferQueueProducer> producer;
    R_TRY(m_container.GetLayerProducerHandle(std::addressof(producer), layer_id));

    // Set the event.
    *out_event = producer->GetNativeHandle({});

    // We succeeded.
    R_SUCCEED();
}

Result SharedBufferManager::WriteAppletCaptureBuffer(bool* out_was_written, int32_t* out_layer_index,
                                                       CaptureKind kind) {
    std::scoped_lock lk{m_guard};
    R_UNLESS(m_buffer_page_group != nullptr, VI::ResultNotFound);

    IVideo& video = m_system.GetVideo();
    const uint32_t capture_size = video.GetAppletCaptureBuffer(nullptr, 0);
    const uint32_t slot = GetCaptureSlot(kind);

    if (capture_size < SharedBufferSlotSize) {
        *out_was_written = false;
        *out_layer_index = static_cast<int32_t>(slot);
        R_SUCCEED();
    }

    std::vector<uint8_t> capture_buffer(capture_size);
    video.GetAppletCaptureBuffer(capture_buffer.data(), capture_size);

    ForEachPoolChunk(m_system, *m_buffer_page_group, uint64_t{slot} * SharedBufferSlotSize,
                     SharedBufferSlotSize, [&](uint8_t* dst, uint64_t src_offset, uint64_t length) {
                         std::memcpy(dst, capture_buffer.data() + src_offset, length);
                     });

    *out_was_written = true;
    *out_layer_index = static_cast<int32_t>(slot);
    R_SUCCEED();
}

Result SharedBufferManager::ClearAppletCaptureBuffer(int32_t layer_index, uint32_t color) {
    std::scoped_lock lk{m_guard};
    R_UNLESS(m_buffer_page_group != nullptr, VI::ResultNotFound);

    if (layer_index < 0 || layer_index >= static_cast<int32_t>(SharedBufferNumCaptureSlots)) {
        LOG_WARNING(Service_VI, "Couldn't clear non-capture slot {}", layer_index);
        R_SUCCEED();
    }

    ForEachPoolChunk(m_system, *m_buffer_page_group,
                     uint64_t{static_cast<uint32_t>(layer_index)} * SharedBufferSlotSize,
                     SharedBufferSlotSize, [&](uint8_t* dst, uint64_t, uint64_t length) {
                         ASSERT(length % sizeof(uint32_t) == 0);
                         std::fill_n(reinterpret_cast<uint32_t*>(dst), length / sizeof(uint32_t), color);
                     });

    R_SUCCEED();
}

} // namespace Service::VI
