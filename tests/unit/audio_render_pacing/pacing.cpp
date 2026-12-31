// SPDX-License-Identifier: GPL-2.0-or-later
// The audio renderer waits for the first session that plays. It waited only for session 0, so a game
// that keeps the second session alone had its sound rendered as fast as the CPU allows.
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <future>
#include <memory>
#include <vector>

#include "nxemu-audio/adsp/apps/audio_renderer/audio_renderer.h"
#include "nxemu-audio/audio_settings.h"
#include "nxemu-audio/renderer/command/command_list_header.h"
#include "nxemu-audio/sink/sink.h"

AudioSettings audioSettings{};

namespace {

using namespace std::chrono_literals;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

struct Host final : IAudioHost {
    uint64_t GlobalTimeNs() const override {
        return static_cast<uint64_t>(std::chrono::nanoseconds{std::chrono::steady_clock::now().time_since_epoch()}.count());
    }
    uint64_t GlobalTimeUs() const override { return GlobalTimeNs() / 1000; }
    bool IsPaused() const override { return false; }
    bool IsShuttingDown() const override { return false; }
    bool SurroundAllowed() const override { return true; }
    void GuestChannelsChanged() override {}
};

/// Plays nothing: its queue stays full until the stream stops
struct StalledStream final : AudioSinkStream {
    using AudioSinkStream::AudioSinkStream;
    void Start(bool) override { paused = false; }
    void Stop() override { SignalPause(); }
    void Fill() {
        for (int i = 0; i < 9; ++i) {
            AudioSinkBuffer buffer{.frames = 240, .channels = 2};
            AppendBuffer(buffer, {});
        }
    }
};

struct StalledSink final : AudioSink {
    std::vector<std::unique_ptr<StalledStream>> streams;
    AudioSinkStream* AcquireSinkStream(IAudioHost& host, uint32_t, const std::string&, AudioStreamType type) override {
        return streams.emplace_back(std::make_unique<StalledStream>(host, type)).get();
    }
    void CloseStream(AudioSinkStream*) override {}
    void CloseStreams() override {}
    float GetDeviceVolume() const override { return 1.0f; }
    void SetDeviceVolume(float) override {}
    void SetSystemVolume(float) override {}
};

enum class First { Closed, Paused, Playing };

/// Does a frame wait for the full queue of session 1
bool WaitsForSecond(First first) {
    Host host;
    StalledSink sink;
    AdspAudioRenderer renderer{host, sink};
    renderer.Start();
    StalledStream& second = *sink.streams.at(1);
    second.Start(false);
    second.Fill();
    if (first == First::Playing) {
        sink.streams[0]->Start(false);
    }
    // Lists without commands, which never reach the guest memory
    alignas(IMemory) std::array<std::byte, sizeof(IMemory)> memory{};
    std::array<CommandListHeader, 2> lists{};
    for (int32_t session = first == First::Closed ? 1 : 0; session < 2; ++session) {
        CommandListHeader& list = lists[static_cast<size_t>(session)];
        renderer.SetCommandBuffer(session, reinterpret_cast<IMemory&>(memory), reinterpret_cast<uint8_t*>(&list),
                                  sizeof(list), 0, sizeof(list), false);
    }
    renderer.Signal();
    std::future<void> rendered = std::async(std::launch::async, [&renderer] { renderer.Wait(); });
    // Longer than the 5 ms that a queue which is only just full can take
    const bool waits = rendered.wait_for(300ms) == std::future_status::timeout;
    second.Stop();
    Check(rendered.wait_for(10s) == std::future_status::ready, "stopping the stream ends the wait");
    rendered.wait();
    renderer.Stop();
    return waits;
}

} // namespace

int main() {
    Check(WaitsForSecond(First::Closed), "session 1 sets the pace when session 0 is closed");
    Check(WaitsForSecond(First::Paused), "session 1 sets the pace when session 0 is paused");
    Check(!WaitsForSecond(First::Playing), "session 0 sets the pace when both play");
    if (failures == 0) {
        std::puts("audio render pacing: OK");
    }
    return failures == 0 ? 0 : 1;
}
