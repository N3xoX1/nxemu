// SPDX-License-Identifier: GPL-2.0-or-later
// Bindings of a draw (yuzu_video_core/bindings/draw_bindings.h): unit tests of LocalSignal,
// Signal, UniformSignals, WatchedSlotTable, WatchedVersions, CompareWatched (including per-buffer
// content filtering and prepare_views), GeometryStamp, and an invalidation fuzzer.
//
// The fuzzer models what the caches do with the signals: writers raise them where they change
// memory, mappings or resources (guest CPU writes, GPU writes, constant buffer uploads through
// aliases, GPU unmaps, buffer deletions, descriptor table writes, channel resets), and a pipeline
// keeps a published set, replacing only the parts CompareWatched names, as GraphicsPipeline does.
// An oracle resolves every draw from scratch: a part kept while the oracle resolves it differently
// is a stale binding.

#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/bindings/draw_bindings.h"

namespace {

using namespace VideoCommon::Bindings;

unsigned failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAILED: %s\n", what);
    }
}

void TestSignals() {
    LocalSignal local;
    const uint64_t local_first = local.Value();
    Check(local_first != 0, "a local signal never reads zero");
    local.Raise();
    Check(local.Value() == local_first + 1, "a raise moves the local signal");

    Signal signal;
    const uint64_t first = signal.Value();
    Check(first != 0, "a signal never reads zero, the value of untracked state");
    signal.Raise();
    Check(signal.Value() == first + 1, "a raise moves the signal");

    // Guest synchronizations raise signals without the cache mutex the other writers hold
    constexpr uint64_t RAISES = 2000000;
    const uint64_t before = signal.Value();
    std::atomic<int> ready{0};
    const auto raise_all = [&signal, &ready] {
        ready.fetch_add(1);
        while (ready.load() < 2) {
        }
        for (uint64_t i = 0; i < RAISES; ++i) {
            signal.Raise();
        }
    };
    std::thread other{raise_all};
    raise_all();
    other.join();
    Check(signal.Value() == before + 2 * RAISES, "concurrent raises are never lost");
}

void TestUniformSignals() {
    UniformSignals signals;
    signals.Rebind(1, 3, true);
    signals.Rebind(2, 4, true);
    signals.Rebind(2, 5, false);
    Check(signals.Bound(1) == (1U << 3) && signals.Bound(2) == (1U << 4), "bound masks");
    Check(signals.Binding()[2][5] == 1, "disabling a slot raises its binding");

    const uint64_t seq0 = signals.WriteSeq();
    signals.PushWrite(0x1000, 0x10);
    signals.PushWrite(0x1010, 0x10);
    Check(signals.WriteSeq() == seq0 + 1, "contiguous writes before ObserveWrites coalesce");
    const std::pair<DAddr, DAddr> merged = signals.WriteEntry(seq0);
    Check(merged.first == 0x1000 && merged.second == 0x1020, "coalesced write bounds");

    signals.ObserveWrites();
    signals.PushWrite(0x1020, 0x10);
    Check(signals.WriteSeq() == seq0 + 2, "writes after ObserveWrites do not coalesce into observed");

    signals.PushUntrackedWrite();
    signals.PushUntrackedWrite();
    Check(signals.WriteSeq() == seq0 + 3, "adjacent untracked writes coalesce");
    const std::pair<DAddr, DAddr> untracked = signals.WriteEntry(seq0 + 2);
    Check(untracked.first == 0 && untracked.second == ~DAddr{0}, "untracked write spans all memory");

    const UniformSignals::Versions binding = signals.Binding();
    signals.RebindAll();
    Check(signals.Binding()[0][0] == binding[0][0] + 1 &&
              signals.Binding()[4][17] == binding[4][17] + 1,
          "RebindAll raises every slot");
    signals.RebindAll(std::array<uint32_t, NUM_STAGES>{1, 0, 0, 0, 2});
    Check(signals.Bound(0) == 1 && signals.Bound(1) == 0 && signals.Bound(4) == 2,
          "a restored state sets the bound masks");
}

Stamp BaseStamp() {
    return Stamp{
        .channel = &failures,
        .undeclared = 1,
        .mapping = 1,
        .buffer_binding = 1,
        .buffer_content = 1,
        .view_binding = 1,
        .view_content = 1,
        .tick = 1,
        .linked_samplers = false,
    };
}

void TestSingleUniformUpdate() {
    UniformSignals signals;
    Reads reads{};
    reads.handles[0] = 1U;
    reads.uniforms[0] = 1U << 3;
    reads.uniforms[4] = (1U << 1) | (1U << 7);
    WatchedSlotTable table;
    table.Build(reads);
    table.SetUniformEntryOffsets({0, 0, 0, 0, 6});
    WatchedVersions seen;
    const Stamp stamp = BaseStamp();
    seen.Take(table, signals, stamp.mapping, [](size_t, uint32_t) {
        return std::pair<DAddr, DAddr>{0, 0};
    });
    signals.Rebind(4, 7, true);
    const Changes one = CompareWatched(stamp, seen, stamp, signals, table);
    Check(one.updated_uniform_slots_mask == 8 &&
              table.slots[std::countr_zero(one.updated_uniform_slots_mask)].entry_index == 7,
          "a single uniform selects its payload entry across stages and handle-only slots");
    signals.Rebind(0, 3, true);
    const Changes two = CompareWatched(stamp, seen, stamp, signals, table);
    Check(!std::has_single_bit(two.updated_uniform_slots_mask),
          "two rebound uniforms require more than a single descriptor push");
}

