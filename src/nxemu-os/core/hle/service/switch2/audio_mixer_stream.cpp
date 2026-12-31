// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/core.h"
#include "core/audio/audio_core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/audio/errors.h"
#include "core/hle/service/switch2/audio_mixer_stream.h"
#include "core/memory.h"

namespace Service::Switch2 {

namespace {

constexpr uint64_t RING_READ_INDEX = 0x44;
constexpr uint64_t RING_WRITE_INDEX = 0x1004;
constexpr uint64_t RING_SAMPLES = 0x1040;

// Blocks queued on the host: enough to cover the jitter of the pump timer.
constexpr uint32_t MAX_HOST_BLOCKS = 5;

constexpr uint32_t NOTIFY_FREE_SPACE = 2;

} // namespace

AudioMixerStream::AudioMixerStream(Core::System& system, Kernel::KProcess& process, uint64_t ring_address, uint64_t ring_size)
    : m_system{system}, m_process{process}, m_context{system, "AudioMixerStream"},
      m_state_event{m_context.CreateEvent("AudioMixerStream:State")},
      m_data_event{m_context.CreateEvent("AudioMixerStream:Data")}, m_ring_address{ring_address}, m_ring_size{ring_size} {
    m_process.Open();
}

AudioMixerStream::~AudioMixerStream() {
    CloseHostStream();
    m_context.CloseEvent(m_data_event);
    m_context.CloseEvent(m_state_event);
    m_process.Close();
}

bool AudioMixerStream::IsFormatSupported(uint32_t sample_type, uint32_t channels, uint32_t sample_rate) {
    const bool known_type = sample_type == static_cast<uint32_t>(SampleFormat::PcmInt16) ||
                            sample_type == static_cast<uint32_t>(SampleFormat::PcmFloat);
    return known_type && (channels == 2 || channels == MaxChannels) && sample_rate == TargetSampleRate;
}

Result AudioMixerStream::Open(uint32_t sample_type, uint32_t channels, uint32_t sample_rate, uint32_t frames) {
    std::scoped_lock lock{m_mutex};
    R_UNLESS(m_host_stream == nullptr, Audio::ResultOperationFailed);
    R_UNLESS(IsFormatSupported(sample_type, channels, sample_rate), Audio::ResultNotSupported);

    m_format = static_cast<SampleFormat>(sample_type);
    m_channels = channels;
    m_frame_size = channels * (m_format == SampleFormat::PcmInt16 ? sizeof(int16_t) : sizeof(float));
    // One slot stays empty to tell a full ring from an empty one.
    const uint64_t slots = uint64_t{frames} + 1;
    R_UNLESS(frames != 0 && RING_SAMPLES + slots * m_frame_size <= m_ring_size, Audio::ResultInsufficientBuffer);
    R_UNLESS(m_process.GetMemory().IsValidVirtualAddressRange(m_ring_address, m_ring_size), Audio::ResultInvalidAddressInfo);
    m_slots = static_cast<uint32_t>(slots);

    m_gain = 1.0f;
    m_engaged = false;
    m_appended_frames = 0;
    m_host_stream = m_system.AudioCore().Audio().OpenStream(AudioStreamType::Out, channels, "AudioMixerStream");
    R_UNLESS(m_host_stream != nullptr, Audio::ResultOperationFailed);
    m_state_event->Signal();
    R_SUCCEED();
}

void AudioMixerStream::CloseHostStream() {
    if (m_host_stream != nullptr) {
        m_system.AudioCore().Audio().CloseStream(m_host_stream);
        m_host_stream = nullptr;
    }
}

void AudioMixerStream::Close() {
    std::scoped_lock lock{m_mutex};
    m_engaged = false;
    m_notify_free_space = false;
    CloseHostStream();
    m_state_event->Signal();
}

Result AudioMixerStream::SetEngaged(bool engaged) {
    std::scoped_lock lock{m_mutex};
    R_UNLESS(m_host_stream != nullptr, Audio::ResultOperationFailed);
    if (m_engaged != engaged) {
        m_engaged = engaged;
        if (engaged) {
            m_host_stream->Start();
        } else {
            m_host_stream->Stop();
        }
        m_state_event->Signal();
    }
    R_SUCCEED();
}

Result AudioMixerStream::SetDataNotification(uint32_t mode, uint32_t threshold) {
    std::scoped_lock lock{m_mutex};
    R_UNLESS(mode == 0 || mode == NOTIFY_FREE_SPACE, Audio::ResultNotSupported);
    m_notify_free_space = mode == NOTIFY_FREE_SPACE;
    m_threshold = threshold;
    Ring ring;
    if (m_host_stream != nullptr && ReadRing(ring)) {
        NotifyFreeSpace(ring);
    }
    R_SUCCEED();
}

Result AudioMixerStream::SetGain(float gain) {
    R_UNLESS(std::isfinite(gain) && gain >= 0.0f, Audio::ResultOperationFailed);
    std::scoped_lock lock{m_mutex};
    m_gain = gain;
    R_SUCCEED();
}

float AudioMixerStream::GetGain() const {
    std::scoped_lock lock{m_mutex};
    return m_gain;
}

uint32_t AudioMixerStream::GetState() const {
    std::scoped_lock lock{m_mutex};
    if (m_host_stream == nullptr) {
        return 0;
    }
    return m_engaged ? 2 : 1;
}

// Drops queued frames the host has not taken yet. Zero drops all of them.
Result AudioMixerStream::Purge(uint32_t frames, uint32_t& out_purged) {
    std::scoped_lock lock{m_mutex};
    out_purged = 0;
    Ring ring;
    R_UNLESS(m_host_stream != nullptr && ReadRing(ring), Audio::ResultOperationFailed);
    out_purged = frames == 0 ? ring.filled : std::min(frames, ring.filled);
    ring.read = (ring.read + out_purged) % m_slots;
    ring.filled -= out_purged;
    m_process.GetMemory().Write32(m_ring_address + RING_READ_INDEX, ring.read);
    NotifyFreeSpace(ring);
    R_SUCCEED();
}

bool AudioMixerStream::ReadRing(Ring& ring) const {
    auto& memory = m_process.GetMemory();
    ring.read = memory.Read32(m_ring_address + RING_READ_INDEX);
    ring.write = memory.Read32(m_ring_address + RING_WRITE_INDEX);
    // Samples up to the write index are complete once it is visible.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (ring.read >= m_slots || ring.write >= m_slots) {
        return false;
    }
    ring.filled = (ring.write + m_slots - ring.read) % m_slots;
    return true;
}

