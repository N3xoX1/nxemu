// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_audio_core/audio_core.h"

#include <atomic>

#include "core/core.h"
#include "core/core_timing.h"
#include "nxemu-os/os_settings.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore
{

u64 OutputListeners::Add(std::function<void()> listener)
{
    std::scoped_lock lock{mutex};
    listeners.emplace_back(++next_id, std::move(listener));
    return next_id;
}

void OutputListeners::Remove(u64 id)
{
    std::scoped_lock lock{mutex};
    std::erase_if(listeners, [id](const auto & entry) { return entry.first == id; });
}

void OutputListeners::Notify()
{
    std::scoped_lock lock{mutex};
    for (const auto & entry : listeners)
    {
        entry.second();
    }
}

AudioCore::AudioCore(Core::System & system_, IAudio & audio_) :
    system{system_},
    audio{audio_},
    audio_manager{std::make_shared<AudioManager>()},
    output_listeners{std::make_shared<OutputListeners>()}
{
    if (!audio.StartAudio(*this))
    {
        LOG_ERROR(Audio, "The audio module failed to start");
    }
}

AudioCore::~AudioCore()
{
    audio_manager->Shutdown();
    audio.StopAudio();
}

uint64_t AudioCore::GlobalTimeNs() const
{
    return static_cast<uint64_t>(system.CoreTiming().GetGlobalTimeNs().count());
}

uint64_t AudioCore::GlobalTimeUs() const
{
    return static_cast<uint64_t>(system.CoreTiming().GetGlobalTimeUs().count());
}

bool AudioCore::IsPaused() const
{
    return system.IsPaused();
}

bool AudioCore::IsShuttingDown() const
{
    return system.IsShuttingDown();
}

bool AudioCore::SurroundAllowed() const
{
    return osSettings.surround_allowed.load(std::memory_order_relaxed);
}

void AudioCore::GuestChannelsChanged()
{
    output_listeners->Notify();
}

std::weak_ptr<OutputListeners> AudioCore::GetOutputListeners() const
{
    return output_listeners;
}

AudioManager & AudioCore::GetAudioManager()
{
    return *audio_manager;
}

std::weak_ptr<AudioManager> AudioCore::GetAudioManagerWeak() const
{
    return audio_manager;
}

IAudio & AudioCore::Audio()
{
    return audio;
}

} // namespace AudioCore
