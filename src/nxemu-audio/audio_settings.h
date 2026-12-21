#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <yuzu_audio_core/audio_types.h>

struct AudioSettings
{
    AudioCore::Sink::AudioEngine sink_id;
    std::string output_device_id;
    std::string input_device_id;
    uint8_t volume;
    bool muted;
    bool dump_audio_commands;
};

extern AudioSettings audioSettings;

const char * AudioEngineToString(AudioCore::Sink::AudioEngine value);
AudioCore::Sink::AudioEngine AudioEngineFromString(std::string_view str);

void SetupAudioSettings(void);
void CleanupAudioSettings(void);
void SaveAudioSettings(void);
