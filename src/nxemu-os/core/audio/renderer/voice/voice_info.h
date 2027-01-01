// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/common/wave_buffer.h"
#include "core/audio/renderer/behavior/behavior_info.h"
#include "nxemu-audio/renderer/command/effect/biquad_filter.h"
#include "core/audio/renderer/memory/address_info.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

struct VoiceState;

namespace AudioCore::Renderer {
class PoolMapper;
class VoiceContext;

/**
 * Represents one voice. Voices are essentially noises, and they can be further mixed and have
 * effects applied to them, but voices are the basis of all sounds.
 */
class VoiceInfo {
public:
    enum class ServerPlayState {
        Started,
        Stopped,
        RequestStop,
        Paused,
    };

    struct Flags {
        uint8_t IsVoicePlayedSampleCountResetAtLoopPointSupported : 1;
        uint8_t IsVoicePitchAndSrcSkippedSupported : 1;
    };

    /**
     * A wavebuffer contains information on the data source buffers.
     */
    struct WaveBuffer {
        void Copy(WaveBufferVersion1& other) {
            other.buffer = buffer_address.GetReference(true);
            other.buffer_size = buffer_address.GetSize();
            other.start_offset = start_offset;
            other.end_offset = end_offset;
            other.loop = loop;
            other.stream_ended = stream_ended;

            if (context_address.GetCpuAddr()) {
                other.context = context_address.GetReference(true);
                other.context_size = context_address.GetSize();
            } else {
                other.context = uint64_t(0);
                other.context_size = 0;
            }
        }

        void Copy(WaveBufferVersion2& other) {
            other.buffer = buffer_address.GetReference(true);
            other.buffer_size = buffer_address.GetSize();
            other.start_offset = start_offset;
            other.end_offset = end_offset;
            other.loop_start_offset = loop_start_offset;
            other.loop_end_offset = loop_end_offset;
            other.loop = loop;
            other.loop_count = loop_count;
            other.stream_ended = stream_ended;

            if (context_address.GetCpuAddr()) {
                other.context = context_address.GetReference(true);
                other.context_size = context_address.GetSize();
            } else {
                other.context = uint64_t(0);
                other.context_size = 0;
            }
        }

        void Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools);

        void Initialize() {
            buffer_address.Setup(0, 0);
            context_address.Setup(0, 0);
            start_offset = 0;
            end_offset = 0;
            loop = false;
            stream_ended = false;
            sent_to_DSP = true;
            loop_start_offset = 0;
            loop_end_offset = 0;
            loop_count = 0;
        }
        /// Game memory address of the wavebuffer data
        AddressInfo buffer_address{0, 0};
        /// Context for decoding, used for ADPCM
        AddressInfo context_address{0, 0};
        /// Starting offset for the wavebuffer
        uint32_t start_offset{};
        /// Ending offset the wavebuffer
        uint32_t end_offset{};
        /// Should this wavebuffer loop?
        bool loop{};
        /// Has this wavebuffer ended?
        bool stream_ended{};
        /// Has this wavebuffer been sent to the AudioRenderer?
        bool sent_to_DSP{true};
        /// Starting offset when looping, can differ from start_offset
        uint32_t loop_start_offset{};
        /// Ending offset when looping, can differ from end_offset
        uint32_t loop_end_offset{};
        /// Number of times to loop this wavebuffer
        int32_t loop_count{};
    };

    struct WaveBufferInternal {
        /* 0x00 */ uint64_t address;
        /* 0x08 */ uint64_t size;
        /* 0x10 */ int32_t start_offset;
        /* 0x14 */ int32_t end_offset;
        /* 0x18 */ bool loop;
        /* 0x19 */ bool stream_ended;
        /* 0x1A */ bool sent_to_DSP;
        /* 0x1C */ int32_t loop_count;
        /* 0x20 */ uint64_t context_address;
        /* 0x28 */ uint64_t context_size;
        /* 0x30 */ uint32_t loop_start;
        /* 0x34 */ uint32_t loop_end;
    };
    static_assert(sizeof(WaveBufferInternal) == 0x38,
                  "VoiceInfo::WaveBufferInternal has the wrong size!");

