// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

#include "yuzu_common/logging/log.h"
#include "core/audio/audio_core.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/audio/errors.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/switch2/audio_device_services.h"
#include "core/hle/service/switch2/audio_mixer_stream.h"

namespace Service::Switch2 {

namespace {

constexpr std::chrono::nanoseconds PUMP_INTERVAL{std::chrono::milliseconds{5}};

// The direction of a device or stream. Recording is not emulated: no device is listed for it.
constexpr uint32_t DIRECTION_OUTPUT = 1;

constexpr size_t DEVICE_NAME_SIZE = 0x100;
constexpr std::string_view VIRTUAL_DEVICE_NAME = "AudioVirtualOutput0";
constexpr std::string_view PHYSICAL_DEVICE_NAME = "AudioTvOutput";

using DeviceName = std::array<char, DEVICE_NAME_SIZE>;

DeviceName MakeDeviceName(std::string_view name) {
    DeviceName result{};
    std::ranges::copy(name, result.begin());
    return result;
}

struct DeviceProperties {
    DeviceName name;
    uint32_t type;
    uint32_t unknown_104;
    uint32_t channel_count;
    uint32_t sample_rate;
    DeviceName physical_name;
    uint32_t physical_id;
    uint32_t padding;
    uint64_t latency_ns;
    uint32_t device_id; // Applications reject zero.
    uint32_t reserved;
};
static_assert(offsetof(DeviceProperties, channel_count) == 0x108);
static_assert(offsetof(DeviceProperties, latency_ns) == 0x218);
static_assert(sizeof(DeviceProperties) == 0x228);

void ReplyResult(HLERequestContext& ctx, Result result) {
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(result);
}

class IAudioVirtualDeviceManager final : public ServiceFramework<IAudioVirtualDeviceManager> {
public:
    IAudioVirtualDeviceManager(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams)
        : ServiceFramework{system_, "IAudioVirtualDeviceManager"}, m_context{system_, "IAudioVirtualDeviceManager"},
          m_state_event{m_context.CreateEvent("IAudioVirtualDeviceManager:State")}, m_streams{std::move(streams)} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IAudioVirtualDeviceManager::ListVirtualDevices, "ListVirtualDevices"},
            {100, &IAudioVirtualDeviceManager::GetDefaultVirtualDevice, "GetDefaultVirtualDevice"},
            {300, &IAudioVirtualDeviceManager::IsStreamFormatSupported, "IsStreamFormatSupported"},
            {401, &IAudioVirtualDeviceManager::GetVirtualDeviceProperties, "GetVirtualDeviceProperties"},
            {500, &IAudioVirtualDeviceManager::AcquireStateChangeEvent, "AcquireStateChangeEvent"},
            {700, &IAudioVirtualDeviceManager::AttachStream, "AttachStream"},
            {800, &IAudioVirtualDeviceManager::DetachStream, "DetachStream"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

    ~IAudioVirtualDeviceManager() override {
        m_context.CloseEvent(m_state_event);
    }

private:
    void ListVirtualDevices(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t direction = rp.Pop<uint32_t>();
        const uint32_t count = direction == DIRECTION_OUTPUT && ctx.GetWriteBufferSize() >= DEVICE_NAME_SIZE ? 1 : 0;
        if (count != 0) {
            ctx.WriteBuffer(MakeDeviceName(VIRTUAL_DEVICE_NAME));
        }
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(count);
    }

    void GetDefaultVirtualDevice(HLERequestContext& ctx) {
        ctx.WriteBuffer(MakeDeviceName(VIRTUAL_DEVICE_NAME));
        ReplyResult(ctx, ResultSuccess);
    }

    void IsStreamFormatSupported(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t sample_type = rp.Pop<uint32_t>();
        const uint32_t channels = rp.Pop<uint32_t>();
        const uint32_t sample_rate = rp.Pop<uint32_t>();
        const uint32_t direction = rp.Pop<uint32_t>();
        const bool supported = direction == DIRECTION_OUTPUT && AudioMixerStream::IsFormatSupported(sample_type, channels, sample_rate);
        ReplyResult(ctx, supported ? ResultSuccess : Audio::ResultNotSupported);
    }

    void GetVirtualDeviceProperties(HLERequestContext& ctx) {
        ctx.WriteBuffer(DeviceProperties{
            .name = MakeDeviceName(VIRTUAL_DEVICE_NAME),
            .type = 3,
            .unknown_104 = 2,
            .channel_count = system.AudioCore().Audio().GuestChannels(),
            .sample_rate = TargetSampleRate,
            .physical_name = MakeDeviceName(PHYSICAL_DEVICE_NAME),
            .physical_id = 0,
            .latency_ns = 10'000'000,
            .device_id = 1,
        });
        ReplyResult(ctx, ResultSuccess);
    }

    void AcquireStateChangeEvent(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(m_state_event->GetReadableEvent());
    }

    void AttachStream(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t stream_id = rp.Pop<uint32_t>();
        LOG_INFO(Service_Audio, "Audio stream {} starts", stream_id);
        ReplyResult(ctx, m_streams->SetEngaged(stream_id, true));
    }

    void DetachStream(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t stream_id = rp.Pop<uint32_t>();
        LOG_INFO(Service_Audio, "Audio stream {} stops", stream_id);
        ReplyResult(ctx, m_streams->SetEngaged(stream_id, false));
    }

    KernelHelpers::ServiceContext m_context;
    Kernel::KEvent* m_state_event;
    std::shared_ptr<AudioMixerStreams> m_streams;
};

class IAudioMixerStreamSession final : public ServiceFramework<IAudioMixerStreamSession> {
public:
    IAudioMixerStreamSession(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams, std::shared_ptr<AudioMixerStream> stream, uint32_t id)
        : ServiceFramework{system_, "IAudioMixerStreamSession"}, m_streams{std::move(streams)}, m_stream{std::move(stream)}, m_id{id} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IAudioMixerStreamSession::Open, "Open"},
            {1, &IAudioMixerStreamSession::Close, "Close"},
            {2, &IAudioMixerStreamSession::GetState, "GetState"},
            {3, &IAudioMixerStreamSession::GetGain, "GetGain"},
            {4, &IAudioMixerStreamSession::SetGain, "SetGain"},
            {5, &IAudioMixerStreamSession::AcquireStateChangeEvent, "AcquireStateChangeEvent"},
            {6, &IAudioMixerStreamSession::Succeed, "ReleaseStateChangeEvent"},
            {7, &IAudioMixerStreamSession::AcquireDataEvent, "AcquireDataEvent"},
            {8, &IAudioMixerStreamSession::ReleaseDataEvent, "ReleaseDataEvent"},
            {9, nullptr, "Clock"},
            {10, nullptr, "Prime"},
            {11, &IAudioMixerStreamSession::Purge, "Purge"},
            {12, &IAudioMixerStreamSession::Succeed, "Rename"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

    ~IAudioMixerStreamSession() override {
        m_streams->Remove(m_id);
        m_stream->Close();
    }

private:
    void Open(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t sample_type = rp.Pop<uint32_t>();
        const uint32_t channels = rp.Pop<uint32_t>();
        const uint32_t sample_rate = rp.Pop<uint32_t>();
        const uint32_t frames = rp.Pop<uint32_t>();
        const Result result = m_stream->Open(sample_type, channels, sample_rate, frames);
        LOG_INFO(Service_Audio, "Audio stream {} opened: sample type {}, {} channels, {} Hz, {} frames, result {:#x}", m_id, sample_type, channels, sample_rate, frames, result.raw);
        ReplyResult(ctx, result);
    }

    void Close(HLERequestContext& ctx) {
        m_stream->Close();
        ReplyResult(ctx, ResultSuccess);
    }

    void GetState(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(m_stream->GetState());
    }

    void GetGain(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(m_stream->GetGain());
    }

    // The ramp time that follows the gain is ignored.
    void SetGain(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        ReplyResult(ctx, m_stream->SetGain(rp.Pop<float>()));
    }

    void AcquireStateChangeEvent(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(m_stream->GetStateEvent());
    }

    void AcquireDataEvent(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t mode = rp.Pop<uint32_t>();
        const uint32_t threshold = rp.Pop<uint32_t>();
        if (const Result result = m_stream->SetDataNotification(mode, threshold); result.IsError()) {
            ReplyResult(ctx, result);
            return;
        }
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(m_stream->GetDataEvent());
    }

    void ReleaseDataEvent(HLERequestContext& ctx) {
        ReplyResult(ctx, m_stream->SetDataNotification(0, 0));
    }

    void Purge(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        uint32_t purged{};
        const Result result = m_stream->Purge(rp.Pop<uint32_t>(), purged);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(result);
        rb.Push(purged);
    }

    void Succeed(HLERequestContext& ctx) {
        ReplyResult(ctx, ResultSuccess);
    }

    std::shared_ptr<AudioMixerStreams> m_streams;
    std::shared_ptr<AudioMixerStream> m_stream;
    uint32_t m_id;
};

class IAudioMixerUserSession final : public ServiceFramework<IAudioMixerUserSession> {
public:
    IAudioMixerUserSession(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams)
        : ServiceFramework{system_, "IAudioMixerUserSession"}, m_streams{std::move(streams)} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {1, &IAudioMixerUserSession::CreateStream, "CreateStream"},
            {2, &IAudioMixerUserSession::EngageStreams, "EngageStreams"},
            {3, &IAudioMixerUserSession::DisengageStreams, "DisengageStreams"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

private:
    void CreateStream(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const uint32_t direction = rp.Pop<uint32_t>();
        const uint32_t flags = rp.Pop<uint32_t>();
        rp.Pop<uint64_t>(); // Applet resource user id
        const uint64_t ring_address = rp.Pop<uint64_t>();
        const uint64_t ring_size = rp.Pop<uint64_t>();
        if (direction != DIRECTION_OUTPUT) {
            ReplyResult(ctx, Audio::ResultNotSupported);
            return;
        }
        auto stream = std::make_shared<AudioMixerStream>(system, *ctx.GetThread().GetOwnerKProcess(), ring_address, ring_size);
        const uint32_t id = m_streams->Add(stream);
        LOG_INFO(Service_Audio, "Audio stream {} created: flags={:#x} ring={:#x} size={:#x}", id, flags, ring_address, ring_size);
        IPC::ResponseBuilder rb{ctx, 3, 0, 1};
        rb.Push(ResultSuccess);
        rb.Push(id);
        rb.PushIpcInterface<IAudioMixerStreamSession>(system, m_streams, std::move(stream), id);
    }

    void SetStreamsEngaged(HLERequestContext& ctx, bool engaged) {
        const auto buffer = ctx.ReadBuffer();
        std::vector<uint32_t> ids(buffer.size() / sizeof(uint32_t));
        std::memcpy(ids.data(), buffer.data(), ids.size() * sizeof(uint32_t));
        Result result = ResultSuccess;
        for (const uint32_t id : ids) {
            if (result = m_streams->SetEngaged(id, engaged); result.IsError()) {
                break;
            }
        }
        ReplyResult(ctx, result);
    }

    void EngageStreams(HLERequestContext& ctx) {
        SetStreamsEngaged(ctx, true);
    }

    void DisengageStreams(HLERequestContext& ctx) {
        SetStreamsEngaged(ctx, false);
    }

    std::shared_ptr<AudioMixerStreams> m_streams;
};

} // namespace

AudioMixerStreams::AudioMixerStreams(Core::System& system) : m_system{system} {
    m_pump_timer = Core::Timing::CreateEvent("AudioMixerStreams:Pump", [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
        std::scoped_lock lock{m_mutex};
        for (const auto& [id, stream] : m_streams) {
            stream->Pump();
        }
        return std::nullopt;
    });
}

AudioMixerStreams::~AudioMixerStreams() {
    m_system.CoreTiming().UnscheduleEvent(m_pump_timer);
}

uint32_t AudioMixerStreams::Add(std::shared_ptr<AudioMixerStream> stream) {
    std::scoped_lock lock{m_mutex};
    // The timer runs from the first stream on, so applications without one do not pay for it.
    if (m_next_id == 1) {
        m_system.CoreTiming().ScheduleLoopingEvent(PUMP_INTERVAL, PUMP_INTERVAL, m_pump_timer);
    }
    m_streams.emplace(m_next_id, std::move(stream));
    return m_next_id++;
}

void AudioMixerStreams::Remove(uint32_t id) {
    std::scoped_lock lock{m_mutex};
    m_streams.erase(id);
}

Result AudioMixerStreams::SetEngaged(uint32_t id, bool engaged) {
    std::scoped_lock lock{m_mutex};
    const auto it = m_streams.find(id);
    R_UNLESS(it != m_streams.end(), Audio::ResultNotFound);
    R_RETURN(it->second->SetEngaged(engaged));
}

IAudioDeviceManagerService::IAudioDeviceManagerService(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams)
    : ServiceFramework{system_, "auddmg:u"}, m_streams{std::move(streams)} {
    static const FunctionInfo functions[] = {
        {0, &IAudioDeviceManagerService::OpenVirtualDeviceManager, "OpenVirtualDeviceManager"},
    };

    RegisterHandlers(functions);
}

IAudioDeviceManagerService::~IAudioDeviceManagerService() = default;

void IAudioDeviceManagerService::OpenVirtualDeviceManager(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IAudioVirtualDeviceManager>(system, m_streams);
}

IAudioMixerService::IAudioMixerService(Core::System& system_, std::shared_ptr<AudioMixerStreams> streams)
    : ServiceFramework{system_, "audsmx:u"}, m_streams{std::move(streams)} {
    static const FunctionInfo functions[] = {
        {0, &IAudioMixerService::OpenUserSession, "OpenUserSession"},
    };

    RegisterHandlers(functions);
}

IAudioMixerService::~IAudioMixerService() = default;

void IAudioMixerService::OpenUserSession(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IAudioMixerUserSession>(system, m_streams);
}

} // namespace Service::Switch2
