// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/renderer/sink/sink_context.h"

namespace AudioCore::Renderer {

void SinkContext::Initialize(std::span<SinkInfoBase> sink_infos_, const uint32_t sink_count_) {
    sink_infos = sink_infos_;
    sink_count = sink_count_;
}

SinkInfoBase* SinkContext::GetInfo(const uint32_t index) {
    return &sink_infos[index];
}

uint32_t SinkContext::GetCount() const {
    return sink_count;
}

} // namespace AudioCore::Renderer