void TestExpireWrittenUniforms() {
    struct Cache {
        bool UniformContentChangedSince(size_t, uint32_t slot, uint64_t version) const noexcept {
            return written[slot] > version;
        }
        bool IsUniformEphemeral(size_t, uint32_t slot) const noexcept {
            return copied[slot];
        }
        std::array<uint64_t, 4> written{};
        std::array<bool, 4> copied{};
    };
    Reads reads{};
    reads.uniforms[0] = 0b0111;
    reads.handles[0] = 0b1000;
    WatchedSlotTable table;
    table.Build(reads);
    WatchedVersions versions;
    versions.slots.resize(4);
    const auto expire = [&](const Cache& cache, uint64_t rebound) {
        for (size_t i = 0; i < 4; ++i) {
            versions.slots[i].write_version = 10;
        }
        return ExpireWrittenEphemeralUniforms(versions, table, cache, 5, rebound);
    };

    Cache cache;
    cache.written = {5, 5, 5, 9};
    cache.copied = {true, true, true, true};
    Check(!expire(cache, ~uint64_t{0}), "no uniform was written since, and handles do not count");

    cache.written = {9, 9, 5, 5};
    cache.copied = {true, false, true, true};
    Check(expire(cache, ~uint64_t{0}), "a written copy is found");
    Check(versions.slots[0].write_version == 9, "and bound again by the next draw");
    Check(versions.slots[1].write_version == 10, "a uniform bound from its buffer sees the write");
    Check(versions.slots[2].write_version == 10, "a copy that nothing wrote stays");

    Check(expire(cache, 0b01), "a bind of an earlier draw is not known");
    Check(versions.slots[1].write_version == 9, "so it counts as a copy");
}