    struct InParameter {
        /* 0x000 */ uint32_t id;
        /* 0x004 */ uint32_t node_id;
        /* 0x008 */ bool is_new;
        /* 0x009 */ bool in_use;
        /* 0x00A */ PlayState play_state;
        /* 0x00B */ SampleFormat sample_format;
        /* 0x00C */ uint32_t sample_rate;
        /* 0x010 */ int32_t priority;
        /* 0x014 */ int32_t sort_order;
        /* 0x018 */ uint32_t channel_count;
        /* 0x01C */ float pitch;
        /* 0x020 */ float volume;
        /* 0x024 */ std::array<BiquadFilterParameter, MaxBiquadFilters> biquads;
        /* 0x03C */ uint32_t wave_buffer_count;
        /* 0x040 */ uint16_t wave_buffer_index;
        /* 0x042 */ char unk042[0x6];
        /* 0x048 */ uint64_t src_data_address;
        /* 0x050 */ uint64_t src_data_size;
        /* 0x058 */ uint32_t mix_id;
        /* 0x05C */ uint32_t splitter_id;
        /* 0x060 */ std::array<WaveBufferInternal, MaxWaveBuffers> wave_buffer_internal;
        /* 0x140 */ std::array<uint32_t, MaxChannels> channel_resource_ids;
        /* 0x158 */ bool clear_voice_drop;
        /* 0x159 */ uint8_t flush_buffer_count;
        /* 0x15A */ char unk15A[0x2];
        /* 0x15C */ Flags flags;
        /* 0x15D */ char unk15D[0x1];
        /* 0x15E */ SrcQuality src_quality;
        /* 0x15F */ char unk15F[0x11];
    };
    static_assert(sizeof(InParameter) == 0x170, "VoiceInfo::InParameter has the wrong size!");

    struct InParameter2 {
        /* 0x000 */ uint32_t id;
        /* 0x004 */ uint32_t node_id;
        /* 0x008 */ bool is_new;
        /* 0x009 */ bool in_use;
        /* 0x00A */ PlayState play_state;
        /* 0x00B */ SampleFormat sample_format;
        /* 0x00C */ uint32_t sample_rate;
        /* 0x010 */ int32_t priority;
        /* 0x014 */ int32_t sort_order;
        /* 0x018 */ uint32_t channel_count;
        /* 0x01C */ float pitch;
        /* 0x020 */ float volume;
        /* 0x024 */ std::array<BiquadFilterParameter2, MaxBiquadFilters> biquads;
        /* 0x054 */ uint32_t wave_buffer_count;
        /* 0x058 */ uint32_t wave_buffer_index;
        /* 0x05C */ uint32_t reserved1;
        /* 0x060 */ uint64_t src_data_address;
        /* 0x068 */ uint64_t src_data_size;
        /* 0x070 */ uint32_t mix_id;
        /* 0x074 */ uint32_t splitter_id;
        /* 0x078 */ std::array<WaveBufferInternal, MaxWaveBuffers> wave_buffer_internal;
        /* 0x158 */ std::array<int32_t, MaxChannels> channel_resource_ids;
        /* 0x170 */ bool clear_voice_drop;
        /* 0x171 */ uint8_t flush_buffer_count;
        /* 0x172 */ uint16_t reserved2;
        /* 0x174 */ Flags flags;
        /* 0x175 */ uint8_t reserved3;
        /* 0x176 */ SrcQuality src_quality;
        /* 0x177 */ uint8_t reserved4;
        /* 0x178 */ uint32_t external_context;
        /* 0x17C */ uint32_t external_context_size;
        /* 0x180 */ uint32_t reserved5;
        /* 0x184 */ uint32_t reserved6;
    };
    static_assert(sizeof(InParameter2) == 0x188, "VoiceInfo::InParameter2 has the wrong size!");

