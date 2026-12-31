// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <span>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <queue>

#include "common/bit_field.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/scratch_buffer.h"
#include "yuzu_video_core/command_header.h"
#include "yuzu_video_core/engines/engine_interface.h"
#include "yuzu_video_core/engines/puller.h"

namespace VideoCapture {
class StateAccess;
}

namespace Core {
class System;
}

namespace Tegra {

namespace Control {
struct ChannelState;
}

class GPU;
class MemoryManager;

// Note that, traditionally, methods are treated as 4-byte addressable locations, and hence
// their numbers are written down multiplied by 4 in Docs. Here we are not multiply by 4.
// So the values you see in docs might be multiplied by 4.
// Register documentation:
// https://github.com/NVIDIA/open-gpu-doc/blob/ab27fc22db5de0d02a4cabe08e555663b62db4d4/classes/host/cla26f.h
//
// Register Description (approx):
// https://github.com/NVIDIA/open-gpu-doc/blob/ab27fc22db5de0d02a4cabe08e555663b62db4d4/manuals/volta/gv100/dev_pbdma.ref.txt
enum class BufferMethods : uint32_t {
    BindObject = 0x0,
    Illegal = 0x1,
    Nop = 0x2,
    SemaphoreAddressHigh = 0x4,
    SemaphoreAddressLow = 0x5,
    SemaphoreSequencePayload = 0x6,
    SemaphoreOperation = 0x7,
    NonStallInterrupt = 0x8,
    WrcacheFlush = 0x9,
    MemOpA = 0xA,
    MemOpB = 0xB,
    MemOpC = 0xC,
    MemOpD = 0xD,
    RefCnt = 0x14,
    SemaphoreAcquire = 0x1A,
    SemaphoreRelease = 0x1B,
    SyncpointPayload = 0x1C,
    SyncpointOperation = 0x1D,
    WaitForIdle = 0x1E,
    CRCCheck = 0x1F,
    Yield = 0x20,
    NonPullerMethods = 0x40,
};

struct CommandListHeader {
    union {
        uint64_t raw;
        BitField<0, 1, uint64_t> conditional_fetch;
        BitField<40, 1, uint64_t> is_privileged;
        BitField<41, 1, uint64_t> is_non_main;
        BitField<42, 21, uint64_t> size;
        BitField<63, 1, uint64_t> sync;
    };

    [[nodiscard]] GPUVAddr Address() const {
        // GP_ENTRY0 bits 0-1 are not part of the byte address.
        return static_cast<GPUVAddr>(raw & 0xFFFFFFFFFCULL);
    }
};
static_assert(sizeof(CommandListHeader) == sizeof(uint64_t), "CommandListHeader is incorrect size");

inline CommandHeader BuildCommandHeader(BufferMethods method, uint32_t arg_count, SubmissionMode mode) {
    CommandHeader result{};
    result.method.Assign(static_cast<uint32_t>(method));
    result.arg_count.Assign(arg_count);
    result.mode.Assign(mode);
    return result;
}

struct CommandList final {
    CommandList() = default;
    explicit CommandList(std::size_t size) : command_lists(size) {}
    explicit CommandList(
        boost::container::small_vector<CommandHeader, 512>&& prefetch_command_list_)
        : prefetch_command_list{std::move(prefetch_command_list_)} {}

    boost::container::small_vector<CommandListHeader, 512> command_lists;
    boost::container::small_vector<CommandHeader, 512> prefetch_command_list;
};

/**
 * The DmaPusher class implements DMA submission to FIFOs, providing an area of memory that the
 * emulated app fills with commands and tells PFIFO to process. The pushbuffers are then assembled
 * into a "command stream" consisting of 32-bit words that make up "commands".
 * See https://envytools.readthedocs.io/en/latest/hw/fifo/dma-pusher.html#fifo-dma-pusher for
 * details on this implementation.
 */
class DmaPusher final {
public:
    friend class ::VideoCapture::StateAccess;
    explicit DmaPusher(GPU& gpu_, MemoryManager& memory_manager_, Control::ChannelState& channel_state_);
    ~DmaPusher();

    void Push(CommandList&& entries) {
        dma_pushbuffer.push(std::move(entries));
    }

    void DispatchCalls();

    void BindSubchannel(Engines::EngineInterface* engine, uint32_t subchannel_id,
                        Engines::EngineTypes engine_type) {
        FlushFrontSink(subchannel_id);
        subchannels[subchannel_id] = engine;
        subchannel_type[subchannel_id] = engine_type;
        if (engine_type == Engines::EngineTypes::Maxwell3D) {
            maxwell3d_engine = engine;
        }
    }

    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    void SignalFencesAtDecode() {
        signals_fences_at_decode = true;
    }

    bool SignalsFencesAtDecode() const {
        return signals_fences_at_decode;
    }

