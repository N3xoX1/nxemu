// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>

#include "yuzu_common/logging/log.h"
#include "common/thread.h"

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/switch2/decoder_image_layout.h"
#include "core/hle/service/switch2/switch2_ipc.h"
#include "core/hle/service/switch2/video_decoder_session.h"

namespace Service::Switch2 {

namespace {

// nn::codec's module, 111, is named HwOpus
constexpr Result ResultDecoderBusy{ErrorModule::HwOpus, 3603};
// What the client's own acquire returns for an empty ring
constexpr uint32_t RESULT_NO_OUTPUT = 0x1c286f;

// Clients that queue a whole movie ahead starve its first pictures, so refuse packets from this many
constexpr size_t MAX_INPUTS = 24;
constexpr size_t MAX_DECODED_AHEAD = 2;
constexpr uint32_t MAX_DROPPED_IN_A_ROW = 30;
// A client holding more images than this paces the frames itself
constexpr size_t MAX_HELD_FOR_PACING = 2;
constexpr uint32_t HOST_SYNCPOINT_COUNT = 192;
constexpr std::chrono::milliseconds READY_INTERVAL{4};
constexpr std::chrono::milliseconds RELEASE_TIMEOUT{100};

constexpr int64_t CLOCK_PAUSE_US = 1'000'000;
constexpr int64_t CLOCK_MAX_CATCH_UP_US = 3'000'000;
constexpr uint64_t MAX_FRAME_INTERVAL_US = 100'000;

} // namespace

IVideoDecoderSession::IVideoDecoderSession(Core::System& system_, std::shared_ptr<NativeObjects> native_objects, const char* name)
    : ServiceFramework{system_, name}, m_context{system_, name}, m_native_objects{std::move(native_objects)} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {1, &IVideoDecoderSession::CreateDecoderService, "CreateVideoDecoderService"},
        {3, &IVideoDecoderSession::GetReadyEvent, "GetReadyEvent"},
        {6, &IVideoDecoderSession::Start, "Start"},
        {8, &IVideoDecoderSession::Flush, "Flush"},
        {101, &IVideoDecoderSession::Configure, "Configure"},
        {109, &IVideoDecoderSession::SubmitInput, "SubmitInput"},
        {115, &IVideoDecoderSession::Finalize, "Finalize"},
        {200, &IVideoDecoderSession::Succeed, "Initialize"},
        {201, &IVideoDecoderSession::Succeed, "InitializeWithFlag"},
        {202, &IVideoDecoderSession::Succeed, "InitializeWithFlagAndValue"},
        {207, &IVideoDecoderSession::Stop, "Stop"},
        {210, &IVideoDecoderSession::Succeed, "Unknown210"},
        {212, &IVideoDecoderSession::UnregisterImage, "UnregisterImage"},
        {213, &IVideoDecoderSession::GetOutputInfo, "GetOutputInfo"},
        {311, &IVideoDecoderSession::RegisterImage, "RegisterImage"},
        {314, &IVideoDecoderSession::ReleaseImage, "ReleaseImage"},
        {400, &IVideoDecoderSession::SubmitInput, "SubmitInputWithInfo"},
    };
    // clang-format on
    RegisterHandlersTipc(functions);
}

IVideoDecoderSession::~IVideoDecoderSession() {
    m_thread = {};
    if (m_ready_timer) {
        system.CoreTiming().UnscheduleEvent(m_ready_timer);
    }
    if (m_ready_event != nullptr) {
        m_context.CloseEvent(m_ready_event);
    }
    if (m_syncpoint != NO_SYNCPOINT) {
        Syncpoints().FreeSyncpoint(m_syncpoint);
    }
}

Nvidia::NvCore::SyncpointManager& IVideoDecoderSession::Syncpoints() {
    return system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true)->GetModule()->GetContainer().GetSyncpointManager();
}

void IVideoDecoderSession::Succeed(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {});
}

void IVideoDecoderSession::CreateDecoderService(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<IVideoDecoderSession>(system, m_native_objects, "nx2:vdecsvc"));
}

