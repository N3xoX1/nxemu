// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nxemu-module-spec/video.h>

#include "yuzu_common/logging/log.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/switch2/gpu_session.h"
#include "core/hle/service/switch2/switch2_ipc.h"

namespace Service::Switch2 {

namespace {

void ReplyU64s(HLERequestContext& ctx, std::initializer_list<uint64_t> values) {
    std::vector<uint32_t> words;
    for (const uint64_t value : values) {
        words.push_back(static_cast<uint32_t>(value));
        words.push_back(static_cast<uint32_t>(value >> 32));
    }
    TipcReplyWords(ctx, words);
}

} // namespace

namespace {

std::shared_ptr<Nvidia::Module> GetNvdrvModule(Core::System& system) {
    return system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true)->GetModule();
}

} // namespace

IGpuSession::IGpuSession(Core::System& system_)
    : ServiceFramework{system_, "nx2:gpu"}, m_context{system_, "nx2:gpu"},
      m_nvdrv{GetNvdrvModule(system_)},
      m_gpu_memory{m_nvdrv->GetContainer().GetSwitch2GpuMemory()} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &IGpuSession::Handshake, "Handshake"},
        {11, &IGpuSession::GetIdRange, "GetIdRange"},
        {12, &IGpuSession::GetIdEvent, "GetIdEvent"},
        {21, &IGpuSession::Start, "Start"},
        {22, &IGpuSession::OpenSubSession, "OpenSubSession"},
        {23, &IGpuSession::StubReplyZeroed, "Unknown23"},
        {24, &IGpuSession::StubReplyZeroed, "Unknown24"},
        {25, &IGpuSession::StubReplyZeroed, "Unknown25"},
        {33, &IGpuSession::GetAddressSpaceCount, "GetAddressSpaceCount"},
        {34, &IGpuSession::StubReplyZeroed, "Unknown34"},
        {41, &IGpuSession::CreateGraphicsDevice, "CreateGraphicsDevice"},
        {42, &IGpuSession::DestroyGraphicsDevice, "DestroyGraphicsDevice"},
        {51, &IGpuSession::StubReplyZeroed, "Unknown51"},
        {101, &IGpuSession::CreateGpuAccessibleMemory, "CreateGpuAccessibleMemory"},
        {102, &IGpuSession::DestroyGpuAccessibleMemory, "DestroyGpuAccessibleMemory"},
        {211, &IGpuSession::MapGpuMemory, "NormalMapGpuMemory4K"},
        {212, &IGpuSession::ModifyMemoryKind, "NormalModifyMemoryKind4K"},
        {213, &IGpuSession::UnmapGpuMemory, "NormalUnmapGpuMemory4K"},
        {214, &IGpuSession::CompleteJob<11>, "CreateSparseRegion"},
        {215, &IGpuSession::UnmapGpuMemory, "DestroySparseRegion"},
        {216, &IGpuSession::ExecuteSparseMapRequests, "ExecuteSparseMapRequests"},
        {201, &IGpuSession::GetUserPartition, "GetUserPartition"},
        {202, &IGpuSession::GetGsvPartition, "GetGsvPartition"},
        {203, &IGpuSession::GetVaRange, "GetVaRange"},
    };
    // clang-format on
    RegisterHandlersTipc(functions);
}

IGpuSession::~IGpuSession() {
    for (Kernel::KEvent* event : m_events) {
        if (event != nullptr) {
            m_context.CloseEvent(event);
        }
    }
}

void IGpuSession::Handshake(HLERequestContext& ctx) {
    TipcHandshake(ctx);
}

Kernel::KEvent* IGpuSession::EventFor(uint32_t id) {
    Kernel::KEvent*& event = m_events[id % EVENT_ID_COUNT];
    if (event == nullptr) {
        event = m_context.CreateEvent(fmt::format("nx2:gpu:Event{}", id % EVENT_ID_COUNT));
    }
    return event;
}

void IGpuSession::GetIdRange(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {0, EVENT_ID_COUNT - 1});
}

void IGpuSession::GetIdEvent(HLERequestContext& ctx) {
    const uint32_t id = ctx.CommandBuffer()[2];
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(EventFor(id)->GetReadableEvent());
}

// The SDK waits on the id's event after starting an operation; nothing runs here, so it completes at once.
void IGpuSession::Start(HLERequestContext& ctx) {
    EventFor(ctx.CommandBuffer()[2])->Signal();
    TipcReplyWords(ctx, {});
}

void IGpuSession::OpenSubSession(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::static_pointer_cast<IGpuSession>(shared_from_this()));
}

void IGpuSession::GetAddressSpaceCount(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {1});
}

// 41(name uint64_t, flags uint64_t, debug label uint64_t): a device id later NvRm calls name; 0 is not valid.
void IGpuSession::CreateGraphicsDevice(HLERequestContext& ctx) {
    for (uint32_t id = 1; id < m_devices.size(); ++id) {
        if (!m_devices[id]) {
            m_devices[id] = true;
            TipcReplyWords(ctx, {id});
            return;
        }
    }
    TipcReplyResult(ctx, Kernel::ResultOutOfResource);
}

void IGpuSession::DestroyGraphicsDevice(HLERequestContext& ctx) {
    const uint32_t id = ctx.CommandBuffer()[2] & 0xff;
    const bool existed = id < m_devices.size() && std::exchange(m_devices[id], false);
    TipcReplyResult(ctx, existed ? ResultSuccess : Kernel::ResultNotFound);
}

// Read either as (start, size) or (min, max); both describe the same range here.
void IGpuSession::GetUserPartition(HLERequestContext& ctx) {
    ReplyU64s(ctx, {GPU_VA_START, GPU_VA_END - GPU_VA_START});
}

