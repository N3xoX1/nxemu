// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "core/audio/opus/parameters.h"
#include <cstdint>
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/audio/errors.h"

namespace Core {
class System;
}

namespace AudioCore::OpusDecoder {
class HardwareOpus;

class OpusDecoder {
public:
    explicit OpusDecoder(Core::System& system, HardwareOpus& hardware_opus_);
    ~OpusDecoder();

    Result Initialize(const OpusParametersEx& params, Kernel::KTransferMemory* transfer_memory,
                      uint64_t transfer_memory_size);
    Result Initialize(const OpusMultiStreamParametersEx& params,
                      Kernel::KTransferMemory* transfer_memory, uint64_t transfer_memory_size);
    Result DecodeInterleaved(uint32_t* out_data_size, uint64_t* out_time_taken, uint32_t* out_sample_count,
                             std::span<const uint8_t> input_data, std::span<uint8_t> output_data, bool reset);
    Result SetContext([[maybe_unused]] std::span<const uint8_t> context);
    Result DecodeInterleavedForMultiStream(uint32_t* out_data_size, uint64_t* out_time_taken,
                                           uint32_t* out_sample_count, std::span<const uint8_t> input_data,
                                           std::span<uint8_t> output_data, bool reset);

private:
    Core::System& system;
    HardwareOpus& hardware_opus;
    std::unique_ptr<uint8_t[]> shared_buffer{};
    uint64_t shared_buffer_size;
    std::span<uint8_t> in_data{};
    std::span<uint8_t> out_data{};
    uint64_t buffer_size{};
    int32_t sample_rate{};
    int32_t channel_count{};
    bool use_large_frame_size{false};
    int32_t total_stream_count{};
    int32_t stereo_stream_count{};
    bool shared_memory_mapped{false};
    bool decode_object_initialized{false};
};

} // namespace AudioCore::OpusDecoder
