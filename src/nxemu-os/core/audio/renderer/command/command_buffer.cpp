// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "core/audio/renderer/behavior/behavior_info.h"
#include "core/audio/renderer/command/command_buffer.h"
#include "nxemu-audio/renderer/command/command_list_header.h"
#include "core/audio/renderer/command/command_processing_time_estimator.h"
#include "core/audio/renderer/effect/biquad_filter.h"
#include "core/audio/renderer/effect/compressor.h"
#include "core/audio/renderer/effect/delay.h"
#include "core/audio/renderer/effect/i3dl2.h"
#include "core/audio/renderer/effect/reverb.h"
#include "core/audio/renderer/memory/memory_pool_info.h"
#include "core/audio/renderer/mix/mix_info.h"
#include "core/audio/renderer/sink/circular_buffer_sink_info.h"
#include "core/audio/renderer/sink/device_sink_info.h"
#include "core/audio/renderer/sink/sink_info_base.h"
#include "core/audio/renderer/voice/voice_info.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::Renderer {

namespace {
constexpr float BiquadParameterFixedScaleQ14 = 16384.0f; // 1 << 14

[[nodiscard]] inline int16_t ToQ14Clamped(float v) {
    if (!std::isfinite(v)) {
        return 0;
    }
    const float scaled = std::clamp(v * BiquadParameterFixedScaleQ14, -32768.0f, 32767.0f);
    return static_cast<int16_t>(scaled);
}
} // namespace

WorkbufferOffset CommandBuffer::WorkbufferOffsetOf(const uint64_t address) const {
    if (address == 0) {
        return NoWorkbufferOffset;
    }
    return address - reinterpret_cast<uint64_t>(workbuffer);
}

template <typename T, CommandId Id>
T& CommandBuffer::GenerateStart(const int32_t node_id) {
    if (size + sizeof(T) >= command_list.size_bytes()) {
        LOG_ERROR(
            Service_Audio,
            "Attempting to write commands beyond the end of allocated command buffer memory!");
        UNREACHABLE();
    }

    auto& cmd{*std::construct_at<T>(reinterpret_cast<T*>(&command_list[size]))};

    cmd.magic = CommandMagic;
    cmd.enabled = true;
    cmd.type = Id;
    cmd.size = sizeof(T);
    cmd.node_id = node_id;

    return cmd;
}

template <typename T>
void CommandBuffer::GenerateEnd(T& cmd) {
    cmd.estimated_process_time = time_estimator->Estimate(cmd);
    estimated_process_time += cmd.estimated_process_time;
    size += sizeof(T);
    count++;
}

void CommandBuffer::GeneratePcmInt16Version1Command(const int32_t node_id,
                                                    const MemoryPoolInfo& memory_pool_,
                                                    VoiceInfo& voice_info,
                                                    const VoiceState& voice_state,
                                                    const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<PcmInt16DataSourceVersion1Command, CommandId::DataSourcePcmInt16Version1>(
            node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;
    cmd.channel_index = channel;
    cmd.channel_count = voice_info.channel_count;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool_.Translate(uint64_t(&voice_state), sizeof(VoiceState)));

    GenerateEnd<PcmInt16DataSourceVersion1Command>(cmd);
}

void CommandBuffer::GeneratePcmInt16Version2Command(const int32_t node_id, VoiceInfo& voice_info,
                                                    const VoiceState& voice_state,
                                                    const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<PcmInt16DataSourceVersion2Command, CommandId::DataSourcePcmInt16Version2>(
            node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;
    cmd.channel_index = channel;
    cmd.channel_count = voice_info.channel_count;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool->Translate(uint64_t(&voice_state), sizeof(VoiceState)));

    GenerateEnd<PcmInt16DataSourceVersion2Command>(cmd);
}

void CommandBuffer::GeneratePcmFloatVersion1Command(const int32_t node_id,
                                                    const MemoryPoolInfo& memory_pool_,
                                                    VoiceInfo& voice_info,
                                                    const VoiceState& voice_state,
                                                    const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<PcmFloatDataSourceVersion1Command, CommandId::DataSourcePcmFloatVersion1>(
            node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;
    cmd.channel_index = channel;
    cmd.channel_count = voice_info.channel_count;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool_.Translate(uint64_t(&voice_state), sizeof(VoiceState)));

    GenerateEnd<PcmFloatDataSourceVersion1Command>(cmd);
}

