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

#include <cstdint>

namespace VideoCommon::Bindless {

/// Image arrays of the global set: one per image dimension a shader can declare for sampling
enum class ImageKind : uint8_t {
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
constexpr uint32_t NUM_IMAGE_KINDS = 9;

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
constexpr uint32_t NULL_SLOT = 0;
/// Slots are packed 16 bits wide in the draw indices
constexpr uint32_t MAX_SLOTS = 0x10000;

/// Packs the slots of one sampled texture: the image in the low half, the sampler in the high one
[[nodiscard]] constexpr uint32_t PackSlots(uint32_t image_slot, uint32_t sampler_slot) noexcept {
    return image_slot | (sampler_slot << 16);
}

/// Hands out the slots of an array of capacity entries, past the reserved ones
class SlotAllocator {
public:
    explicit SlotAllocator(uint32_t capacity_, uint32_t reserved = 1)
        : capacity{capacity_ < MAX_SLOTS ? capacity_ : MAX_SLOTS},
          first{reserved < capacity ? reserved : capacity}, next{first} {}

    /// A free slot, or nothing when every slot is taken or waits for the GPU
    [[nodiscard]] std::optional<uint32_t> Allocate() {
        if (!free_slots.empty()) {
            const uint32_t slot = free_slots.back();
            free_slots.pop_back();
            return slot;
        }
        if (next < capacity) {
            return next++;
        }
        return std::nullopt;
    }

    /// The slot may still be read by work up to tick
    void Release(uint32_t slot, uint64_t tick) {
        // Ticks only grow, so the oldest release is always at the front
        if (!pending.empty() && tick < pending.back().first) {
            tick = pending.back().first;
        }
        pending.emplace_back(tick, slot);
    }

    /// Frees the slots whose work the GPU finished
    void Reclaim(uint64_t completed_tick) {
        while (!pending.empty() && pending.front().first <= completed_tick) {
            free_slots.push_back(pending.front().second);
            pending.pop_front();
        }
    }

    [[nodiscard]] uint32_t Capacity() const noexcept {
        return capacity;
    }

    /// Slots handed out and not yet free again, pending ones included
    [[nodiscard]] uint32_t Used() const noexcept {
        return next - first - static_cast<uint32_t>(free_slots.size());
    }

    [[nodiscard]] size_t PendingCount() const noexcept {
        return pending.size();
    }

    [[nodiscard]] bool HasPending() const noexcept {
        return !pending.empty();
    }

private:
    uint32_t capacity;
    uint32_t first;
    uint32_t next;
    std::vector<uint32_t> free_slots;
    std::deque<std::pair<uint64_t, uint32_t>> pending;
};

/// The slot of a key and whether its descriptor must be written first
struct SlotLookup {
    uint32_t slot{NULL_SLOT};
    bool write{};
};

/// Only unsent writes can be cancelled. Image and sampler slot numbers overlap.
template <class Writes>
void CancelImageWrites(Writes& writes, uint32_t slot) {
    if (slot != NULL_SLOT) {
        std::erase_if(writes, [slot](const typename Writes::value_type& write) {
            return write.binding < NUM_IMAGE_KINDS && write.slot == slot;
        });
    }
}

/// Slots of image views, keyed by the index of their id
class ImageSlots {
public:
    explicit ImageSlots(uint32_t capacity) : allocator{capacity} {}

    /// The slot of a view sampled as kind. write is true the first time the slot holds the view
    /// in that array. Without a free slot, the null one and a count of misses.
    [[nodiscard]] SlotLookup Acquire(uint32_t view_index, ImageKind kind) {
        if (view_index >= entries.size()) {
            entries.resize(static_cast<size_t>(view_index) + 1);
        }
        Entry& entry = entries[view_index];
        if (entry.slot == NULL_SLOT) {
            const std::optional<uint32_t> slot = allocator.Allocate();
            if (!slot) {
                ++misses;
                return SlotLookup{};
            }
            entry.slot = *slot;
            entry.written = 0;
        }
        const uint16_t bit = static_cast<uint16_t>(1U << static_cast<uint32_t>(kind));
        const bool write = (entry.written & bit) == 0;
        entry.written = static_cast<uint16_t>(entry.written | bit);
        return SlotLookup{.slot = entry.slot, .write = write};
    }

    /// The view is gone: its slot is free once the GPU finished the work up to tick
    void Release(uint32_t view_index, uint64_t tick) {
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

    void Reclaim(uint64_t completed_tick) {
        allocator.Reclaim(completed_tick);
    }

    [[nodiscard]] const SlotAllocator& Allocator() const noexcept {
        return allocator;
    }

    /// Acquisitions that found no slot left
    [[nodiscard]] uint64_t Misses() const noexcept {
        return misses;
    }

    /// True when the view holds a slot: Acquire allocates nothing
    [[nodiscard]] bool HasSlot(uint32_t view_index) const noexcept {
        return view_index < entries.size() && entries[view_index].slot != NULL_SLOT;
    }

    [[nodiscard]] uint32_t SlotOf(uint32_t view_index) const noexcept {
        return view_index < entries.size() ? entries[view_index].slot : NULL_SLOT;
    }

private:
    struct Entry {
        uint32_t slot{NULL_SLOT};
        /// Image arrays the descriptor was written in, one bit per ImageKind
        uint16_t written{};
    };

    std::vector<Entry> entries;
    SlotAllocator allocator;
    uint64_t misses{};
};

/// The host samplers a guest sampler resolves to, depending on the view it samples
enum class SamplerVariant : uint32_t {
    Guest,             ///< With the anisotropy the user added
    DefaultAnisotropy, ///< Without it, for views that cannot use it
    Integer,           ///< Without filtering and with integer borders, for integer views
};
inline constexpr size_t NUM_SAMPLER_VARIANTS = 3;

/// Slots of host samplers, one per variant in use of each guest sampler
class SamplerSlots {
public:
    explicit SamplerSlots(uint32_t capacity) : allocator{capacity} {}

