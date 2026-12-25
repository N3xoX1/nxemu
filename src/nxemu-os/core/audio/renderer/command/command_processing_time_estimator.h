// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/renderer/command/commands.h"
#include <cstdint>

namespace AudioCore::Renderer {
/**
 * Estimate the processing time required for all commands.
 */
class ICommandProcessingTimeEstimator {
public:
    virtual ~ICommandProcessingTimeEstimator() = default;

    virtual uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const = 0;
    virtual uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const = 0;
    virtual uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const = 0;
    virtual uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const = 0;
    virtual uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const = 0;
    virtual uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const = 0;
    virtual uint32_t Estimate(const VolumeCommand& command) const = 0;
    virtual uint32_t Estimate(const VolumeRampCommand& command) const = 0;
    virtual uint32_t Estimate(const BiquadFilterCommand& command) const = 0;
    virtual uint32_t Estimate(const MixCommand& command) const = 0;
    virtual uint32_t Estimate(const MixRampCommand& command) const = 0;
    virtual uint32_t Estimate(const MixRampGroupedCommand& command) const = 0;
    virtual uint32_t Estimate(const DepopPrepareCommand& command) const = 0;
    virtual uint32_t Estimate(const DepopForMixBuffersCommand& command) const = 0;
    virtual uint32_t Estimate(const DelayCommand& command) const = 0;
    virtual uint32_t Estimate(const UpsampleCommand& command) const = 0;
    virtual uint32_t Estimate(const DownMix6chTo2chCommand& command) const = 0;
    virtual uint32_t Estimate(const AuxCommand& command) const = 0;
    virtual uint32_t Estimate(const DeviceSinkCommand& command) const = 0;
    virtual uint32_t Estimate(const CircularBufferSinkCommand& command) const = 0;
    virtual uint32_t Estimate(const ReverbCommand& command) const = 0;
    virtual uint32_t Estimate(const I3dl2ReverbCommand& command) const = 0;
    virtual uint32_t Estimate(const PerformanceCommand& command) const = 0;
    virtual uint32_t Estimate(const ClearMixBufferCommand& command) const = 0;
    virtual uint32_t Estimate(const CopyMixBufferCommand& command) const = 0;
    virtual uint32_t Estimate(const LightLimiterVersion1Command& command) const = 0;
    virtual uint32_t Estimate(const LightLimiterVersion2Command& command) const = 0;
    virtual uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const = 0;
    virtual uint32_t Estimate(const CaptureCommand& command) const = 0;
    virtual uint32_t Estimate(const CompressorCommand& command) const = 0;
};

class CommandProcessingTimeEstimatorVersion1 final : public ICommandProcessingTimeEstimator {
public:
    CommandProcessingTimeEstimatorVersion1(uint32_t sample_count_, uint32_t buffer_count_)
        : sample_count{sample_count_}, buffer_count{buffer_count_} {}

    uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const VolumeCommand& command) const override;
    uint32_t Estimate(const VolumeRampCommand& command) const override;
    uint32_t Estimate(const BiquadFilterCommand& command) const override;
    uint32_t Estimate(const MixCommand& command) const override;
    uint32_t Estimate(const MixRampCommand& command) const override;
    uint32_t Estimate(const MixRampGroupedCommand& command) const override;
    uint32_t Estimate(const DepopPrepareCommand& command) const override;
    uint32_t Estimate(const DepopForMixBuffersCommand& command) const override;
    uint32_t Estimate(const DelayCommand& command) const override;
    uint32_t Estimate(const UpsampleCommand& command) const override;
    uint32_t Estimate(const DownMix6chTo2chCommand& command) const override;
    uint32_t Estimate(const AuxCommand& command) const override;
    uint32_t Estimate(const DeviceSinkCommand& command) const override;
    uint32_t Estimate(const CircularBufferSinkCommand& command) const override;
    uint32_t Estimate(const ReverbCommand& command) const override;
    uint32_t Estimate(const I3dl2ReverbCommand& command) const override;
    uint32_t Estimate(const PerformanceCommand& command) const override;
    uint32_t Estimate(const ClearMixBufferCommand& command) const override;
    uint32_t Estimate(const CopyMixBufferCommand& command) const override;
    uint32_t Estimate(const LightLimiterVersion1Command& command) const override;
    uint32_t Estimate(const LightLimiterVersion2Command& command) const override;
    uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const override;
    uint32_t Estimate(const CaptureCommand& command) const override;
    uint32_t Estimate(const CompressorCommand& command) const override;

private:
    uint32_t sample_count{};
    uint32_t buffer_count{};
};

