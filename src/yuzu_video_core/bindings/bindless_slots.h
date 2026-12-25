// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Slots of the global sampled image and sampler arrays that bindless pipelines index.
//
// Shared by the backends. An image view takes one slot when it is first sampled, the same in every
// image array, and its descriptor is written in an array the first time a shader declares that
// kind of image for it. A sampler takes one slot per host sampler it can resolve to. Draws then
// pass the slots instead of descriptors.
//
// A slot whose view is gone is released with the tick of the work that may still read it, and it
// is only handed out again once the GPU has finished that work: a new descriptor is never written
// over one a pending submission can read.
//
// GPU thread only. Descriptor writes are left to the backend, which flushes them before the draws
// that read them.

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

#include "yuzu_common/common_types.h"

namespace VideoCommon::Bindless {

/// Image arrays of the global set: one per image dimension a shader can declare for sampling
enum class ImageKind : u8 {
    e1D,
    e1DArray,
    e2D,
    e2DArray,
    e3D,
    Cube,
    CubeArray,
    e2DMultisample,
    e2DArrayMultisample,
};
constexpr u32 NUM_IMAGE_KINDS = 9;

/// Shader::TextureType without the include: Color2DRect is sampled as a 2D image
template <typename TextureType>
[[nodiscard]] constexpr ImageKind KindOf(TextureType type, bool multisample) noexcept {
    switch (type) {
    case TextureType::Color1D:
        return ImageKind::e1D;
    case TextureType::ColorArray1D:
        return ImageKind::e1DArray;
    case TextureType::ColorArray2D:
        return multisample ? ImageKind::e2DArrayMultisample : ImageKind::e2DArray;
    case TextureType::Color3D:
        return ImageKind::e3D;
    case TextureType::ColorCube:
        return ImageKind::Cube;
    case TextureType::ColorArrayCube:
        return ImageKind::CubeArray;
    default:
        return multisample ? ImageKind::e2DMultisample : ImageKind::e2D;
    }
}

/// Slot 0 of every array holds the null descriptors. Draws read it when no slot was left.
constexpr u32 NULL_SLOT = 0;
/// Slots are packed 16 bits wide in the draw indices
constexpr u32 MAX_SLOTS = 0x10000;

/// Packs the slots of one sampled texture: the image in the low half, the sampler in the high one
[[nodiscard]] constexpr u32 PackSlots(u32 image_slot, u32 sampler_slot) noexcept {
    return image_slot | (sampler_slot << 16);
}

/// Hands out the slots of an array of capacity entries, past the reserved ones
class SlotAllocator {
public:
    explicit SlotAllocator(u32 capacity_, u32 reserved = 1)
        : capacity{capacity_ < MAX_SLOTS ? capacity_ : MAX_SLOTS},
          first{reserved < capacity ? reserved : capacity}, next{first} {}

    /// A free slot, or nothing when every slot is taken or waits for the GPU
    [[nodiscard]] std::optional<u32> Allocate() {
        if (!free_slots.empty()) {
            const u32 slot = free_slots.back();
            free_slots.pop_back();
            return slot;
        }
        if (next < capacity) {
            return next++;
        }
        return std::nullopt;
    }

    /// The slot may still be read by work up to tick
    void Release(u32 slot, u64 tick) {
        // Ticks only grow, so the oldest release is always at the front
        if (!pending.empty() && tick < pending.back().first) {
            tick = pending.back().first;
        }
        pending.emplace_back(tick, slot);
    }

    /// Frees the slots whose work the GPU finished
    void Reclaim(u64 completed_tick) {
        while (!pending.empty() && pending.front().first <= completed_tick) {
            free_slots.push_back(pending.front().second);
            pending.pop_front();
        }
    }

    [[nodiscard]] u32 Capacity() const noexcept {
        return capacity;
    }

    /// Slots handed out and not yet free again, pending ones included
    [[nodiscard]] u32 Used() const noexcept {
        return next - first - static_cast<u32>(free_slots.size());
    }

    [[nodiscard]] size_t PendingCount() const noexcept {
        return pending.size();
    }

    [[nodiscard]] bool HasPending() const noexcept {
        return !pending.empty();
    }

private:
    u32 capacity;
    u32 first;
    u32 next;
    std::vector<u32> free_slots;
    std::deque<std::pair<u64, u32>> pending;
};

/// The slot of a key and whether its descriptor must be written first
struct SlotLookup {
    u32 slot{NULL_SLOT};
    bool write{};
};

/// Only unsent writes can be cancelled. Image and sampler slot numbers overlap.
template <class Writes>
void CancelImageWrites(Writes& writes, u32 slot) {
    if (slot != NULL_SLOT) {
        std::erase_if(writes, [slot](const typename Writes::value_type& write) {
            return write.binding < NUM_IMAGE_KINDS && write.slot == slot;
        });
    }
}

/// Slots of image views, keyed by the index of their id
class ImageSlots {
public:
    explicit ImageSlots(u32 capacity) : allocator{capacity} {}