// An empty partition is min > max; (0, 0) reads as a one-byte partition at address 0.
void IGpuSession::GetGsvPartition(HLERequestContext& ctx) {
    ReplyU64s(ctx, {~0ULL, 0});
}

// A kind (0 is none) and the range of the in-process VirtualMachine that serves AllocSpace.
void IGpuSession::GetVaRange(HLERequestContext& ctx) {
    constexpr uint64_t VIRTUAL_MACHINE_KIND = 1;
    ReplyU64s(ctx, {VIRTUAL_MACHINE_KIND, GPU_VA_START, GPU_VA_END - GPU_VA_START});
}

// Jobs name a slot whose event (command 12) the SDK waits on; nothing runs here, so they complete at once.
template <size_t JobSlotWord>
void IGpuSession::CompleteJob(HLERequestContext& ctx) {
    EventFor(ctx.CommandBuffer()[JobSlotWord])->Signal();
    TipcReplyWords(ctx, {});
}

// 101(first address uint64_t, last address uint64_t, flags...), after svc 0x80 made the memory GPU accessible.
void IGpuSession::CreateGpuAccessibleMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint64_t first = MakeU64(words[2], words[3]);
    const uint64_t last = MakeU64(words[4], words[5]);
    const uint64_t size = last - first + 1;
    const uint32_t handle = m_next_memory_handle++;
    m_memory[handle] = {first, size};
    m_gpu_memory.Map(first, first, size);
    TipcReplyWords(ctx, {handle});
}

// 211(address space, first uint64_t, last uint64_t, memory handle, offset uint64_t, ..., job slot at word 17).
void IGpuSession::MapGpuMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint64_t first = MakeU64(words[3], words[4]);
    const uint64_t last = MakeU64(words[5], words[6]);
    const uint32_t handle = words[7];
    const uint64_t offset = MakeU64(words[8], words[9]);
    MapMemory(first, last - first + 1, handle, offset);
    EventFor(words[17])->Signal();
    TipcReplyWords(ctx, {});
}

void IGpuSession::MapMemory(uint64_t gpu_address, uint64_t size, uint32_t handle, uint64_t offset) {
    const auto memory = m_memory.find(handle);
    if (memory == m_memory.end() || offset > memory->second.size || size > memory->second.size - offset) {
        LOG_WARNING(Service, "nx2:gpu map of [{:#x}, +{:#x}] to unknown memory {} at {:#x}", gpu_address, size, handle, offset);
        return;
    }
    m_gpu_memory.Map(gpu_address, memory->second.address + offset, size);
}

// 213(address space, first uint64_t, last uint64_t, job slot).
void IGpuSession::UnmapGpuMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint64_t first = MakeU64(words[3], words[4]);
    const uint64_t last = MakeU64(words[5], words[6]);
    m_gpu_memory.Unmap(first, last - first + 1);
    EventFor(words[8])->Signal();
    TipcReplyWords(ctx, {});
}

// 102(memory handle, job slot).
void IGpuSession::DestroyGpuAccessibleMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    if (const auto memory = m_memory.find(words[2]); memory != m_memory.end()) {
        m_gpu_memory.Unmap(memory->second.address, memory->second.size);
        m_memory.erase(memory);
    }
    EventFor(words[3])->Signal();
    TipcReplyWords(ctx, {});
}

// 212(address space, first uint64_t, last uint64_t, wanted kind, fallback kind, sync flag, job slot) replies with
// the kind applied. Kinds do not matter to the emulated GPU, so the wanted one is.
void IGpuSession::ModifyMemoryKind(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t wanted_kind = words[7] & 0xff;
    EventFor(words[10])->Signal();
    TipcReplyWords(ctx, {wanted_kind});
}

// 216: an A buffer of requests whose kinds go to the B buffer; word 14 is the job slot. Each maps a part
// of a region 214 created to memory, or unmaps it when the memory handle is 0. A game can map the same
// memory at several addresses, each with its own kind. The reply is the number of requests done.
void IGpuSession::ExecuteSparseMapRequests(HLERequestContext& ctx) {
    struct SparseMapRequest {
        uint64_t gpu_address;
        uint64_t size;
        uint8_t no_write;
        uint8_t cacheable;
        uint8_t unknown_12;
        uint8_t kind;
        uint8_t fallback_kind;
        uint8_t unknown_15;
        uint16_t padding_16;
        uint32_t memory_handle;
        uint32_t padding_1c;
        uint64_t offset;
    };
    static_assert(sizeof(SparseMapRequest) == 40);

    const std::span<const uint8_t> data =
        ctx.BufferDescriptorA().empty() ? std::span<const uint8_t>{} : ctx.ReadBufferA(0);
    const size_t count = data.size() / sizeof(SparseMapRequest);
    std::vector<uint8_t> kinds(count);
    for (size_t i = 0; i < count; ++i) {
        SparseMapRequest request;
        std::memcpy(&request, data.data() + i * sizeof(request), sizeof(request));
        kinds[i] = request.kind;
        if (request.memory_handle != 0) {
            MapMemory(request.gpu_address, request.size, request.memory_handle, request.offset);
        } else {
            m_gpu_memory.Unmap(request.gpu_address, request.size);
        }
    }
    if (!ctx.BufferDescriptorB().empty() && count != 0) {
        ctx.WriteBufferB(kinds.data(), kinds.size(), 0);
    }
    EventFor(ctx.CommandBuffer()[14])->Signal();
    ReplyU64s(ctx, {count});
}

} // namespace Service::Switch2
