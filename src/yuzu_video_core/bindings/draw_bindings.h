// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Bindings of a draw: which host resources a draw uses, and until when that stays true.
//
// Shared by Vulkan and Metal. A pipeline resolves its bindings once and publishes them. Later draws
// read the published set until a signal says that a part of it changed. There are two kinds of
// signals, and a counter never serves both:
//  - binding: the part may resolve to another range or another host resource.
//  - content: the bytes behind the same resolution changed.
// Writers raise signals where they change memory, mappings or resources. Draws compare only the
// compact per-pipeline watched slots (typically 3-8) against bind versions and the recent CBData
// write ring, with zero eager per-draw stage scans and zero GpuToCpuAddress calls.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon::Bindings {

/// Single-thread signal (GPU thread only): zero atomic overhead.
class LocalSignal {
public:
    void Raise() noexcept {
        ++value;
    }

    [[nodiscard]] uint64_t Value() const noexcept {
        return value;
    }

private:
    uint64_t value{1};
};

/// Cross-thread signal. Guest synchronizations raise it without the cache mutex the other writers
/// hold, so a raise is one atomic increment: none can be lost. Lock-free readers use acquire loads.
class Signal {
public:
    void Raise() noexcept {
        value.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] uint64_t Value() const noexcept {
        return value.load(std::memory_order_acquire);
    }

private:
    std::atomic<uint64_t> value{1};
};

inline constexpr size_t NUM_STAGES = 5;
inline constexpr size_t NUM_UNIFORM_SLOTS = 18;
inline constexpr size_t MAX_WATCHED_SLOTS = NUM_STAGES * NUM_UNIFORM_SLOTS;

/// Per-channel uniform slot bind versions and a compact ring buffer of CBData device-address
/// writes. Zero work on draws when nothing changed; pipelines only check their own 3-8 watched
/// slots against the few writes since their last draw.
class UniformSignals {
public:
    using Versions = std::array<std::array<uint32_t, NUM_UNIFORM_SLOTS>, NUM_STAGES>;

    static constexpr uint64_t WRITE_HISTORY = 32;

    /// The slot points at another range, or was enabled or disabled
    void Rebind(size_t stage, uint32_t slot, bool enabled) noexcept {
        ++binding[stage][slot];
        ++bind_epoch;
        const uint32_t bit = 1U << slot;
        bound[stage] = enabled ? (bound[stage] | bit) : (bound[stage] & ~bit);
    }

    /// Every slot points at another range (or the same range through another copy)
    void RebindAll() noexcept {
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            for (uint32_t slot = 0; slot < NUM_UNIFORM_SLOTS; ++slot) {
                ++binding[stage][slot];
            }
        }
        ++bind_epoch;
    }

    /// The slots were set again from scratch (a restored state): all are bound again
    void RebindAll(const std::array<uint32_t, NUM_STAGES>& bound_slots) noexcept {
        RebindAll();
        bound = bound_slots;
    }

    /// Records an engine CBData write in device memory. Contiguous writes since the last draw
    /// observation coalesce into one entry.
    void PushWrite(DAddr address, uint64_t size) noexcept {
        const DAddr end = address + size;
        if (write_seq > observed_write_seq) {
            std::pair<DAddr, DAddr>& prev = write_history[(write_seq - 1) % WRITE_HISTORY];
            if (prev.second == address) {
                prev.second = end;
                return;
            }
        }
        write_history[write_seq % WRITE_HISTORY] = {address, end};
        ++write_seq;
    }

    /// Records a write whose device address is unknown (overlaps every slot).
    void PushUntrackedWrite() noexcept {
        if (write_seq > observed_write_seq) {
            const std::pair<DAddr, DAddr>& prev = write_history[(write_seq - 1) % WRITE_HISTORY];
            if (prev.first == 0 && prev.second == ~DAddr{0}) {
                return;
            }
        }
        write_history[write_seq % WRITE_HISTORY] = {0, ~DAddr{0}};
        ++write_seq;
    }

    /// Marks the current write_seq as observed by a draw so subsequent writes will not coalesce
    /// into an already-observed entry.
    void ObserveWrites() const noexcept {
        observed_write_seq = write_seq;
    }

    [[nodiscard]] const Versions& Binding() const noexcept {
        return binding;
    }

    [[nodiscard]] uint64_t BindEpoch() const noexcept {
        return bind_epoch;
    }

    [[nodiscard]] uint64_t WriteSeq() const noexcept {
        return write_seq;
    }

    [[nodiscard]] const std::pair<DAddr, DAddr>& WriteEntry(uint64_t seq) const noexcept {
        return write_history[seq % WRITE_HISTORY];
    }

    [[nodiscard]] uint32_t Bound(size_t stage) const noexcept {
        return bound[stage];
    }