void TestCompareWatched() {
    UniformSignals signals;
    signals.Rebind(0, 0, true);
    signals.Rebind(0, 1, true);
    signals.Rebind(4, 2, true);

    Reads reads;
    reads.uniforms[0] = 0b01;
    reads.handles[4] = 0b100;
    WatchedSlotTable table;
    table.Build(reads);
    table.SetUniformEntryOffsets(std::array<uint32_t, NUM_STAGES>{10, 0, 0, 0, 20});
    Check(table.slots.size() == 2, "watched slot table holds only read slots");
    Check(table.slots[0].stage == 0 && table.slots[0].slot == 0 && table.slots[0].entry_index == 10,
          "uniform slot entry offset");
    Check(table.slots[1].stage == 4 && table.slots[1].slot == 2 &&
              table.slots[1].flags == WatchedSlot::FLAG_HANDLES,
          "handle-only slot flags");

    DAddr uniform_base = 0x2000;
    const auto range_of = [&](size_t stage, uint32_t slot) noexcept -> std::pair<DAddr, DAddr> {
        if (stage == 0 && slot == 0) {
            return {uniform_base, uniform_base + 0x100};
        }
        return {0x4000, 0x4100};
    };
    std::array<uint32_t, 3> buf_versions{0, 10, 20};
    const auto buf_info_of = [&](size_t stage, uint32_t, DAddr, DAddr) noexcept -> std::pair<uint32_t, uint32_t> {
        const uint32_t id = stage == 0 ? 1U : 2U;
        return {id, buf_versions[id]};
    };

    const Stamp stamp = BaseStamp();
    WatchedVersions seen;
    seen.Take(table, signals, stamp.mapping, range_of, buf_info_of);
    // Ranges [begin, end) holding a CPU-modified page: writes there go unreported
    std::vector<std::pair<DAddr, DAddr>> unreported;
    const auto has_unreported = [&](DAddr begin, DAddr end) noexcept {
        for (const std::pair<DAddr, DAddr>& range : unreported) {
            if (begin < range.second && range.first < end) {
                return true;
            }
        }
        return false;
    };
    const auto compare_with_bufs = [&](const Stamp& now, uint64_t streamed_mask = ~uint64_t{0}) {
        return CompareWatched(stamp, seen, now, signals, table, streamed_mask,
                              [&](uint32_t id, DAddr, DAddr) noexcept { return buf_versions[id]; },
                              has_unreported);
    };

    Check(compare_with_bufs(stamp).None(), "nothing changed");

    Stamp now = stamp;
    now.channel = &seen;
    Check(compare_with_bufs(now).replace_all, "another channel replaces all");
    now = stamp;
    ++now.undeclared;
    Check(compare_with_bufs(now).replace_all, "an undeclared effect replaces all");
    now = stamp;
    ++now.mapping;
    Check(compare_with_bufs(now).replace_all, "a mapping change replaces all");
    now = stamp;
    now.linked_samplers = true;
    Check(compare_with_bufs(now).replace_all, "another sampler mode replaces all");

    now = stamp;
    ++now.buffer_binding;
    Changes changes = compare_with_bufs(now);
    Check(!changes.replace_all && changes.uniforms[0] == 0b01 && changes.textures &&
              !changes.view_binding,
          "a deleted buffer marks watched slots dirty");

    now = stamp;
    ++now.tick;
    changes = compare_with_bufs(now, ~uint64_t{0});
    Check(changes.uniforms[0] == 0b01 && !changes.textures &&
              changes.updated_uniform_slots_mask == 1ULL,
          "a new tick refreshes streamed uniforms without touching handles");
    changes = compare_with_bufs(now, 0ULL);
    Check(changes.None(), "a new tick with zero streamed mask changes nothing");

    // Per-buffer content filtering: unrelated buffer write leaves all slots clean
    now = stamp;
    ++now.buffer_content;
    changes = compare_with_bufs(now);
    Check(changes.None(), "unrelated buffer_content raise is filtered out per buffer");
    ++buf_versions[1];
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0b01 && !changes.textures && changes.dirty_slots_mask == 1ULL,
          "write to uniform slot's buffer dirties only that slot");
    buf_versions[1] = 10;
    ++buf_versions[2];
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0 && changes.textures && !changes.view_binding &&
              changes.dirty_slots_mask == 2ULL,
          "write to handle slot's buffer triggers texture refresh only");
    buf_versions[2] = 20;

    // A guest synchronization checks only the slots whose writes may have gone unreported
    now = stamp;
    ++now.guest_sync;
    Check(compare_with_bufs(now).None(), "a synchronization with every page reported changes nothing");
    unreported.push_back({0x9000, 0xA000});
    Check(compare_with_bufs(now).None(), "an unreported write elsewhere changes nothing");
    unreported.push_back({0x2080, 0x2081});
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0b01 && !changes.textures && changes.dirty_slots_mask == 1ULL,
          "an unreported write to a uniform slot uploads it again after a synchronization");
    unreported.back() = {0x40FF, 0x4100};
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0 && changes.textures && changes.dirty_slots_mask == 2ULL,
          "an unreported write to a handle slot reads the handles again after a synchronization");
    Check(compare_with_bufs(stamp).None(), "unreported writes wait for a synchronization");
    unreported.clear();
    // Another use uploaded the unreported bytes before the synchronization: the page is tracked
    // again, only the version of its buffer shows the write
    ++buf_versions[1];
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0b01 && changes.dirty_slots_mask == 1ULL,
          "an upload of unreported bytes is seen after a synchronization");
    buf_versions[1] = 10;

    now = stamp;
    ++now.view_binding;
    changes = compare_with_bufs(now);
    Check(changes.uniforms[0] == 0 && changes.textures && changes.view_binding &&
              !changes.prepare_views,
          "a view binding change resolves the textures again, keeps the uniforms");
    now = stamp;
    now.view_binding = 0;
    changes = CompareWatched(now, seen, now, signals, table);
    Check(changes.textures && changes.view_binding,
          "untracked tables resolve the textures each draw");

    now = stamp;
    ++now.view_content;
    changes = compare_with_bufs(now);
    Check(changes.prepare_views && !changes.textures && !changes.view_binding &&
              changes.uniforms[0] == 0,
          "a view content change asks only to prepare views, not re-read handles");

    // Rebinding an unwatched slot changes nothing
    signals.Rebind(0, 1, true);
    Check(compare_with_bufs(stamp).None(), "an unwatched slot rebind changes nothing");

    // Rebinding a watched uniform slot sets rebound_slots_mask and updated_uniform_slots_mask
    signals.Rebind(0, 0, true);
    changes = compare_with_bufs(stamp);
    Check(changes.uniforms[0] == 0b01 && !changes.textures &&
              changes.rebound_slots_mask == 1ULL && changes.updated_uniform_slots_mask == 1ULL,
          "a rebound uniform slot alone");
    seen.Take(table, signals, stamp.mapping, range_of, buf_info_of);

    // CBData write outside watched ranges changes nothing
    signals.PushWrite(0x9000, 0x20);
    Check(compare_with_bufs(stamp).None(), "disjoint CBData write changes nothing");

    // CBData write overlapping only the handle slot sets textures only
    signals.PushWrite(0x4020, 0x10);
    changes = compare_with_bufs(stamp);
    Check(changes.uniforms[0] == 0 && changes.textures && !changes.view_binding,
          "CBData write to handle slot reads handles again without rebinding uniforms");
    seen.Take(table, signals, stamp.mapping, range_of, buf_info_of);

    // A GPU remap without a slot rebind must refresh cached device ranges on Take()
    uniform_base = 0x6000;
    Stamp remapped = stamp;
    ++remapped.mapping;
    seen.Take(table, signals, remapped.mapping, range_of, buf_info_of);
    signals.PushWrite(0x6020, 0x10);
    changes = CompareWatched(remapped, seen, remapped, signals, table, ~uint64_t{0},
                             [&](uint32_t id, DAddr, DAddr) noexcept { return buf_versions[id]; }, has_unreported);
    Check(changes.uniforms[0] == 0b01 && !changes.textures,
          "mapping change refreshes watched slot device ranges for subsequent CBData writes");
    seen.Take(table, signals, remapped.mapping, range_of, buf_info_of);

    // Overflowing the write history conservatively marks all watched slots dirty
    for (uint64_t i = 0; i <= UniformSignals::WRITE_HISTORY; ++i) {
        signals.PushWrite(0x90000 + i * 0x100, 0x10);
    }
    changes = CompareWatched(remapped, seen, remapped, signals, table, ~uint64_t{0},
                             [&](uint32_t id, DAddr, DAddr) noexcept { return buf_versions[id]; }, has_unreported);
    Check(changes.uniforms[0] == 0b01 && changes.textures,
          "overflowed write history marks every watched slot dirty");
}