    struct OutStatus {
        /* 0x00 */ uint64_t played_sample_count;
        /* 0x08 */ uint32_t wave_buffers_consumed;
        /* 0x0C */ bool voice_dropped;
    };
    static_assert(sizeof(OutStatus) == 0x10, "OutStatus::InParameter has the wrong size!");

    VoiceInfo();

    /**
     * Initialize this voice.
     */
    void Initialize();

    /**
     * Does this voice need an update?
     *
     * @param params - Input parameters to check matching.
     *
     * @return True if this voice needs an update, otherwise false.
     */
    bool ShouldUpdateParameters(const InParameter& params) const;

    /**
     * Update the parameters of this voice.
     *
     * @param error_info  - Output error code.
     * @param params      - Input parameters to update from.
     * @param pool_mapper - Used to map buffers.
     * @param behavior    - behavior to check supported features.
     */
    void UpdateParameters(BehaviorInfo::ErrorInfo& error_info, const InParameter& params,
                          const PoolMapper& pool_mapper, const BehaviorInfo& behavior);

    /**
     * Update the current play state.
     *
     * @param state - New play state for this voice.
     */
    void UpdatePlayState(PlayState state);

    /**
     * Update the current sample rate conversion quality.
     *
     * @param quality - New quality.
     */
    void UpdateSrcQuality(SrcQuality quality);

    /**
     * Update all wavebuffers.
     *
     * @param error_infos  - Output 2D array of errors, 2 per wavebuffer.
     * @param error_count  - Number of errors provided. Unused.
     * @param params       - Input parameters to be used for the update.
     * @param voice_states - The voice states for each channel in this voice to be updated.
     * @param pool_mapper  - Used to map the wavebuffers.
     * @param behavior     - Used to check for supported features.
     */
    void UpdateWaveBuffers(std::span<std::array<BehaviorInfo::ErrorInfo, 2>> error_infos,
                           uint32_t error_count, const InParameter& params,
                           std::span<VoiceState*> voice_states, const PoolMapper& pool_mapper,
                           const BehaviorInfo& behavior);

    /**
     * Update a wavebuffer.
     *
     * @param error_info           - Output array of errors.
     * @param wave_buffer          - The wavebuffer to be updated.
     * @param wave_buffer_internal - Input parameters to be used for the update.
     * @param sample_format        - Sample format of the wavebuffer.
     * @param valid                - Is this wavebuffer valid?
     * @param pool_mapper          - Used to map the wavebuffers.
     * @param behavior             - Used to check for supported features.
     */
    void UpdateWaveBuffer(std::span<BehaviorInfo::ErrorInfo> error_info, WaveBuffer& wave_buffer,
                          const WaveBufferInternal& wave_buffer_internal,
                          SampleFormat sample_format, bool valid, const PoolMapper& pool_mapper,
                          const BehaviorInfo& behavior);

    /**
     * Check if the input wavebuffer needs an update.
     *
     * @param wave_buffer_internal - Input wavebuffer parameters to check.
     * @return True if the given wavebuffer needs an update, otherwise false.
     */
    bool ShouldUpdateWaveBuffer(const WaveBufferInternal& wave_buffer_internal) const;

    /**
     * Write the number of played samples, number of consumed wavebuffers and if this voice was
     * dropped, to the given out_status.
     *
     * @param out_status   - Output status to be written to.
     * @param in_params    - Input parameters to check if the wavebuffer is new.
     * @param voice_states - Current host voice states for this voice, source of the output.
     */
    void WriteOutStatus(OutStatus& out_status, const InParameter& in_params,
                        std::span<VoiceState*> voice_states);

    /**
     * Check if this voice should be skipped for command generation.
     * Checks various things such as usage state, whether data is mapped etc.
     *
     * @return True if this voice should not be generated, otherwise false.
     */
    bool ShouldSkip() const;

    /**
     * Check if this voice has any mixing connections.
     *
     * @return True if this voice participates in mixing, otherwise false.
     */
    bool HasAnyConnection() const;