void CommandBuffer::GeneratePcmFloatVersion2Command(const int32_t node_id, VoiceInfo& voice_info,
                                                    const VoiceState& voice_state,
                                                    const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<PcmFloatDataSourceVersion2Command, CommandId::DataSourcePcmFloatVersion2>(
            node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;
    cmd.channel_index = channel;
    cmd.channel_count = voice_info.channel_count;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool->Translate(uint64_t(&voice_state), sizeof(VoiceState)));

    GenerateEnd<PcmFloatDataSourceVersion2Command>(cmd);
}

void CommandBuffer::GenerateAdpcmVersion1Command(const int32_t node_id,
                                                 const MemoryPoolInfo& memory_pool_,
                                                 VoiceInfo& voice_info,
                                                 const VoiceState& voice_state,
                                                 const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<AdpcmDataSourceVersion1Command, CommandId::DataSourceAdpcmVersion1>(node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool_.Translate(uint64_t(&voice_state), sizeof(VoiceState)));
    cmd.data_address = voice_info.data_address.GetReference(true);
    cmd.data_size = voice_info.data_address.GetSize();

    GenerateEnd<AdpcmDataSourceVersion1Command>(cmd);
}

void CommandBuffer::GenerateAdpcmVersion2Command(const int32_t node_id, VoiceInfo& voice_info,
                                                 const VoiceState& voice_state,
                                                 const int16_t buffer_count, const int8_t channel) {
    auto& cmd{
        GenerateStart<AdpcmDataSourceVersion2Command, CommandId::DataSourceAdpcmVersion2>(node_id)};

    cmd.src_quality = voice_info.src_quality;
    cmd.output_index = buffer_count + channel;
    cmd.flags = voice_info.flags & 3;
    cmd.sample_rate = voice_info.sample_rate;
    cmd.pitch = voice_info.pitch;
    cmd.channel_index = channel;
    cmd.channel_count = voice_info.channel_count;

    for (uint32_t i = 0; i < MaxWaveBuffers; i++) {
        voice_info.wavebuffers[i].Copy(cmd.wave_buffers[i]);
    }

    cmd.voice_state = WorkbufferOffsetOf(memory_pool->Translate(uint64_t(&voice_state), sizeof(VoiceState)));
    cmd.data_address = voice_info.data_address.GetReference(true);
    cmd.data_size = voice_info.data_address.GetSize();

    GenerateEnd<AdpcmDataSourceVersion2Command>(cmd);
}

void CommandBuffer::GenerateVolumeCommand(const int32_t node_id, const int16_t buffer_offset,
                                          const int16_t input_index, const float volume,
                                          const uint8_t precision) {
    auto& cmd{GenerateStart<VolumeCommand, CommandId::Volume>(node_id)};

    cmd.precision = precision;
    cmd.input_index = buffer_offset + input_index;
    cmd.output_index = buffer_offset + input_index;
    cmd.volume = volume;

    GenerateEnd<VolumeCommand>(cmd);
}

void CommandBuffer::GenerateVolumeRampCommand(const int32_t node_id, VoiceInfo& voice_info,
                                              const int16_t buffer_count, const uint8_t precision) {
    auto& cmd{GenerateStart<VolumeRampCommand, CommandId::VolumeRamp>(node_id)};

    cmd.input_index = buffer_count;
    cmd.output_index = buffer_count;
    cmd.prev_volume = voice_info.prev_volume;
    cmd.volume = voice_info.volume;
    cmd.precision = precision;

    GenerateEnd<VolumeRampCommand>(cmd);
}