// A slot read only for its texture handles has no resolved buffer. Its watched version sums those
// of the buffers holding its range (the buffer cache's WatchedUniformBuffer), so a DMA copy or a
// GPU write there, or a buffer created over it, reads as a change.
void TestUnresolvedHandleSlot() {
    constexpr uint32_t INVALID = ~uint32_t{0};
    UniformSignals signals;
    signals.Rebind(4, 2, true);
    Reads reads;
    reads.handles[4] = 0b100;
    WatchedSlotTable table;
    table.Build(reads);
    table.SetUniformEntryOffsets({});

    struct FakeBuffer {
        DAddr begin;
        DAddr end;
        uint32_t version;
    };
    std::vector<FakeBuffer> buffers;
    const auto range_sum = [&](DAddr begin, DAddr end) {
        uint32_t sum = 0;
        for (const FakeBuffer& buffer : buffers) {
            if (begin < buffer.end && buffer.begin < end) {
                sum += buffer.version;
            }
        }
        return sum;
    };
    const auto range_of = [](size_t, uint32_t) noexcept {
        return std::pair<DAddr, DAddr>{0x4000, 0x4100};
    };
    const auto info_of = [&](size_t, uint32_t, DAddr begin, DAddr end) noexcept {
        const bool covered = !buffers.empty() && buffers.front().begin <= begin &&
                             buffers.front().end >= end;
        return std::pair<uint32_t, uint32_t>{covered ? 1U : INVALID, range_sum(begin, end)};
    };
    const auto version_of = [&](uint32_t id, DAddr begin, DAddr end) noexcept {
        return id == INVALID || id == 1 ? range_sum(begin, end) : ~uint32_t{0};
    };
    const auto no_unreported = [](DAddr, DAddr) noexcept { return false; };

    const Stamp stamp = BaseStamp();
    WatchedVersions seen;
    seen.Take(table, signals, stamp.mapping, range_of, info_of);
    Stamp now = stamp;
    ++now.buffer_content;
    const auto compare = [&] {
        return CompareWatched(stamp, seen, now, signals, table, 0, version_of, no_unreported);
    };
    Check(compare().None(), "GPU writes and uploads elsewhere leave handles without a buffer");
    ++now.engine_write;
    Check(compare().textures, "inline writes invalidate handles without a host buffer");
    buffers.push_back({0x4000, 0x4080, 1});
    seen.Take(table, signals, stamp.mapping, range_of, info_of);
    Check(compare().textures, "a partial buffer misses inline writes in the uncovered tail");
    buffers.front().end = 0x8000;
    Check(compare().textures, "a buffer created over the handles reads as a change");
    seen.Take(table, signals, stamp.mapping, range_of, info_of);
    Check(compare().None(), "the new buffer is watched");
    buffers.push_back({0x9000, 0xA000, 1});
    ++buffers.back().version;
    Check(compare().None(), "a write to a disjoint buffer changes nothing");
    ++buffers.front().version;
    Check(compare().textures, "a copy into the handles' buffer re-reads them");
}

void TestGeometryStamp() {
    const GeometryStamp a{.channel = &failures,
                          .buffer_binding = 1,
                          .buffer_content = 2,
                          .frame = 3,
                          .tick = 4};
    GeometryStamp b = a;
    Check(a == b, "same geometry stamp");
    ++b.tick;
    Check(!(a == b), "a new submission synchronizes the index buffer again");
    b = a;
    ++b.frame;
    Check(!(a == b), "a new frame marks the index buffer used again");
}

// ---------------------------------------------------------------------------------------------
// Invalidation fuzzer

constexpr uint32_t PAGE_SIZE = 64;
constexpr uint32_t NUM_DEVICE_PAGES = 32;
constexpr uint32_t NUM_GPU_PAGES = 48;
constexpr uint32_t UNMAPPED = ~0U;
constexpr uint32_t SLOT_SIZE = 16;
constexpr uint32_t NUM_FUZZ_STAGES = 2;
constexpr uint32_t NUM_FUZZ_SLOTS = 4;
constexpr uint32_t NUM_TABLE_ENTRIES = 8;
constexpr uint32_t NUM_IMAGES = 6;
constexpr uint32_t NUM_CHANNELS = 2;

using Bytes = std::array<uint8_t, SLOT_SIZE>;

struct UniformPart {
    bool enabled{};
    DAddr address{};
    uint32_t buffer{};
    uint64_t tick{};
    Bytes bytes{};

    bool operator==(const UniformPart&) const = default;
};

struct TexturePart {
    uint32_t handle{};
    uint32_t image{};
    uint64_t prepared{};

    bool operator==(const TexturePart&) const = default;
};

struct Channel {
    UniformSignals uniform_signals;
    LocalSignal undeclared;
    std::array<std::array<uint32_t, NUM_FUZZ_SLOTS>, NUM_FUZZ_STAGES> slot_gpu{};
    DAddr index_address{};
};

struct World {
    std::array<uint8_t, NUM_DEVICE_PAGES * PAGE_SIZE> guest{};
    std::array<uint32_t, NUM_GPU_PAGES> gpu_to_device{};
    Signal mapping;
    // Buffer cache
    LocalSignal buffer_binding;
    LocalSignal cpu_dirty_signal;
    Signal buffer_content;
    bool had_const_buffer_write = false;
    std::array<uint32_t, NUM_DEVICE_PAGES> page_buffer{};
    uint32_t next_buffer = 1;
    std::vector<bool> live_buffers{false};
    std::vector<uint32_t> buffer_write_versions{0};
    // Memory tracker: a write to a page already CPU-modified raises nothing. Such writes are
    // only promised to be seen after the next guest synchronization.
    std::array<bool, NUM_DEVICE_PAGES> cpu_modified{};
    std::array<bool, NUM_DEVICE_PAGES> unreported_pending{};
    Signal guest_sync;
    uint64_t tick = 1;
    uint64_t frame = 1;
    // Texture cache
    Signal view_binding;
    Signal view_content;
    bool tables_tracked = true;
    uint32_t table_page = 30;
    std::array<uint64_t, NUM_IMAGES> image_content{};
    std::array<uint32_t, NUM_IMAGES> image_page{};
    std::array<Channel, NUM_CHANNELS> channels;
    uint32_t channel = 0;
    // Index buffer gate of the buffer cache
    GeometryStamp index_sync_stamp;
    DAddr index_sync_address{};
    uint32_t index_sync_buffer{};
    // One buffer covers the index range in the cache: here, the buffers of both of its pages
    std::array<uint32_t, 2> index_sync_versions{};
    uint64_t index_sync_dirty{};
    Bytes index_bytes{};