    [[nodiscard]] SlotLookup Acquire(uint32_t sampler_index, SamplerVariant variant) {
        const size_t key =
            static_cast<size_t>(sampler_index) * NUM_SAMPLER_VARIANTS + static_cast<size_t>(variant);
        if (key >= slots.size()) {
            slots.resize(key + 1, NULL_SLOT);
        }
        uint32_t& slot = slots[key];
        if (slot != NULL_SLOT) {
            return SlotLookup{.slot = slot, .write = false};
        }
        const std::optional<uint32_t> allocated = allocator.Allocate();
        if (!allocated) {
            ++misses;
            return SlotLookup{};
        }
        slot = *allocated;
        return SlotLookup{.slot = slot, .write = true};
    }

    /// The sampler is gone: its host samplers are free once the work up to tick is done
    void Release(uint32_t sampler_index, uint64_t tick) {
        for (size_t variant = 0; variant < NUM_SAMPLER_VARIANTS; ++variant) {
            const size_t key = static_cast<size_t>(sampler_index) * NUM_SAMPLER_VARIANTS + variant;
            if (key < slots.size() && slots[key] != NULL_SLOT) {
                allocator.Release(slots[key], tick);
                slots[key] = NULL_SLOT;
            }
        }
    }

    void Reclaim(uint64_t completed_tick) {
        allocator.Reclaim(completed_tick);
    }

    [[nodiscard]] const SlotAllocator& Allocator() const noexcept {
        return allocator;
    }

    [[nodiscard]] uint64_t Misses() const noexcept {
        return misses;
    }

private:
    std::vector<uint32_t> slots;
    SlotAllocator allocator;
    uint64_t misses{};
};

/// Which path the sampled textures of graphics pipelines take
enum class Mode : uint8_t {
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
    uint32_t max_update_after_bind_sampled_images{};
    uint32_t max_update_after_bind_samplers{};
    uint32_t max_per_stage_update_after_bind_sampled_images{};
    uint32_t max_per_stage_update_after_bind_samplers{};
    uint32_t max_per_stage_update_after_bind_resources{};
    /// Descriptors every update-after-bind pool of the device can hold together
    uint32_t max_update_after_bind_descriptors_in_all_pools{};
};

/// Sizes of the global set
struct Capacity {
    /// Entries of each image array
    uint32_t images{};
    uint32_t samplers{};
};

/// Descriptors per array the global set needs at least to be worth using
constexpr uint32_t MIN_IMAGE_SLOTS = 4096;
constexpr uint32_t MIN_SAMPLER_SLOTS = 512;
/// The most it takes: views and samplers beyond these are rare enough to read the null slot
constexpr uint32_t WANTED_IMAGE_SLOTS = MAX_SLOTS;
constexpr uint32_t WANTED_SAMPLER_SLOTS = 4096;
/// Descriptors per stage left at least to the per-draw set of a pipeline: direct texture tables
/// take one descriptor per pool entry
constexpr uint32_t PER_DRAW_RESERVE = 16384;
/// Part of the device budget of update-after-bind descriptors left to other pools: the per-draw
/// pools are created update-after-bind too on MoltenVK
constexpr uint32_t OTHER_POOLS_SHARE_DIVISOR = 4;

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
    const auto room = [](uint32_t limit) noexcept { return limit > PER_DRAW_RESERVE ? limit - PER_DRAW_RESERVE : 0U; };
    const uint32_t image_limit = std::min({room(device.max_update_after_bind_sampled_images),
                                      room(device.max_per_stage_update_after_bind_sampled_images)});
    const uint32_t sampler_limit = std::min({room(device.max_update_after_bind_samplers),
                                        room(device.max_per_stage_update_after_bind_samplers)});
    const uint32_t all_pools = device.max_update_after_bind_descriptors_in_all_pools;
    const uint32_t resource_limit = std::min(room(device.max_per_stage_update_after_bind_resources),
                                        all_pools - all_pools / OTHER_POOLS_SHARE_DIVISOR);
    uint32_t images = std::min(WANTED_IMAGE_SLOTS, image_limit / NUM_IMAGE_KINDS);
    uint32_t samplers = std::min(WANTED_SAMPLER_SLOTS, sampler_limit);
    // Both kinds of descriptors count as resources of every stage
    const uint64_t total = uint64_t{images} * NUM_IMAGE_KINDS + samplers;
    if (total > resource_limit) {
        const uint64_t scale_images = resource_limit > samplers ? (resource_limit - samplers) / NUM_IMAGE_KINDS : 0;
        images = static_cast<uint32_t>(std::min<uint64_t>(images, scale_images));
    }
    if (images < MIN_IMAGE_SLOTS || samplers < MIN_SAMPLER_SLOTS) {
        return std::nullopt;
    }
    return Capacity{.images = images, .samplers = samplers};
}

/// Sampled descriptors per stage the per-draw set of a pipeline may take beside the global set.
/// Every graphics layout holds the global set, so the update-after-bind limits count both.
[[nodiscard]] inline uint32_t PerDrawRoom(const DeviceSupport& device, const Capacity& capacity) noexcept {
    const uint64_t images = uint64_t{capacity.images} * NUM_IMAGE_KINDS;
    const uint64_t samplers = capacity.samplers;
    const auto left = [](uint32_t limit, uint64_t used) noexcept {
        return limit > used ? static_cast<uint32_t>(limit - used) : 0U;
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
