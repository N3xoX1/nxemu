// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "video_settings.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/engines/puller.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace Tegra::Engines {

Puller::Puller(GPU& gpu_, MemoryManager& memory_manager_, DmaPusher& dma_pusher_,
               Control::ChannelState& channel_state_)
    : gpu{gpu_}, memory_manager{memory_manager_}, dma_pusher{dma_pusher_}, channel_state{
                                                                               channel_state_} {}

Puller::~Puller() = default;

void Puller::ProcessBindMethod(const MethodCall& method_call) {
    // Bind the current subchannel to the desired engine id.
    LOG_DEBUG(HW_GPU, "Binding subchannel {} to engine {}", method_call.subchannel,
              method_call.argument);
    const EngineID engine_id = static_cast<EngineID>(method_call.argument);
    bound_engines[method_call.subchannel] = engine_id;
    switch (engine_id) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.BindSubchannel(channel_state.fermi_2d.get(), method_call.subchannel,
                                  EngineTypes::Fermi2D);
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.BindSubchannel(channel_state.maxwell_3d.get(), method_call.subchannel,
                                  EngineTypes::Maxwell3D);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.BindSubchannel(channel_state.kepler_compute.get(), method_call.subchannel,
                                  EngineTypes::KeplerCompute);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.BindSubchannel(channel_state.maxwell_dma.get(), method_call.subchannel,
                                  EngineTypes::MaxwellDMA);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.BindSubchannel(channel_state.kepler_memory.get(), method_call.subchannel,
                                  EngineTypes::KeplerMemory);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine {:04X}", engine_id);
        break;
    }
}

void Puller::ProcessFenceActionMethod() {
    switch (regs.fence_action.op) {
    case Puller::FenceOperation::Acquire: {
        rasterizer->OnGuestSynchronization();
        // UNIMPLEMENTED_MSG("Channel Scheduling pending.");
        // A syncpoint the host has already reached needs no wait. Otherwise, without channel
        // scheduling, the pending fences are released as before.
        const Host1x::SyncpointManager& syncpoints = gpu.Host1x().GetSyncpointManager();
        // Not IsReadyHost, which fences passed at decode raise before the producing work is encoded
        if (syncpoints.IsCompleted(regs.fence_action.syncpoint_id, regs.fence_value)) {
            break;
        }
        // The guest value is raised once the producing GPU work is encoded earlier on
        // the same in-order host GPU queue. A GPU-side ordering barrier suffices without
        // stalling the GPU thread in WaitForFence(). Skip under Exact accuracy so strict
        // synchronous readback/fence semantics remain intact.
        if (!Settings::IsGpuReadbackExact() &&
            syncpoints.IsReadyGuest(regs.fence_action.syncpoint_id, regs.fence_value)) {
            rasterizer->Synchronize({VideoCommon::IR::SyncOperation::WaitForIdle});
            break;
        }
        rasterizer->ReleaseFences();
        break;
    }
    case Puller::FenceOperation::Increment:
        if (dma_pusher.SignalsFencesAtDecode())
        {
            rasterizer->Synchronize({VideoCommon::IR::SyncOperation::SignalAtDecode, regs.fence_action.syncpoint_id});
            break;
        }
        rasterizer->Synchronize({VideoCommon::IR::SyncOperation::Signal, regs.fence_action.syncpoint_id});
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented operation {}", regs.fence_action.op.Value());
        break;
    }
}

template <typename Condition>
bool Puller::IsSemaphoreReleased(Condition&& condition) {
    // Same as the syncpoints above: the work before the release is recorded earlier on the same
    // in-order host GPU queue, and only the write of the value to guest memory is pending.
    if (Settings::IsGpuReadbackExact()) {
        return false;
    }
    const std::optional<uint32_t> value =
        rasterizer->PendingSemaphoreValue(regs.semaphore_address.SemaphoreAddress());
    if (!value || !condition(*value)) {
        return false;
    }
    rasterizer->Synchronize({VideoCommon::IR::SyncOperation::WaitForIdle});
    return true;
}