    Channel& Current() {
        return channels[channel];
    }

    std::optional<DAddr> Translate(uint32_t gpu_addr) const {
        const uint32_t page = gpu_addr / PAGE_SIZE;
        if (page >= NUM_GPU_PAGES || gpu_to_device[page] == UNMAPPED) {
            return std::nullopt;
        }
        return DAddr{gpu_to_device[page]} * PAGE_SIZE + gpu_addr % PAGE_SIZE;
    }

    uint32_t BufferOf(DAddr address) {
        const uint32_t page = static_cast<uint32_t>(address / PAGE_SIZE);
        if (page_buffer[page] == 0) {
            page_buffer[page] = next_buffer++;
            live_buffers.push_back(true);
            buffer_write_versions.push_back(1);
        }
        return page_buffer[page];
    }

    void MarkPageBufferDirty(DAddr address) {
        cpu_dirty_signal.Raise();
        const uint32_t page = static_cast<uint32_t>(address / PAGE_SIZE);
        if (const uint32_t id = page_buffer[page]; id != 0) {
            ++buffer_write_versions[id];
        }
    }

    // Writers, each raising what the caches raise

    void CpuWrite(DAddr address, uint8_t value) {
        guest[address] = value;
        const uint32_t page = static_cast<uint32_t>(address / PAGE_SIZE);
        if (cpu_modified[page]) {
            unreported_pending[page] = true;
        } else {
            cpu_modified[page] = true;
            MarkPageBufferDirty(address);
            buffer_content.Raise();
        }
        TextureWrite(address);
    }

    void GuestSynchronization() {
        guest_sync.Raise();
        unreported_pending.fill(false);
    }

    /// SynchronizeBuffer: the CPU-modified bytes are uploaded and the page is tracked again
    void UploadPage(uint32_t page) {
        if (!cpu_modified[page]) {
            return;
        }
        cpu_modified[page] = false;
        if (const uint32_t id = page_buffer[page]; id != 0) {
            ++buffer_write_versions[id];
        }
    }

    /// DMACopy: the destination is synchronized, then written in the buffer and in guest memory
    void DmaWrite(DAddr address, uint8_t value) {
        UploadPage(static_cast<uint32_t>(address / PAGE_SIZE));
        guest[address] = value;
        const uint32_t page = static_cast<uint32_t>(address / PAGE_SIZE);
        if (const uint32_t id = page_buffer[page]; id != 0) {
            ++buffer_write_versions[id];
        }
        buffer_content.Raise();
        TextureWrite(address);
    }

    bool HasUnreportedWrites(DAddr begin, DAddr end) const {
        for (DAddr page = begin / PAGE_SIZE; page * PAGE_SIZE < end; ++page) {
            if (cpu_modified[page]) {
                return true;
            }
        }
        return false;
    }

    void GpuWrite(DAddr address, uint8_t value) {
        guest[address] = value;
        MarkPageBufferDirty(address);
        buffer_content.Raise();
        TextureWrite(address);
    }

    void ConstBufferUpload(uint32_t gpu_addr, uint8_t value) {
        const std::optional<DAddr> address = Translate(gpu_addr);
        if (!address) {
            Current().uniform_signals.PushUntrackedWrite();
            return;
        }
        guest[*address] = value;
        // ConstBufferWriteMemory marks the buffer dirty (bumping write_version) without raising
        // buffer_content: UniformSignals::write_history covers constant buffers on this channel,
        // and BindToChannel raises buffer_content on channel switch.
        MarkPageBufferDirty(*address);
        had_const_buffer_write = true;
        Current().uniform_signals.PushWrite(*address, 1);
        TextureWrite(*address);
    }

    void SwitchChannel(uint32_t next_channel) {
        if (had_const_buffer_write) {
            had_const_buffer_write = false;
            buffer_content.Raise();
        }
        channel = next_channel;
    }

    void TextureWrite(DAddr address) {
        const uint32_t page = static_cast<uint32_t>(address / PAGE_SIZE);
        if (page == table_page && tables_tracked) {
            view_binding.Raise();
        }
        for (uint32_t image = 0; image < NUM_IMAGES; ++image) {
            if (image_page[image] == page) {
                ++image_content[image];
                view_content.Raise();
            }
        }
    }

    void Map(uint32_t gpu_page, uint32_t device_page) {
        gpu_to_device[gpu_page] = device_page;
        mapping.Raise();
        view_binding.Raise();
    }

    void DeleteBuffer(uint32_t device_page) {
        const uint32_t buffer = page_buffer[device_page];
        if (buffer == 0) {
            return;
        }
        live_buffers[buffer] = false;
        page_buffer[device_page] = 0;
        buffer_binding.Raise();
    }

    void BindSlot(uint32_t stage, uint32_t slot, uint32_t gpu_addr) {
        Channel& current = Current();
        current.slot_gpu[stage][slot] = gpu_addr;
        current.uniform_signals.Rebind(stage, slot, gpu_addr != UNMAPPED);
    }

