#pragma once
#include "base.h"

nxinterface IMemory;

typedef void (*DeviceEnumCallback)(const char * device, void * userData);

typedef struct AudioOutputStatus
{
    uint32_t outputChannels; // 0 when no game runs
    uint32_t hostChannels;   // the most the output device plays
    uint32_t sourceChannels; // the most the game sends, 0 when it plays nothing
    bool surroundAllowed;    // false when the output is forced to stereo
} AudioOutputStatus;

enum class AudioStreamType : uint32_t
{
    Render,
    Out,
    In,
};

nxinterface IAudioHost
{
    virtual uint64_t GlobalTimeNs() const = 0;
    virtual uint64_t GlobalTimeUs() const = 0;
    virtual bool IsPaused() const = 0;
    virtual bool IsShuttingDown() const = 0;
    virtual bool SurroundAllowed() const = 0;
    virtual void GuestChannelsChanged() = 0;
};

nxinterface IAudioStream
{
    virtual void Start() = 0;
    virtual void Stop() = 0;
    virtual void ClearQueue() = 0;
    // The stream applies the volume to samples in place; an audin buffer gets its samples on release
    virtual void AppendBuffer(uint64_t tag, uint64_t frames, int16_t * samples, uint64_t sampleCount) = 0;
    virtual void ReleaseBuffer(int16_t * samples, uint64_t sampleCount) = 0;
    virtual void SetSystemVolume(float volume) = 0;
    virtual uint64_t ExpectedPlayedSampleCount() = 0;
    virtual void SetRingSize(uint32_t ringSize) = 0;
};

nxinterface IAudioRenderer
{
    virtual void Start() = 0;
    virtual void Stop() = 0;
    virtual void Signal() = 0;
    virtual void Wait() = 0;
    // The command list, and every work buffer offset in it, is relative to the start of workbuffer
    virtual void SetCommandBuffer(int32_t session, IMemory & memory, uint8_t * workbuffer, uint64_t workbufferSize, uint64_t offset, uint64_t size, bool reset) = 0;
    virtual uint32_t RemainingCommandCount(int32_t session) const = 0;
    virtual void ClearRemainingCommandCount(int32_t session) = 0;
    virtual uint64_t RenderingStartTick(int32_t session) const = 0;
};

typedef struct AudioOpusResult
{
    bool dspResponded;
    int32_t error; // libopus error code
    uint32_t sampleCount;
    uint64_t timeTakenUs;
} AudioOpusResult;

// Buffers belong to the caller
nxinterface IAudioOpus
{
    virtual bool IsRunning() const = 0;
    virtual uint32_t WorkBufferSize(uint32_t channels) = 0;
    virtual uint32_t WorkBufferSizeForMultiStream(uint32_t totalStreams, uint32_t stereoStreams) = 0;
    virtual AudioOpusResult InitializeDecodeObject(uint32_t sampleRate, uint32_t channels, void * buffer, uint64_t bufferSize) = 0;
    virtual AudioOpusResult InitializeMultiStreamDecodeObject(uint32_t sampleRate, uint32_t channels, uint32_t totalStreams, uint32_t stereoStreams, const uint8_t * mappings, void * buffer, uint64_t bufferSize) = 0;
    virtual AudioOpusResult ShutdownDecodeObject(void * buffer, uint64_t bufferSize) = 0;
    virtual AudioOpusResult ShutdownMultiStreamDecodeObject(void * buffer, uint64_t bufferSize) = 0;
    virtual AudioOpusResult DecodeInterleaved(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset) = 0;
    virtual AudioOpusResult DecodeInterleavedForMultiStream(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset) = 0;
    virtual bool MapMemory(void * buffer, uint64_t bufferSize) = 0;
    virtual bool UnmapMemory(void * buffer, uint64_t bufferSize) = 0;
};

nxinterface IAudio
{
    // The operating system starts audio as emulation starts, and stops it after its audio services are gone
    virtual bool StartAudio(IAudioHost & host) = 0;
    virtual void StopAudio() = 0;

    // Valid between StartAudio and StopAudio
    virtual IAudioRenderer & Renderer() = 0;
    virtual IAudioOpus & Opus() = 0;
    virtual IAudioStream * OpenStream(AudioStreamType type, uint32_t channels, const char * name) = 0;
    virtual void CloseStream(IAudioStream * stream) = 0;
    virtual uint32_t GuestChannels() const = 0;
    virtual uint32_t DeviceChannels() const = 0;
    virtual float DeviceVolume() const = 0;
    virtual void SetDeviceVolume(float volume) = 0;

    virtual uint32_t SelectedSinkId() const = 0;
    virtual void GetSinkIds(uint32_t * ids, uint32_t maxCount, uint32_t * actualCount) = 0;
    virtual void GetDeviceListForSink(uint32_t sinkId, bool capture, DeviceEnumCallback callback, void * userData) = 0;
    virtual AudioOutputStatus OutputStatus() const = 0;
};

EXPORT IAudio * CALL CreateAudio(ISystemModules & modules);
EXPORT void CALL DestroyAudio(IAudio * audio);
