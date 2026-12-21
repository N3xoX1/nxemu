// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>

#include "yuzu_audio_core/common/common.h"
#include "yuzu_audio_core/renderer/command/command_list_header.h"
#include "yuzu_common/common_types.h"

namespace AudioCore {
namespace Sink {
class SinkStream;
}

namespace ADSP::AudioRenderer {

/**
 * A processor for command lists given to the AudioRenderer.
 */
class CommandListProcessor {
public:
    /**
     * Initialize the processor.
     *
     * @param host            - The operating system, for the time.
     * @param memory          - Guest memory of the process the commands are for.
     * @param workbuffer      - The session's work buffer.
     * @param workbuffer_size - The size of the work buffer.
     * @param offset          - Where the command list is in the work buffer.
     * @param size            - The size of the command list.
     * @param stream          - The stream to be used for sending the samples.
     */
    void Initialize(IAudioHost& host, IMemory& memory, u8* workbuffer, u64 workbuffer_size,
                    u64 offset, u64 size, Sink::SinkStream* stream);

    /**
     * Get the remaining command count for this list.
     *
     * @return The remaining command count.
     */
    u32 GetRemainingCommandCount() const;

    /**
     * Get the stream for this command list.
     *
     * @return The stream associated with this command list.
     */
    Sink::SinkStream* GetOutputSinkStream() const;

    /**
     * Process the command list.
     *
     * @param session_id - Session ID for the commands being processed.
     */
    void Process(u32 session_id);

    template <typename T>
    T* WorkbufferAt(WorkbufferOffset offset) const {
        if (offset == NoWorkbufferOffset) {
            return nullptr;
        }
        return reinterpret_cast<T*>(workbuffer + offset);
    }

    IAudioHost* host{};
    IMemory* memory{};
    u8* workbuffer{};
    u64 workbuffer_size{};
    /// Stream for the processed samples
    Sink::SinkStream* stream{};
    /// Header info for this command list
    Renderer::CommandListHeader* header{};
    /// The command buffer
    u8* commands{};
    /// The command buffer size
    u64 commands_buffer_size{};
    /// The number of commands in the buffer
    u32 command_count{};
    /// The target sample count for output
    u32 sample_count{};
    /// The target sample rate for output
    u32 target_sample_rate{};
    /// The mixing buffers used by the commands
    std::span<s32> mix_buffers{};
    /// The number of mix buffers
    u32 buffer_count{};
    /// The number of processed commands so far
    u32 processed_command_count{};
    /// The processing start time of this list
    u64 start_time{};
    /// The current processing time for this list
    u64 current_processing_time{};
    /// The end processing time for this list
    u64 end_time{};
    /// Last command list string generated, used for dumping audio commands to console
    std::string last_dump{};
};

} // namespace ADSP::AudioRenderer
} // namespace AudioCore