class CommandProcessingTimeEstimatorVersion2 final : public ICommandProcessingTimeEstimator {
public:
    CommandProcessingTimeEstimatorVersion2(uint32_t sample_count_, uint32_t buffer_count_)
        : sample_count{sample_count_}, buffer_count{buffer_count_} {}

    uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const VolumeCommand& command) const override;
    uint32_t Estimate(const VolumeRampCommand& command) const override;
    uint32_t Estimate(const BiquadFilterCommand& command) const override;
    uint32_t Estimate(const MixCommand& command) const override;
    uint32_t Estimate(const MixRampCommand& command) const override;
    uint32_t Estimate(const MixRampGroupedCommand& command) const override;
    uint32_t Estimate(const DepopPrepareCommand& command) const override;
    uint32_t Estimate(const DepopForMixBuffersCommand& command) const override;
    uint32_t Estimate(const DelayCommand& command) const override;
    uint32_t Estimate(const UpsampleCommand& command) const override;
    uint32_t Estimate(const DownMix6chTo2chCommand& command) const override;
    uint32_t Estimate(const AuxCommand& command) const override;
    uint32_t Estimate(const DeviceSinkCommand& command) const override;
    uint32_t Estimate(const CircularBufferSinkCommand& command) const override;
    uint32_t Estimate(const ReverbCommand& command) const override;
    uint32_t Estimate(const I3dl2ReverbCommand& command) const override;
    uint32_t Estimate(const PerformanceCommand& command) const override;
    uint32_t Estimate(const ClearMixBufferCommand& command) const override;
    uint32_t Estimate(const CopyMixBufferCommand& command) const override;
    uint32_t Estimate(const LightLimiterVersion1Command& command) const override;
    uint32_t Estimate(const LightLimiterVersion2Command& command) const override;
    uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const override;
    uint32_t Estimate(const CaptureCommand& command) const override;
    uint32_t Estimate(const CompressorCommand& command) const override;

private:
    uint32_t sample_count{};
    uint32_t buffer_count{};
};

class CommandProcessingTimeEstimatorVersion3 final : public ICommandProcessingTimeEstimator {
public:
    CommandProcessingTimeEstimatorVersion3(uint32_t sample_count_, uint32_t buffer_count_)
        : sample_count{sample_count_}, buffer_count{buffer_count_} {}

    uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const VolumeCommand& command) const override;
    uint32_t Estimate(const VolumeRampCommand& command) const override;
    uint32_t Estimate(const BiquadFilterCommand& command) const override;
    uint32_t Estimate(const MixCommand& command) const override;
    uint32_t Estimate(const MixRampCommand& command) const override;
    uint32_t Estimate(const MixRampGroupedCommand& command) const override;
    uint32_t Estimate(const DepopPrepareCommand& command) const override;
    uint32_t Estimate(const DepopForMixBuffersCommand& command) const override;
    uint32_t Estimate(const DelayCommand& command) const override;
    uint32_t Estimate(const UpsampleCommand& command) const override;
    uint32_t Estimate(const DownMix6chTo2chCommand& command) const override;
    uint32_t Estimate(const AuxCommand& command) const override;
    uint32_t Estimate(const DeviceSinkCommand& command) const override;
    uint32_t Estimate(const CircularBufferSinkCommand& command) const override;
    uint32_t Estimate(const ReverbCommand& command) const override;
    uint32_t Estimate(const I3dl2ReverbCommand& command) const override;
    uint32_t Estimate(const PerformanceCommand& command) const override;
    uint32_t Estimate(const ClearMixBufferCommand& command) const override;
    uint32_t Estimate(const CopyMixBufferCommand& command) const override;
    uint32_t Estimate(const LightLimiterVersion1Command& command) const override;
    uint32_t Estimate(const LightLimiterVersion2Command& command) const override;
    uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const override;
    uint32_t Estimate(const CaptureCommand& command) const override;
    uint32_t Estimate(const CompressorCommand& command) const override;

private:
    uint32_t sample_count{};
    uint32_t buffer_count{};
};

