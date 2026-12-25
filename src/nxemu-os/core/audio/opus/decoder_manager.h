// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/opus/hardware_opus.h"
#include "core/audio/opus/parameters.h"
#include <array>
#include <cstdint>
#include "core/hle/service/audio/errors.h"

namespace Core {
class System;
}

namespace AudioCore::OpusDecoder {

class OpusDecoderManager {
public:
    OpusDecoderManager(Core::System& system);

    HardwareOpus& GetHardwareOpus() {
        return hardware_opus;
    }

    Result GetWorkBufferSize(const OpusParameters& params, uint32_t& out_size);
    Result GetWorkBufferSizeEx(const OpusParametersEx& params, uint32_t& out_size);
    Result GetWorkBufferSizeExEx(const OpusParametersEx& params, uint32_t& out_size);
    Result GetWorkBufferSizeForMultiStream(const OpusMultiStreamParameters& params, uint32_t& out_size);
    Result GetWorkBufferSizeForMultiStreamEx(const OpusMultiStreamParametersEx& params,
                                             uint32_t& out_size);
    Result GetWorkBufferSizeForMultiStreamExEx(const OpusMultiStreamParametersEx& params,
                                               uint32_t& out_size);

private:
    Core::System& system;
    HardwareOpus hardware_opus;
    std::array<uint32_t, MaxChannels> required_workbuffer_sizes{};
};

} // namespace AudioCore::OpusDecoder