void CommandBuffer::GenerateBiquadFilterCommand(const int32_t node_id, VoiceInfo& voice_info,
                                                const VoiceState& voice_state,
                                                const int16_t buffer_count, const int8_t channel,
                                                const uint32_t biquad_index,
                                                const bool use_float_processing) {
    auto& cmd{GenerateStart<BiquadFilterCommand, CommandId::BiquadFilter>(node_id)};

    cmd.input = buffer_count + channel;
    cmd.output = buffer_count + channel;

    cmd.biquad = voice_info.biquads[biquad_index];

    if (voice_info.use_float_biquads) {
        cmd.biquad_float = voice_info.biquads_float[biquad_index];
        cmd.use_float_coefficients = true;
    } else {
        cmd.use_float_coefficients = false;
    }

    cmd.state = WorkbufferOffsetOf(
        memory_pool->Translate(uint64_t(voice_state.biquad_states[biquad_index].data()),
                               MaxBiquadFilters * sizeof(VoiceState::BiquadFilterState)));

    cmd.needs_init = !voice_info.biquad_initialized[biquad_index];
    cmd.use_float_processing = use_float_processing;

    GenerateEnd<BiquadFilterCommand>(cmd);
}

void CommandBuffer::GenerateBiquadFilterCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                                const int16_t buffer_offset, const int8_t channel,
                                                const bool needs_init,
                                                const bool use_float_processing) {
    auto& cmd{GenerateStart<BiquadFilterCommand, CommandId::BiquadFilter>(node_id)};

    const auto& biquad_info = static_cast<const BiquadFilterInfo&>(effect_info);
    const auto state{reinterpret_cast<VoiceState::BiquadFilterState*>(
        effect_info.GetStateBuffer() + channel * sizeof(VoiceState::BiquadFilterState))};

    if (biquad_info.UsesFloatParameterFormat()) {
        const auto& parameter{
            *reinterpret_cast<BiquadFilterInfo::ParameterVersion2*>(effect_info.GetParameter())};

        cmd.input = buffer_offset + parameter.inputs[channel];
        cmd.output = buffer_offset + parameter.outputs[channel];

        // Convert float coefficients to Q2.14 fixed-point as expected by the legacy DSP path.
        cmd.biquad.b[0] = ToQ14Clamped(parameter.b[0]);
        cmd.biquad.b[1] = ToQ14Clamped(parameter.b[1]);
        cmd.biquad.b[2] = ToQ14Clamped(parameter.b[2]);
        cmd.biquad.a[0] = ToQ14Clamped(parameter.a[0]);
        cmd.biquad.a[1] = ToQ14Clamped(parameter.a[1]);
    } else {
        const auto& parameter{
            *reinterpret_cast<BiquadFilterInfo::ParameterVersion1*>(effect_info.GetParameter())};

        cmd.input = buffer_offset + parameter.inputs[channel];
        cmd.output = buffer_offset + parameter.outputs[channel];

        cmd.biquad.b = parameter.b;
        cmd.biquad.a = parameter.a;
    }

    // Effects always use the fixed-point coefficient path on the DSP.
    cmd.use_float_coefficients = false;

    cmd.state = WorkbufferOffsetOf(memory_pool->Translate(
        uint64_t(state), MaxBiquadFilters * sizeof(VoiceState::BiquadFilterState)));

    cmd.needs_init = needs_init;
    cmd.use_float_processing = use_float_processing;

    GenerateEnd<BiquadFilterCommand>(cmd);
}

void CommandBuffer::GenerateMixCommand(const int32_t node_id, const int16_t input_index,
                                       const int16_t output_index, const int16_t buffer_offset,
                                       const float volume, const uint8_t precision) {
    auto& cmd{GenerateStart<MixCommand, CommandId::Mix>(node_id)};

    cmd.input_index = input_index;
    cmd.output_index = output_index;
    cmd.volume = volume;
    cmd.precision = precision;

    GenerateEnd<MixCommand>(cmd);
}

void CommandBuffer::GenerateMixRampCommand(const int32_t node_id,
                                           [[maybe_unused]] const int16_t buffer_count,
                                           const int16_t input_index, const int16_t output_index,
                                           const float volume, const float prev_volume,
                                           const uint64_t prev_samples, const uint8_t precision) {
    if (volume == 0.0f && prev_volume == 0.0f) {
        return;
    }

    auto& cmd{GenerateStart<MixRampCommand, CommandId::MixRamp>(node_id)};

    cmd.input_index = input_index;
    cmd.output_index = output_index;
    cmd.prev_volume = prev_volume;
    cmd.volume = volume;
    cmd.previous_sample = WorkbufferOffsetOf(prev_samples);
    cmd.precision = precision;

    GenerateEnd<MixRampCommand>(cmd);
}

