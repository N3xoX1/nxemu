// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>

#include "core/hle/service/nvdrv/core/container.h"
#include "common/math_util.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "core/hle/service/nvnflinger/ui/fence.h"

namespace Kernel
{
class KPageGroup;
class KReadableEvent;
} // namespace Kernel

namespace Service::android
{
class BufferQueueProducer;
}

namespace Service::Nvidia
{
class Module;
}

union Result;

namespace Service::VI
{

class Container;

struct SharedMemorySlot
{
    uint64_t buffer_offset;
    uint64_t size;
    int32_t width;
    int32_t height;
};
static_assert(sizeof(SharedMemorySlot) == 0x18, "SharedMemorySlot has wrong size");

struct SharedMemoryPoolLayout
{
    int32_t num_slots;
    std::array<SharedMemorySlot, 0x10> slots;
};
static_assert(sizeof(SharedMemoryPoolLayout) == 0x188, "SharedMemoryPoolLayout has wrong size");

struct SharedBufferSession;

enum class CaptureKind : uint32_t
{
    LastApplication,
    LastForeground,
    CallerApplet,
};

class SharedBufferManager final
{
public:
    explicit SharedBufferManager(Core::System & system, Container & container, std::shared_ptr<Nvidia::Module> nvdrv);
    ~SharedBufferManager();

    Result CreateSession(Kernel::KProcess * owner_process, uint64_t * out_buffer_id, uint64_t * out_layer_handle, uint64_t display_id, bool enable_blending);
    void DestroySession(Kernel::KProcess * owner_process);
    bool IsUsed()
    {
        std::scoped_lock lk{m_guard};
        return !m_sessions.empty();
    }

    Result GetSharedBufferMemoryHandleId(uint64_t * out_buffer_size, int32_t * out_nvmap_handle, SharedMemoryPoolLayout * out_pool_layout, uint64_t buffer_id, uint64_t applet_resource_user_id);
    Result AcquireSharedFrameBuffer(android::Fence * out_fence, std::array<int32_t, 4> & out_slots, int64_t * out_target_slot, uint64_t layer_id);
    Result PresentSharedFrameBuffer(android::Fence fence, Common::Rectangle<int32_t> crop_region, uint32_t transform, int32_t swap_interval, uint64_t layer_id, int64_t slot);
    Result CancelSharedFrameBuffer(uint64_t layer_id, int64_t slot);
    Result GetSharedFrameBufferAcquirableEvent(Kernel::KReadableEvent ** out_event, uint64_t layer_id);

    Result WriteAppletCaptureBuffer(bool * out_was_written, int32_t * out_layer_index, CaptureKind kind);
    Result ClearAppletCaptureBuffer(int32_t layer_index, uint32_t color);

private:
    uint64_t m_next_buffer_id = 1;
    uint64_t m_display_id = 0;
    uint64_t m_buffer_id = 0;
    SharedMemoryPoolLayout m_pool_layout = {};
    std::map<uint64_t, SharedBufferSession> m_sessions;
    std::unique_ptr<Kernel::KPageGroup> m_buffer_page_group;

    std::mutex m_guard;
    Core::System & m_system;
    Container & m_container;
    const std::shared_ptr<Nvidia::Module> m_nvdrv;
};

struct SharedBufferSession
{
    Nvidia::DeviceFD nvmap_fd = {};
    Nvidia::NvCore::SessionId session_id = {};
    uint64_t layer_id = {};
    uint32_t buffer_nvmap_handle = 0;
};

} // namespace Service::VI
