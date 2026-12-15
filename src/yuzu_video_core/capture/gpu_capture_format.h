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
    // u32 result, u64 address_space_bits, u64 split_address, u64 big_page_bits, u64 page_bits
    AllocAs = 1,
    // u32 gmmu, u64 gpu_addr, u64 device_addr, u64 size, u16 kind, u8 big_pages
    MapBuffer,
    // u32 gmmu, u64 gpu_addr, u64 size, u8 big_pages
    MapSparse,
    // u32 gmmu, u64 gpu_addr, u64 size
    Unmap,
    // u64 result, u64 size
    Host1xMemoryAllocate,
    // u32 result, u32 size
    Host1xAllocatorAllocate,
    // u32 address, u32 size
    Host1xAllocatorFree,
    // u64 address, u64 virtual_address, u64 size
    Host1xGMMUMap,
    // u64 address, u64 size
    Host1xGMMUUnmap,
    // u64 address, u64 virtual_address, u64 size, u64 asid, u8 track,
    // u32 run_count, then run_count x {u64 first_page_offset, u64 physical_address, u64 pages}
    // (physical_address 0 = unmapped). Lets the replayer answer GetPointerSilent.
    Host1xMemoryMap,
    // u64 address, u64 size
    Host1xMemoryUnmap,
    // u64 region_start, u64 region_size
    Host1xFree,
    // u64 address, u64 virtual_address, u64 size, u64 asid
    Host1xTrackContinuity,
    // u64 asid
    RegisterProcess,
    // u64 asid
    UnregisterProcess,
    // s32 bind_id
    AllocateChannel,
    // s32 bind_id, u64 program_id
    ChannelInit,
    // s32 bind_id, u32 gmmu
    ChannelSetMemoryManager,
    // u32 id
    SyncpointIncrement,
    // u32 layer_count, u32 fence_count, VideoFramebufferConfig[layer_count], VideoNvFence[fence_count]
    Composite,
    // u32 width, u32 height
    FramebufferLayout,
    // s32 bind_id, u32 entry_count, u32 prefetch_count, u64[entry_count], u32[prefetch_count]
    Submit,
    // Runs of changed guest memory: repeated {u64 physical_address, u32 size, u8[size]}
    MemDiff,
    // u64 frame_index, u64 host_time_ns. Written after each Composite.
    Frame,
    // u64 record_count. Last record of a complete capture.
    End,
    // Hot start only, written once before the first MemDiff (the full memory snapshot):
    // u32 count, u32 guest[count], u32 host[count], optional u32 completed[count]
    SyncpointState,
    // s32 bind_id, then the engine state of the channel (StateAccess::SaveChannel)
    ChannelState,
    // No payload. A layer was removed while the last Composite still waited for its fences:
    // that frame is never composed.
    CancelComposite,
};

} // namespace VideoCapture