void Puller::ProcessSemaphoreTriggerMethod() {
    const int semaphoreOperationMask = 0xF;
    const Puller::GpuSemaphoreOperation op =
        static_cast<GpuSemaphoreOperation>(regs.semaphore_trigger & semaphoreOperationMask);
    if (op == GpuSemaphoreOperation::WriteLong) {
        const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
        const uint32_t payload = regs.semaphore_sequence;
        rasterizer->Query({sequence_address, VideoCommon::QueryType::Payload,
                          VideoCommon::QueryPropertiesFlags::HasTimeout, payload, 0});
    } else {
        rasterizer->OnGuestSynchronization();
        do {
            const uint32_t word{memory_manager.Read<uint32_t>(regs.semaphore_address.SemaphoreAddress())};
            regs.acquire_source = true;
            regs.acquire_value = regs.semaphore_sequence;
            if (op == GpuSemaphoreOperation::AcquireEqual) {
                regs.acquire_active = true;
                regs.acquire_mode = false;
                if (word != regs.acquire_value && !IsSemaphoreReleased([&](uint32_t value) {
                        return value == regs.acquire_value;
                    })) {
                    rasterizer->ReleaseFences();
                    continue;
                }
            } else if (op == GpuSemaphoreOperation::AcquireGequal) {
                regs.acquire_active = true;
                regs.acquire_mode = true;
                if (word < regs.acquire_value && !IsSemaphoreReleased([&](uint32_t value) {
                        return value >= regs.acquire_value;
                    })) {
                    rasterizer->ReleaseFences();
                    continue;
                }
            } else if (op == GpuSemaphoreOperation::AcquireMask) {
                if (word && regs.semaphore_sequence == 0) {
                    rasterizer->ReleaseFences();
                    continue;
                }
            } else {
                LOG_ERROR(HW_GPU, "Invalid semaphore operation");
            }
        } while (false);
    }
}

void Puller::ProcessSemaphoreRelease() {
    const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
    const uint32_t payload = regs.semaphore_release;
    rasterizer->Query({sequence_address, VideoCommon::QueryType::Payload,
                      VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0});
}

void Puller::ProcessSemaphoreAcquire() {
    rasterizer->OnGuestSynchronization();
    uint32_t word = memory_manager.Read<uint32_t>(regs.semaphore_address.SemaphoreAddress());
    const uint32_t value = regs.semaphore_acquire;
    while (word != value) {
        if (memory_manager.GetPointer(regs.semaphore_address.SemaphoreAddress()) == nullptr)
            [[unlikely]] {
            // The guest unmapped the semaphore, as on exit: nothing can release it anymore
            LOG_WARNING(HW_GPU, "Semaphore acquire on unmapped memory 0x{:x}",
                        regs.semaphore_address.SemaphoreAddress());
            break;
        }
        regs.acquire_active = true;
        regs.acquire_value = value;
        if (IsSemaphoreReleased([value](uint32_t released) { return released == value; })) {
            break;
        }
        rasterizer->ReleaseFences();
        // The guest thread that releases the semaphore may be waiting for recorded work
        rasterizer->ServiceInPlaceWaits();
        // A CPU fault can be waiting for a deferred readback before releasing this semaphore.
        gpu.TickWork();
        word = memory_manager.Read<uint32_t>(regs.semaphore_address.SemaphoreAddress());
        // TODO(kemathe73) figure out how to do the acquire_timeout
        regs.acquire_mode = false;
        regs.acquire_source = false;
    }

    // CPU writes wait for a harvest: the commands after the acquire must see the ones made before the release
    rasterizer->InvalidateGPUCache();
}