// The client's wait consumes the signal, so it is repeated for as long as the queue has room.
void IVideoDecoderSession::GetReadyEvent(HLERequestContext& ctx) {
    if (m_ready_event == nullptr) {
        m_ready_event = m_context.CreateEvent("nx2:vdec:Ready");
        m_ready_timer = Core::Timing::CreateEvent("nx2:vdec:Ready", [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            SignalReady();
            return std::nullopt;
        });
        system.CoreTiming().ScheduleLoopingEvent(READY_INTERVAL, READY_INTERVAL, m_ready_timer);
    }
    SignalReady();
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(m_ready_event->GetReadableEvent());
}

void IVideoDecoderSession::SignalReady() {
    if (m_ready_event != nullptr && m_is_running && m_has_room) {
        m_ready_event->Signal();
    }
}

void IVideoDecoderSession::Start(HLERequestContext& ctx) {
    m_is_running = true;
    SignalReady();
    TipcReplyWords(ctx, {});
}

// Drops what is not in an image yet. The images handed out keep their place, and their sync values.
void IVideoDecoderSession::DiscardStream() {
    m_inputs.clear();
    m_refused_input.reset();
    m_flush = true;
    m_end_queued = false;
    m_has_room = true;
    RestartClock();
}

// Passes no fences, unlike a stop: a client takes each one for a frame it can acquire.
void IVideoDecoderSession::Flush(HLERequestContext& ctx) {
    {
        std::scoped_lock lock{m_mutex};
        DiscardStream();
    }
    m_wake.notify_one();
    TipcReplyWords(ctx, {});
}

void IVideoDecoderSession::Stop(HLERequestContext& ctx) {
    m_is_running = false;
    {
        std::scoped_lock lock{m_mutex};
        DiscardStream();
        CompleteHandedFences();
    }
    m_wake.notify_one();
    TipcReplyWords(ctx, {});
}

void IVideoDecoderSession::Finalize(HLERequestContext& ctx) {
    m_is_running = false;
    {
        std::scoped_lock lock{m_mutex};
        CompleteHandedFences();
        RestartClock();
    }
    TipcReplyWords(ctx, {});
}

// 101(buffer codec name, .., uint32_t width, uint32_t height).
void IVideoDecoderSession::Configure(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    std::span<const uint8_t> name;
    if (!ctx.BufferDescriptorA().empty()) {
        name = ctx.ReadBufferA(0);
    }
    if (name.empty() && !ctx.BufferDescriptorX().empty()) {
        name = ctx.ReadBufferX(0);
    }
    const char* const name_text = reinterpret_cast<const char*>(name.data());
    {
        std::scoped_lock lock{m_mutex};
        m_codec = name.empty() ? std::string{} : std::string{name_text, strnlen(name_text, name.size())};
        m_width = words[5];
        m_height = words[6];
        RestartClock();
        LOG_INFO(Service, "{} decodes \"{}\" {}x{}", GetServiceName(), m_codec, m_width, m_height);
    }
    m_memory = &ctx.GetThread().GetOwnerKProcess()->GetMemory();
    if (!m_thread.joinable()) {
        m_thread = std::jthread([this](std::stop_token stop) { DecodeLoop(stop); });
    }
    TipcReplyWords(ctx, {});
}

// 109(buffer frame, uint64_t timestamp in microseconds, uint8_t end of stream) and 400, which has one more buffer.
void IVideoDecoderSession::SubmitInput(HLERequestContext& ctx) {
    constexpr size_t HEADER_WORDS = 2;
    constexpr size_t BUFFER_WORDS = 3;

    const uint32_t* data = ctx.CommandBuffer() + HEADER_WORDS + BUFFER_WORDS * ctx.BufferDescriptorA().size();
    Input input{{}, MakeU64(data[0], data[1]), (data[2] & 0xFF) != 0};
    if (!ctx.BufferDescriptorA().empty()) {
        const std::span<const uint8_t> frame = ctx.ReadBufferA(0);
        input.data.assign(frame.begin(), frame.end());
    }
    {
        std::scoped_lock lock{m_mutex};
        const bool is_end = input.is_end;
        if (!QueueInput(std::move(input))) {
            m_has_room = false;
            TipcReplyResult(ctx, ResultDecoderBusy);
            return;
        }
        m_end_queued |= is_end;
        m_has_room = !m_end_queued && m_inputs.size() < MAX_INPUTS;
    }
    m_wake.notify_one();
    const uint64_t id = ++m_submitted;
    TipcReplyWords(ctx, {static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32)});
}

