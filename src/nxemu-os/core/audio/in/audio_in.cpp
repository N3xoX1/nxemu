// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_in_manager.h"
#include "core/audio/in/audio_in.h"
#include "core/hle/kernel/k_event.h"

namespace AudioCore::AudioIn {

In::In(Core::System& system_, Manager& manager_, Kernel::KEvent* event_, size_t session_id_)
    : manager{manager_}, parent_mutex{manager.mutex}, event{event_}, system{system_, event,
                                                                            session_id_} {}

void In::Free() {
    std::scoped_lock l{parent_mutex};
    manager.ReleaseSessionId(system.GetSessionId());
}

System& In::GetSystem() {
    return system;
}

AudioIn::State In::GetState() {
    std::scoped_lock l{parent_mutex};
    return system.GetState();
}

Result In::StartSystem() {
    std::scoped_lock l{parent_mutex};
    return system.Start();
}

void In::StartSession() {
    std::scoped_lock l{parent_mutex};
    system.StartSession();
}

Result In::StopSystem() {
    std::scoped_lock l{parent_mutex};
    return system.Stop();
}

Result In::AppendBuffer(const AudioInBuffer& buffer, uint64_t tag) {
    std::scoped_lock l{parent_mutex};

    if (system.AppendBuffer(buffer, tag)) {
        return ResultSuccess;
    }
    return Service::Audio::ResultBufferCountReached;
}

void In::ReleaseAndRegisterBuffers() {
    std::scoped_lock l{parent_mutex};
    if (system.GetState() == State::Started) {
        system.ReleaseBuffers();
        system.RegisterBuffers();
    }
}

bool In::FlushAudioInBuffers() {
    std::scoped_lock l{parent_mutex};
    return system.FlushAudioInBuffers();
}

uint32_t In::GetReleasedBuffers(std::span<uint64_t> tags) {
    std::scoped_lock l{parent_mutex};
    return system.GetReleasedBuffers(tags);
}

Kernel::KReadableEvent& In::GetBufferEvent() {
    std::scoped_lock l{parent_mutex};
    return event->GetReadableEvent();
}

float In::GetVolume() const {
    std::scoped_lock l{parent_mutex};
    return system.GetVolume();
}

void In::SetVolume(float volume) {
    std::scoped_lock l{parent_mutex};
    system.SetVolume(volume);
}

bool In::ContainsAudioBuffer(uint64_t tag) const {
    std::scoped_lock l{parent_mutex};
    return system.ContainsAudioBuffer(tag);
}

uint32_t In::GetBufferCount() const {
    std::scoped_lock l{parent_mutex};
    return system.GetBufferCount();
}

uint64_t In::GetPlayedSampleCount() const {
    std::scoped_lock l{parent_mutex};
    return system.GetPlayedSampleCount();
}

void In::Serialize(Common::StateArchive& ar) {
    std::scoped_lock l{parent_mutex};
    system.Serialize(ar);
}

} // namespace AudioCore::AudioIn
