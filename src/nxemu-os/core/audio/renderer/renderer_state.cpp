// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// What a save state keeps of an audio renderer. The buffers that a frame is mixed in and the lists of
// commands are not saved: the next frame makes them again. The memory of the effects (the tail of a
// reverb) is not either, the DSP starts them again from silence.

#include <cstring>

#include "common/state_archive.h"
#include "core/audio/renderer/effect/effect_reset.h"
#include "core/audio/renderer/sink/circular_buffer_sink_info.h"
#include "core/audio/renderer/sink/device_sink_info.h"
#include "core/audio/renderer/system.h"
#include "nxemu-audio/renderer/voice/voice_state.h"

template <>
inline constexpr bool Common::IsStatePlain<AudioCore::Renderer::BehaviorInfo::ErrorInfo> = true;
template <>
inline constexpr bool Common::IsStatePlain<BiquadFilterParameter> = true;
template <>
inline constexpr bool Common::IsStatePlain<BiquadFilterParameter2> = true;
template <>
inline constexpr bool Common::IsStatePlain<AudioCore::Renderer::SplitterDestinationData::BiquadFilterParameter2> = true;

namespace AudioCore::Renderer {

namespace {

// A pointer to an element of a table that the renderer has made, or null
template <typename T>
void Element(Common::StateArchive& ar, T*& element, std::span<T> table) {
    std::uint32_t number = element ? static_cast<std::uint32_t>(element - table.data()) + 1 : 0;
    ar(number);
    if (number > table.size()) {
        throw Common::StateError("The state of the audio renderer is damaged");
    }
    if (ar.IsLoading()) {
        element = number == 0 ? nullptr : &table[number - 1];
    }
}

void RawBytes(Common::StateArchive& ar, std::span<VoiceState> states) {
    static_assert(std::is_standard_layout_v<VoiceState>);
    ar.Bytes(states.data(), states.size_bytes());
}

} // namespace

void MemoryPoolInfo::Serialize(Common::StateArchive& ar) {
    ar(cpu_address, dsp_address, size, location, in_use);
}

void AddressInfo::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    ar(cpu_address, size, dsp_address);
    Element(ar, memory_pool, pools);
}

void VoiceInfo::WaveBuffer::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    buffer_address.Serialize(ar, pools);
    context_address.Serialize(ar, pools);
    ar(start_offset, end_offset, loop, stream_ended, sent_to_DSP, loop_start_offset, loop_end_offset,
       loop_count);
}

void VoiceInfo::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    ar(in_use, is_new, was_playing, sample_format, sample_rate, channel_count, id, node_id, mix_id,
       current_play_state, last_play_state, priority, sort_order, pitch, volume, prev_volume, biquads,
       biquads_float, use_float_biquads, wave_buffer_count, wave_buffer_index, flags,
       channel_resource_ids, splitter_id, src_quality, voice_dropped, data_unmapped, buffer_unmapped,
       biquad_initialized, flush_buffer_count);
    data_address.Serialize(ar, pools);
    for (WaveBuffer& buffer : wavebuffers) {
        buffer.Serialize(ar, pools);
    }
}

void VoiceContext::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    for (VoiceInfo& voice : voices) {
        voice.Serialize(ar, pools);
    }
    for (VoiceChannelResource& resource : channel_resources) {
        ar(resource.mix_volumes, resource.prev_mix_volumes, resource.in_use);
    }
    RawBytes(ar, cpu_states);
    RawBytes(ar, dsp_states);
    ar(active_count);
}

void EdgeMatrix::Serialize(Common::StateArchive& ar) {
    const size_t size = edges.buffer.size();
    ar(edges.buffer);
    if (edges.buffer.size() != size) {
        throw Common::StateError("The state of the audio renderer is damaged");
    }
}

void MixInfo::Serialize(Common::StateArchive& ar) {
    ar(volume, sample_rate, buffer_count, in_use, enabled, mix_id, node_id, buffer_offset,
       distance_from_final_mix, dst_mix_id, mix_volumes, dst_splitter_id);
}

void MixContext::Serialize(Common::StateArchive& ar) {
    for (MixInfo& mix : mix_infos) {
        mix.Serialize(ar);
    }
    for (MixInfo*& sorted : sorted_mix_infos) {
        Element(ar, sorted, mix_infos);
    }
    for (int32_t& order : effect_process_order_buffer) {
        ar(order);
    }
    edge_matrix.Serialize(ar);
}

