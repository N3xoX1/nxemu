// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <mutex>

#include <nxemu-module-spec/audio.h>

#include "core/hle/result.h"
#include "core/hle/service/kernel_helpers.h"
#include "nxemu-audio/common/common.h"
#include <cstdint>
namespace Core {
class System;
}
namespace Kernel {
class KEvent;
class KProcess;
class KReadableEvent;
} // namespace Kernel

namespace Service::Switch2 {

// A playback stream of the Switch 2 system mixer. The application writes samples into a ring buffer
// in its own memory, and Pump moves them to the host.
class AudioMixerStream {
public:
    AudioMixerStream(Core::System& system, Kernel::KProcess& process, uint64_t ring_address, uint64_t ring_size);
    ~AudioMixerStream();

    static bool IsFormatSupported(uint32_t sample_type, uint32_t channels, uint32_t sample_rate);

    Result Open(uint32_t sample_type, uint32_t channels, uint32_t sample_rate, uint32_t frames);
    void Close();
    Result SetEngaged(bool engaged);
    Result SetDataNotification(uint32_t mode, uint32_t threshold);
    Result SetGain(float gain);
    float GetGain() const;
    uint32_t GetState() const;
    Result Purge(uint32_t frames, uint32_t& out_purged);
    void Pump();

    Kernel::KReadableEvent& GetStateEvent();
    Kernel::KReadableEvent& GetDataEvent();

private:
    struct Ring {
        uint32_t read;
        uint32_t write;
        uint32_t filled;
    };

    static constexpr uint32_t BLOCK_FRAMES = TargetSampleCount;

    bool ReadRing(Ring& ring) const;
    bool ReadSamples(const Ring& ring, uint32_t frames);
    void NotifyFreeSpace(const Ring& ring);
    void CloseHostStream();

    Core::System& m_system;
    Kernel::KProcess& m_process;
    KernelHelpers::ServiceContext m_context;
    Kernel::KEvent* m_state_event;
    Kernel::KEvent* m_data_event;

    mutable std::mutex m_mutex;
    IAudioStream* m_host_stream{};
    const uint64_t m_ring_address;
    const uint64_t m_ring_size;
    SampleFormat m_format{};
    uint32_t m_channels{};
    uint32_t m_frame_size{};
    uint32_t m_slots{};
    // Frames given to the host stream since it was opened
    uint64_t m_appended_frames{};
    uint32_t m_threshold{};
    bool m_notify_free_space{};
    bool m_engaged{};
    float m_gain{1.0f};
    std::array<uint8_t, BLOCK_FRAMES * MaxChannels * sizeof(float)> m_guest_samples{};
    std::array<int16_t, BLOCK_FRAMES * MaxChannels> m_host_samples{};
};

} // namespace Service::Switch2