    /// True while a Switch 2 channel is suspended on an unmet semaphore acquire
    [[nodiscard]] bool HasPendingAcquire() const {
        return puller.HasPendingAcquire();
    }

    [[nodiscard]] bool CanResumeAcquire() const {
        return puller.CanResumeAcquire();
    }

private:
    static constexpr uint32_t non_puller_methods = 0x40;
    static constexpr uint64_t MaxListsAheadOfGpuThread = 2;
    static constexpr uint32_t max_subchannels = 8;
    enum class MemoryOperationSyncState : uint8_t {
        None,
        Skip,
        Armed,
    };

    bool Step();
    void SynchronizeMemoryOperations();
    void ArmMemoryOperationSync();
    void WaitForArmedMemoryOperationSync();
    bool CanSkipCleanMemoryOperationSync(const CommandListHeader& header) const;
    /// Starts at `first` and returns the next command to process: fewer than all of them when a
    /// semaphore acquire suspended the channel
    std::size_t ProcessCommands(std::span<const CommandHeader> commands, std::size_t first);
    void ResolveSplitMethod(const CommandList& command_list, const CommandListHeader& header);

    void SetState(const CommandHeader& command_header);

    /// Hands the queued Maxwell3D methods to the GPU thread
    void DrainMaxwell3D() const;
    /// payload: the entry only holds parameters the GPU thread reads again after the queued work
    void DrainMaxwell3DMemoryWrites(GPUVAddr address, size_t size, bool payload) const;
    /// The whole entry continues a macro or inline compute parameter command
    bool IsPayloadEntry(size_t words) const;
    bool IsAcquireMet(uint32_t method, uint32_t argument) const;
    void UpdateUniformPrefetchAtAcquire(uint32_t method, uint32_t argument) const;
    void FrontSyncpointIncrement(uint32_t method, uint32_t argument) const;
    void WaitForGpuThreadToCatchUp();
    void ResumeUniformPrefetch() const;

    /// True when a decode thread runs this pusher
    bool IsThreaded() const;
    /// Guest memory a push for the GPU thread may write, see BackQueue::MayWrite
    struct BackWrites {
        enum class Kind { Anywhere, Range, Nothing };
        Kind kind{Kind::Anywhere};
        GPUVAddr address{};
        uint64_t size{};
        /// A second range, such as the semaphore a copy releases
        GPUVAddr extra_address{};
        uint64_t extra_size{};
    };

    /// Runs `work` on the GPU thread after the queued Maxwell3D methods
    void PostBack(std::function<void()>&& work) const;
    void PostBack(std::function<void()>&& work, BackWrites writes) const;
    BackWrites PullerWrites(uint32_t method, std::span<const uint32_t> arguments) const;
    BackWrites EngineWrites(uint32_t subchannel_id, uint32_t method) const;
    BackWrites UploadWrites(uint32_t subchannel_id) const;
    BackWrites CopyWrites() const;
    BackWrites BlitWrites() const;
    static uint64_t BlockLinearSize(uint64_t line_bytes, uint32_t height, uint32_t depth, uint32_t block_height,
                               uint32_t block_depth);
    void TrackFrontRegister(uint32_t subchannel_id, uint32_t method, uint32_t argument) const;
    void ApplyFrontSink(uint32_t subchannel_id) const;
    /// Records the pages of a fetched entry, true when one was never fetched before
    bool FetchesNewPages(DAddr address, uint64_t size) const;
    /// Decode thread, after reading an entry: keeps it while dispatches launched before it may
    /// still be queued
    void RecordUnwaitedEntry(GPUVAddr address, size_t size) const;
    /// True when an entry read while dispatch `id` was queued now lies in compute written pages
    bool UnwaitedEntryWritten(uint64_t id) const;
    /// GPU thread, after dispatch `id` ran
    void DispatchRan(uint64_t id) const;
    bool IsKnownPushbuffer(GPUVAddr address, size_t size) const;
    /// Records the entry pages, true when a queued dispatch may have written the entry
    bool DispatchMayWrite(GPUVAddr address, size_t size,
                          std::span<const std::pair<DAddr, std::size_t>> ranges) const;
    std::vector<std::pair<uint32_t, uint32_t>>& SinkFor(uint32_t subchannel_id) const;
    void FlushFrontSink(uint32_t subchannel_id) const;

    void CallMethod(uint32_t argument) const;
    void CallMultiMethod(const uint32_t* base_start, uint32_t num_methods) const;

    Common::ScratchBuffer<CommandHeader>
        command_headers; ///< Buffer for list of commands fetched at once

    std::queue<CommandList> dma_pushbuffer; ///< Queue of command lists to be processed
    std::size_t dma_pushbuffer_subindex{};  ///< Index within a command list within the pushbuffer