    /// The slot of a view sampled as kind. write is true the first time the slot holds the view
    /// in that array. Without a free slot, the null one and a count of misses.
    [[nodiscard]] SlotLookup Acquire(u32 view_index, ImageKind kind) {
        if (view_index >= entries.size()) {
            entries.resize(static_cast<size_t>(view_index) + 1);
        }
        Entry& entry = entries[view_index];
        if (entry.slot == NULL_SLOT) {
            const std::optional<u32> slot = allocator.Allocate();
            if (!slot) {
                ++misses;
                return SlotLookup{};
            }
            entry.slot = *slot;
            entry.written = 0;
        }
        const u16 bit = static_cast<u16>(1U << static_cast<u32>(kind));
        const bool write = (entry.written & bit) == 0;
        entry.written = static_cast<u16>(entry.written | bit);
        return SlotLookup{.slot = entry.slot, .write = write};
    }

    /// The view is gone: its slot is free once the GPU finished the work up to tick
    void Release(u32 view_index, u64 tick) {
        if (view_index >= entries.size()) {
            return;
        }
        Entry& entry = entries[view_index];
        if (entry.slot == NULL_SLOT) {
            return;
        }
        allocator.Release(entry.slot, tick);
        entry = Entry{};
    }

    void Reclaim(u64 completed_tick) {
        allocator.Reclaim(completed_tick);
    }

    [[nodiscard]] const SlotAllocator& Allocator() const noexcept {
        return allocator;
    }

    /// Acquisitions that found no slot left
    [[nodiscard]] u64 Misses() const noexcept {
        return misses;
    }

    /// True when the view holds a slot: Acquire allocates nothing
    [[nodiscard]] bool HasSlot(u32 view_index) const noexcept {
        return view_index < entries.size() && entries[view_index].slot != NULL_SLOT;
    }

    [[nodiscard]] u32 SlotOf(u32 view_index) const noexcept {
        return view_index < entries.size() ? entries[view_index].slot : NULL_SLOT;
    }

private:
    struct Entry {
        u32 slot{NULL_SLOT};
        /// Image arrays the descriptor was written in, one bit per ImageKind
        u16 written{};
    };

    std::vector<Entry> entries;
    SlotAllocator allocator;
    u64 misses{};
};

/// The host samplers a guest sampler resolves to, depending on the view it samples
enum class SamplerVariant : u32 {
    Guest,             ///< With the anisotropy the user added
    DefaultAnisotropy, ///< Without it, for views that cannot use it
    Integer,           ///< Without filtering and with integer borders, for integer views
};
inline constexpr size_t NUM_SAMPLER_VARIANTS = 3;

/// Slots of host samplers, one per variant in use of each guest sampler
class SamplerSlots {
public:
    explicit SamplerSlots(u32 capacity) : allocator{capacity} {}

    [[nodiscard]] SlotLookup Acquire(u32 sampler_index, SamplerVariant variant) {
        const size_t key =
            static_cast<size_t>(sampler_index) * NUM_SAMPLER_VARIANTS + static_cast<size_t>(variant);
        if (key >= slots.size()) {
            slots.resize(key + 1, NULL_SLOT);
        }
        u32& slot = slots[key];
        if (slot != NULL_SLOT) {
            return SlotLookup{.slot = slot, .write = false};
        }
        const std::optional<u32> allocated = allocator.Allocate();
        if (!allocated) {
            ++misses;
            return SlotLookup{};
        }
        slot = *allocated;
        return SlotLookup{.slot = slot, .write = true};
    }

    /// The sampler is gone: its host samplers are free once the work up to tick is done
    void Release(u32 sampler_index, u64 tick) {
        for (size_t variant = 0; variant < NUM_SAMPLER_VARIANTS; ++variant) {
            const size_t key = static_cast<size_t>(sampler_index) * NUM_SAMPLER_VARIANTS + variant;
            if (key < slots.size() && slots[key] != NULL_SLOT) {
                allocator.Release(slots[key], tick);
                slots[key] = NULL_SLOT;
            }
        }
    }

    void Reclaim(u64 completed_tick) {
        allocator.Reclaim(completed_tick);
    }

    [[nodiscard]] const SlotAllocator& Allocator() const noexcept {
        return allocator;
    }

    [[nodiscard]] u64 Misses() const noexcept {
        return misses;
    }

private:
    std::vector<u32> slots;
    SlotAllocator allocator;
    u64 misses{};
};

/// Which path the sampled textures of graphics pipelines take
enum class Mode : u8 {
    /// Bindless when the device has every feature the global set needs
    Auto,
    Off,
    On,
};

/// NXEMU_BINDLESS=0 or 1 forces the mode, anything else leaves it automatic
[[nodiscard]] inline Mode ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return Mode::Auto;
    }
    return value[0] == '0' ? Mode::Off : value[0] == '1' ? Mode::On : Mode::Auto;
}

