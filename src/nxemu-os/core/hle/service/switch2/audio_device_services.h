// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <memory>
#include <mutex>

#include "core/hle/result.h"
#include "core/hle/service/service.h"

namespace Core::Timing {
struct EventType;
}

namespace Service::Switch2 {

class AudioMixerStream;

// The open streams of the system mixer. Applications create them through audsmx:u and attach them
// to a device through auddmg:u.
class AudioMixerStreams {
public:
    explicit AudioMixerStreams(Core::System& system);
    ~AudioMixerStreams();

    uint32_t Add(std::shared_ptr<AudioMixerStream> stream);
    void Remove(uint32_t id);
    Result SetEngaged(uint32_t id, bool engaged);

private:
    Core::System& m_system;
    std::mutex m_mutex;
    std::map<uint32_t, std::shared_ptr<AudioMixerStream>> m_streams;
    uint32_t m_next_id{1};
    std::shared_ptr<Core::Timing::EventType> m_pump_timer;
};

// auddmg:u, the audio device manager.
class IAudioDeviceManagerService final : public ServiceFramework<IAudioDeviceManagerService> {
public:
    IAudioDeviceManagerService(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams);
    ~IAudioDeviceManagerService() override;

private:
    void OpenVirtualDeviceManager(HLERequestContext& ctx);

    std::shared_ptr<AudioMixerStreams> m_streams;
};

// audsmx:u, the system mixer.
class IAudioMixerService final : public ServiceFramework<IAudioMixerService> {
public:
    IAudioMixerService(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams);
    ~IAudioMixerService() override;

private:
    void OpenUserSession(HLERequestContext& ctx);

    std::shared_ptr<AudioMixerStreams> m_streams;
};

} // namespace Service::Switch2