void CommandBuffer::GenerateMixRampGroupedCommand(const int32_t node_id, const int16_t buffer_count,
                                                  const int16_t input_index, int16_t output_index,
                                                  std::span<const float> volumes,
                                                  std::span<const float> prev_volumes,
                                                  const uint64_t prev_samples, const uint8_t precision) {
    auto& cmd{GenerateStart<MixRampGroupedCommand, CommandId::MixRampGrouped>(node_id)};

    cmd.buffer_count = buffer_count;

    for (int32_t i = 0; i < buffer_count; i++) {
        cmd.inputs[i] = input_index;
        cmd.outputs[i] = output_index++;
        cmd.prev_volumes[i] = prev_volumes[i];
        cmd.volumes[i] = volumes[i];
    }

    cmd.previous_samples = WorkbufferOffsetOf(prev_samples);
    cmd.precision = precision;

    GenerateEnd<MixRampGroupedCommand>(cmd);
}

void CommandBuffer::GenerateDepopPrepareCommand(const int32_t node_id, const VoiceState& voice_state,
                                                std::span<const int32_t> buffer, const int16_t buffer_count,
                                                int16_t buffer_offset, const bool was_playing) {
    auto& cmd{GenerateStart<DepopPrepareCommand, CommandId::DepopPrepare>(node_id)};

    cmd.enabled = was_playing;

    // The depop buffer holds one entry per mix buffer, and inputs are int16_t.
    // A mix buffer offset outside the depop buffer is marked with -1; the
    // command skips it when it runs instead of writing out of bounds. This can
    // be reached when the summed buffer counts of the in-use mixes exceed the
    // depop buffer's entry count.
    const int64_t depop_entries{static_cast<int64_t>(buffer.size())};
    int32_t index{buffer_offset};
    for (uint32_t i = 0; i < MaxMixBuffers; i++) {
        const bool in_range{index >= 0 && index < depop_entries &&
                            index <= (std::numeric_limits<int16_t>::max)()};
        cmd.inputs[i] = in_range ? static_cast<int16_t>(index) : int16_t{-1};
        index++;
    }

    cmd.previous_samples = WorkbufferOffsetOf(memory_pool->Translate(
        uint64_t(voice_state.previous_samples.data()), MaxMixBuffers * sizeof(int32_t)));
    cmd.buffer_count = buffer_count < 0 ? 0 : std::min(static_cast<uint32_t>(buffer_count),
                                                       static_cast<uint32_t>(MaxMixBuffers));
    cmd.depop_buffer =
        WorkbufferOffsetOf(memory_pool->Translate(uint64_t(buffer.data()), buffer.size_bytes()));

    GenerateEnd<DepopPrepareCommand>(cmd);
}

void CommandBuffer::GenerateDepopForMixBuffersCommand(const int32_t node_id, const MixInfo& mix_info,
                                                      std::span<const int32_t> depop_buffer) {
    auto& cmd{GenerateStart<DepopForMixBuffersCommand, CommandId::DepopForMixBuffers>(node_id)};

    cmd.input = mix_info.buffer_offset;
    cmd.count = mix_info.buffer_count;
    cmd.decay = mix_info.sample_rate == TargetSampleRate ? 0.96218872f : 0.94369507f;
    cmd.depop_buffer = WorkbufferOffsetOf(
        memory_pool->Translate(uint64_t(depop_buffer.data()), mix_info.buffer_count * sizeof(int32_t)));

    GenerateEnd<DepopForMixBuffersCommand>(cmd);
}

void CommandBuffer::GenerateDelayCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                         const int16_t buffer_offset) {
    auto& cmd{GenerateStart<DelayCommand, CommandId::Delay>(node_id)};

    const auto& parameter{
        *reinterpret_cast<DelayInfo::ParameterVersion1*>(effect_info.GetParameter())};
    const auto state{effect_info.GetStateBuffer()};

    if (IsChannelCountValid(parameter.channel_count)) {
        const uint64_t state_buffer{memory_pool->Translate(uint64_t(state), sizeof(DelayInfo::State))};
        if (state_buffer) {
            for (int16_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }

            if (!behavior->IsDelayChannelMappingChanged() && parameter.channel_count == 6) {
                UseOldChannelMapping(cmd.inputs, cmd.outputs);
            }

            cmd.parameter = parameter;
            cmd.effect_enabled = effect_info.IsEnabled();
            cmd.state = WorkbufferOffsetOf(state_buffer);
            cmd.workbuffer = effect_info.GetWorkbuffer(-1);
        }
    }

    GenerateEnd<DelayCommand>(cmd);
}

