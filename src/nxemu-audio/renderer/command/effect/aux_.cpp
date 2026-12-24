// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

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

    AuxInfoDsp info{};
    memory.ReadBlockUnsafe(aux_info, &info, sizeof(AuxInfoDsp));

    info.read_offset = 0;
    info.write_offset = 0;
    info.total_sample_count = 0;

    memory.WriteBlockUnsafe(aux_info, &info, sizeof(AuxInfoDsp));
}

// A non-zero update_count also updates send_info_, telling the game new samples arrived.
static uint32_t WriteAuxBufferDsp(IMemory & memory, CpuAddr send_info_, [[maybe_unused]] uint32_t sample_count, CpuAddr send_buffer, uint32_t count_max, std::span<const int32_t> input, uint32_t write_count_, uint32_t write_offset, uint32_t update_count)
{
    if (write_count_ > count_max)
    {
        LOG_ERROR(Service_Audio, "write_count must be smaller than count_max! write_count {}, count_max {}", write_count_, count_max);
        return 0;
    }

    if (send_info_ == 0)
    {
        LOG_ERROR(Service_Audio, "send_info_ is 0!");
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

    AuxInfoDsp send_info{};
    memory.ReadBlockUnsafe(send_info_, &send_info, sizeof(AuxInfoDsp));

    uint32_t target_write_offset{send_info.write_offset + write_offset};
    if (target_write_offset > count_max)
    {
        return 0;
    }

    uint32_t write_count{write_count_};
    uint32_t read_pos{0};
    while (write_count > 0)
    {
        uint32_t to_write{std::min(count_max - target_write_offset, write_count)};
        if (to_write > 0)
        {
            const uint64_t write_addr = send_buffer + target_write_offset * sizeof(int32_t);
            memory.WriteBlockUnsafe(write_addr, &input[read_pos], to_write * sizeof(int32_t));
        }
        target_write_offset = (target_write_offset + to_write) % count_max;
        write_count -= to_write;
        read_pos += to_write;
    }

    if (update_count)
    {
        send_info.write_offset = (send_info.write_offset + update_count) % count_max;
    }

    memory.WriteBlockUnsafe(send_info_, &send_info, sizeof(AuxInfoDsp));
    return write_count_;
}

// A non-zero update_count also updates return_info_, telling the game samples were read.
static uint32_t ReadAuxBufferDsp(IMemory & memory, CpuAddr return_info_, CpuAddr return_buffer, uint32_t count_max, std::span<int32_t> output, uint32_t read_count_, uint32_t read_offset, uint32_t update_count)
{
    if (count_max == 0)
    {
        return 0;
    }

    if (read_count_ > count_max)
    {
        LOG_ERROR(Service_Audio, "count must be smaller than count_max! count {}, count_max {}", read_count_, count_max);
        return 0;
    }

    if (return_info_ == 0)
    {
        LOG_ERROR(Service_Audio, "return_info_ is 0!");
        return 0;
    }

    if (output.empty())
    {
        LOG_ERROR(Service_Audio, "output buffer is empty!");
        return 0;
    }

    if (return_buffer == 0)
    {
        LOG_ERROR(Service_Audio, "return_buffer is 0!");
        return 0;
    }

    AuxInfoDsp return_info{};
    memory.ReadBlockUnsafe(return_info_, &return_info, sizeof(AuxInfoDsp));

    uint32_t target_read_offset{return_info.read_offset + read_offset};
    if (target_read_offset > count_max)
    {
        return 0;
    }

    uint32_t read_count{read_count_};
    uint32_t write_pos{0};
    while (read_count > 0)
    {
        uint32_t to_read{std::min(count_max - target_read_offset, read_count)};
        if (to_read > 0)
        {
            const uint64_t read_addr = return_buffer + target_read_offset * sizeof(int32_t);
            memory.ReadBlockUnsafe(read_addr, &output[write_pos], to_read * sizeof(int32_t));
        }
        target_read_offset = (target_read_offset + to_read) % count_max;
        read_count -= to_read;
        write_pos += to_read;
    }

    if (update_count)
    {
        return_info.read_offset = (return_info.read_offset + update_count) % count_max;
    }

    memory.WriteBlockUnsafe(return_info_, &return_info, sizeof(AuxInfoDsp));
    return read_count_;
}

void AuxCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("AuxCommand\n\tenabled {} input {:02X} output {:02X}\n", effect_enabled, input, output);
}

void AuxCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> input_buffer{processor.mix_buffers.subspan(input * processor.sample_count, processor.sample_count)};
    std::span<int32_t> output_buffer{processor.mix_buffers.subspan(output * processor.sample_count, processor.sample_count)};

    if (effect_enabled)
    {
        WriteAuxBufferDsp(*processor.memory, send_buffer_info, processor.sample_count, send_buffer, count_max, input_buffer, processor.sample_count, write_offset, update_count);

        uint32_t read{ReadAuxBufferDsp(*processor.memory, return_buffer_info, return_buffer, count_max, output_buffer, processor.sample_count, write_offset, update_count)};

        if (read != processor.sample_count)
        {
            std::memset(&output_buffer[read], 0, (processor.sample_count - read) * sizeof(int32_t));
        }
    }
    else
    {
        ResetAuxBufferDsp(*processor.memory, send_buffer_info);
        ResetAuxBufferDsp(*processor.memory, return_buffer_info);
        if (input != output)
        {
            std::memcpy(output_buffer.data(), input_buffer.data(), output_buffer.size_bytes());
        }
    }
}

bool AuxCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