    /**
     * Flush flush_count wavebuffers, marking them as consumed.
     *
     * @param flush_count   - Number of wavebuffers to flush.
     * @param voice_states  - Voice states for these wavebuffers.
     * @param channel_count - Number of active channels.
     */
    void FlushWaveBuffers(uint32_t flush_count, std::span<VoiceState*> voice_states, int8_t channel_count);

    /**
     * Update this voice's parameters on command generation,
     * updating voice states and flushing if needed.
     *
     * @param voice_states  - Voice states for these wavebuffers.
     * @return True if this voice should be generated, otherwise false.
     */
    bool UpdateParametersForCommandGeneration(std::span<VoiceState*> voice_states);

    /**
     * Update this voice on command generation.
     *
     * @param voice_context - Voice context for these wavebuffers.
     *
     * @return True if this voice should be generated, otherwise false.
     */
    bool UpdateForCommandGeneration(VoiceContext& voice_context);

    /**
     * Reset the AudioRenderer-side voice states, and the channel resources for this voice.
     *
     * @param voice_context - Context from which to get the resources.
     */
    void ResetResources(VoiceContext& voice_context) const;

    /// Is this voice in use?
    bool in_use{};
    /// Is this voice new?
    bool is_new{};
    /// Was this voice last playing? Used for depopping
    bool was_playing{};
    /// Sample format of the wavebuffers in this voice
    SampleFormat sample_format{};
    /// Sample rate of the wavebuffers in this voice
    uint32_t sample_rate{};
    /// Number of channels in this voice
    int8_t channel_count{};
    /// Id of this voice
    uint32_t id{};
    /// Node id of this voice
    uint32_t node_id{};
    /// Mix id this voice is mixed to
    uint32_t mix_id{};
    /// Play state of this voice
    ServerPlayState current_play_state{ServerPlayState::Stopped};
    /// Last play state of this voice
    ServerPlayState last_play_state{ServerPlayState::Started};
    /// Priority of this voice, lower is higher
    int32_t priority{};
    /// Sort order of this voice, used when same priority
    int32_t sort_order{};
    /// Pitch of this voice (for sample rate conversion)
    float pitch{};
    /// Current volume of this voice
    float volume{};
    /// Previous volume of this voice
    float prev_volume{};
    /// Biquad filters for generating filter commands on this voice
    std::array<BiquadFilterParameter, MaxBiquadFilters> biquads{};
    /// Float biquad filters for REV15+ (native float coefficients)
    std::array<BiquadFilterParameter2, MaxBiquadFilters> biquads_float{};
    /// Use float biquad coefficients (REV15+)
    bool use_float_biquads{};
    /// Number of active wavebuffers
    uint32_t wave_buffer_count{};
    /// Current playing wavebuffer index
    uint16_t wave_buffer_index{};
    /// Flags controlling decode behavior
    uint16_t flags{};
    /// Game memory for ADPCM coefficients
    AddressInfo data_address{0, 0};
    /// Wavebuffers
    std::array<WaveBuffer, MaxWaveBuffers> wavebuffers{};
    /// Channel resources for this voice
    std::array<uint32_t, MaxChannels> channel_resource_ids{};
    /// Splitter id this voice is connected with
    int32_t splitter_id{UnusedSplitterId};
    /// Sample rate conversion quality
    SrcQuality src_quality{SrcQuality::Medium};
    /// Was this voice dropped due to limited time?
    bool voice_dropped{};
    /// Is this voice's coefficient (data_address) unmapped?
    bool data_unmapped{};
    /// Is this voice's buffers (wavebuffer data and ADPCM context) unmapped?
    bool buffer_unmapped{};
    /// Initialisation state of the biquads
    std::array<bool, MaxBiquadFilters> biquad_initialized{};
    /// Number of wavebuffers to flush
    uint8_t flush_buffer_count{};

    void Serialize(Common::StateArchive& ar, std::span<MemoryPoolInfo> pools);
};

} // namespace AudioCore::Renderer