    struct DmaState {
        uint32_t method;            ///< Current method
        uint32_t subchannel;        ///< Current subchannel
        uint32_t method_count;      ///< Current method count
        uint32_t length_pending;    ///< Large NI command length pending
        GPUVAddr dma_get;      ///< Currently read segment
        uint64_t dma_word_offset;   ///< Current word offset from address
        bool non_incrementing; ///< Current command's NI flag
        bool is_last_call;
    };

    DmaState dma_state{};
    /// Commands of the current entry processed before the channel was suspended
    std::size_t command_resume_index{};

    /// Switch 2 can end a GP entry inside a method, call another command buffer, and only then
    /// continue the method
    struct ParkedMethod {
        uint32_t method;
        uint32_t subchannel;
        uint32_t method_count;
        bool non_incrementing;
        bool increment_once;
        GPUVAddr resume_address;
    };
    std::vector<ParkedMethod> parked_methods;
    GPUVAddr split_method_end{}; ///< End of the last entry that ended inside a method

    bool dma_increment_once{};
    MemoryOperationSyncState memory_operation_sync_state{MemoryOperationSyncState::None};
    std::atomic<bool> memory_operation_sync_ready{};

    const bool ib_enable{true}; ///< IB mode enabled

    std::array<Engines::EngineInterface*, max_subchannels> subchannels{};
    std::array<Engines::EngineTypes, max_subchannels> subchannel_type{};
    Engines::EngineInterface* maxwell3d_engine{};
    /// Register writes for engines that run on the GPU thread, see SinkFor
    mutable std::array<std::vector<std::pair<uint32_t, uint32_t>>, max_subchannels> front_sinks;
    /// Puller methods that only write a register, sent with the next puller method that acts
    mutable std::vector<Engines::Puller::MethodCall> pending_puller;
    /// The current GP entry continues a compute parameter payload, see Step
    bool compute_payload_entry{};
    /// GPU-thread scratch buffer for compute parameter payloads re-read after queued work
    mutable Common::ScratchBuffer<uint32_t> reread_payload;
    mutable std::array<uint32_t, static_cast<uint32_t>(BufferMethods::NonPullerMethods)> front_puller_regs{};
    mutable bool unmet_acquire_seen{};
    /// A compute dispatch may still be queued for the GPU thread
    mutable bool queued_dispatch{};

    /// Dispatches launched by the decode thread without a wait, numbered from 1
    mutable uint64_t launched_dispatches{};
    /// The dispatch the method being posted launches, 0 for none
    mutable uint64_t posted_dispatch{};
    /// The last dispatch the GPU thread ran
    mutable std::atomic<uint64_t> completed_dispatches{};
    /// Entries read while dispatches first..last were queued, see DispatchRan. Atomic fields:
    /// the GPU thread reads them while the decode thread records more.
    struct UnwaitedEntry
    {
        std::atomic<uint64_t> address{};
        std::atomic<uint64_t> size{};
        std::atomic<uint64_t> first{};
        std::atomic<uint64_t> last{};
    };
    static constexpr size_t UnwaitedEntryCount = 2048;
    mutable std::array<UnwaitedEntry, UnwaitedEntryCount> unwaited_entries{};
    mutable std::atomic<uint64_t> unwaited_count{};
    /// GPU thread: the compute write epoch at the last dispatch that ran
    mutable uint64_t checked_epoch{};
    /// A dispatch wrote commands read before it ran: every dispatch is waited for
    mutable std::atomic<bool> strict_dispatch_wait{};
    /// Device pages fetched as pushbuffer entries, see FetchesNewPages
    static constexpr unsigned FetchedAddressBits = 34;
    static constexpr unsigned FetchedPageBits = 12;
    mutable std::vector<uint64_t> fetched_pages =
        std::vector<uint64_t>((uint64_t{1} << (FetchedAddressBits - FetchedPageBits)) / 64);
    /// GPU pages fetched before that no dispatch wrote, valid while the mapping and the
    /// dispatch written pages stay the same, see IsKnownPushbuffer
    struct KnownPage
    {
        uint64_t page{~uint64_t{0}};
        uint64_t mapping_generation{};
        uint64_t compute_write_epoch{};
    };
    static constexpr size_t KnownPageCount = 1024;
    mutable std::vector<KnownPage> known_pages = std::vector<KnownPage>(KnownPageCount);
    /// Inline to memory registers of KeplerCompute and KeplerMemory, as the engines will have them
    mutable std::array<std::array<uint32_t, 13>, 2> front_upload{};
    /// MaxwellDMA and Fermi2D registers, as the engines will have them when they run
    mutable std::array<uint32_t, 0x800> front_copy{};
    mutable std::array<uint32_t, 0x258> front_blit{};

    GPU& gpu;
    MemoryManager& memory_manager;
    mutable Engines::Puller puller;
    bool signals_fences_at_decode{};
    uint64_t lists_posted{};
    std::atomic<uint64_t> lists_done{};

    VideoCore::RasterizerInterface* rasterizer{};
};

} // namespace Tegra