void CommandBuffer::GenerateUpsampleCommand(const int32_t node_id, const int16_t buffer_offset,
                                            UpsamplerInfo& upsampler_info, const uint32_t input_count,
                                            std::span<const int8_t> inputs, const int16_t buffer_count,
                                            const uint32_t sample_count_, const uint32_t sample_rate_) {
    auto& cmd{GenerateStart<UpsampleCommand, CommandId::Upsample>(node_id)};

    cmd.samples_buffer = WorkbufferOffsetOf(memory_pool->Translate(
        upsampler_info.samples_pos, upsampler_info.sample_count * sizeof(int32_t)));
    cmd.inputs =
        WorkbufferOffsetOf(memory_pool->Translate(uint64_t(upsampler_info.inputs.data()), MaxChannels));
    cmd.buffer_count = buffer_count;
    cmd.unk_20 = 0;
    cmd.source_sample_count = sample_count_;
    cmd.source_sample_rate = sample_rate_;

    // input_count comes from the guest's sink parameters; inputs holds MaxChannels.
    upsampler_info.input_count = std::min(input_count, static_cast<uint32_t>(MaxChannels));
    for (uint32_t i = 0; i < upsampler_info.input_count; i++) {
        upsampler_info.inputs[i] = buffer_offset + inputs[i];
    }

    cmd.upsampler_info =
        WorkbufferOffsetOf(memory_pool->Translate(uint64_t(&upsampler_info), sizeof(UpsamplerInfo)));

    GenerateEnd<UpsampleCommand>(cmd);
}

void CommandBuffer::GenerateDownMix6chTo2chCommand(const int32_t node_id, std::span<const int8_t> inputs,
                                                   const int16_t buffer_offset,
                                                   std::span<const float> downmix_coeff) {
    auto& cmd{GenerateStart<DownMix6chTo2chCommand, CommandId::DownMix6chTo2ch>(node_id)};

    for (uint32_t i = 0; i < MaxChannels; i++) {
        cmd.inputs[i] = buffer_offset + inputs[i];
        cmd.outputs[i] = buffer_offset + inputs[i];
    }

    for (uint32_t i = 0; i < 4; i++) {
        cmd.down_mix_coeff[i] = downmix_coeff[i];
    }

    GenerateEnd<DownMix6chTo2chCommand>(cmd);
}

void CommandBuffer::GenerateAuxCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                       const int16_t input_index, const int16_t output_index,
                                       const int16_t buffer_offset, const uint32_t update_count,
                                       const uint32_t count_max, const uint32_t write_offset) {
    auto& cmd{GenerateStart<AuxCommand, CommandId::Aux>(node_id)};

    if (effect_info.GetSendBuffer() != 0 && effect_info.GetReturnBuffer() != 0) {
        cmd.input = buffer_offset + input_index;
        cmd.output = buffer_offset + output_index;
        cmd.send_buffer_info = effect_info.GetSendBufferInfo();
        cmd.send_buffer = effect_info.GetSendBuffer();
        cmd.return_buffer_info = effect_info.GetReturnBufferInfo();
        cmd.return_buffer = effect_info.GetReturnBuffer();
        cmd.count_max = count_max;
        cmd.write_offset = write_offset;
        cmd.update_count = update_count;
        cmd.effect_enabled = effect_info.IsEnabled();
    }

    GenerateEnd<AuxCommand>(cmd);
}

