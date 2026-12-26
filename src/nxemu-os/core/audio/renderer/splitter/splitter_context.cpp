// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/common/audio_renderer_parameter.h"
#include "core/audio/common/workbuffer_allocator.h"
#include "core/audio/renderer/behavior/behavior_info.h"
#include "core/audio/renderer/splitter/splitter_context.h"
#include "common/alignment.h"

namespace AudioCore::Renderer {

namespace {
/// Whether size bytes at offset lie inside the section.
bool Fits(std::span<const uint8_t> input, uint64_t offset, uint64_t size) {
    return offset <= input.size() && size <= input.size() - offset;
}
} // namespace

SplitterDestinationData* SplitterContext::GetDestinationData(const int32_t splitter_id,
                                                             const int32_t destination_id) {
    return splitter_infos[splitter_id].GetData(destination_id);
}

SplitterInfo& SplitterContext::GetInfo(const int32_t splitter_id) {
    return splitter_infos[splitter_id];
}

uint32_t SplitterContext::GetDataCount() const {
    return destinations_count;
}

uint32_t SplitterContext::GetInfoCount() const {
    return info_count;
}

SplitterDestinationData& SplitterContext::GetData(const uint32_t index) {
    return splitter_destinations[index];
}

void SplitterContext::Setup(std::span<SplitterInfo> splitter_infos_, const uint32_t splitter_info_count_,
                            SplitterDestinationData* splitter_destinations_,
                            const uint32_t destination_count_, const bool splitter_bug_fixed_,
                            const BehaviorInfo& behavior) {
    splitter_infos = splitter_infos_;
    info_count = splitter_info_count_;
    splitter_destinations = splitter_destinations_;
    destinations_count = destination_count_;
    splitter_bug_fixed = splitter_bug_fixed_;
    splitter_prev_volume_reset_supported = behavior.IsSplitterPrevVolumeResetSupported();
    splitter_biquad_param_supported = behavior.IsBiquadFilterParameterForSplitterEnabled();
    splitter_float_coeff_supported = behavior.IsSplitterDestinationV2bSupported();
}

bool SplitterContext::UsingSplitter() const {
    return splitter_infos.size() > 0 && info_count > 0 && splitter_destinations != nullptr &&
           destinations_count > 0;
}

void SplitterContext::ClearAllNewConnectionFlag() {
    for (int32_t i = 0; i < info_count; i++) {
        splitter_infos[i].SetNewConnectionFlag();
    }
}

bool SplitterContext::Initialize(const BehaviorInfo& behavior,
                                 const AudioRendererParameterInternal& params,
                                 WorkbufferAllocator& allocator) {
    if (behavior.IsSplitterSupported() && params.splitter_infos > 0 &&
        params.splitter_destinations > 0) {
        splitter_infos = allocator.Allocate<SplitterInfo>(params.splitter_infos, 0x10);

        for (uint32_t i = 0; i < params.splitter_infos; i++) {
            std::construct_at<SplitterInfo>(&splitter_infos[i], static_cast<int32_t>(i));
        }

        if (splitter_infos.size() == 0) {
            splitter_infos = {};
            return false;
        }

        splitter_destinations =
            allocator.Allocate<SplitterDestinationData>(params.splitter_destinations, 0x10).data();

        for (int32_t i = 0; i < params.splitter_destinations; i++) {
            std::construct_at<SplitterDestinationData>(&splitter_destinations[i], i);
        }

        if (params.splitter_destinations <= 0) {
            splitter_infos = {};
            splitter_destinations = nullptr;
            return false;
        }

        Setup(splitter_infos, params.splitter_infos, splitter_destinations,
              params.splitter_destinations, behavior.IsSplitterBugFixed(), behavior);
    }
    return true;
}

bool SplitterContext::Update(std::span<const uint8_t> input) {
    if (destinations_count == 0 || info_count == 0) {
        return true;
    }

    if (!Fits(input, 0, sizeof(InParameterHeader))) {
        return false;
    }
    auto in_params{reinterpret_cast<const InParameterHeader*>(input.data())};

    if (in_params->magic != GetSplitterInParamHeaderMagic()) {
        return false;
    }

    for (auto& splitter_info : splitter_infos) {
        splitter_info.ClearNewConnectionFlag();
    }

    uint32_t offset{sizeof(InParameterHeader)};
    offset = UpdateInfo(input, offset, in_params->info_count);
    UpdateData(input, offset, in_params->destination_count);
    return true;
}

uint32_t SplitterContext::UpdateInfo(std::span<const uint8_t> input, uint32_t offset, const uint32_t splitter_count) {
    for (uint32_t i = 0; i < splitter_count; i++) {
        if (!Fits(input, offset, sizeof(SplitterInfo::InParameter))) {
            break;
        }
        auto info_header{
            reinterpret_cast<const SplitterInfo::InParameter*>(input.data() + offset)};

        if (info_header->magic != GetSplitterInfoMagic()) {
            break;
        }

        if (info_header->id < 0 || info_header->id >= info_count) {
            break;
        }

        // The entry is the header, then the destination ids and three more words, the size
        // SplitterInfo::Update consumes.
        const uint64_t ids_size{3 * sizeof(int32_t) + uint64_t{info_header->destination_count} * sizeof(uint32_t)};
        if (!Fits(input, offset + sizeof(SplitterInfo::InParameter), ids_size)) {
            break;
        }

        auto& info{splitter_infos[info_header->id]};
        RecomposeDestination(info, info_header);

        offset += info.Update(info_header);
    }

    return offset;
}

uint32_t SplitterContext::UpdateData(std::span<const uint8_t> input, uint32_t offset, const uint32_t count) {
    const size_t entry_size{!splitter_biquad_param_supported
                                ? sizeof(SplitterDestinationData::InParameter)
                            : !splitter_float_coeff_supported
                                ? sizeof(SplitterDestinationData::InParameterVersion2a)
                                : sizeof(SplitterDestinationData::InParameterVersion2b)};
    for (uint32_t i = 0; i < count; i++) {
        if (!Fits(input, offset, entry_size)) {
            break;
        }
        // Version selection based on feature flags:
        // - REV12: integer biquad params (Version2a)
        // - REV15: float coeff/biquad v2b
        // - older: no biquad fields
        if (!splitter_biquad_param_supported) {
            const auto* data_header =
                reinterpret_cast<const SplitterDestinationData::InParameter*>(input.data() +
                                                                             offset);

            if (data_header->magic != GetSplitterSendDataMagic()) {
                break;
            }
            if (data_header->id < 0 || data_header->id >= destinations_count) {
                offset += sizeof(SplitterDestinationData::InParameter);
                continue;
            }

            auto modified_params = *data_header;
            if (!splitter_prev_volume_reset_supported) {
                modified_params.reset_prev_volume = false;
            }
            splitter_destinations[data_header->id].Update(modified_params,
                                                          splitter_prev_volume_reset_supported);
            offset += sizeof(SplitterDestinationData::InParameter);
        } else if (!splitter_float_coeff_supported) {
            // Version 2a: struct contains legacy fixed-point biquad filter fields (REV12+)
            const auto* data_header_v2a =
                reinterpret_cast<const SplitterDestinationData::InParameterVersion2a*>(
                    input.data() + offset);

            if (data_header_v2a->magic != GetSplitterSendDataMagic()) {
                break;
            }
            if (data_header_v2a->id < 0 || data_header_v2a->id >= destinations_count) {
                offset += static_cast<uint32_t>(sizeof(SplitterDestinationData::InParameterVersion2a));
                continue;
            }

            // Map common fields to the base format
            SplitterDestinationData::InParameter mapped{};
            mapped.magic = data_header_v2a->magic;
            mapped.id = data_header_v2a->id;
            mapped.mix_volumes = data_header_v2a->mix_volumes;
            mapped.mix_id = data_header_v2a->mix_id;
            mapped.in_use = data_header_v2a->in_use;
            mapped.reset_prev_volume =
                splitter_prev_volume_reset_supported ? data_header_v2a->reset_prev_volume : false;

            auto& destination = splitter_destinations[data_header_v2a->id];
            destination.Update(mapped, splitter_prev_volume_reset_supported);

            // Convert legacy fixed-point biquad params into float representation
            auto biquad_filters = destination.GetBiquadFilters();
            for (size_t filter_idx = 0; filter_idx < MaxBiquadFilters; filter_idx++) {
                const auto& legacy = data_header_v2a->biquad_filters[filter_idx];
                auto& out = biquad_filters[filter_idx];
                out.enabled = legacy.enabled;
                // int16_t fixed-point scale: use Q14 like voices (b and a are int16_t, 1.0 ~= 1<<14)
                constexpr float scale = 1.0f / static_cast<float>(1 << 14);
                out.numerator[0] = static_cast<float>(legacy.b[0]) * scale;
                out.numerator[1] = static_cast<float>(legacy.b[1]) * scale;
                out.numerator[2] = static_cast<float>(legacy.b[2]) * scale;
                out.denominator[0] = static_cast<float>(legacy.a[0]) * scale;
                out.denominator[1] = static_cast<float>(legacy.a[1]) * scale;
            }

            offset += static_cast<uint32_t>(sizeof(SplitterDestinationData::InParameterVersion2a));
        } else {
            // Version 2b: struct contains extra biquad filter fields with float coeffs
            const auto* data_header_v2b =
                reinterpret_cast<const SplitterDestinationData::InParameterVersion2b*>(
                    input.data() + offset);

            if (data_header_v2b->magic != GetSplitterSendDataMagic()) {
                break;
            }
            if (data_header_v2b->id < 0 || data_header_v2b->id >= destinations_count) {
                offset += static_cast<uint32_t>(sizeof(SplitterDestinationData::InParameterVersion2b));
                continue;
            }

            // Map common fields to the old format
            SplitterDestinationData::InParameter mapped{};
            mapped.magic = data_header_v2b->magic;
            mapped.id = data_header_v2b->id;
            mapped.mix_volumes = data_header_v2b->mix_volumes;
            mapped.mix_id = data_header_v2b->mix_id;
            mapped.in_use = data_header_v2b->in_use;
            mapped.reset_prev_volume =
                splitter_prev_volume_reset_supported ? data_header_v2b->reset_prev_volume : false;

            // Store biquad filters from V2b (REV15+)
            auto& destination = splitter_destinations[data_header_v2b->id];
            destination.Update(mapped, splitter_prev_volume_reset_supported);

            // Copy biquad filter parameters
            auto biquad_filters = destination.GetBiquadFilters();
            for (size_t filter_idx = 0; filter_idx < MaxBiquadFilters; filter_idx++) {
                biquad_filters[filter_idx] = data_header_v2b->biquad_filters[filter_idx];
            }

            offset += static_cast<uint32_t>(sizeof(SplitterDestinationData::InParameterVersion2b));
        }
    }

    return offset;
}

void SplitterContext::UpdateInternalState() {
    for (int32_t i = 0; i < info_count; i++) {
        splitter_infos[i].UpdateInternalState();
    }
}

void SplitterContext::RecomposeDestination(SplitterInfo& out_info,
                                           const SplitterInfo::InParameter* info_header) {
    auto destination{out_info.GetData(0)};
    while (destination != nullptr) {
        auto dest{destination->GetNext()};
        destination->SetNext(nullptr);
        destination = dest;
    }
    out_info.SetDestinations(nullptr);

    auto dest_count{info_header->destination_count};
    if (!splitter_bug_fixed) {
        dest_count = (std::min)(dest_count, GetDestCountPerInfoForCompat());
    }

    if (dest_count == 0) {
        return;
    }

    std::span<const uint32_t> destination_ids{reinterpret_cast<const uint32_t*>(&info_header[1]), dest_count};
    for (const uint32_t destination_id : destination_ids) {
        if (destination_id >= static_cast<uint32_t>(destinations_count)) {
            return;
        }
    }

    auto head{&splitter_destinations[destination_ids[0]]};
    auto current_destination{head};
    for (uint32_t i = 1; i < dest_count; i++) {
        auto next_destination{&splitter_destinations[destination_ids[i]]};
        current_destination->SetNext(next_destination);
        current_destination = next_destination;
    }

    out_info.SetDestinations(head);
    out_info.SetDestinationCount(dest_count);
}

uint32_t SplitterContext::GetDestCountPerInfoForCompat() const {
    if (info_count <= 0) {
        return 0;
    }
    return static_cast<uint32_t>(destinations_count / info_count);
}

uint64_t SplitterContext::CalcWorkBufferSize(const BehaviorInfo& behavior,
                                        const AudioRendererParameterInternal& params) {
    uint64_t size{0};
    if (!behavior.IsSplitterSupported()) {
        return size;
    }

    size += params.splitter_destinations * sizeof(SplitterDestinationData) +
            params.splitter_infos * sizeof(SplitterInfo);

    if (behavior.IsSplitterBugFixed()) {
        size += Common::AlignUp(params.splitter_destinations * sizeof(uint32_t), 0x10);
    }
    return size;
}

} // namespace AudioCore::Renderer
