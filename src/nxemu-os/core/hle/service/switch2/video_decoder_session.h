// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/video.h>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"
#include "core/hle/service/switch2/native_objects.h"

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KEvent;
}

namespace Service::Nvidia::NvCore {
class SyncpointManager;
}

namespace Service::Switch2 {

// nn::codec's video decoder. The client queues compressed frames and hands out output images, each with
// the value the decoder's syncpoint will have once the image holds a frame.
class IVideoDecoderSession final : public ServiceFramework<IVideoDecoderSession> {
public:
    IVideoDecoderSession(Core::System& system_, std::shared_ptr<NativeObjects> native_objects, const char* name);
    ~IVideoDecoderSession() override;

private:
    struct Input {
        std::vector<uint8_t> data;
        uint64_t timestamp{};
        bool is_end{};
    };

    struct Decoded {
        uint64_t timestamp{};
        uint32_t width{};
        uint32_t height{};
        bool has_picture{};
        bool is_end{};
    };

    struct Output {
        uint32_t image{};
        uint32_t width{};
        uint32_t height{};
        uint64_t timestamp{};
        bool is_end{};
    };

    struct Fence {
        uint32_t syncpoint{};
        uint32_t value{};
    };

    struct DecoderDeleter {
        void operator()(IVideoStreamDecoder* decoder) const {
            decoder->Release();
        }
    };

    static constexpr uint32_t NO_SYNCPOINT = ~0U;

    void Succeed(HLERequestContext& ctx);
    void CreateDecoderService(HLERequestContext& ctx);
    void GetReadyEvent(HLERequestContext& ctx);
    void Start(HLERequestContext& ctx);
    void Flush(HLERequestContext& ctx);
    void Stop(HLERequestContext& ctx);
    void Finalize(HLERequestContext& ctx);
    void Configure(HLERequestContext& ctx);
    void SubmitInput(HLERequestContext& ctx);
    void RegisterImage(HLERequestContext& ctx);
    void ReleaseImage(HLERequestContext& ctx);
    void UnregisterImage(HLERequestContext& ctx);
    void GetOutputInfo(HLERequestContext& ctx);

    Nvidia::NvCore::SyncpointManager& Syncpoints();
    void SignalReady();
    bool QueueInput(Input input);
    void DiscardStream();
    std::array<uint32_t, 4> HandOut(uint32_t image, std::optional<Fence> release_fence);
    void CompleteHandedFences();

    void DecodeLoop(std::stop_token stop);
    void DecodeNext(std::unique_lock<std::mutex>& lock);
    void FillNext(std::unique_lock<std::mutex>& lock);
    bool DropLateFrames();
    void WaitForRelease(const Fence& fence);
    void WriteImage(uint32_t image_id, Decoded& frame);

    int64_t NowUs() const;
    std::optional<uint64_t> DueTimestamp() const;
    void RestartClock();

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<NativeObjects> m_native_objects;
    IMemory* m_memory{};

    // Tells the client to queue more input
    Kernel::KEvent* m_ready_event{};
    std::shared_ptr<Core::Timing::EventType> m_ready_timer;
    std::atomic_bool m_is_running{};
    std::atomic_bool m_has_room{true};

    // Counts the frames written to images
    uint32_t m_syncpoint{NO_SYNCPOINT};
    uint32_t m_syncpoint_base{};
    uint32_t m_handed_out{};
    uint64_t m_submitted{};

    std::mutex m_mutex;
    std::condition_variable_any m_wake;
    std::string m_codec;
    uint32_t m_width{};
    uint32_t m_height{};
    bool m_flush{};
    bool m_end_queued{};
    std::deque<Input> m_inputs;
    std::optional<Input> m_refused_input;
    std::deque<Decoded> m_decoded;
    std::deque<Output> m_outputs;
    std::deque<uint32_t> m_free_images;
    std::set<uint32_t> m_images;
    std::map<uint32_t, Fence> m_release_fences;
    // Images whose fence was passed before a frame was written to them
    std::set<uint32_t> m_passed_images;
    bool m_is_writing{};
    bool m_is_written_passed{};

    // The movie's clock, to drop the frames a slow client has no time for
    std::optional<int64_t> m_clock_start;
    int64_t m_last_acquire{};
    uint64_t m_last_acquired_timestamp{};
    std::optional<uint64_t> m_last_decoded_timestamp;
    uint64_t m_frame_interval{};
    uint32_t m_dropped_in_a_row{};

    // Used by the decode thread only
    std::unique_ptr<IVideoStreamDecoder, DecoderDeleter> m_decoder;
    std::string m_decoder_codec;
    std::vector<uint8_t> m_pixels;

    std::jthread m_thread;
};

} // namespace Service::Switch2