void CommandBuffer::GenerateDeviceSinkCommand(const int32_t node_id, const int16_t buffer_offset,
                                              SinkInfoBase& sink_info, const uint32_t session_id,
                                              const WorkbufferOffset samples_buffer,
                                              const uint64_t samples_buffer_count) {
    auto& cmd{GenerateStart<DeviceSinkCommand, CommandId::DeviceSink>(node_id)};
    const auto& parameter{
        *reinterpret_cast<DeviceSinkInfo::DeviceInParameter*>(sink_info.GetParameter())};
    auto state{*reinterpret_cast<DeviceSinkInfo::DeviceState*>(sink_info.GetState())};

    cmd.session_id = session_id;

    // input_count comes from the guest; the command holds MaxChannels inputs.
    cmd.input_count = std::min(parameter.input_count, static_cast<uint32_t>(MaxChannels));
    int16_t max_input{0};
    for (uint32_t i = 0; i < cmd.input_count; i++) {
        cmd.inputs[i] = buffer_offset + parameter.inputs[i];
        max_input = std::max(max_input, cmd.inputs[i]);
    }

    if (state.upsampler_info != nullptr) {
        const auto size_{state.upsampler_info->sample_count * cmd.input_count};
        const uint64_t size_bytes{size_ * sizeof(int32_t)};
        const auto addr{memory_pool->Translate(state.upsampler_info->samples_pos, size_bytes)};
        cmd.sample_buffer = WorkbufferOffsetOf(addr);
        cmd.sample_buffer_count = (max_input + 1) * state.upsampler_info->sample_count;
    } else {
        cmd.sample_buffer = samples_buffer;
        cmd.sample_buffer_count = samples_buffer_count;
    }

    GenerateEnd<DeviceSinkCommand>(cmd);
}

void CommandBuffer::GenerateCircularBufferSinkCommand(const int32_t node_id, SinkInfoBase& sink_info,
                                                      const int16_t buffer_offset) {
    auto& cmd{GenerateStart<CircularBufferSinkCommand, CommandId::CircularBufferSink>(node_id)};
    const auto& parameter{*reinterpret_cast<CircularBufferSinkInfo::CircularBufferInParameter*>(
        sink_info.GetParameter())};
    auto state{
        *reinterpret_cast<CircularBufferSinkInfo::CircularBufferState*>(sink_info.GetState())};

    // input_count comes from the guest; the command holds MaxChannels inputs.
    cmd.input_count = std::min(parameter.input_count, static_cast<uint32_t>(MaxChannels));
    for (uint32_t i = 0; i < cmd.input_count; i++) {
        cmd.inputs[i] = buffer_offset + parameter.inputs[i];
    }

    cmd.address = state.address_info.GetReference(true);
    cmd.size = parameter.size;
    cmd.pos = state.current_pos;

    GenerateEnd<CircularBufferSinkCommand>(cmd);
}

void CommandBuffer::GenerateReverbCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                          const int16_t buffer_offset,
                                          const bool long_size_pre_delay_supported) {
    auto& cmd{GenerateStart<ReverbCommand, CommandId::Reverb>(node_id)};

    const auto& parameter{
        *reinterpret_cast<ReverbInfo::ParameterVersion2*>(effect_info.GetParameter())};
    const auto state{effect_info.GetStateBuffer()};

    if (IsChannelCountValid(parameter.channel_count)) {
        const uint64_t state_buffer{memory_pool->Translate(uint64_t(state), sizeof(ReverbInfo::State))};
        if (state_buffer) {
            for (int16_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }

            if (!behavior->IsReverbChannelMappingChanged() && parameter.channel_count == 6) {
                UseOldChannelMapping(cmd.inputs, cmd.outputs);
            }

            cmd.parameter = parameter;
            cmd.effect_enabled = effect_info.IsEnabled();
            cmd.state = WorkbufferOffsetOf(state_buffer);
            cmd.workbuffer = effect_info.GetWorkbuffer(-1);
            cmd.long_size_pre_delay_supported = long_size_pre_delay_supported;
        }
    }

    GenerateEnd<ReverbCommand>(cmd);
}

void CommandBuffer::GenerateI3dl2ReverbCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                               const int16_t buffer_offset) {
    auto& cmd{GenerateStart<I3dl2ReverbCommand, CommandId::I3dl2Reverb>(node_id)};

    const auto& parameter{
        *reinterpret_cast<I3dl2ReverbInfo::ParameterVersion1*>(effect_info.GetParameter())};
    const auto state{effect_info.GetStateBuffer()};

    if (IsChannelCountValid(parameter.channel_count)) {
        const auto state_buffer{
            memory_pool->Translate(uint64_t(state), sizeof(I3dl2ReverbInfo::State))};
        if (state_buffer) {
            for (int16_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }

            if (!behavior->IsI3dl2ReverbChannelMappingChanged() && parameter.channel_count == 6) {
                UseOldChannelMapping(cmd.inputs, cmd.outputs);
            }

            cmd.parameter = parameter;
            cmd.effect_enabled = effect_info.IsEnabled();
            cmd.state = WorkbufferOffsetOf(state_buffer);
            cmd.workbuffer = effect_info.GetWorkbuffer(-1);
        }
    }

    GenerateEnd<I3dl2ReverbCommand>(cmd);
}

