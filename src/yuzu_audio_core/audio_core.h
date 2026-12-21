// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include <nxemu-module-spec/audio.h>

#include "yuzu_audio_core/audio_manager.h"
#include "yuzu_common/common_types.h"

namespace Core {
class System;
}

namespace AudioCore {

class AudioManager;

/**
 * Functions called, off any emulated thread, when the layout of the output changes.
 */
class OutputListeners {
public:
    u64 Add(std::function<void()> listener);
    void Remove(u64 id);
    void Notify();

private:
    std::mutex mutex;
    u64 next_id{};
    std::vector<std::pair<u64, std::function<void()>>> listeners;
};

/**
 * Main audio class, stored inside the core, holding the audio manager and the audio module's
 * renderer, opus decoder and streams, which it starts for the emulation.
 */
class AudioCore : public IAudioHost {
public:
    explicit AudioCore(Core::System& system, IAudio& audio);
    ~AudioCore();

    AudioCore(const AudioCore&) = delete;
    AudioCore& operator=(const AudioCore&) = delete;

    /**
     * Get a reference to the audio manager.
     *
     * @return Ref to the audio manager.
     */
    AudioManager& GetAudioManager();

    /// Weak handle for callbacks which may outlive the owning HLE service.
    std::weak_ptr<AudioManager> GetAudioManagerWeak() const;

    IAudio& Audio();

    /// Listeners told when the output layout games see changes. Outlives services safely.
    std::weak_ptr<OutputListeners> GetOutputListeners() const;

    // IAudioHost
    uint64_t GlobalTimeNs() const override;
    uint64_t GlobalTimeUs() const override;
    bool IsPaused() const override;
    bool IsShuttingDown() const override;
    bool SurroundAllowed() const override;
    void GuestChannelsChanged() override;

private:
    Core::System& system;
    IAudio& audio;
    /// Main audio manager for audio in/out
    std::shared_ptr<AudioManager> audio_manager;
    /// Told when the output layout changes
    std::shared_ptr<OutputListeners> output_listeners;
};

} // namespace AudioCore