// Some clients send a refused packet again and others move on to the next one, so it is kept until the
// next packet shows which: a lost packet breaks every frame up to the next keyframe.
bool IVideoDecoderSession::QueueInput(Input input) {
    if (m_refused_input) {
        if (m_refused_input->timestamp != input.timestamp || m_refused_input->data != input.data) {
            m_inputs.push_back(std::move(*m_refused_input));
        }
        m_refused_input.reset();
    }
    if (!input.is_end && m_inputs.size() >= MAX_INPUTS) {
        m_refused_input = std::move(input);
        return false;
    }
    m_inputs.push_back(std::move(input));
    return true;
}

// Queues an image for the next frame, and returns the native sync handle that signals once it is written.
std::array<uint32_t, 4> IVideoDecoderSession::HandOut(uint32_t image, std::optional<Fence> release_fence) {
    if (m_syncpoint == NO_SYNCPOINT) {
        m_syncpoint = Syncpoints().AllocateSyncpoint(false);
        m_syncpoint_base = system.GetVideo().GuestSyncpointValue(m_syncpoint);
    }
    uint32_t value;
    {
        std::scoped_lock lock{m_mutex};
        m_free_images.push_back(image);
        m_images.insert(image);
        if (release_fence) {
            m_release_fences[image] = *release_fence;
        }
        value = m_syncpoint_base + ++m_handed_out;
        // No frame will fill an image released after the stop, and the client's GPU work may wait for it
        if (release_fence && !m_is_running) {
            CompleteHandedFences();
        }
    }
    m_wake.notify_one();
    return {~m_syncpoint, 0, value, 0};
}

void IVideoDecoderSession::RegisterImage(HLERequestContext& ctx) {
    TipcReplyWords(ctx, HandOut(ctx.CommandBuffer()[2], std::nullopt));
}

// 314(uint32_t image, uint32_t, native sync handle the client's reads of the image end with).
void IVideoDecoderSession::ReleaseImage(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    TipcReplyWords(ctx, HandOut(words[2], Fence{~words[4], words[6]}));
}

void IVideoDecoderSession::UnregisterImage(HLERequestContext& ctx) {
    const uint32_t image = ctx.CommandBuffer()[2];
    {
        std::scoped_lock lock{m_mutex};
        std::erase(m_free_images, image);
        m_images.erase(image);
        m_release_fences.erase(image);
        m_passed_images.erase(image);
    }
    TipcReplyWords(ctx, {});
}

void IVideoDecoderSession::GetOutputInfo(HLERequestContext& ctx) {
    constexpr uint64_t NS_PER_US = 1000;

    std::optional<Output> output;
    {
        std::scoped_lock lock{m_mutex};
        if (!m_outputs.empty()) {
            output = m_outputs.front();
            m_outputs.pop_front();
            const int64_t now = NowUs();
            const int64_t start = now - static_cast<int64_t>(output->timestamp);
            if (!m_clock_start || now - m_last_acquire > CLOCK_PAUSE_US || output->timestamp < m_last_acquired_timestamp ||
                start - *m_clock_start > CLOCK_MAX_CATCH_UP_US) {
                m_clock_start = start;
            }
            m_last_acquire = now;
            m_last_acquired_timestamp = output->timestamp;
        }
    }
    if (!output) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.PushRaw<uint32_t>(RESULT_NO_OUTPUT);
        return;
    }
    const uint64_t timestamp_ns = output->timestamp * NS_PER_US;
    std::array<uint32_t, 16> words{output->image, output->width, output->height, output->width, output->height};
    words[6] = static_cast<uint32_t>(timestamp_ns);
    words[7] = static_cast<uint32_t>(timestamp_ns >> 32);
    words[8] = output->is_end ? 1 : 0;
    TipcReplyWords(ctx, words);
}

