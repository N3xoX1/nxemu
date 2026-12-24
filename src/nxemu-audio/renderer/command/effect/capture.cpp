// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/effect/capture.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/aux_.h"
#include "yuzu_common/logging/log.h"
#include <nxemu-module-spec/cpu.h>

static void ResetAuxBufferDsp(IMemory & memory, const CpuAddr aux_info)
{
    if (aux_info == 0)
    {
        LOG_ERROR(Service_Audio, "Aux info is 0!");
        return;
    }

    memory.Write32(aux_info + offsetof(AuxInfoDsp, read_offset), 0);
    memory.Write32(aux_info + offsetof(AuxInfoDsp, write_offset), 0);
    memory.Write32(aux_info + offsetof(AuxInfoDsp, total_sample_count), 0);
}

// A non-zero update_count also updates send_info_, telling the game new samples arrived.
static uint32_t WriteAuxBufferDsp(IMemory & memory, const CpuAddr send_info_, const CpuAddr send_buffer, uint32_t count_max, std::span<const int32_t> input, const uint32_t write_count_, const uint32_t write_offset, const uint32_t update_count)
{
    if (write_count_ > count_max)
    {
        LOG_ERROR(Service_Audio, "write_count must be smaller than count_max! write_count {}, count_max {}", write_count_, count_max);
        return 0;
    }

    if (send_info_ == 0)
    {
        LOG_ERROR(Service_Audio, "send_info is 0!");
        return 0;
    }

    if (input.empty())
    {
        LOG_ERROR(Service_Audio, "input buffer is empty!");
        return 0;
    }

    if (send_buffer == 0)
    {
        LOG_ERROR(Service_Audio, "send_buffer is 0!");
        return 0;
    }

    if (count_max == 0)
    {
        return 0;
    }

    AuxBufferInfo send_info{};
    memory.ReadBlockUnsafe(send_info_, &send_info, sizeof(AuxBufferInfo));

    uint32_t target_write_offset{send_info.dsp_info.write_offset + write_offset};
    if (target_write_offset > count_max || write_count_ == 0)
    {
        return 0;
    }

    uint32_t write_count{write_count_};
    uint32_t write_pos{0};
    while (write_count > 0)
    {
        uint32_t to_write{std::min(count_max - target_write_offset, write_count)};

        if (to_write > 0)
        {
            memory.WriteBlockUnsafe(send_buffer + target_write_offset * sizeof(int32_t), &input[write_pos], to_write * sizeof(int32_t));
        }

        target_write_offset = (target_write_offset + to_write) % count_max;
        write_count -= to_write;
        write_pos += to_write;
    }

    if (update_count)
    {
        const uint32_t count_diff{send_info.dsp_info.total_sample_count - send_info.cpu_info.total_sample_count};
        if (count_diff >= count_max)
        {
            uint32_t dsp_lost_count{send_info.dsp_info.lost_sample_count + update_count};
            if (dsp_lost_count - send_info.cpu_info.lost_sample_count < send_info.dsp_info.lost_sample_count - send_info.cpu_info.lost_sample_count)
            {
                dsp_lost_count = send_info.cpu_info.lost_sample_count - 1;
            }
            send_info.dsp_info.lost_sample_count = dsp_lost_count;
        }

        send_info.dsp_info.write_offset = (send_info.dsp_info.write_offset + update_count + count_max) % count_max;

        uint32_t new_sample_count{send_info.dsp_info.total_sample_count + update_count};
        if (new_sample_count - send_info.cpu_info.total_sample_count < count_diff)
        {
            new_sample_count = send_info.cpu_info.total_sample_count - 1;
        }
        send_info.dsp_info.total_sample_count = new_sample_count;
    }

    memory.WriteBlockUnsafe(send_info_, &send_info, sizeof(AuxBufferInfo));

    return write_count_;
}

void CaptureCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("CaptureCommand\n\tenabled {} input {:02X} output {:02X}", effect_enabled, input, output);
}

void CaptureCommand::Process(const CommandListProcessor & processor)
{
    if (effect_enabled)
    {
        std::span<int32_t> input_buffer{processor.mix_buffers.subspan(input * processor.sample_count, processor.sample_count)};
        WriteAuxBufferDsp(*processor.memory, send_buffer_info, send_buffer, count_max, input_buffer, processor.sample_count, write_offset, update_count);
    }
    else
    {
        ResetAuxBufferDsp(*processor.memory, send_buffer_info);
    }
}

bool CaptureCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
