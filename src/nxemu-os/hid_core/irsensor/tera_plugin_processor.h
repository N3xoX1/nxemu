// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/bit_field.h"
#include <array>
#include <cstdint>
#include "hid_core/irsensor/irs_types.h"
#include "hid_core/irsensor/processor_base.h"

namespace Service::IRS {
class TeraPluginProcessor final : public ProcessorBase {
public:
    explicit TeraPluginProcessor(Core::IrSensor::DeviceFormat& device_format);
    ~TeraPluginProcessor() override;

    // Called when the processor is initialized
    void StartProcessor() override;

    // Called when the processor is suspended
    void SuspendProcessor() override;

    // Called when the processor is stopped
    void StopProcessor() override;

    // Sets config parameters of the camera
    void SetConfig(Core::IrSensor::PackedTeraPluginProcessorConfig config);

private:
    // This is nn::irsensor::TeraPluginProcessorConfig
    struct TeraPluginProcessorConfig {
        uint8_t mode;
        uint8_t unknown_1;
        uint8_t unknown_2;
        uint8_t unknown_3;
    };
    static_assert(sizeof(TeraPluginProcessorConfig) == 0x4,
                  "TeraPluginProcessorConfig is an invalid size");

    struct TeraPluginProcessorState {
        int64_t sampling_number;
        uint64_t timestamp;
        Core::IrSensor::CameraAmbientNoiseLevel ambient_noise_level;
        std::array<uint8_t, 0x12c> data;
    };
    static_assert(sizeof(TeraPluginProcessorState) == 0x140,
                  "TeraPluginProcessorState is an invalid size");

    TeraPluginProcessorConfig current_config{};
    Core::IrSensor::DeviceFormat& device;
};

} // namespace Service::IRS
