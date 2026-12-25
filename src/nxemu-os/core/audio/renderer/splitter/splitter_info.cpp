// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/renderer/splitter/splitter_info.h"

namespace AudioCore::Renderer {

SplitterInfo::SplitterInfo(const int32_t id_) : id{id_} {}

void SplitterInfo::InitializeInfos(SplitterInfo* splitters, const uint32_t count) {
    if (splitters == nullptr) {
        return;
    }

    for (uint32_t i = 0; i < count; i++) {
        auto& splitter{splitters[i]};
        splitter.destinations = nullptr;
        splitter.destination_count = 0;
        splitter.has_new_connection = true;
    }
}

uint32_t SplitterInfo::Update(const InParameter* params) {
    if (params->id != id) {
        return 0;
    }
    sample_rate = params->sample_rate;
    has_new_connection = true;
    return static_cast<uint32_t>((sizeof(InParameter) + 3 * sizeof(int32_t)) +
                            params->destination_count * sizeof(int32_t));
}

SplitterDestinationData* SplitterInfo::GetData(const uint32_t destination_id) {
    auto out_destination{destinations};
    uint32_t i{0};
    while (i < destination_id) {
        if (out_destination == nullptr) {
            break;
        }
        out_destination = out_destination->GetNext();
        i++;
    }

    return out_destination;
}

uint32_t SplitterInfo::GetDestinationCount() const {
    return destination_count;
}

void SplitterInfo::SetDestinationCount(const uint32_t count) {
    destination_count = count;
}

bool SplitterInfo::HasNewConnection() const {
    return has_new_connection;
}

void SplitterInfo::ClearNewConnectionFlag() {
    has_new_connection = false;
}

void SplitterInfo::SetNewConnectionFlag() {
    has_new_connection = true;
}

void SplitterInfo::UpdateInternalState() {
    auto destination{destinations};
    while (destination != nullptr) {
        destination->UpdateInternalState();
        destination = destination->GetNext();
    }
}

void SplitterInfo::SetDestinations(SplitterDestinationData* destinations_) {
    destinations = destinations_;
}

} // namespace AudioCore::Renderer
