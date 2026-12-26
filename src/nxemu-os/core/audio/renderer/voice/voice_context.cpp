// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <ranges>

#include "core/audio/renderer/voice/voice_context.h"
#include "common/polyfill_ranges.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::Renderer {

VoiceState& VoiceContext::GetDspSharedState(const uint32_t index) {
    if (index >= dsp_states.size()) {
        LOG_ERROR(Service_Audio, "Invalid voice dsp state index {:04X}", index);
    }
    return dsp_states[index];
}

VoiceChannelResource& VoiceContext::GetChannelResource(const uint32_t index) {
    if (index >= channel_resources.size()) {
        LOG_ERROR(Service_Audio, "Invalid voice channel resource index {:04X}", index);
    }
    return channel_resources[index];
}

void VoiceContext::Initialize(std::span<VoiceInfo*> sorted_voice_infos_,
                              std::span<VoiceInfo> voice_infos_,
                              std::span<VoiceChannelResource> voice_channel_resources_,
                              std::span<VoiceState> cpu_states_, std::span<VoiceState> dsp_states_,
                              const uint32_t voice_count_) {
    sorted_voice_info = sorted_voice_infos_;
    voices = voice_infos_;
    channel_resources = voice_channel_resources_;
    cpu_states = cpu_states_;
    dsp_states = dsp_states_;
    voice_count = voice_count_;
    active_count = 0;
}

VoiceInfo* VoiceContext::GetSortedInfo(const uint32_t index) {
    if (index >= sorted_voice_info.size()) {
        LOG_ERROR(Service_Audio, "Invalid voice sorted info index {:04X}", index);
    }
    return sorted_voice_info[index];
}

VoiceInfo& VoiceContext::GetInfo(const uint32_t index) {
    if (index >= voices.size()) {
        LOG_ERROR(Service_Audio, "Invalid voice info index {:04X}", index);
    }
    return voices[index];
}

VoiceState& VoiceContext::GetState(const uint32_t index) {
    if (index >= cpu_states.size()) {
        LOG_ERROR(Service_Audio, "Invalid voice cpu state index {:04X}", index);
    }
    return cpu_states[index];
}

uint32_t VoiceContext::GetStateCount() const {
    return static_cast<uint32_t>(cpu_states.size());
}

uint32_t VoiceContext::GetCount() const {
    return voice_count;
}

uint32_t VoiceContext::GetActiveCount() const {
    return active_count;
}

void VoiceContext::SetActiveCount(const uint32_t active_count_) {
    active_count = active_count_;
}

void VoiceContext::SortInfo() {
    for (uint32_t i = 0; i < voice_count; i++) {
        sorted_voice_info[i] = &voices[i];
    }

    std::ranges::sort(sorted_voice_info, [](const VoiceInfo* a, const VoiceInfo* b) {
        return a->priority != b->priority ? a->priority > b->priority
                                          : a->sort_order > b->sort_order;
    });
}

void VoiceContext::UpdateStateByDspShared() {
    std::memcpy(cpu_states.data(), dsp_states.data(), voice_count * sizeof(VoiceState));
}

} // namespace AudioCore::Renderer
