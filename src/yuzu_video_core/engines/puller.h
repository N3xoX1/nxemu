// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <vector>
#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/engine_interface.h"

namespace VideoCapture {
class StateAccess;
}

namespace Core {
class System;
}

namespace Tegra {
class GPU;
class MemoryManager;
class DmaPusher;

enum class EngineID {
    FERMI_TWOD_A = 0x902D, // 2D Engine
    MAXWELL_B = 0xB197,    // 3D Engine
    KEPLER_COMPUTE_B = 0xB1C0,
    KEPLER_INLINE_TO_MEMORY_B = 0xA140,
    MAXWELL_DMA_COPY_A = 0xB0B5,
    AMPERE_B = 0xC797,
    AMPERE_COMPUTE_B = 0xC7C0,
    AMPERE_DMA_COPY_B = 0xC7B5,
};

namespace Control {
struct ChannelState;
}
} // namespace Tegra

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra::Engines {

class Puller final {
public:
    friend class ::VideoCapture::StateAccess;
    struct MethodCall {
        uint32_t method{};
        uint32_t argument{};
        uint32_t subchannel{};
        uint32_t method_count{};

        explicit MethodCall(uint32_t method_, uint32_t argument_, uint32_t subchannel_ = 0, uint32_t method_count_ = 0)
            : method(method_), argument(argument_), subchannel(subchannel_),
              method_count(method_count_) {}

        [[nodiscard]] bool IsLastCall() const {
            return method_count <= 1;
        }
    };

    enum class FenceOperation : uint32_t {
        Acquire = 0,
        Increment = 1,
    };

    union FenceAction {
        uint32_t raw;
        BitField<0, 1, FenceOperation> op;
        BitField<8, 24, uint32_t> syncpoint_id;
    };

    explicit Puller(GPU& gpu_, MemoryManager& memory_manager_, DmaPusher& dma_pusher,
                    Control::ChannelState& channel_state);
    ~Puller();

    /// True while a Switch 2 channel waits on a semaphore the CPU or another channel releases
    [[nodiscard]] bool HasPendingAcquire() const {
        return pending_acquire.has_value();
    }
    [[nodiscard]] bool CanResumeAcquire();
    /// Clears the pending acquire once it is met, false while the channel has to keep waiting
    [[nodiscard]] bool ResumeAcquire();

    void CallMethod(const MethodCall& method_call);

    void CallMultiMethod(uint32_t method, uint32_t subchannel, const uint32_t* base_start, uint32_t amount,
                         uint32_t methods_pending);

    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    void CallPullerMethod(const MethodCall& method_call);

    void CallEngineMethod(const MethodCall& method_call);

    void CallEngineMultiMethod(uint32_t method, uint32_t subchannel, const uint32_t* base_start, uint32_t amount,
                               uint32_t methods_pending);

private:
    Tegra::GPU& gpu;

    MemoryManager& memory_manager;
    DmaPusher& dma_pusher;
    Control::ChannelState& channel_state;
    VideoCore::RasterizerInterface* rasterizer = nullptr;

    static constexpr std::size_t NUM_REGS = 0x800;
    struct Regs {
        static constexpr size_t NUM_REGS = 0x40;

        union {
            struct {
                INSERT_PADDING_WORDS_NOINIT(0x4);
                struct {
                    uint32_t address_high;
                    uint32_t address_low;

                    [[nodiscard]] GPUVAddr SemaphoreAddress() const {
                        return static_cast<GPUVAddr>((static_cast<GPUVAddr>(address_high) << 32) |
                                                     address_low);
                    }
                } semaphore_address;

                uint32_t semaphore_sequence;
                uint32_t semaphore_trigger;
                INSERT_PADDING_WORDS_NOINIT(0xC);

                // The pusher and the puller share the reference counter, the pusher only has read
                // access
                uint32_t reference_count;
                INSERT_PADDING_WORDS_NOINIT(0x5);

                uint32_t semaphore_acquire;
                uint32_t semaphore_release;
                uint32_t fence_value;
                FenceAction fence_action;
                INSERT_PADDING_WORDS_NOINIT(0xE2);

                // Puller state
                uint32_t acquire_mode;
                uint32_t acquire_source;
                uint32_t acquire_active;
                uint32_t acquire_timeout;
                uint32_t acquire_value;
            };
            std::array<uint32_t, NUM_REGS> reg_array;
        };
    } regs{};

    void ProcessBindMethod(const MethodCall& method_call);
    void ProcessFenceActionMethod();
    void ProcessSemaphoreAcquire();
    void ProcessSemaphoreRelease();
    void ProcessSemaphoreTriggerMethod();
    void ProcessAmpereSemaphoreExecute(uint32_t argument);
    void ReleaseAmpereSemaphore(GPUVAddr address, uint32_t payload, bool has_timestamp);
    void SuspendOnAcquire(GPUVAddr address, uint32_t value, uint32_t operation);
    [[nodiscard]] uint32_t ReadSemaphoreWord(GPUVAddr address) const;
    [[nodiscard]] bool ExecuteMethodOnEngine(uint32_t method);

    /// Mapping of command subchannels to their bound engine ids
    std::array<EngineID, 8> bound_engines{};

    enum class GpuSemaphoreOperation {
        AcquireEqual = 0x1,
        WriteLong = 0x2,
        AcquireGequal = 0x4,
        AcquireMask = 0x8,
    };

    struct PendingAcquire {
        GPUVAddr address;
        uint32_t value;
        GpuSemaphoreOperation operation;
        std::chrono::steady_clock::time_point since;
        bool reported;

        [[nodiscard]] bool Matches(uint32_t word) const;
    };
    std::optional<PendingAcquire> pending_acquire;

    [[nodiscard]] bool IsAcquireMet(const PendingAcquire& acquire) const;

#define ASSERT_REG_POSITION(field_name, position)                                                  \
    static_assert(offsetof(Regs, field_name) == position * 4,                                      \
                  "Field " #field_name " has invalid position")

    ASSERT_REG_POSITION(semaphore_address, 0x4);
    ASSERT_REG_POSITION(semaphore_sequence, 0x6);
    ASSERT_REG_POSITION(semaphore_trigger, 0x7);
    ASSERT_REG_POSITION(reference_count, 0x14);
    ASSERT_REG_POSITION(semaphore_acquire, 0x1A);
    ASSERT_REG_POSITION(semaphore_release, 0x1B);
    ASSERT_REG_POSITION(fence_value, 0x1C);
    ASSERT_REG_POSITION(fence_action, 0x1D);

    ASSERT_REG_POSITION(acquire_mode, 0x100);
    ASSERT_REG_POSITION(acquire_source, 0x101);
    ASSERT_REG_POSITION(acquire_active, 0x102);
    ASSERT_REG_POSITION(acquire_timeout, 0x103);
    ASSERT_REG_POSITION(acquire_value, 0x104);

#undef ASSERT_REG_POSITION
};

} // namespace Tegra::Engines