    void Reset() {
        Channel& current = Current();
        current.undeclared.Raise();
        std::array<uint32_t, NUM_STAGES> bound{};
        for (uint32_t stage = 0; stage < NUM_FUZZ_STAGES; ++stage) {
            for (uint32_t slot = 0; slot < NUM_FUZZ_SLOTS; ++slot) {
                bound[stage] |= current.slot_gpu[stage][slot] != UNMAPPED ? 1U << slot : 0U;
            }
        }
        current.uniform_signals.RebindAll(bound);
        current.uniform_signals.PushUntrackedWrite();
    }

    // Resolution from scratch

    UniformPart ResolveUniform(uint32_t stage, uint32_t slot) {
        const uint32_t gpu_addr = Current().slot_gpu[stage][slot];
        UniformPart part;
        if (gpu_addr == UNMAPPED) {
            return part;
        }
        const std::optional<DAddr> address = Translate(gpu_addr);
        if (!address) {
            return part;
        }
        part.enabled = true;
        part.address = *address;
        part.buffer = BufferOf(*address);
        part.tick = tick;
        std::memcpy(part.bytes.data(), guest.data() + *address, SLOT_SIZE);
        return part;
    }

    TexturePart ResolveTexture() {
        const UniformPart handles = ResolveUniform(1, 0);
        TexturePart part;
        part.handle = handles.enabled ? handles.bytes[0] % NUM_TABLE_ENTRIES : 0;
        part.image = guest[table_page * PAGE_SIZE + part.handle] % NUM_IMAGES;
        part.prepared = image_content[part.image];
        return part;
    }

    Stamp CurrentStamp() {
        return Stamp{
            .channel = &Current(),
            .undeclared = Current().undeclared.Value(),
            .mapping = mapping.Value(),
            .buffer_binding = buffer_binding.Value(),
            .buffer_content = buffer_content.Value(),
            .view_binding = tables_tracked ? view_binding.Value() : 0,
            .view_content = view_content.Value(),
            .tick = tick,
            .guest_sync = guest_sync.Value(),
            .linked_samplers = false,
        };
    }

    std::pair<DAddr, DAddr> SlotRange(size_t stage, uint32_t slot) const {
        const uint32_t gpu_addr = channels[channel].slot_gpu[stage][slot];
        if (gpu_addr == UNMAPPED) {
            return {0, 0};
        }
        const std::optional<DAddr> address = Translate(gpu_addr);
        if (!address) {
            return {0, 0};
        }
        return {*address, *address + SLOT_SIZE};
    }

    std::pair<uint32_t, uint32_t> SlotBufferInfo(size_t stage, uint32_t slot) {
        const std::pair<DAddr, DAddr> r = SlotRange(stage, slot);
        if (r.first >= r.second) {
            return {0, 0};
        }
        const uint32_t id = BufferOf(r.first);
        return {id, buffer_write_versions[id]};
    }
};

struct Pipeline {
    Reads reads;
    WatchedSlotTable watched;
    bool valid{};
    Stamp stamp;
    WatchedVersions uniforms_seen;
    std::array<std::array<UniformPart, NUM_FUZZ_SLOTS>, NUM_FUZZ_STAGES> uniforms{};
    TexturePart texture;
};

struct FuzzStats {
    uint64_t draws{};
    uint64_t replaced{};
    uint64_t kept_uniforms{};
    uint64_t kept_textures{};
    uint64_t prepared_only_textures{};
    uint64_t kept_indices{};
};

void ResolveAll(World& world, Pipeline& pipeline) {
    for (uint32_t stage = 0; stage < NUM_FUZZ_STAGES; ++stage) {
        for (uint32_t slot = 0; slot < NUM_FUZZ_SLOTS; ++slot) {
            pipeline.uniforms[stage][slot] = world.ResolveUniform(stage, slot);
        }
    }
    pipeline.texture = world.ResolveTexture();
}