private:
    Versions binding{};
    uint64_t bind_epoch{1};
    std::array<uint32_t, NUM_STAGES> bound{};
    std::array<std::pair<DAddr, DAddr>, WRITE_HISTORY> write_history{};
    uint64_t write_seq{};
    mutable uint64_t observed_write_seq{};
};

/// The value of every signal a published set of bindings depends on, taken when it was resolved.
struct Stamp {
    /// The engine of the channel the set was resolved for
    const void* channel{};
    /// Engine methods whose effects on memory and bindings the frontend does not declare yet
    uint64_t undeclared{};
    /// GPU address space mappings
    uint64_t mapping{};
    /// Host buffers created, joined or deleted
    uint64_t buffer_binding{};
    /// Bytes of tracked buffer memory written by the guest CPU, the GPU or a copy engine
    uint64_t buffer_content{};
    /// Engine writes to guest memory, which can land on bytes no host buffer holds. Each one also
    /// raises buffer_content.
    uint64_t engine_write{};
    /// What a texture handle may resolve to: descriptor tables, images and views, scales. Zero
    /// when the tables are not tracked: the handles resolve again at every draw.
    uint64_t view_binding{};
    /// Images to prepare again before they are sampled (written by the CPU or through an alias)
    uint64_t view_content{};
    /// Uniform buffers copied to stream memory live until the end of this tick
    uint64_t tick{};
    /// Guest synchronizations. A CPU write to a page that is already CPU-modified raises nothing:
    /// the slots reading such pages are checked again after the next one.
    uint64_t guest_sync{};
    /// Texture handles are read with the sampler index of the texture header
    bool linked_samplers{};

    bool operator==(const Stamp&) const noexcept = default;
};

/// Constant buffer slots from which @p info reads texture/image handles.
template <typename StageInfo>
[[nodiscard]] inline uint32_t HandleConstBufferMask(const StageInfo& info) noexcept {
    uint32_t mask{};
    const auto add = [&mask](const auto& desc) noexcept {
        mask |= 1U << desc.cbuf_index;
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary) {
                mask |= 1U << desc.secondary_cbuf_index;
            }
        }
        if constexpr (requires { desc.extra_terms; }) {
            for (size_t i = 0; i < desc.extra_terms.size(); ++i) {
                mask |= 1U << desc.extra_terms[i].cbuf_index;
            }
        }
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                mask |= 1U << desc.index_cbuf_index;
            }
        }
    };
    const auto add_with_sources = [&add](const auto& desc) noexcept {
        add(desc);
        for (size_t i = 0; i < desc.sources.size(); ++i) {
            add(desc.sources[i]);
        }
    };
    for (size_t i = 0; i < info.texture_buffer_descriptors.size(); ++i) {
        add_with_sources(info.texture_buffer_descriptors[i]);
    }
    for (size_t i = 0; i < info.image_buffer_descriptors.size(); ++i) {
        add(info.image_buffer_descriptors[i]);
    }
    for (size_t i = 0; i < info.texture_descriptors.size(); ++i) {
        if constexpr (requires { info.texture_descriptors[i].is_direct; }) {
            // The shader reads the handle as a uniform. There is no CPU handle to refresh.
            if (info.texture_descriptors[i].is_direct) {
                continue;
            }
        }
        add_with_sources(info.texture_descriptors[i]);
    }
    for (size_t i = 0; i < info.image_descriptors.size(); ++i) {
        add(info.image_descriptors[i]);
    }
    return mask;
}

