// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_core.h"
#include "core/audio/audio_manager.h"
#include "core/audio/device/audio_buffer.h"
#include "core/audio/device/device_session.h"
#include "yuzu_common/guest_memory.h"
#include "yuzu_common/logging/formatter.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"

#include "core/hle/kernel/k_process.h"

namespace AudioCore {

using namespace std::literals;
constexpr auto INCREMENT_TIME{5ms};

DeviceSession::DeviceSession(Core::System& system_)
    : system{system_}, thread_event{Core::Timing::CreateEvent(
                           "AudioOutSampleTick",
                           [this](int64_t time, std::chrono::nanoseconds) { return ThreadFunc(); })} {}

DeviceSession::~DeviceSession() {
    Finalize();
}

Result DeviceSession::Initialize(std::string_view name_, SampleFormat sample_format_,
                                 uint16_t channel_count_, size_t session_id_, Kernel::KProcess* handle_,
                                 uint64_t applet_resource_user_id_, AudioStreamType type_) {
    if (stream) {
        Finalize();
    }
    name = fmt::format("{}-{}", name_, session_id_);
    type = type_;
    sample_format = sample_format_;
    channel_count = channel_count_;
    session_id = session_id_;
    handle = handle_;
    handle->Open();
    applet_resource_user_id = applet_resource_user_id_;

    audio = &system.AudioCore().Audio();
    stream = audio->OpenStream(type, channel_count, name.c_str());
    initialized = true;
    return ResultSuccess;
}

void DeviceSession::Finalize() {
    if (initialized) {
        Stop();
        audio->CloseStream(stream);
        stream = nullptr;
    }

    if (handle) {
        handle->Close();
        handle = nullptr;
    }
}

void DeviceSession::Start() {
    if (stream) {
        stream->Start();
        system.CoreTiming().ScheduleLoopingEvent(std::chrono::nanoseconds::zero(), INCREMENT_TIME,
                                                 thread_event);
    }
}

void DeviceSession::Stop() {
    if (stream) {
        stream->Stop();
        system.CoreTiming().UnscheduleEvent(thread_event, {});
    }
}

void DeviceSession::ClearBuffers() {
    if (stream) {
        stream->ClearQueue();
    }
}

void DeviceSession::AppendBuffers(std::span<const AudioBuffer> buffers) {
    for (const auto& buffer : buffers) {
        const uint64_t frames{buffer.size / (channel_count * sizeof(int16_t))};
        tmp_samples.resize_destructive(buffer.size / sizeof(int16_t));
        if (type == AudioStreamType::In) {
            stream->AppendBuffer(buffer.tag, frames, tmp_samples.data(), tmp_samples.size());
        } else {
            Core::Memory::CpuGuestMemory<int16_t, ::GuestMemoryFlags::UnsafeRead> samples(
                handle->GetCoreMemory(), buffer.samples, buffer.size / sizeof(int16_t));
            stream->AppendBuffer(buffer.tag, frames, samples.data(), samples.size());
        }
    }
}

void DeviceSession::ReleaseBuffer(const AudioBuffer& buffer) const {
    if (type == AudioStreamType::In) {
        std::vector<int16_t> samples(buffer.size / sizeof(int16_t));
        stream->ReleaseBuffer(samples.data(), samples.size());
        handle->GetCoreMemory().WriteBlockUnsafe(buffer.samples, samples.data(), buffer.size);
    }
}

bool DeviceSession::IsBufferConsumed(const AudioBuffer& buffer) const {
    return played_sample_count >= buffer.end_timestamp;
}

void DeviceSession::SetVolume(float volume) const {
    if (stream) {
        stream->SetSystemVolume(volume);
    }
}

uint64_t DeviceSession::GetPlayedSampleCount() const {
    return played_sample_count;
}

std::optional<std::chrono::nanoseconds> DeviceSession::ThreadFunc() {
    played_sample_count = stream->ExpectedPlayedSampleCount();
    if (type == AudioStreamType::Out) {
        system.AudioCore().GetAudioManager().SetEvent(Event::Type::AudioOutManager, true);
    } else {
        system.AudioCore().GetAudioManager().SetEvent(Event::Type::AudioInManager, true);
    }
    return std::nullopt;
}

void DeviceSession::SetRingSize(uint32_t ring_size) {
    stream->SetRingSize(ring_size);
}

} // namespace AudioCore
