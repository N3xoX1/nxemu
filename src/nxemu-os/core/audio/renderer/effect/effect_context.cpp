// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <memory>

#include "core/audio/renderer/effect/delay.h"
#include "core/audio/renderer/effect/effect_context.h"
#include "core/audio/renderer/effect/i3dl2.h"
#include "core/audio/renderer/effect/light_limiter.h"
#include "core/audio/renderer/effect/reverb.h"

namespace AudioCore::Renderer {

namespace {
template <typename Effect>
void DestroyState(EffectInfoBase& effect) {
    // An effect that the DSP never ran has a state of zeros, which owns nothing.
    std::destroy_at(reinterpret_cast<typename Effect::State*>(effect.GetStateBuffer()));
    std::fill_n(effect.GetStateBuffer(), sizeof(typename Effect::State), uint8_t{0});
}
} // namespace

void EffectContext::Initialize(std::span<EffectInfoBase> effect_infos_, const uint32_t effect_count_,
                               std::span<EffectResultState> result_states_cpu_,
                               std::span<EffectResultState> result_states_dsp_,
                               const size_t dsp_state_count_) {
    effect_infos = effect_infos_;
    effect_count = effect_count_;
    result_states_cpu = result_states_cpu_;
    result_states_dsp = result_states_dsp_;
    dsp_state_count = dsp_state_count_;
}

EffectInfoBase& EffectContext::GetInfo(const uint32_t index) {
    return effect_infos[index];
}

EffectResultState& EffectContext::GetResultState(const uint32_t index) {
    return result_states_cpu[index];
}

EffectResultState& EffectContext::GetDspSharedResultState(const uint32_t index) {
    return result_states_dsp[index];
}

uint32_t EffectContext::GetCount() const {
    return effect_count;
}

void EffectContext::UpdateStateByDspShared() {
    for (size_t i = 0; i < dsp_state_count; i++) {
        effect_infos[i].UpdateResultState(result_states_cpu[i], result_states_dsp[i]);
    }
}

void EffectContext::ReleaseStates() {
    for (EffectInfoBase& effect : effect_infos) {
        switch (effect.GetType()) {
        case EffectInfoBase::Type::Delay:
            DestroyState<DelayInfo>(effect);
            break;
        case EffectInfoBase::Type::Reverb:
            DestroyState<ReverbInfo>(effect);
            break;
        case EffectInfoBase::Type::I3dl2Reverb:
            DestroyState<I3dl2ReverbInfo>(effect);
            break;
        case EffectInfoBase::Type::LightLimiter:
            DestroyState<LightLimiterInfo>(effect);
            break;
        default:
            break;
        }
    }
}

} // namespace AudioCore::Renderer
