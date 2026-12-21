// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "yuzu_audio_core/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

struct AuxInfoDsp {
    /* 0x00 */ u32 read_offset;
    /* 0x04 */ u32 write_offset;
    /* 0x08 */ u32 lost_sample_count;
    /* 0x0C */ u32 total_sample_count;
    /* 0x10 */ char unk10[0x30];
};
static_assert(sizeof(AuxInfoDsp) == 0x40, "AuxInfoDsp has the wrong size!");

struct AuxBufferInfo {
    /* 0x00 */ AuxInfoDsp cpu_info;
    /* 0x40 */ AuxInfoDsp dsp_info;
};
static_assert(sizeof(AuxBufferInfo) == 0x80, "AuxBufferInfo has the wrong size!");

/**
 * AudioRenderer command to read and write an auxiliary buffer, writing the input mix buffer to game
 * memory, and reading into the output buffer from game memory.
 */
struct AuxCommand : CommandHeader {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string    - The string to print into.
     */
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string);

    /**
     * Process this command.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    void Process(const AudioRenderer::CommandListProcessor& processor);

    /**
     * Verify this command's data is valid.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @return True if the command is valid, otherwise false.
     */
    bool Verify(const AudioRenderer::CommandListProcessor& processor);

    /// Input mix buffer index
    s16 input;
    /// Output mix buffer index
    s16 output;
    /// Meta info for writing
    CpuAddr send_buffer_info;
    /// Meta info for reading
    CpuAddr return_buffer_info;
    /// Game memory write buffer
    CpuAddr send_buffer;
    /// Game memory read buffer
    CpuAddr return_buffer;
    /// Max samples to read/write
    u32 count_max;
    /// Current read/write offset
    u32 write_offset;
    /// Number of samples to update per call
    u32 update_count;
    /// is this effect enabled?
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