void EffectInfoBase::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    ar(enabled, buffer_unmapped, usage_state, mix_id, process_order, send_buffer_info, send_buffer,
       return_buffer_info, return_buffer, parameter);
    for (AddressInfo& workbuffer : workbuffers) {
        workbuffer.Serialize(ar, pools);
    }
}

void EffectContext::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    for (EffectInfoBase& effect : effect_infos) {
        EffectInfoBase::Type type = effect.GetType();
        ar(type);
        if (ar.IsLoading()) {
            ResetEffect(&effect, type);
        }
        effect.Serialize(ar, pools);
        if (ar.IsLoading()) {
            std::launder(&effect)->Restart();
        }
    }
    for (std::span<EffectResultState> states : {result_states_cpu, result_states_dsp}) {
        for (EffectResultState& state : states) {
            ar(state.state);
        }
    }
}

void SinkInfoBase::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    ar(in_use, buffer_unmapped, node_id, parameter);
    if (type == Type::DeviceSink) {
        // It gets an upsampler again when it needs one.
        for (Common::FixedPoint<16, 16>& coefficient : reinterpret_cast<DeviceState*>(state.data())->downmix_coeff) {
            ar.Bytes(&coefficient, sizeof(coefficient));
        }
    } else if (type == Type::CircularBufferSink) {
        CircularBufferState& circular = *reinterpret_cast<CircularBufferState*>(state.data());
        ar(circular.last_pos2, circular.current_pos, circular.last_pos);
        circular.address_info.Serialize(ar, pools);
    }
}

void SinkContext::Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools) {
    for (SinkInfoBase& sink : sink_infos) {
        SinkInfoBase::Type type = sink.GetType();
        ar(type);
        if (ar.IsLoading()) {
            switch (type) {
            case SinkInfoBase::Type::DeviceSink:
                std::construct_at(reinterpret_cast<DeviceSinkInfo*>(&sink));
                break;
            case SinkInfoBase::Type::CircularBufferSink:
                std::construct_at(reinterpret_cast<CircularBufferSinkInfo*>(&sink));
                break;
            default:
                std::construct_at(&sink);
                break;
            }
        }
        sink.Serialize(ar, pools);
    }
}

void SplitterDestinationData::Serialize(Common::StateArchive& ar,
                                        std::span<SplitterDestinationData> all_destinations) {
    ar(destination_id, mix_volumes, prev_mix_volumes, biquad_filters, in_use, need_update);
    Element(ar, next, all_destinations);
}

void SplitterInfo::Serialize(Common::StateArchive& ar,
                             std::span<SplitterDestinationData> all_destinations) {
    ar(sample_rate, destination_count, has_new_connection, channel_count);
    Element(ar, destinations, all_destinations);
}

void SplitterContext::Serialize(Common::StateArchive& ar) {
    const std::span<SplitterDestinationData> all_destinations{
        splitter_destinations, static_cast<size_t>(destinations_count)};
    for (SplitterDestinationData& destination : all_destinations) {
        destination.Serialize(ar, all_destinations);
    }
    for (SplitterInfo& info : splitter_infos) {
        info.Serialize(ar, all_destinations);
    }
}

void BehaviorInfo::Serialize(Common::StateArchive& ar) {
    ar.Bytes(&flags, sizeof(flags));
    ar(errors, error_count);
}

void System::Serialize(Common::StateArchive& ar) {
    std::scoped_lock l{lock};
    ar.Expect(static_cast<uint32_t>(voice_context.GetCount()), "voices of the audio renderer");
    ar(active, state, render_time_limit_percent, drop_voice_param, frames_elapsed);
    behavior.Serialize(ar);
    for (MemoryPoolInfo& pool : memory_pool_workbuffer) {
        pool.Serialize(ar);
    }
    voice_context.Serialize(ar, memory_pool_workbuffer);
    mix_context.Serialize(ar);
    effect_context.Serialize(ar, memory_pool_workbuffer);
    sink_context.Serialize(ar, memory_pool_workbuffer);
    splitter_context.Serialize(ar);
    for (int32_t& sample : depop_buffer) {
        ar(sample);
    }
    if (ar.IsLoading()) {
        reset_command_buffers = true;
    }
}

} // namespace AudioCore::Renderer