void Draw(World& world, Pipeline& pipeline, FuzzStats& stats) {
    ++stats.draws;
    const Stamp now = world.CurrentStamp();
    Channel& channel = world.Current();
    bool kept_texture = false;
    std::array<uint32_t, NUM_FUZZ_STAGES> kept_slots{};
    if (!pipeline.valid) {
        ResolveAll(world, pipeline);
        ++stats.replaced;
    } else {
        const Changes changes = CompareWatched(
            pipeline.stamp, pipeline.uniforms_seen, now, channel.uniform_signals, pipeline.watched,
            ~uint64_t{0},
            [&](uint32_t id, DAddr, DAddr) noexcept { return world.buffer_write_versions[id]; },
            [&](DAddr begin, DAddr end) noexcept { return world.HasUnreportedWrites(begin, end); });
        if (changes.replace_all) {
            ResolveAll(world, pipeline);
            ++stats.replaced;
        } else {
            for (uint32_t stage = 0; stage < NUM_FUZZ_STAGES; ++stage) {
                for (uint32_t slot = 0; slot < NUM_FUZZ_SLOTS; ++slot) {
                    if (((pipeline.reads.uniforms[stage] >> slot) & 1) == 0) {
                        continue;
                    }
                    if (((changes.uniforms[stage] >> slot) & 1) != 0) {
                        pipeline.uniforms[stage][slot] = world.ResolveUniform(stage, slot);
                    } else {
                        kept_slots[stage] |= 1U << slot;
                    }
                }
            }
            if (changes.textures) {
                const bool prepare_all = changes.view_binding || changes.prepare_views;
                const TexturePart fresh = world.ResolveTexture();
                if (prepare_all || fresh.handle != pipeline.texture.handle) {
                    pipeline.texture = fresh;
                } else {
                    kept_texture = true;
                }
            } else if (changes.prepare_views) {
                // Only view_content changed: prepare already-resolved image without re-reading
                // handles or descriptor tables.
                pipeline.texture.prepared = world.image_content[pipeline.texture.image];
                ++stats.prepared_only_textures;
                kept_texture = true;
            } else {
                kept_texture = true;
            }
        }
    }
    // The oracle: a kept part must match resolution from scratch
    for (uint32_t stage = 0; stage < NUM_FUZZ_STAGES; ++stage) {
        for (uint32_t slot = 0; slot < NUM_FUZZ_SLOTS; ++slot) {
            if (((kept_slots[stage] >> slot) & 1) == 0) {
                continue;
            }
            ++stats.kept_uniforms;
            const UniformPart& kept = pipeline.uniforms[stage][slot];
            const UniformPart fresh = world.ResolveUniform(stage, slot);
            if (kept.enabled && world.unreported_pending[kept.address / PAGE_SIZE]) {
                // Written unreported since the last synchronization: may still be stale
                continue;
            }
            Check(kept.enabled == fresh.enabled,
                  "fuzz: a kept uniform slot was enabled or disabled");
            if (kept.enabled && fresh.enabled) {
                Check(kept.address == fresh.address, "fuzz: a kept uniform slot moved");
                Check(world.live_buffers[kept.buffer], "fuzz: a kept uniform buffer was deleted");
                Check(kept.tick == world.tick, "fuzz: a kept stream copy outlived its tick");
                Check(kept.bytes == fresh.bytes, "fuzz: a kept uniform buffer holds stale bytes");
            }
        }
    }
    const UniformPart handle_slot = world.ResolveUniform(1, 0);
    if (kept_texture &&
        !(handle_slot.enabled && world.unreported_pending[handle_slot.address / PAGE_SIZE])) {
        ++stats.kept_textures;
        const TexturePart fresh = world.ResolveTexture();
        Check(pipeline.texture.handle == fresh.handle, "fuzz: a kept texture read a stale handle");
        Check(pipeline.texture.image == fresh.image, "fuzz: a kept texture resolved a stale view");
        Check(pipeline.texture.prepared == fresh.prepared,
              "fuzz: a kept texture was not prepared again");
    }
    // Index buffer: synchronized via per-buffer write_version and GeometryStamp
    const uint32_t idx_buf = world.BufferOf(channel.index_address);
    const std::array<uint32_t, 2> index_versions{
        world.buffer_write_versions[idx_buf],
        world.buffer_write_versions[world.BufferOf(channel.index_address + SLOT_SIZE - 1)]};
    const GeometryStamp geometry{
        .channel = &channel,
        .buffer_binding = world.buffer_binding.Value(),
        .buffer_content = world.buffer_content.Value(),
        .frame = world.frame,
        .tick = world.tick,
    };
    if (geometry.channel == world.index_sync_stamp.channel &&
        geometry.buffer_binding == world.index_sync_stamp.buffer_binding &&
        geometry.frame == world.index_sync_stamp.frame &&
        geometry.tick == world.index_sync_stamp.tick &&
        channel.index_address == world.index_sync_address &&
        idx_buf == world.index_sync_buffer &&
        index_versions == world.index_sync_versions &&
        world.cpu_dirty_signal.Value() == world.index_sync_dirty) {
        ++stats.kept_indices;
        Bytes fresh{};
        std::memcpy(fresh.data(), world.guest.data() + channel.index_address, SLOT_SIZE);
        Check(fresh == world.index_bytes, "fuzz: kept index bytes are stale");
    } else {
        // SynchronizeBuffer of the index range: its pages are tracked again
        world.UploadPage(static_cast<uint32_t>(channel.index_address / PAGE_SIZE));
        world.UploadPage(static_cast<uint32_t>((channel.index_address + SLOT_SIZE - 1) / PAGE_SIZE));
        std::memcpy(world.index_bytes.data(), world.guest.data() + channel.index_address,
                    SLOT_SIZE);
        world.index_sync_stamp = geometry;
        world.index_sync_address = channel.index_address;
        world.index_sync_buffer = idx_buf;
        world.index_sync_versions = index_versions;
        world.index_sync_dirty = world.cpu_dirty_signal.Value();
    }
    pipeline.stamp = world.CurrentStamp();
    pipeline.uniforms_seen.Take(
        pipeline.watched, channel.uniform_signals, pipeline.stamp.mapping,
        [&](size_t stage, uint32_t slot) noexcept { return world.SlotRange(stage, slot); },
        [&](size_t stage, uint32_t slot, DAddr, DAddr) noexcept {
            return world.SlotBufferInfo(stage, slot);
        });
    pipeline.valid = true;
}