class CommandProcessingTimeEstimatorVersion4 final : public ICommandProcessingTimeEstimator {
public:
    CommandProcessingTimeEstimatorVersion4(uint32_t sample_count_, uint32_t buffer_count_)
        : sample_count{sample_count_}, buffer_count{buffer_count_} {}

    uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const VolumeCommand& command) const override;
    uint32_t Estimate(const VolumeRampCommand& command) const override;
    uint32_t Estimate(const BiquadFilterCommand& command) const override;
    uint32_t Estimate(const MixCommand& command) const override;
    uint32_t Estimate(const MixRampCommand& command) const override;
    uint32_t Estimate(const MixRampGroupedCommand& command) const override;
    uint32_t Estimate(const DepopPrepareCommand& command) const override;
    uint32_t Estimate(const DepopForMixBuffersCommand& command) const override;
    uint32_t Estimate(const DelayCommand& command) const override;
    uint32_t Estimate(const UpsampleCommand& command) const override;
    uint32_t Estimate(const DownMix6chTo2chCommand& command) const override;
    uint32_t Estimate(const AuxCommand& command) const override;
    uint32_t Estimate(const DeviceSinkCommand& command) const override;
    uint32_t Estimate(const CircularBufferSinkCommand& command) const override;
    uint32_t Estimate(const ReverbCommand& command) const override;
    uint32_t Estimate(const I3dl2ReverbCommand& command) const override;
    uint32_t Estimate(const PerformanceCommand& command) const override;
    uint32_t Estimate(const ClearMixBufferCommand& command) const override;
    uint32_t Estimate(const CopyMixBufferCommand& command) const override;
    uint32_t Estimate(const LightLimiterVersion1Command& command) const override;
    uint32_t Estimate(const LightLimiterVersion2Command& command) const override;
    uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const override;
    uint32_t Estimate(const CaptureCommand& command) const override;
    uint32_t Estimate(const CompressorCommand& command) const override;

private:
    uint32_t sample_count{};
    uint32_t buffer_count{};
};

class CommandProcessingTimeEstimatorVersion5 final : public ICommandProcessingTimeEstimator {
public:
    CommandProcessingTimeEstimatorVersion5(uint32_t sample_count_, uint32_t buffer_count_)
        : sample_count{sample_count_}, buffer_count{buffer_count_} {}

    uint32_t Estimate(const PcmInt16DataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmInt16DataSourceVersion2Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const PcmFloatDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion1Command& command) const override;
    uint32_t Estimate(const AdpcmDataSourceVersion2Command& command) const override;
    uint32_t Estimate(const VolumeCommand& command) const override;
    uint32_t Estimate(const VolumeRampCommand& command) const override;
    uint32_t Estimate(const BiquadFilterCommand& command) const override;
    uint32_t Estimate(const MixCommand& command) const override;
    uint32_t Estimate(const MixRampCommand& command) const override;
    uint32_t Estimate(const MixRampGroupedCommand& command) const override;
    uint32_t Estimate(const DepopPrepareCommand& command) const override;
    uint32_t Estimate(const DepopForMixBuffersCommand& command) const override;
    uint32_t Estimate(const DelayCommand& command) const override;
    uint32_t Estimate(const UpsampleCommand& command) const override;
    uint32_t Estimate(const DownMix6chTo2chCommand& command) const override;
    uint32_t Estimate(const AuxCommand& command) const override;
    uint32_t Estimate(const DeviceSinkCommand& command) const override;
    uint32_t Estimate(const CircularBufferSinkCommand& command) const override;
    uint32_t Estimate(const ReverbCommand& command) const override;
    uint32_t Estimate(const I3dl2ReverbCommand& command) const override;
    uint32_t Estimate(const PerformanceCommand& command) const override;
    uint32_t Estimate(const ClearMixBufferCommand& command) const override;
    uint32_t Estimate(const CopyMixBufferCommand& command) const override;
    uint32_t Estimate(const LightLimiterVersion1Command& command) const override;
    uint32_t Estimate(const LightLimiterVersion2Command& command) const override;
    uint32_t Estimate(const MultiTapBiquadFilterCommand& command) const override;
    uint32_t Estimate(const CaptureCommand& command) const override;
    uint32_t Estimate(const CompressorCommand& command) const override;

private:
    uint32_t sample_count{};
    uint32_t buffer_count{};
};

} // namespace AudioCore::Renderer