void CommandBuffer::GeneratePerformanceCommand(const int32_t node_id, const PerformanceState state,
                                               const PerformanceEntryAddresses& entry_addresses) {
    auto& cmd{GenerateStart<PerformanceCommand, CommandId::Performance>(node_id)};

    const WorkbufferOffset entry{WorkbufferOffsetOf(entry_addresses.translated_address)};
    cmd.state = state;
    if (entry != NoWorkbufferOffset) {
        cmd.entry_start_time = entry + entry_addresses.entry_start_time_offset;
        cmd.entry_processed_time = entry + entry_addresses.entry_processed_time_offset;
        cmd.header_entry_count = entry + entry_addresses.header_entry_count_offset;
    }

    GenerateEnd<PerformanceCommand>(cmd);
}

void CommandBuffer::GenerateClearMixCommand(const int32_t node_id) {
    auto& cmd{GenerateStart<ClearMixBufferCommand, CommandId::ClearMixBuffer>(node_id)};
    GenerateEnd<ClearMixBufferCommand>(cmd);
}

void CommandBuffer::GenerateCopyMixBufferCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                                 const int16_t buffer_offset, const int8_t channel) {
    auto& cmd{GenerateStart<CopyMixBufferCommand, CommandId::CopyMixBuffer>(node_id)};

    const auto& biquad_info = static_cast<const BiquadFilterInfo&>(effect_info);
    if (biquad_info.UsesFloatParameterFormat()) {
        const auto& parameter_v2{
            *reinterpret_cast<BiquadFilterInfo::ParameterVersion2*>(effect_info.GetParameter())};
        cmd.input_index = buffer_offset + parameter_v2.inputs[channel];
        cmd.output_index = buffer_offset + parameter_v2.outputs[channel];
        GenerateEnd<CopyMixBufferCommand>(cmd);
        return;
    }

    const auto& parameter{
        *reinterpret_cast<BiquadFilterInfo::ParameterVersion1*>(effect_info.GetParameter())};
    cmd.input_index = buffer_offset + parameter.inputs[channel];
    cmd.output_index = buffer_offset + parameter.outputs[channel];

    GenerateEnd<CopyMixBufferCommand>(cmd);
}

void CommandBuffer::GenerateLightLimiterCommand(
    const int32_t node_id, const int16_t buffer_offset,
    const LightLimiterInfo::ParameterVersion1& parameter, const LightLimiterInfo::State& state,
    const bool enabled, const uint64_t workbuffer) {
    auto& cmd{GenerateStart<LightLimiterVersion1Command, CommandId::LightLimiterVersion1>(node_id)};

    if (IsChannelCountValid(parameter.channel_count)) {
        const auto state_buffer{
            memory_pool->Translate(uint64_t(&state), sizeof(LightLimiterInfo::State))};
        if (state_buffer) {
            for (int8_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }

            std::memcpy(&cmd.parameter, &parameter, sizeof(LightLimiterInfo::ParameterVersion1));
            cmd.effect_enabled = enabled;
            cmd.state = WorkbufferOffsetOf(state_buffer);
            cmd.workbuffer = workbuffer;
        }
    }

    GenerateEnd<LightLimiterVersion1Command>(cmd);
}

void CommandBuffer::GenerateLightLimiterCommand(
    const int32_t node_id, const int16_t buffer_offset,
    const LightLimiterInfo::ParameterVersion2& parameter,
    const LightLimiterInfo::StatisticsInternal& statistics, const LightLimiterInfo::State& state,
    const bool enabled, const uint64_t workbuffer) {
    auto& cmd{GenerateStart<LightLimiterVersion2Command, CommandId::LightLimiterVersion2>(node_id)};
    if (IsChannelCountValid(parameter.channel_count)) {
        const auto state_buffer{
            memory_pool->Translate(uint64_t(&state), sizeof(LightLimiterInfo::State))};
        if (state_buffer) {
            for (int8_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }

            cmd.parameter = parameter;
            cmd.effect_enabled = enabled;
            cmd.state = WorkbufferOffsetOf(state_buffer);
            if (cmd.parameter.statistics_enabled) {
                cmd.result_state = WorkbufferOffsetOf(memory_pool->Translate(
                    uint64_t(&statistics), sizeof(LightLimiterInfo::StatisticsInternal)));
            } else {
                cmd.result_state = NoWorkbufferOffset;
            }
            cmd.workbuffer = workbuffer;
        }
    }

    GenerateEnd<LightLimiterVersion2Command>(cmd);
}

