// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/mix/depop_for_mix_buffers.h"
#include "yuzu_common/logging/formatter.h"

static int32_t ApplyDepopMix(std::span<int32_t> output, const int32_t depop_sample, Common::FixedPoint<49, 15> & decay_, const uint32_t sample_count)
{
    int32_t sample{std::abs(depop_sample)};
    int64_t decay{decay_.to_raw()};

    if (depop_sample <= 0)
    {
        for (uint32_t i = 0; i < sample_count; i++)
        {
            sample = static_cast<int32_t>((static_cast<int64_t>(sample) * decay) >> 15);
            output[i] -= sample;
        }
        return -sample;
    }
    else
    {
        for (uint32_t i = 0; i < sample_count; i++)
        {
            sample = static_cast<int32_t>((static_cast<int64_t>(sample) * decay) >> 15);
            output[i] += sample;
        }
        return sample;
    }
}

void DepopForMixBuffersCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DepopForMixBuffersCommand\n\tinput {:02X} count {} decay {}\n", input, count, decay.to_float());
}

void DepopForMixBuffersCommand::Process(const CommandListProcessor & processor)
{
    uint32_t end_index{std::min(processor.buffer_count, input + count)};
    std::span<int32_t> depop_buff{processor.WorkbufferAt<int32_t>(depop_buffer), end_index};

    for (uint32_t index = input; index < end_index; index++)
    {
        const int32_t depop_sample{depop_buff[index]};
        if (depop_sample != 0)
        {
            std::span<int32_t> input_buffer{processor.mix_buffers.subspan(index * processor.sample_count, processor.sample_count)};
            depop_buff[index] = ApplyDepopMix(input_buffer, depop_sample, decay, processor.sample_count);
        }
    }
}

bool DepopForMixBuffersCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
