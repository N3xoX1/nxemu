// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Coherency observer, step 1 of docs/gpu-ir-coherence-contract.md.
//
// Built only with NXEMU_COHERENCE_OBSERVER. It keeps its own model of which guest bytes hold GPU
// data that guest memory does not have yet, keyed by physical page, and compares it with what the
// buffer cache answers when the CPU writes. It also counts aliases and partial writes. It never
// changes a decision of the caches. Without the define, the hooks compile to nothing.

#ifdef NXEMU_COHERENCE_OBSERVER

#include <cstdint>
#include <vector>

#include "yuzu_video_core/coherence/contract.h"

namespace VideoCommon::Coherence {

class Observer {
public:
    static constexpr std::uint64_t PAGE_BITS = 12;
    static constexpr std::uint64_t PAGE_SIZE = std::uint64_t{1} << PAGE_BITS;

    enum class Event : std::uint8_t {
        BufferGpuWrite, ///< a buffer range written by the GPU (render, storage, copy)
        ImageGpuWrite,  ///< an image marked modified by the GPU
        GuestDownload,  ///< GPU data written back to guest memory
        EngineWrite,    ///< a GPU engine wrote guest memory directly (DMA)
        Unmap,          ///< the device view of the range is going away
        DiscardedGpuWrite, ///< a GPU write the cache was told to forget
    };

    static Observer& Instance();

    /// Calls Record for each physical page piece of a device range
    template <typename DeviceMemory>
    void OnRange(DeviceMemory& memory, Event event, std::uint64_t device_addr, std::uint64_t size) {
        if (size == 0) {
            return;
        }
        std::vector<Piece>& pieces = Scratch();
        if (event == Event::ImageGpuWrite) {
            // Images are only checked for aliases: their first and last pages are enough, a walk
            // over every page of every render target write slows games down to a crawl
            AddPiece(memory, pieces, device_addr, 1);
            AddPiece(memory, pieces, device_addr + size - 1, 1);
        } else {
            ForEachPiece(memory, device_addr, size, [&](std::uint64_t page, std::uint32_t begin,
                                                        std::uint32_t end) {
                pieces.push_back({page, begin, end});
            });
        }
        RecordRange(event, device_addr, size, pieces);
    }

    /// The CPU writes a range. `cache_has_gpu_data` is the buffer cache answer with its fast path
    /// gates; `cache_keeps_gpu_data` is true when the cache keeps its GPU data over the write.
    template <typename DeviceMemory>
    void OnCpuWrite(DeviceMemory& memory, std::uint64_t device_addr, std::uint64_t size,
                    bool cache_asked, bool cache_has_gpu_data, bool cache_keeps_gpu_data) {
        if (size == 0) {
            return;
        }
        std::vector<Piece>& pieces = Scratch();
        ForEachPiece(memory, device_addr, size, [&](std::uint64_t page, std::uint32_t begin,
                                                    std::uint32_t end) {
            pieces.push_back({page, begin, end});
        });
        CheckCpuWrite(device_addr, size, pieces, cache_asked, cache_has_gpu_data,
                      cache_keeps_gpu_data);
    }

    void OnAliasMapped(std::uint64_t physical_page);
    void OnAliasReleased(std::uint64_t physical_page);
    void OnMap();
    void OnFrame();

private:
    struct Piece {
        std::uint64_t page;
        std::uint32_t begin;
        std::uint32_t end;
    };

    Observer() = default;

    static std::vector<Piece>& Scratch() {
        thread_local std::vector<Piece> pieces;
        pieces.clear();
        return pieces;
    }

    template <typename DeviceMemory>
    static void AddPiece(DeviceMemory& memory, std::vector<Piece>& pieces, std::uint64_t addr,
                         std::uint64_t size) {
        ForEachPiece(memory, addr, size, [&](std::uint64_t page, std::uint32_t begin,
                                             std::uint32_t end) {
            pieces.push_back({page, begin, end});
        });
    }

    template <typename DeviceMemory, typename Func>
    static void ForEachPiece(DeviceMemory& memory, std::uint64_t device_addr, std::uint64_t size,
                             Func&& func) {
        std::uint64_t cursor = device_addr;
        const std::uint64_t end = device_addr + size;
        while (cursor < end) {
            const std::uint64_t page_end = (cursor | (PAGE_SIZE - 1)) + 1;
            const std::uint64_t piece_end = page_end < end ? page_end : end;
            const std::uint64_t physical = memory.GetPhysicalRawAddressFromDAddr(cursor);
            if (physical != 0) {
                func(physical >> PAGE_BITS, static_cast<std::uint32_t>(cursor & (PAGE_SIZE - 1)),
                     static_cast<std::uint32_t>(((piece_end - 1) & (PAGE_SIZE - 1)) + 1));
            }
            cursor = piece_end;
        }
    }

    void RecordRange(Event event, std::uint64_t device_addr, std::uint64_t size,
                     const std::vector<Piece>& pieces);
    void CheckCpuWrite(std::uint64_t device_addr, std::uint64_t size,
                       const std::vector<Piece>& pieces, bool cache_asked,
                       bool cache_has_gpu_data, bool cache_keeps_gpu_data);
};

} // namespace VideoCommon::Coherence

#define NX_COHERENCE(call) (::VideoCommon::Coherence::Observer::Instance().call)
#define NX_COHERENCE_CODE(...) __VA_ARGS__

#else

#define NX_COHERENCE(call) ((void)0)
#define NX_COHERENCE_CODE(...)

#endif