void CommandBuffer::GenerateMultitapBiquadFilterCommand(const int32_t node_id, VoiceInfo& voice_info,
                                                        const VoiceState& voice_state,
                                                        const int16_t buffer_count, const int8_t channel) {
    auto& cmd{GenerateStart<MultiTapBiquadFilterCommand, CommandId::MultiTapBiquadFilter>(node_id)};

    cmd.input = buffer_count + channel;
    cmd.output = buffer_count + channel;
    cmd.biquads = voice_info.biquads;

    if (voice_info.use_float_biquads) {
        cmd.biquads_float = voice_info.biquads_float;
        cmd.use_float_coefficients = true;
    } else {
        cmd.use_float_coefficients = false;
    }

    cmd.states[0] = WorkbufferOffsetOf(
        memory_pool->Translate(uint64_t(voice_state.biquad_states[0].data()),
                               MaxBiquadFilters * sizeof(VoiceState::BiquadFilterState)));
    cmd.states[1] = WorkbufferOffsetOf(
        memory_pool->Translate(uint64_t(voice_state.biquad_states[1].data()),
                               MaxBiquadFilters * sizeof(VoiceState::BiquadFilterState)));

    cmd.needs_init[0] = !voice_info.biquad_initialized[0];
    cmd.needs_init[1] = !voice_info.biquad_initialized[1];
    cmd.filter_tap_count = MaxBiquadFilters;

    GenerateEnd<MultiTapBiquadFilterCommand>(cmd);
}

void CommandBuffer::GenerateCaptureCommand(const int32_t node_id, EffectInfoBase& effect_info,
                                           const int16_t input_index, const int16_t output_index,
                                           const int16_t buffer_offset, const uint32_t update_count,
                                           const uint32_t count_max, const uint32_t write_offset) {
    auto& cmd{GenerateStart<CaptureCommand, CommandId::Capture>(node_id)};

    if (effect_info.GetSendBuffer()) {
        cmd.input = buffer_offset + input_index;
        cmd.output = buffer_offset + output_index;
        cmd.send_buffer_info = effect_info.GetSendBufferInfo();
        cmd.send_buffer = effect_info.GetSendBuffer();
        cmd.count_max = count_max;
        cmd.write_offset = write_offset;
        cmd.update_count = update_count;
        cmd.effect_enabled = effect_info.IsEnabled();
    }

    GenerateEnd<CaptureCommand>(cmd);
}

void CommandBuffer::GenerateCompressorCommand(int16_t buffer_offset, EffectInfoBase& effect_info,
                                              int32_t node_id) {
    auto& cmd{GenerateStart<CompressorCommand, CommandId::Compressor>(node_id)};

    auto& parameter{
        *reinterpret_cast<CompressorInfo::ParameterVersion2*>(effect_info.GetParameter())};
    auto state{reinterpret_cast<CompressorInfo::State*>(effect_info.GetStateBuffer())};

    if (IsChannelCountValid(parameter.channel_count)) {
        uint64_t state_buffer{memory_pool->Translate(uint64_t(state), sizeof(CompressorInfo::State))};
        if (state_buffer) {
            for (uint16_t channel = 0; channel < parameter.channel_count; channel++) {
                cmd.inputs[channel] = buffer_offset + parameter.inputs[channel];
                cmd.outputs[channel] = buffer_offset + parameter.outputs[channel];
            }
            cmd.parameter = parameter;
            cmd.effect_enabled = effect_info.IsEnabled();
            cmd.state = WorkbufferOffsetOf(state_buffer);
        }
    }

    GenerateEnd<CompressorCommand>(cmd);
}

} // namespace AudioCore::Renderer