// Passes every fence handed out. The free images keep their place, and writing them later must not
// advance the syncpoint again.
void IVideoDecoderSession::CompleteHandedFences() {
    if (m_syncpoint == NO_SYNCPOINT) {
        return;
    }
    m_passed_images.insert(m_free_images.begin(), m_free_images.end());
    m_is_written_passed |= m_is_writing;
    IVideo& video = system.GetVideo();
    const uint32_t target = m_syncpoint_base + m_handed_out;
    for (uint32_t value = video.GuestSyncpointValue(m_syncpoint); static_cast<int32_t>(target - value) > 0; ++value) {
        video.HostSyncpointIncrement(m_syncpoint);
    }
}

int64_t IVideoDecoderSession::NowUs() const {
    return system.CoreTiming().GetGlobalTimeUs().count();
}

void IVideoDecoderSession::RestartClock() {
    m_clock_start.reset();
    m_last_decoded_timestamp.reset();
}

// The timestamp the movie's audio has reached, unless the client stopped acquiring frames.
std::optional<uint64_t> IVideoDecoderSession::DueTimestamp() const {
    const int64_t now = NowUs();
    if (!m_clock_start || now < *m_clock_start || now - m_last_acquire > CLOCK_PAUSE_US) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(now - *m_clock_start);
}

// Some games show one decoded frame per frame they draw, so a slow game's picture falls behind its
// sound. Drops frames whose successor is due already. Returns whether the only frame left is late and
// more input waits, which is better decoded first.
bool IVideoDecoderSession::DropLateFrames() {
    const std::optional<uint64_t> due = DueTimestamp();
    const size_t own_images = m_free_images.size() + m_outputs.size();
    const size_t client_images = m_images.size() > own_images ? m_images.size() - own_images : 0;
    if (!due || m_decoded.front().timestamp < m_last_acquired_timestamp || client_images > MAX_HELD_FOR_PACING) {
        m_dropped_in_a_row = 0;
        return false;
    }
    while (m_decoded.size() >= 2 && m_dropped_in_a_row < MAX_DROPPED_IN_A_ROW) {
        const Decoded& front = m_decoded[0];
        const Decoded& next = m_decoded[1];
        if (front.is_end || !front.has_picture || next.timestamp <= front.timestamp || next.timestamp > *due) {
            break;
        }
        m_decoder->DropPicture();
        m_decoded.pop_front();
        ++m_dropped_in_a_row;
    }
    const Decoded& front = m_decoded.front();
    return m_decoded.size() == 1 && !m_inputs.empty() && !front.is_end && m_dropped_in_a_row < MAX_DROPPED_IN_A_ROW &&
           front.timestamp + m_frame_interval < *due;
}

void IVideoDecoderSession::DecodeLoop(std::stop_token stop) {
    Common::SetCurrentThreadName("VideoDecoder");
    std::unique_lock lock{m_mutex};
    while (true) {
        m_wake.wait(lock, stop, [this] {
            return m_flush || (!m_decoded.empty() && !m_free_images.empty()) ||
                   (!m_inputs.empty() && m_decoded.size() < MAX_DECODED_AHEAD);
        });
        if (stop.stop_requested()) {
            return;
        }
        if (m_flush) {
            m_flush = false;
            m_decoded.clear();
            m_dropped_in_a_row = 0;
            if (m_decoder) {
                m_decoder->Reset();
            }
        } else if (!m_decoded.empty() && !m_free_images.empty() && !DropLateFrames()) {
            FillNext(lock);
        } else {
            DecodeNext(lock);
        }
    }
}

