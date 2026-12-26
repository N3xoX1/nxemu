// SPDX-License-Identifier: GPL-2.0-or-later
// GPU capture file format (.nxgcap), shared by the recorder and the replayer.
// See docs/gpu-capture.md.

#pragma once

#include <cstdint>

namespace VideoCapture {

constexpr char FileMagic[8] = {'N', 'X', 'G', 'C', 'A', 'P', '0', '1'};
constexpr uint32_t FormatVersion = 1;

// The file is a FileHeader followed by chunks. Each chunk is a ChunkHeader and
// raw_size bytes of records, zstd compressed to compressed_size bytes. Records
// never span chunks.
// FileHeader::flags
constexpr uint32_t FlagHotStart = 1; // Started mid-game: state records come before frame 0

#pragma pack(push, 1)
struct FileHeader {
    char magic[8];
    uint32_t version;
    uint32_t header_size;
    uint64_t program_id;
    uint64_t physical_size; // Device memory backing size, in bytes
    uint32_t page_bits;     // SMMU page size used by MemDiff and physical runs
    uint32_t flags;
    char build[64];
};

struct ChunkHeader {
    uint32_t compressed_size;
    uint32_t raw_size;
};

struct RecordHeader {
    uint16_t type;
    uint16_t reserved;
    uint32_t size; // Payload bytes after this header
};
#pragma pack(pop)

// Record payloads are listed next to each type. All integers are little endian.
enum class Rec : uint16_t {
    // uint32_t result, uint64_t address_space_bits, uint64_t split_address, uint64_t big_page_bits, uint64_t page_bits
    AllocAs = 1,
    // uint32_t gmmu, uint64_t gpu_addr, uint64_t device_addr, uint64_t size, uint16_t kind, uint8_t big_pages
    MapBuffer,
    // uint32_t gmmu, uint64_t gpu_addr, uint64_t size, uint8_t big_pages
    MapSparse,
    // uint32_t gmmu, uint64_t gpu_addr, uint64_t size
    Unmap,
    // uint64_t result, uint64_t size
    Host1xMemoryAllocate,
    // uint32_t result, uint32_t size
    Host1xAllocatorAllocate,
    // uint32_t address, uint32_t size
    Host1xAllocatorFree,
    // uint64_t address, uint64_t virtual_address, uint64_t size
    Host1xGMMUMap,
    // uint64_t address, uint64_t size
    Host1xGMMUUnmap,
    // uint64_t address, uint64_t virtual_address, uint64_t size, uint64_t asid, uint8_t track,
    // uint32_t run_count, then run_count x {uint64_t first_page_offset, uint64_t physical_address, uint64_t pages}
    // (physical_address 0 = unmapped). Lets the replayer answer GetPointerSilent.
    Host1xMemoryMap,
    // uint64_t address, uint64_t size
    Host1xMemoryUnmap,
    // uint64_t region_start, uint64_t region_size
    Host1xFree,
    // uint64_t address, uint64_t virtual_address, uint64_t size, uint64_t asid
    Host1xTrackContinuity,
    // uint64_t asid
    RegisterProcess,
    // uint64_t asid
    UnregisterProcess,
    // int32_t bind_id
    AllocateChannel,
    // int32_t bind_id, uint64_t program_id
    ChannelInit,
    // int32_t bind_id, uint32_t gmmu
    ChannelSetMemoryManager,
    // uint32_t id
    SyncpointIncrement,
    // uint32_t layer_count, uint32_t fence_count, VideoFramebufferConfig[layer_count], VideoNvFence[fence_count]
    Composite,
    // uint32_t width, uint32_t height
    FramebufferLayout,
    // int32_t bind_id, uint32_t entry_count, uint32_t prefetch_count, uint64_t[entry_count], uint32_t[prefetch_count]
    Submit,
    // Runs of changed guest memory: repeated {uint64_t physical_address, uint32_t size, uint8_t[size]}
    MemDiff,
    // uint64_t frame_index, uint64_t host_time_ns. Written after each Composite.
    Frame,
    // uint64_t record_count. Last record of a complete capture.
    End,
    // Hot start only, written once before the first MemDiff (the full memory snapshot):
    // uint32_t count, uint32_t guest[count], uint32_t host[count], optional uint32_t completed[count]
    SyncpointState,
    // int32_t bind_id, then the engine state of the channel (StateAccess::SaveChannel)
    ChannelState,
    // No payload. A layer was removed while the last Composite still waited for its fences:
    // that frame is never composed.
    CancelComposite,
};

} // namespace VideoCapture
