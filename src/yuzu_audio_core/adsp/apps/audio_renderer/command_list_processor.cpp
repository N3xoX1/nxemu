// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

#include "nxemu-audio/audio_settings.h"
#include "yuzu_audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "yuzu_audio_core/renderer/command/command_list_header.h"
#include "yuzu_audio_core/renderer/command/commands.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::ADSP::AudioRenderer
{

namespace
{
template <typename Visitor>
bool VisitCommand(Renderer::CommandHeader & header, Visitor && visit)
{
    using namespace Renderer;
    switch (header.type)
    {
    case CommandId::DataSourcePcmInt16Version1: visit(static_cast<PcmInt16DataSourceVersion1Command &>(header)); return true;
    case CommandId::DataSourcePcmInt16Version2: visit(static_cast<PcmInt16DataSourceVersion2Command &>(header)); return true;
    case CommandId::DataSourcePcmFloatVersion1: visit(static_cast<PcmFloatDataSourceVersion1Command &>(header)); return true;
    case CommandId::DataSourcePcmFloatVersion2: visit(static_cast<PcmFloatDataSourceVersion2Command &>(header)); return true;
    case CommandId::DataSourceAdpcmVersion1: visit(static_cast<AdpcmDataSourceVersion1Command &>(header)); return true;
    case CommandId::DataSourceAdpcmVersion2: visit(static_cast<AdpcmDataSourceVersion2Command &>(header)); return true;
    case CommandId::Volume: visit(static_cast<VolumeCommand &>(header)); return true;
    case CommandId::VolumeRamp: visit(static_cast<VolumeRampCommand &>(header)); return true;
    case CommandId::BiquadFilter: visit(static_cast<BiquadFilterCommand &>(header)); return true;
    case CommandId::Mix: visit(static_cast<MixCommand &>(header)); return true;
    case CommandId::MixRamp: visit(static_cast<MixRampCommand &>(header)); return true;
    case CommandId::MixRampGrouped: visit(static_cast<MixRampGroupedCommand &>(header)); return true;
    case CommandId::DepopPrepare: visit(static_cast<DepopPrepareCommand &>(header)); return true;
    case CommandId::DepopForMixBuffers: visit(static_cast<DepopForMixBuffersCommand &>(header)); return true;
    case CommandId::Delay: visit(static_cast<DelayCommand &>(header)); return true;
    case CommandId::Upsample: visit(static_cast<UpsampleCommand &>(header)); return true;
    case CommandId::DownMix6chTo2ch: visit(static_cast<DownMix6chTo2chCommand &>(header)); return true;
    case CommandId::Aux: visit(static_cast<AuxCommand &>(header)); return true;
    case CommandId::DeviceSink: visit(static_cast<DeviceSinkCommand &>(header)); return true;
    case CommandId::CircularBufferSink: visit(static_cast<CircularBufferSinkCommand &>(header)); return true;
    case CommandId::Reverb: visit(static_cast<ReverbCommand &>(header)); return true;
    case CommandId::I3dl2Reverb: visit(static_cast<I3dl2ReverbCommand &>(header)); return true;
    case CommandId::Performance: visit(static_cast<PerformanceCommand &>(header)); return true;
    case CommandId::ClearMixBuffer: visit(static_cast<ClearMixBufferCommand &>(header)); return true;
    case CommandId::CopyMixBuffer: visit(static_cast<CopyMixBufferCommand &>(header)); return true;
    case CommandId::LightLimiterVersion1: visit(static_cast<LightLimiterVersion1Command &>(header)); return true;
    case CommandId::LightLimiterVersion2: visit(static_cast<LightLimiterVersion2Command &>(header)); return true;
    case CommandId::MultiTapBiquadFilter: visit(static_cast<MultiTapBiquadFilterCommand &>(header)); return true;
    case CommandId::Capture: visit(static_cast<CaptureCommand &>(header)); return true;
    case CommandId::Compressor: visit(static_cast<CompressorCommand &>(header)); return true;
    case CommandId::Invalid: break;
    }
    return false;
}
} // namespace

void CommandListProcessor::Initialize(IAudioHost & host_, IMemory & memory_, u8 * workbuffer_, u64 workbuffer_size_, u64 offset, u64 size, Sink::SinkStream * stream_)
{
    host = &host_;
    memory = &memory_;
    workbuffer = workbuffer_;
    workbuffer_size = workbuffer_size_;
    stream = stream_;
    header = reinterpret_cast<Renderer::CommandListHeader *>(workbuffer + offset);
    commands = workbuffer + offset + sizeof(Renderer::CommandListHeader);
    commands_buffer_size = size;
    command_count = header->command_count;
    sample_count = header->sample_count;
    target_sample_rate = header->sample_rate;
    mix_buffers = {WorkbufferAt<s32>(header->samples_buffer), header->samples_buffer_count};
    buffer_count = header->buffer_count;
    processed_command_count = 0;
}

u32 CommandListProcessor::GetRemainingCommandCount() const
{
    return command_count - processed_command_count;
}

Sink::SinkStream * CommandListProcessor::GetOutputSinkStream() const
{
    return stream;
}

void CommandListProcessor::Process(u32 session_id)
{
    const u64 start_time_{host->GlobalTimeUs()};
    const auto command_base{CpuAddr(commands)};

    if (processed_command_count > 0)
    {
        current_processing_time += start_time_ - end_time;
    }
    else
    {
        start_time = start_time_;
        current_processing_time = 0;
    }

    std::string dump{fmt::format("\nSession {}\n", session_id)};

    for (u32 index = 0; index < command_count; index++)
    {
        Renderer::CommandHeader & command{*reinterpret_cast<Renderer::CommandHeader *>(commands)};

        if (command.magic != 0xCAFEBABE)
        {
            LOG_ERROR(Service_Audio, "Command has invalid magic! Expected 0xCAFEBABE, got {:08X}",
                      command.magic);
            return;
        }

        auto current_offset{CpuAddr(commands) - command_base};

        if (current_offset + command.size > commands_buffer_size)
        {
            LOG_ERROR(Service_Audio, "Command exceeded command buffer, buffer size {:08X}, command ends at {:08X}", commands_buffer_size, CpuAddr(commands) + command.size - sizeof(Renderer::CommandListHeader));
            return;
        }

        bool verified{false};
        const bool known = VisitCommand(command, [&](auto & typed) {
            if (audioSettings.dump_audio_commands)
            {
                typed.Dump(*this, dump);
            }
            verified = typed.Verify(*this);
            if (!verified)
            {
                return;
            }
            if (command.enabled)
            {
                typed.Process(*this);
            }
            else
            {
                dump += fmt::format("\tDisabled!\n");
            }
        });
        if (!known)
        {
            LOG_ERROR(Service_Audio, "Command has unknown type {}", static_cast<u32>(command.type));
            return;
        }
        if (!verified)
        {
            break;
        }

        processed_command_count++;
        commands += command.size;
    }

    if (audioSettings.dump_audio_commands && dump != last_dump)
    {
        LOG_WARNING(Service_Audio, "{}", dump);
        last_dump = dump;
    }

    end_time = host->GlobalTimeUs();
}

} // namespace AudioCore::ADSP::AudioRenderer