/// Calls a GPU puller method.
void Puller::CallPullerMethod(const MethodCall& method_call) {
    regs.reg_array[method_call.method] = method_call.argument;
    const BufferMethods method = static_cast<BufferMethods>(method_call.method);

    switch (method) {
    case BufferMethods::BindObject: {
        ProcessBindMethod(method_call);
        break;
    }
    case BufferMethods::Nop:
    case BufferMethods::SemaphoreAddressHigh:
    case BufferMethods::SemaphoreAddressLow:
    case BufferMethods::SemaphoreSequencePayload:
    case BufferMethods::SyncpointPayload:
    case BufferMethods::WrcacheFlush:
        break;
    case BufferMethods::NonStallInterrupt:
        // Games push it right after a semaphore release so the host wakes CPU waiters.
        // That release already wrote memory, and HOS exposes no event for the interrupt.
        break;
    case BufferMethods::RefCnt:
        rasterizer->SignalReference();
        break;
    case BufferMethods::SyncpointOperation:
        ProcessFenceActionMethod();
        break;
    case BufferMethods::WaitForIdle:
        rasterizer->Synchronize({VideoCommon::IR::SyncOperation::WaitForIdle});
        break;
    case BufferMethods::SemaphoreOperation: {
        ProcessSemaphoreTriggerMethod();
        break;
    }
    case BufferMethods::MemOpA: {
        LOG_ERROR(HW_GPU, "Memory Operation A");
        break;
    }
    case BufferMethods::MemOpB: {
        // Implement this better.
        rasterizer->InvalidateGPUCache();
        break;
    }
    case BufferMethods::MemOpC:
    case BufferMethods::MemOpD: {
        LOG_ERROR(HW_GPU, "Memory Operation C,D");
        break;
    }
    case BufferMethods::SemaphoreAcquire: {
        ProcessSemaphoreAcquire();
        break;
    }
    case BufferMethods::SemaphoreRelease: {
        ProcessSemaphoreRelease();
        break;
    }
    case BufferMethods::Yield: {
        // TODO(Kmather73): Research and implement this method.
        LOG_ERROR(HW_GPU, "Special puller engine method Yield not implemented");
        break;
    }
    default:
        LOG_ERROR(HW_GPU, "Special puller engine method {:X} not implemented", method);
        break;
    }
}

/// Calls a GPU engine method.
void Puller::CallEngineMethod(const MethodCall& method_call) {
    const EngineID engine = bound_engines[method_call.subchannel];

    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        channel_state.fermi_2d->CallMethod(method_call.method, method_call.argument,
                                           method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_B:
        channel_state.maxwell_3d->CallMethod(method_call.method, method_call.argument,
                                             method_call.IsLastCall());
        break;
    case EngineID::KEPLER_COMPUTE_B:
        channel_state.kepler_compute->CallMethod(method_call.method, method_call.argument,
                                                 method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        channel_state.maxwell_dma->CallMethod(method_call.method, method_call.argument,
                                              method_call.IsLastCall());
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        channel_state.kepler_memory->CallMethod(method_call.method, method_call.argument,
                                                method_call.IsLastCall());
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU engine multivalue method.
void Puller::CallEngineMultiMethod(uint32_t method, uint32_t subchannel, const uint32_t* base_start, uint32_t amount,
                                   uint32_t methods_pending) {
    const EngineID engine = bound_engines[subchannel];

    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        channel_state.fermi_2d->CallMultiMethod(method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_B:
        channel_state.maxwell_3d->CallMultiMethod(method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        channel_state.kepler_compute->CallMultiMethod(method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        channel_state.maxwell_dma->CallMultiMethod(method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        channel_state.kepler_memory->CallMultiMethod(method, base_start, amount, methods_pending);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU method.
void Puller::CallMethod(const MethodCall& method_call) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method_call.method,
              method_call.subchannel);

    ASSERT(method_call.subchannel < bound_engines.size());

    if (ExecuteMethodOnEngine(method_call.method)) {
        CallEngineMethod(method_call);
    } else {
        CallPullerMethod(method_call);
    }
}

/// Calls a GPU multivalue method.
void Puller::CallMultiMethod(uint32_t method, uint32_t subchannel, const uint32_t* base_start, uint32_t amount,
                             uint32_t methods_pending) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method, subchannel);

    ASSERT(subchannel < bound_engines.size());

    if (ExecuteMethodOnEngine(method)) {
        CallEngineMultiMethod(method, subchannel, base_start, amount, methods_pending);
    } else {
        for (uint32_t i = 0; i < amount; i++) {
            CallPullerMethod(MethodCall{
                method,
                base_start[i],
                subchannel,
                methods_pending - i,
            });
        }
    }
}

void Puller::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

/// Determines where the method should be executed.
[[nodiscard]] bool Puller::ExecuteMethodOnEngine(uint32_t method) {
    const BufferMethods buffer_method = static_cast<BufferMethods>(method);
    return buffer_method >= BufferMethods::NonPullerMethods;
}

} // namespace Tegra::Engines