void IVideoDecoderSession::DecodeNext(std::unique_lock<std::mutex>& lock) {
    const Input input = std::move(m_inputs.front());
    m_inputs.pop_front();
    if (!m_end_queued) {
        m_has_room = m_inputs.size() < MAX_INPUTS;
    }
    const std::string codec = m_codec;
    const auto known = static_cast<uint32_t>(std::ranges::count_if(m_decoded, &Decoded::has_picture));
    lock.unlock();

    if (m_decoder_codec != codec) {
        m_decoder.reset(system.GetVideo().CreateStreamDecoder(codec.c_str()));
        m_decoder_codec = codec;
    }
    if (m_decoder) {
        m_decoder->Decode(input.data.data(), static_cast<uint32_t>(input.data.size()), input.timestamp);
        if (input.is_end) {
            m_decoder->Drain();
        }
    }

    lock.lock();
    if (m_flush) {
        return;
    }
    VideoStreamPicture picture;
    for (uint32_t i = known; m_decoder && m_decoder->GetPicture(i, picture); ++i) {
        if (m_last_decoded_timestamp && picture.timestamp > *m_last_decoded_timestamp &&
            picture.timestamp - *m_last_decoded_timestamp <= MAX_FRAME_INTERVAL_US) {
            m_frame_interval = picture.timestamp - *m_last_decoded_timestamp;
        }
        m_last_decoded_timestamp = picture.timestamp;
        m_decoded.push_back({picture.timestamp, picture.width, picture.height, true, false});
    }
    if (input.is_end) {
        // The client stops at the frame marked as the end, so there must be one
        if (m_decoded.empty()) {
            m_decoded.push_back({input.timestamp, m_width, m_height, false, false});
        }
        m_decoded.back().is_end = true;
    }
}

void IVideoDecoderSession::FillNext(std::unique_lock<std::mutex>& lock) {
    m_dropped_in_a_row = 0;
    Decoded frame = m_decoded.front();
    m_decoded.pop_front();
    const uint32_t image = m_free_images.front();
    m_free_images.pop_front();
    m_is_writing = true;
    m_is_written_passed = m_passed_images.erase(image) != 0;
    std::optional<Fence> release_fence;
    if (const auto fence = m_release_fences.find(image); fence != m_release_fences.end()) {
        release_fence = fence->second;
        m_release_fences.erase(fence);
    }
    lock.unlock();

    if (release_fence) {
        WaitForRelease(*release_fence);
    }
    WriteImage(image, frame);
    if (frame.has_picture) {
        m_decoder->DropPicture();
    }

    lock.lock();
    // The client waits for this image's sync value even when the stream was flushed meanwhile
    m_outputs.push_back({image, frame.width, frame.height, frame.timestamp, frame.is_end});
    if (frame.is_end) {
        m_end_queued = false;
        m_has_room = false;
    }
    m_is_writing = false;
    if (!m_is_written_passed) {
        system.GetVideo().HostSyncpointIncrement(m_syncpoint);
    }
}

// The client's GPU work may still be reading the image it gave back.
void IVideoDecoderSession::WaitForRelease(const Fence& fence) {
    if (fence.syncpoint >= HOST_SYNCPOINT_COUNT) {
        return;
    }
    IVideo& video = system.GetVideo();
    const auto deadline = std::chrono::steady_clock::now() + RELEASE_TIMEOUT;
    while (static_cast<int32_t>(video.GuestSyncpointValue(fence.syncpoint) - fence.value) < 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

// Writes the frame to the image, scaled down when it is larger, and sets the frame to the size written.
void IVideoDecoderSession::WriteImage(uint32_t image_id, Decoded& frame) {
    // Keeps the client from freeing the image's memory
    std::scoped_lock write_lock{m_native_objects->decoder_write_mutex};
    const std::optional<NativeObjects::ImageLocation> location = [&] {
        std::scoped_lock lock{m_native_objects->mutex};
        return m_native_objects->Locate(image_id);
    }();
    if (!location) {
        return;
    }
    const DecoderImageLayout layout = CalculateDecoderImageLayout(location->preference.data());
    VideoStreamImage image = layout.image;
    image.width = frame.width = std::min(frame.width, image.width);
    image.height = frame.height = std::min(frame.height, image.height);
    if (!frame.has_picture || location->address == 0) {
        return;
    }
    m_pixels.resize(layout.size);
    if (!m_decoder->Render(image, m_pixels.data(), m_pixels.size())) {
        return;
    }
    const uint64_t address = location->address + location->offset;
    m_memory->WriteBlock(address, m_pixels.data(), image.pitch * image.height);
    if (image.format == VideoStreamFormat::Nv12) {
        m_memory->WriteBlock(address + image.chromaOffset, m_pixels.data() + image.chromaOffset, image.pitch * ((uint64_t{image.height} + 1) / 2));
    }
}

} // namespace Service::Switch2