/// True when @p info binds no storage buffers, texture buffers, or image buffers.
template <typename StageInfo>
[[nodiscard]] inline bool BindsOnlyUniformBuffers(const StageInfo& info) noexcept {
    return info.storage_buffers_descriptors.empty() && info.texture_buffer_descriptors.empty() &&
           info.image_buffer_descriptors.empty();
}

/// The slots a pipeline reads
struct Reads {
    /// Uniform buffers bound for the shaders
    std::array<uint32_t, NUM_STAGES> uniforms{};
    /// Constant buffers the texture handles are read from
    std::array<uint32_t, NUM_STAGES> handles{};
};

/// One constant buffer slot watched by a pipeline (8 bytes).
struct WatchedSlot {
    static constexpr uint8_t FLAG_UNIFORM = 1 << 0;
    static constexpr uint8_t FLAG_HANDLES = 1 << 1;

    uint8_t stage{};
    uint8_t slot{};
    uint8_t flags{};
    uint8_t pad{};
    /// Descriptor entry index for FLAG_UNIFORM slots (unused for handle-only slots)
    uint32_t entry_index{};
};

/// Zero-dependency inline-storage list for <= InlineCap elements, spilling to std::vector only
/// when a pipeline watches more than InlineCap constant buffer slots.
template <typename T, size_t InlineCap>
class SmallList {
public:
    [[nodiscard]] size_t size() const noexcept {
        return count;
    }

    [[nodiscard]] bool empty() const noexcept {
        return count == 0;
    }

    void clear() noexcept {
        count = 0;
        overflow.clear();
    }

    void resize(size_t new_size) {
        if (new_size > InlineCap) {
            if (overflow.size() < new_size) {
                const size_t prev_inline = count <= InlineCap ? count : 0;
                overflow.resize(new_size);
                for (size_t i = 0; i < prev_inline; ++i) {
                    overflow[i] = inline_data[i];
                }
            } else {
                overflow.resize(new_size);
            }
        } else if (count > InlineCap) {
            for (size_t i = 0; i < new_size; ++i) {
                inline_data[i] = overflow[i];
            }
            overflow.clear();
        }
        count = new_size;
    }

    void push_back(const T& value) {
        if (count < InlineCap) {
            inline_data[count++] = value;
            return;
        }
        if (count == InlineCap) {
            overflow.assign(inline_data.begin(), inline_data.end());
        }
        overflow.push_back(value);
        ++count;
    }

    [[nodiscard]] T* data() noexcept {
        return count <= InlineCap ? inline_data.data() : overflow.data();
    }

    [[nodiscard]] const T* data() const noexcept {
        return count <= InlineCap ? inline_data.data() : overflow.data();
    }

    [[nodiscard]] T& operator[](size_t index) noexcept {
        return data()[index];
    }

    [[nodiscard]] const T& operator[](size_t index) const noexcept {
        return data()[index];
    }

    [[nodiscard]] T* begin() noexcept {
        return data();
    }

    [[nodiscard]] T* end() noexcept {
        return data() + count;
    }

    [[nodiscard]] const T* begin() const noexcept {
        return data();
    }

    [[nodiscard]] const T* end() const noexcept {
        return data() + count;
    }

private:
    std::array<T, InlineCap> inline_data{};
    std::vector<T> overflow;
    size_t count{};
};

/// Compact per-pipeline list of only the constant buffer slots this pipeline actually reads
/// (typically 3-8 entries, fitting in 1 cache line instead of 5x18 arrays).
struct WatchedSlotTable {
    SmallList<WatchedSlot, 12> slots;