/// What the device offers for the global set
struct DeviceSupport {
    bool sampled_image_update_after_bind{};
    bool partially_bound{};
    bool update_unused_while_pending{};
    bool sampled_image_array_non_uniform_indexing{};
    bool runtime_descriptor_array{};
    u32 max_update_after_bind_sampled_images{};
    u32 max_update_after_bind_samplers{};
    u32 max_per_stage_update_after_bind_sampled_images{};
    u32 max_per_stage_update_after_bind_samplers{};
    u32 max_per_stage_update_after_bind_resources{};
    /// Descriptors every update-after-bind pool of the device can hold together
    u32 max_update_after_bind_descriptors_in_all_pools{};
};

/// Sizes of the global set
struct Capacity {
    /// Entries of each image array
    u32 images{};
    u32 samplers{};
};

/// Descriptors per array the global set needs at least to be worth using
constexpr u32 MIN_IMAGE_SLOTS = 4096;
constexpr u32 MIN_SAMPLER_SLOTS = 512;
/// The most it takes: views and samplers beyond these are rare enough to read the null slot
constexpr u32 WANTED_IMAGE_SLOTS = MAX_SLOTS;
constexpr u32 WANTED_SAMPLER_SLOTS = 4096;
/// Descriptors per stage left at least to the per-draw set of a pipeline: direct texture tables
/// take one descriptor per pool entry
constexpr u32 PER_DRAW_RESERVE = 16384;
/// Part of the device budget of update-after-bind descriptors left to other pools: the per-draw
/// pools are created update-after-bind too on MoltenVK
constexpr u32 OTHER_POOLS_SHARE_DIVISOR = 4;

/// The capacity of the global set on a device, or nothing when it cannot hold one. The per-stage
/// and per-set limits count every set of a pipeline layout, so room is kept for the per-draw set.
/// Its pool takes at most what the device allows in all update-after-bind pools, less a share
/// for the other pools.
[[nodiscard]] inline std::optional<Capacity> ChooseCapacity(const DeviceSupport& device) noexcept {
    if (!device.sampled_image_update_after_bind || !device.partially_bound ||
        !device.update_unused_while_pending || !device.sampled_image_array_non_uniform_indexing ||
        !device.runtime_descriptor_array) {
        return std::nullopt;
    }
    const auto room = [](u32 limit) noexcept { return limit > PER_DRAW_RESERVE ? limit - PER_DRAW_RESERVE : 0U; };
    const u32 image_limit = std::min({room(device.max_update_after_bind_sampled_images),
                                      room(device.max_per_stage_update_after_bind_sampled_images)});
    const u32 sampler_limit = std::min({room(device.max_update_after_bind_samplers),
                                        room(device.max_per_stage_update_after_bind_samplers)});
    const u32 all_pools = device.max_update_after_bind_descriptors_in_all_pools;
    const u32 resource_limit = std::min(room(device.max_per_stage_update_after_bind_resources),
                                        all_pools - all_pools / OTHER_POOLS_SHARE_DIVISOR);
    u32 images = std::min(WANTED_IMAGE_SLOTS, image_limit / NUM_IMAGE_KINDS);
    u32 samplers = std::min(WANTED_SAMPLER_SLOTS, sampler_limit);
    // Both kinds of descriptors count as resources of every stage
    const u64 total = u64{images} * NUM_IMAGE_KINDS + samplers;
    if (total > resource_limit) {
        const u64 scale_images = resource_limit > samplers ? (resource_limit - samplers) / NUM_IMAGE_KINDS : 0;
        images = static_cast<u32>(std::min<u64>(images, scale_images));
    }
    if (images < MIN_IMAGE_SLOTS || samplers < MIN_SAMPLER_SLOTS) {
        return std::nullopt;
    }
    return Capacity{.images = images, .samplers = samplers};
}

/// Sampled descriptors per stage the per-draw set of a pipeline may take beside the global set.
/// Every graphics layout holds the global set, so the update-after-bind limits count both.
[[nodiscard]] inline u32 PerDrawRoom(const DeviceSupport& device, const Capacity& capacity) noexcept {
    const u64 images = u64{capacity.images} * NUM_IMAGE_KINDS;
    const u64 samplers = capacity.samplers;
    const auto left = [](u32 limit, u64 used) noexcept {
        return limit > used ? static_cast<u32>(limit - used) : 0U;
    };
    return std::min({left(device.max_update_after_bind_sampled_images, images),
                     left(device.max_per_stage_update_after_bind_sampled_images, images),
                     left(device.max_update_after_bind_samplers, samplers),
                     left(device.max_per_stage_update_after_bind_samplers, samplers),
                     left(device.max_per_stage_update_after_bind_resources, images + samplers)});
}

/// Whether bindless is used, from the device and the mode. On cannot force a device that lacks a
/// feature: it falls back like Auto.
[[nodiscard]] inline std::optional<Capacity> Resolve(Mode mode, const DeviceSupport& device) noexcept {
    if (mode == Mode::Off) {
        return std::nullopt;
    }
    return ChooseCapacity(device);
}

} // namespace VideoCommon::Bindless
