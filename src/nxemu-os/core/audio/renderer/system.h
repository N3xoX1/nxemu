// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <span>

#include <nxemu-module-spec/audio.h>

#include "core/audio/renderer/behavior/behavior_info.h"
#include "core/audio/renderer/command/command_processing_time_estimator.h"
#include "core/audio/renderer/effect/effect_context.h"
#include "core/audio/renderer/memory/memory_pool_info.h"
#include "core/audio/renderer/mix/mix_context.h"
#include "core/audio/renderer/performance/performance_manager.h"
#include "core/audio/renderer/sink/sink_context.h"
#include "core/audio/renderer/splitter/splitter_context.h"
#include "core/audio/renderer/upsampler/upsampler_manager.h"
#include "core/audio/renderer/voice/voice_context.h"
#include "common/thread.h"
#include <cstdint>
#include "core/hle/service/audio/errors.h"

namespace Common {
class StateArchive;
}

namespace Core {
namespace Memory {
class Memory;
}
class System;
} // namespace Core

namespace Kernel {
class KEvent;
class KProcess;
class KTransferMemory;
} // namespace Kernel

namespace AudioCore {
struct AudioRendererParameterInternal;

namespace Renderer {
class CommandBuffer;

/**
 * Audio Renderer System, the main worker for audio rendering.
 */
class System {
    enum class State {
        Started = 0,
        Stopped = 2,
    };

public:
    explicit System(Core::System& core, Kernel::KEvent* adsp_rendered_event);

    /**
     * Calculate the total size required for all audio render workbuffers.
     *
     * @param params - Input parameters with the numbers of voices/mixes/sinks/etc.
     * @return Size (in bytes) required for the audio renderer.
     */
    static uint64_t GetWorkBufferSize(const AudioRendererParameterInternal& params);

    /**
     * Initialize the renderer system.
     * Allocates workbuffers and initializes everything to a default state, ready to receive a
     * RequestUpdate.
     *
     * @param params                  - Input parameters to initialize the system with.
     * @param transfer_memory         - Game-supplied memory for all workbuffers. Unused.
     * @param transfer_memory_size    - Size of the transfer memory. Unused.
     * @param process_handle          - Process handle, also used for memory.
     * @param applet_resource_user_id - Applet id for this renderer. Unused.
     * @param session_id              - Session id of this renderer.
     * @return Result code.
     */
    Result Initialize(const AudioRendererParameterInternal& params,
                      Kernel::KTransferMemory* transfer_memory, uint64_t transfer_memory_size,
                      Kernel::KProcess* process_handle, uint64_t applet_resource_user_id,
                      int32_t session_id);

    /**
     * Finalize the system.
     */
    void Finalize();

    /**
     * Free what the effects of this system hold. The DSP must be done with its commands.
     */
    void ReleaseEffects();

    /**
     * Start the system.
     */
    void Start();

    /**
     * Stop the system.
     */
    void Stop();

    /**
     * Update the system.
     *
     * @param input       - Inout buffer containing the update data.
     * @param performance - Optional buffer for writing back performance metrics.
     * @param output      - Output information from rendering.
     * @return Result code.
     */
    Result Update(std::span<const uint8_t> input, std::span<uint8_t> performance, std::span<uint8_t> output);

    /**
     * Get the time limit (percent) for rendering
     *
     * @return Time limit as a percent.
     */
    uint32_t GetRenderingTimeLimit() const;

    /**
     * Set the time limit (percent) for rendering
     *
     * @param limit - New time limit.
     */
    void SetRenderingTimeLimit(uint32_t limit);

    /**
     * Get the session id for this system.
     *
     * @return Session id of this system.
     */
    uint32_t GetSessionId() const;

    /**
     * Get the sample rate of this system.
     *
     * @return Sample rate of this system.
     */
    uint32_t GetSampleRate() const;

    /**
     * Get the sample count of this system.
     *
     * @return Sample count of this system.
     */
    uint32_t GetSampleCount() const;

    /**
     * Get the number of mix buffers for this system.
     *
     * @return Number of mix buffers in the system.
     */
    uint32_t GetMixBufferCount() const;

    /**
     * Get the execution mode of this system.
     * Note: Only Auto is implemented.
     *
     * @return Execution mode for this system.
     */
    ExecutionMode GetExecutionMode() const;

    /**
     * Get the rendering device for this system.
     * This is unused.
     *
     * @return Rendering device for this system.
     */
    uint32_t GetRenderingDevice() const;

    /**
     * Check if this system is currently active.
     *
     * @return True if active, otherwise false.
     */
    bool IsActive() const;

    /**
     * Prepare and generate a list of commands for the AudioRenderer based on current state,
     * signalling the buffer event when all processed.
     */
    void SendCommandToDsp();

    /**
     * Generate a list of commands for the AudioRenderer based on current state.
     *
     * @param command_buffer      - Buffer for commands to be written to.
     * @param command_buffer_size - Size of the command_buffer.
     *
     * @return Number of bytes written.
     */
    uint64_t GenerateCommand(std::span<uint8_t> command_buffer, uint64_t command_buffer_size);