    void Build(const Reads& reads) {
        slots.clear();
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            const uint32_t read = reads.uniforms[stage] | reads.handles[stage];
            for (uint32_t left = read; left != 0; left &= left - 1) {
                const uint32_t slot = static_cast<uint32_t>(std::countr_zero(left));
                const uint32_t bit = 1U << slot;
                uint8_t flags = 0;
                if ((reads.uniforms[stage] & bit) != 0) {
                    flags |= WatchedSlot::FLAG_UNIFORM;
                }
                if ((reads.handles[stage] & bit) != 0) {
                    flags |= WatchedSlot::FLAG_HANDLES;
                }
                slots.push_back(WatchedSlot{
                    .stage = static_cast<uint8_t>(stage),
                    .slot = static_cast<uint8_t>(slot),
                    .flags = flags,
                    .entry_index = 0,
                });
            }
        }
    }

    void SetUniformEntryOffsets(const std::array<uint32_t, NUM_STAGES>& stage_uniform_entries) noexcept {
        std::array<uint32_t, NUM_STAGES> cursor = stage_uniform_entries;
        for (WatchedSlot& w : slots) {
            if ((w.flags & WatchedSlot::FLAG_UNIFORM) != 0) {
                w.entry_index = cursor[w.stage]++;
            }
        }
    }
};

/// Packed per-watched-slot snapshot (24 bytes): keeps bind version, device range, and host buffer
/// write version in a single contiguous cache-friendly array instead of four separate vectors.
struct WatchedSlotSnapshot {
    DAddr range_begin{};
    DAddr range_end{};
    uint32_t bind_version{};
    uint32_t buffer_id{};
    uint32_t write_version{};
};

/// Compact snapshot of a pipeline's watched slots: their bind versions, last seen CBData write
/// sequence, cached device ranges [begin, end), and host buffer write versions.
struct WatchedVersions {
    SmallList<WatchedSlotSnapshot, 12> slots;
    uint64_t bind_epoch{};
    uint64_t write_seq{};
    uint64_t mapping_generation{};
    const UniformSignals* source{};

    template <typename RangeOf, typename BufferInfoOf>
    void Take(const WatchedSlotTable& table, const UniformSignals& signals, uint64_t mapping_gen,
              RangeOf&& range_of, BufferInfoOf&& buffer_info_of) {
        const size_t count = table.slots.size();
        const bool same_source = source == &signals && slots.size() == count;
        const bool mapping_changed = mapping_generation != mapping_gen;
        const bool binds_changed =
            !same_source || mapping_changed || bind_epoch != signals.BindEpoch();
        if (!same_source) {
            slots.resize(count);
        }
        const UniformSignals::Versions& src = signals.Binding();
        for (size_t i = 0; i < count; ++i) {
            const WatchedSlot w = table.slots[i];
            WatchedSlotSnapshot& snap = slots[i];
            if (binds_changed) {
                const uint32_t v = src[w.stage][w.slot];
                if (!same_source || mapping_changed || snap.bind_version != v) {
                    snap.bind_version = v;
                    const std::pair<DAddr, DAddr> r = range_of(w.stage, w.slot);
                    snap.range_begin = r.first;
                    snap.range_end = r.second;
                }
            }
            const std::pair<uint32_t, uint32_t> binfo =
                buffer_info_of(w.stage, w.slot, snap.range_begin, snap.range_end);
            snap.buffer_id = binfo.first;
            snap.write_version = binfo.second;
        }
        bind_epoch = signals.BindEpoch();
        mapping_generation = mapping_gen;
        source = &signals;
        signals.ObserveWrites();
        write_seq = signals.WriteSeq();
    }

    template <typename RangeOf>
    void Take(const WatchedSlotTable& table, const UniformSignals& signals, uint64_t mapping_gen,
              RangeOf&& range_of) {
        Take(table, signals, mapping_gen, std::forward<RangeOf>(range_of),
             [](size_t, uint32_t, DAddr, DAddr) noexcept { return std::pair<uint32_t, uint32_t>{0, 0}; });
    }
};

/// The parts of a published set to replace before the next draw uses it
struct Changes {
    /// Nothing can be kept: the set is resolved again in full
    bool replace_all{};
    /// The texture handles are read again, the views looked up and prepared again
    bool textures{};
    /// What a handle resolves to may have changed: samplers and image descriptors are rebuilt
    bool view_binding{};
    /// View content (CPU write, alias write, or new frame) changed: prepare already-resolved views
    /// without re-reading texture handles or rebuilding descriptors
    bool prepare_views{};
    /// Uniform buffer slots bound again, per stage
    std::array<uint32_t, NUM_STAGES> uniforms{};
    /// Per-watched-slot bitmasks (valid when WatchedSlotTable has <= 64 slots)
    uint64_t rebound_slots_mask{};
    uint64_t dirty_slots_mask{};
    uint64_t updated_uniform_slots_mask{};