void TestInvalidationFuzz() {
    std::mt19937 random{0xB1D1A65U};
    FuzzStats stats;
    for (uint32_t run = 0; run < 64; ++run) {
        World world;
        for (uint32_t page = 0; page < NUM_GPU_PAGES; ++page) {
            world.gpu_to_device[page] = page % NUM_DEVICE_PAGES;
        }
        for (uint32_t image = 0; image < NUM_IMAGES; ++image) {
            world.image_page[image] = 20 + image;
        }
        for (Channel& channel : world.channels) {
            for (std::array<uint32_t, NUM_FUZZ_SLOTS>& stage : channel.slot_gpu) {
                stage.fill(UNMAPPED);
            }
        }
        std::array<Pipeline, 3> pipelines{};
        for (Pipeline& pipeline : pipelines) {
            pipeline.reads.uniforms[0] = random() & 0xF;
            pipeline.reads.uniforms[1] = random() & 0xF;
            pipeline.reads.handles[1] = 1;
            pipeline.watched.Build(pipeline.reads);
        }
        for (uint32_t step = 0; step < 4000; ++step) {
            const uint32_t op = random() % 100;
            const DAddr address = random() % (NUM_DEVICE_PAGES * PAGE_SIZE);
            const uint8_t value = static_cast<uint8_t>(random());
            if (op < 14) {
                world.CpuWrite(address, value);
            } else if (op < 20) {
                world.GpuWrite(address, value);
            } else if (op < 40) {
                const Channel& channel = world.Current();
                const uint32_t stage = random() % NUM_FUZZ_STAGES;
                const uint32_t slot = random() % NUM_FUZZ_SLOTS;
                uint32_t gpu_addr = channel.slot_gpu[stage][slot];
                if (gpu_addr == UNMAPPED || (random() & 3) == 0) {
                    gpu_addr = random() % (NUM_GPU_PAGES * PAGE_SIZE);
                } else if ((random() & 1) != 0) {
                    const uint32_t page = gpu_addr / PAGE_SIZE;
                    const uint32_t alias = page + NUM_DEVICE_PAGES < NUM_GPU_PAGES
                                          ? page + NUM_DEVICE_PAGES
                                          : page;
                    gpu_addr = alias * PAGE_SIZE + gpu_addr % PAGE_SIZE;
                }
                world.ConstBufferUpload(gpu_addr + random() % SLOT_SIZE, value);
            } else if (op < 50) {
                const uint32_t stage = random() % NUM_FUZZ_STAGES;
                const uint32_t slot = random() % NUM_FUZZ_SLOTS;
                const uint32_t gpu_addr = (random() % 8) == 0
                                         ? UNMAPPED
                                         : (random() % (NUM_GPU_PAGES * 4)) * SLOT_SIZE;
                world.BindSlot(stage, slot, gpu_addr);
            } else if (op < 53) {
                world.Map(random() % NUM_GPU_PAGES,
                          (random() % 6) == 0 ? UNMAPPED : random() % NUM_DEVICE_PAGES);
            } else if (op < 57) {
                world.DeleteBuffer(random() % NUM_DEVICE_PAGES);
            } else if (op < 61) {
                const uint32_t page = (random() & 1) != 0 ? world.table_page
                                                     : world.image_page[random() % NUM_IMAGES];
                world.CpuWrite(page * PAGE_SIZE + random() % PAGE_SIZE, value);
            } else if (op < 63) {
                ++world.tick;
                if ((random() & 3) == 0) {
                    ++world.frame;
                    world.view_content.Raise();
                }
            } else if (op < 64) {
                world.Reset();
            } else if (op < 65) {
                world.SwitchChannel(random() % NUM_CHANNELS);
            } else if (op < 66) {
                world.tables_tracked = !world.tables_tracked;
                world.view_binding.Raise();
            } else if (op < 68) {
                Channel& channel = world.Current();
                if ((random() & 1) != 0) {
                    channel.index_address = random() % (NUM_DEVICE_PAGES * PAGE_SIZE - SLOT_SIZE);
                }
            } else if (op < 71) {
                world.GuestSynchronization();
            } else if (op < 72) {
                world.UploadPage(random() % NUM_DEVICE_PAGES);
            } else if (op < 74) {
                world.DmaWrite(address, value);
            } else {
                Draw(world, pipelines[random() % pipelines.size()], stats);
            }
        }
    }
    Check(stats.kept_uniforms > 10000 && stats.kept_textures > 10000 &&
              stats.prepared_only_textures > 1000 && stats.kept_indices > 1000,
          "fuzz: the published parts were kept often enough to test them");
    std::printf("invalidation fuzz: %llu draws, %llu replaced, kept %llu uniforms, %llu textures "
                "(%llu prepare-only), %llu index ranges\n",
                static_cast<unsigned long long>(stats.draws),
                static_cast<unsigned long long>(stats.replaced),
                static_cast<unsigned long long>(stats.kept_uniforms),
                static_cast<unsigned long long>(stats.kept_textures),
                static_cast<unsigned long long>(stats.prepared_only_textures),
                static_cast<unsigned long long>(stats.kept_indices));
}

} // namespace

int main() {
    TestSignals();
    {
        struct Source {
            uint32_t cbuf_index;
        };
        struct Texture {
            uint32_t cbuf_index;
            bool is_direct;
            std::vector<Source> sources;
        };
        struct Stage {
            std::vector<Texture> texture_buffer_descriptors;
            std::vector<Source> image_buffer_descriptors;
            std::vector<Texture> texture_descriptors;
            std::vector<Source> image_descriptors;
        };
        Stage stage{};
        stage.texture_descriptors = {{2, true, {}}, {3, false, {{5}}}};
        Check(HandleConstBufferMask(stage) == ((1U << 3) | (1U << 5)),
              "direct TIC/TSC uses uniforms, mixed host bindings keep their handle sources");
    }
    TestUniformSignals();
    TestExpireWrittenUniforms();
    TestCompareWatched();
    TestSingleUniformUpdate();
    TestUnresolvedHandleSlot();
    TestGeometryStamp();
    TestInvalidationFuzz();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("draw bindings tests passed");
    return 0;
}
