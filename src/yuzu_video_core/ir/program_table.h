// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Names of shader programs in the GPU IR. A block holds a handle, not where the code is: only
// the frontend knows that, and the shader cache asks this table when it loads the code. A
// hardware frontend names a program by its place in the code region, an API frontend can name
// its program objects.

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon::IR {

/// Where the code of a program is in guest memory
struct ProgramSource {
    GpuAddress code_base; ///< start of the code region, the base of branches and constants
    GpuAddress address;   ///< first byte of the program

    bool operator==(const ProgramSource&) const = default;
};

inline std::size_t ProgramHash(const ProgramSource& source) noexcept {
    return static_cast<std::size_t>((source.address ^ (source.code_base << 20)) *
                                    0x9E3779B97F4A7C15ULL >> 16);
}

/// One per channel, shared by the decode and GPU sides of its frontend: the same source always
/// has the same handle. Entries never change or go away.
class ProgramTable {
public:
    ProgramTable() = default;
    ProgramTable(const ProgramTable&) = delete;
    ProgramTable& operator=(const ProgramTable&) = delete;

    ~ProgramTable() {
        for (std::atomic<ProgramSource*>& chunk : chunks) {
            delete[] chunk.load(std::memory_order_relaxed);
        }
    }

    /// Any thread
    ProgramHandle Handle(const ProgramSource& source) {
        std::scoped_lock lock{mutex};
        const std::pair<Map::iterator, bool> entry = handles.try_emplace(source, count + 1);
        if (entry.second) {
            const Place place = PlaceOf(count + 1);
            ProgramSource* chunk = chunks[place.chunk].load(std::memory_order_relaxed);
            if (chunk == nullptr) {
                chunk = new ProgramSource[ChunkSize(place.chunk)];
                chunks[place.chunk].store(chunk, std::memory_order_release);
            }
            chunk[place.index] = source;
            ++count;
        }
        return entry.first->second;
    }

    /// Any thread the handle was handed to. The handle must come from this table.
    ProgramSource Source(ProgramHandle handle) const {
        const Place place = PlaceOf(handle);
        return chunks[place.chunk].load(std::memory_order_acquire)[place.index];
    }

private:
    struct Hash {
        std::size_t operator()(const ProgramSource& source) const noexcept {
            return ProgramHash(source);
        }
    };
    using Map = std::unordered_map<ProgramSource, ProgramHandle, Hash>;

    struct Place {
        std::size_t chunk;
        std::size_t index;
    };

    // Each chunk is twice the size of the one before, so readers never see a table move
    static constexpr std::size_t FirstChunkBits = 8;
    static constexpr std::size_t ChunkSize(std::size_t chunk) {
        return std::size_t{1} << (FirstChunkBits + chunk);
    }
    static Place PlaceOf(ProgramHandle handle) {
        const std::uint64_t number = std::uint64_t{handle} - 1 + ChunkSize(0);
        const std::size_t chunk = static_cast<std::size_t>(std::bit_width(number)) - 1 -
                                  FirstChunkBits;
        return {chunk, static_cast<std::size_t>(number - ChunkSize(chunk))};
    }

    std::array<std::atomic<ProgramSource*>, 33 - FirstChunkBits> chunks{};
    std::mutex mutex;
    Map handles;
    ProgramHandle count = 0;
};

} // namespace VideoCommon::IR