    [[nodiscard]] bool None() const noexcept {
        if (replace_all || textures || view_binding || prepare_views) {
            return false;
        }
        return (uniforms[0] | uniforms[1] | uniforms[2] | uniforms[3] | uniforms[4]) == 0;
    }
};

/// Compares published bindings against current signals using the compact WatchedSlotTable.
/// Zero work per draw when bind_epoch, write_seq, and stamp signals are unchanged.
/// buffer_write_version(buffer_id, begin, end) returns the version to compare with the watched
/// one of a slot whose device range is [begin, end).
/// has_unreported_writes(begin, end) tells whether CPU writes to [begin, end) may have gone
/// unreported (pages already CPU-modified). It is asked only after a guest synchronization.
template <typename BufferWriteVersionFn, typename UnreportedWritesFn>
[[nodiscard]] inline Changes CompareWatched(const Stamp& seen, const WatchedVersions& seen_slots,
                                            const Stamp& now, const UniformSignals& signals,
                                            const WatchedSlotTable& table, uint64_t streamed_mask,
                                            BufferWriteVersionFn&& buffer_write_version,
                                            UnreportedWritesFn&& has_unreported_writes) noexcept {
    Changes changes;
    if (seen.channel != now.channel || seen.undeclared != now.undeclared ||
        seen.mapping != now.mapping || seen.linked_samplers != now.linked_samplers) {
        changes.replace_all = true;
        return changes;
    }
    const bool binding_changed = seen.buffer_binding != now.buffer_binding;
    const bool content_changed = seen.buffer_content != now.buffer_content;
    const bool engine_written = seen.engine_write != now.engine_write;
    const bool tick_changed = seen.tick != now.tick;
    const bool synchronized = seen.guest_sync != now.guest_sync;
    changes.view_binding = now.view_binding == 0 || seen.view_binding != now.view_binding;
    changes.textures = changes.view_binding;
    changes.prepare_views = !changes.view_binding && seen.view_content != now.view_content;

    const bool binds_unchanged =
        seen_slots.source == &signals && seen_slots.bind_epoch == signals.BindEpoch();
    const uint64_t cur_write_seq = signals.WriteSeq();
    const bool writes_unchanged =
        seen_slots.source == &signals && seen_slots.write_seq == cur_write_seq;
    if (binds_unchanged && writes_unchanged && !binding_changed && !content_changed &&
        !engine_written && !synchronized && (!tick_changed || streamed_mask == 0)) [[likely]] {
        return changes;
    }

    const bool writes_overflowed =
        !writes_unchanged && (seen_slots.source != &signals ||
                              cur_write_seq - seen_slots.write_seq > UniformSignals::WRITE_HISTORY);
    const UniformSignals::Versions& src = signals.Binding();
    const size_t count = table.slots.size();
    for (size_t i = 0; i < count; ++i) {
        const WatchedSlot w = table.slots[i];
        const WatchedSlotSnapshot& snap = seen_slots.slots[i];
        const bool rebound = !binds_unchanged && src[w.stage][w.slot] != snap.bind_version;
        bool slot_dirty = binding_changed || rebound;
        if (!slot_dirty && !writes_unchanged) {
            if (writes_overflowed) {
                slot_dirty = true;
            } else if (snap.range_begin < snap.range_end) {
                for (uint64_t s = seen_slots.write_seq; s != cur_write_seq; ++s) {
                    const std::pair<DAddr, DAddr>& wr = signals.WriteEntry(s);
                    if (snap.range_begin < wr.second && wr.first < snap.range_end) {
                        slot_dirty = true;
                        break;
                    }
                }
            }
        }
        // An upload of bytes written unreported bumps the version without raising the content
        // signal: a synchronization checks the versions too
        // An inline engine write can touch bytes outside every registered buffer.
        // No per-buffer version covers the whole handle range in that case. GPU writes,
        // uploads and CPU writes, which raise buffer_content on every draw, cannot.
        if (!slot_dirty && engine_written && snap.buffer_id == ~uint32_t{0} &&
            (w.flags & WatchedSlot::FLAG_HANDLES) != 0 && snap.range_begin < snap.range_end) {
            slot_dirty = true;
        }
        if (!slot_dirty && (content_changed || synchronized) &&
            (snap.buffer_id == 0 ||
             buffer_write_version(snap.buffer_id, snap.range_begin, snap.range_end) !=
                 snap.write_version)) {
            slot_dirty = true;
        }
        // Written bytes no version shows yet: stream copies and handles read them
        if (!slot_dirty && synchronized && snap.range_begin < snap.range_end &&
            has_unreported_writes(snap.range_begin, snap.range_end)) {
            slot_dirty = true;
        }
        const bool slot_stream_expired =
            tick_changed && (i < 64 ? ((streamed_mask >> i) & 1ULL) != 0 : true);
        if (i < 64) {
            const uint64_t slot_bit = 1ULL << i;
            if (rebound) {
                changes.rebound_slots_mask |= slot_bit;
            }
            if (slot_dirty || slot_stream_expired) {
                changes.dirty_slots_mask |= slot_bit;
            }
        }
        if ((w.flags & WatchedSlot::FLAG_UNIFORM) != 0 && (slot_dirty || slot_stream_expired)) {
            changes.uniforms[w.stage] |= 1U << w.slot;
            if (i < 64) {
                changes.updated_uniform_slots_mask |= 1ULL << i;
            }
        }
        if ((w.flags & WatchedSlot::FLAG_HANDLES) != 0 && slot_dirty) {
            changes.textures = true;
        }
    }
    return changes;
}