    /**
     * Try to drop some voices if the AudioRenderer fell behind.
     *
     * @param command_buffer         - Command buffer to drop voices from.
     * @param estimated_process_time - Current estimated processing time of all commands.
     * @param time_limit             - Time limit for rendering, voices are dropped if estimated
     *                                 exceeds this.
     *
     * @return Number of voices dropped.
     */
    uint32_t DropVoices(CommandBuffer& command_buffer, uint32_t estimated_process_time, uint32_t time_limit);

    /**
     * Get the current voice drop parameter.
     *
     * @return The current voice drop.
     */
    float GetVoiceDropParameter() const;

    /**
     * Set the voice drop parameter.
     *
     * @param The new voice drop.
     */
    void SetVoiceDropParameter(float voice_drop);

    // Whether it plays, its parameters and the position of each voice. The caller keeps the DSP from
    // running meanwhile.
    void Serialize(Common::StateArchive& ar);

private:
    /// Core system
    Core::System& core;
    IAudioRenderer& audio_renderer;
    /// Is this system initialized?
    bool initialized{};
    /// Is this system currently active?
    std::atomic<bool> active{};
    /// State of the system
    State state{State::Stopped};
    /// Sample rate for the system
    uint32_t sample_rate{};
    /// Sample count of the system
    uint32_t sample_count{};
    /// Number of mix buffers in use by the system
    int16_t mix_buffer_count{};
    /// Workbuffer for mix buffers, used by the AudioRenderer
    std::span<int32_t> samples_workbuffer{};
    /// Depop samples for depopping commands
    std::span<int32_t> depop_buffer{};
    /// Number of memory pools in the buffer
    uint32_t memory_pool_count{};
    /// Workbuffer for memory pools
    std::span<MemoryPoolInfo> memory_pool_workbuffer{};
    /// System memory pool info
    MemoryPoolInfo memory_pool_info{};
    /// Workbuffer that commands will be generated into
    std::span<uint8_t> command_workbuffer{};
    /// Size of command workbuffer
    uint64_t command_workbuffer_size{};
    /// Number of commands in the workbuffer
    uint64_t command_buffer_size{};
    /// Manager for upsamplers
    UpsamplerManager* upsampler_manager{};
    /// Upsampler workbuffer
    std::span<UpsamplerInfo> upsampler_infos{};
    /// Number of upsamplers in the workbuffer
    uint32_t upsampler_count{};
    /// Holds and controls all voices
    VoiceContext voice_context{};
    /// Holds and controls all mixes
    MixContext mix_context{};
    /// Holds and controls all effects
    EffectContext effect_context{};
    /// Holds and controls all sinks
    SinkContext sink_context{};
    /// Holds and controls all splitters
    SplitterContext splitter_context{};
    /// Estimates the time taken for each command
    std::unique_ptr<ICommandProcessingTimeEstimator> command_processing_time_estimator{};
    /// Session id of this system
    int32_t session_id{};
    /// Number of channels in use by voices
    int32_t voice_channels{};
    /// Event to be called when the AudioRenderer processes a command list
    Kernel::KEvent* adsp_rendered_event{};
    /// Event signalled on system terminate
    Common::Event terminate_event{};
    /// Does what locks do
    std::mutex lock{};
    /// Process this audio render is operating within, used for memory reads/writes.
    Kernel::KProcess* process_handle{};
    /// Applet resource id for this system, unused
    uint64_t applet_resource_user_id{};
    /// Controls performance input and output
    PerformanceManager performance_manager{};
    /// Workbuffer for performance metrics
    std::span<uint8_t> performance_workbuffer{};
    /// Main workbuffer, from which all other workbuffers here allocate into
    std::unique_ptr<uint8_t[]> workbuffer{};
    /// Size of the main workbuffer
    uint64_t workbuffer_size{};
    /// Unknown buffer/marker
    std::span<uint8_t> unk_2A8{};
    /// Size of the above unknown buffer/marker
    uint64_t unk_2B0{};
    /// Rendering time limit (percent)
    uint32_t render_time_limit_percent{};
    /// Should any voices be dropped?
    bool drop_voice{};
    /// Should the backend stream have its buffers flushed?
    bool reset_command_buffers{};
    /// Execution mode of this system, only Auto is supported
    ExecutionMode execution_mode{ExecutionMode::Auto};
    /// Render device, unused
    uint32_t render_device{};
    /// Behaviour to check which features are supported by the user revision
    BehaviorInfo behavior{};
    /// Total ticks the audio system has been running
    uint64_t total_ticks_elapsed{};
    /// Ticks the system has spent in updates
    uint64_t ticks_spent_updating{};
    /// Number of times a command list was generated
    uint64_t num_command_lists_generated{};
    /// Number of times the system has updated
    uint64_t num_times_updated{};
    /// Number of frames generated, written back to the game
    std::atomic<uint64_t> frames_elapsed{};
    /// Is the AudioRenderer running too slow?
    bool adsp_behind{};
    /// Number of voices dropped
    uint32_t num_voices_dropped{};
    /// Tick that rendering started
    uint64_t render_start_tick{};
    /// Parameter to control the threshold for dropping voices if the audio graph gets too large
    float drop_voice_param{1.0f};
};

} // namespace Renderer
} // namespace AudioCore