void AudioMixerStream::NotifyFreeSpace(const Ring& ring) {
    if (m_notify_free_space && m_slots - 1 - ring.filled >= m_threshold) {
        m_data_event->Signal();
    }
}

bool AudioMixerStream::ReadSamples(const Ring& ring, uint32_t frames) {
    auto& memory = m_process.GetMemory();
    const uint64_t samples = m_ring_address + RING_SAMPLES;
    const uint32_t before_end = std::min(frames, m_slots - ring.read);
    if (!memory.ReadBlock(samples + uint64_t{ring.read} * m_frame_size, m_guest_samples.data(), uint64_t{before_end} * m_frame_size)) {
        return false;
    }
    if (frames != before_end &&
        !memory.ReadBlock(samples, m_guest_samples.data() + uint64_t{before_end} * m_frame_size, uint64_t{frames - before_end} * m_frame_size)) {
        return false;
    }
    for (uint32_t i = 0; i < frames * m_channels; ++i) {
        float value;
        if (m_format == SampleFormat::PcmInt16) {
            int16_t sample;
            std::memcpy(&sample, m_guest_samples.data() + i * sizeof(sample), sizeof(sample));
            value = static_cast<float>(sample);
        } else {
            std::memcpy(&value, m_guest_samples.data() + i * sizeof(value), sizeof(value));
            value = std::isfinite(value) ? value * 32768.0f : 0.0f;
        }
        m_host_samples[i] = static_cast<int16_t>(std::clamp(value * m_gain, -32768.0f, 32767.0f));
    }
    return true;
}

void AudioMixerStream::Pump() {
    std::scoped_lock lock{m_mutex};
    if (m_host_stream == nullptr || m_system.IsShuttingDown()) {
        return;
    }
    Ring ring;
    if (!ReadRing(ring)) {
        return;
    }
    if (!m_engaged) {
        NotifyFreeSpace(ring);
        return;
    }
    // Like the audio out sessions, count what the host has not played from the frames given to it
    const uint64_t played = std::min(m_host_stream->ExpectedPlayedSampleCount(), m_appended_frames);
    const uint64_t queued_frames = m_appended_frames - played;
    for (uint32_t queued = static_cast<uint32_t>((queued_frames + BLOCK_FRAMES - 1) / BLOCK_FRAMES);
         queued < MAX_HOST_BLOCKS && ring.filled != 0; ++queued) {
        const uint32_t frames = std::min(ring.filled, BLOCK_FRAMES);
        if (frames < BLOCK_FRAMES && queued != 0) {
            break; // The rest of the block can still arrive.
        }
        if (!ReadSamples(ring, frames)) {
            return;
        }
        m_host_stream->AppendBuffer(0, frames, m_host_samples.data(), uint64_t{frames} * m_channels);
        m_appended_frames += frames;
        ring.read = (ring.read + frames) % m_slots;
        ring.filled -= frames;
        m_process.GetMemory().Write32(m_ring_address + RING_READ_INDEX, ring.read);
    }
    NotifyFreeSpace(ring);
}

Kernel::KReadableEvent& AudioMixerStream::GetStateEvent() {
    return m_state_event->GetReadableEvent();
}

Kernel::KReadableEvent& AudioMixerStream::GetDataEvent() {
    return m_data_event->GetReadableEvent();
}

} // namespace Service::Switch2