/// Convenience overload without per-buffer content filtering.
[[nodiscard]] inline Changes CompareWatched(const Stamp& seen, const WatchedVersions& seen_slots,
                                            const Stamp& now, const UniformSignals& signals,
                                            const WatchedSlotTable& table) noexcept {
    return CompareWatched(seen, seen_slots, now, signals, table, ~uint64_t{0},
                          [](uint32_t, DAddr, DAddr) noexcept { return ~uint32_t{0}; },
                          [](DAddr, DAddr) noexcept { return true; });
}

/// What the vertex and index buffers were last checked against for bytes to upload
struct GeometryStamp {
    const void* channel{};
    uint64_t buffer_binding{};
    uint64_t buffer_content{};
    /// Buffers used in a frame are marked once for that frame
    uint64_t frame{};
    /// Buffers bound across submissions are marked used in each
    uint64_t tick{};

    bool operator==(const GeometryStamp&) const noexcept = default;
};

/// A uniform that a draw copied and then wrote itself has stale bytes in the copy, unlike one bound
/// from its host buffer: the next draw binds it again. Called only when the content signal moved
/// while the draw was bound; version is the ContentVersion() before that. rebound holds the watched
/// slots the draw bound, the others count as copied. Returns true when such a uniform was found:
/// the content stamp that the draw publishes must then precede the writes.
template <typename BufferCache>
[[nodiscard]] bool ExpireWrittenEphemeralUniforms(WatchedVersions& uniforms,
                                                  const WatchedSlotTable& watched,
                                                  const BufferCache& buffer_cache, uint64_t version,
                                                  uint64_t rebound) noexcept {
    const size_t count = std::min(watched.slots.size(), uniforms.slots.size());
    bool expired = false;
    for (size_t i = 0; i < count; ++i) {
        const WatchedSlot w = watched.slots[i];
        if ((w.flags & WatchedSlot::FLAG_UNIFORM) == 0 ||
            !buffer_cache.UniformContentChangedSince(w.stage, w.slot, version)) {
            continue;
        }
        // The last bind of the slot is this draw's when it bound it again; an earlier draw's
        // bind is not known and counts as a copy
        if (i < 64 && ((rebound >> i) & 1) != 0 &&
            !buffer_cache.IsUniformEphemeral(w.stage, w.slot)) {
            continue;
        }
        // Write versions only grow: the next draw finds this one changed and binds the slot
        --uniforms.slots[i].write_version;
        expired = true;
    }
    return expired;
}

} // namespace VideoCommon::Bindings
