// SPDX-License-Identifier: GPL-2.0-or-later
// Slots of the bindless global set (yuzu_video_core/bindings/bindless_slots.h): the allocator,
// deferred recycling, the per-kind descriptor writes, the sampler variants, the fallback when the
// device or the mode does not allow bindless, and a recycling fuzzer.
//
// The fuzzer models the GPU timeline: draws read the slots of the views they sample at the tick
// they are recorded in, views are erased while that work is pending, and the GPU completes ticks
// later. A slot that holds another view while a pending draw can still read the old one is a use
// after free; a draw that reads a slot whose descriptor was never written for its kind reads an
// unwritten descriptor.

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <utility>
#include <vector>

#include "yuzu_video_core/bindings/bindless_slots.h"

namespace {

using namespace VideoCommon::Bindless;

unsigned failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAILED: %s\n", what);
    }
}

enum class TextureType : uint32_t {
    Color1D,
    ColorArray1D,
    Color2D,
    ColorArray2D,
    Color3D,
    ColorCube,
    ColorArrayCube,
    Buffer,
    Color2DRect,
};

void TestKinds() {
    Check(KindOf(TextureType::Color1D, false) == ImageKind::e1D, "1D kind");
    Check(KindOf(TextureType::ColorArray1D, false) == ImageKind::e1DArray, "1D array kind");
    Check(KindOf(TextureType::Color2D, false) == ImageKind::e2D, "2D kind");
    Check(KindOf(TextureType::Color2DRect, false) == ImageKind::e2D, "a rect is sampled as 2D");
    Check(KindOf(TextureType::Color2D, true) == ImageKind::e2DMultisample, "2D MS kind");
    Check(KindOf(TextureType::ColorArray2D, true) == ImageKind::e2DArrayMultisample,
          "2D array MS kind");
    Check(KindOf(TextureType::Color3D, false) == ImageKind::e3D, "3D kind");
    Check(KindOf(TextureType::ColorCube, false) == ImageKind::Cube, "cube kind");
    Check(KindOf(TextureType::ColorArrayCube, false) == ImageKind::CubeArray, "cube array kind");
    Check(static_cast<uint32_t>(ImageKind::e2DArrayMultisample) + 1 == NUM_IMAGE_KINDS,
          "every kind has an array");
    Check(PackSlots(0x1234, 0x0056) == 0x00561234U, "slots pack image low, sampler high");
}

void TestAllocator() {
    SlotAllocator allocator{4};
    Check(allocator.Allocate() == 1U, "slot 0 is reserved for null descriptors");
    Check(allocator.Allocate() == 2U, "slots are handed out in order");
    Check(allocator.Allocate() == 3U, "last slot");
    Check(!allocator.Allocate(), "a full allocator hands out nothing");
    allocator.Release(2, 10);
    Check(!allocator.Allocate(), "a released slot waits for the GPU");
    allocator.Reclaim(9);
    Check(!allocator.Allocate(), "not before its tick is complete");
    allocator.Reclaim(10);
    Check(allocator.Allocate() == 2U, "reused once its tick is complete");
    Check(allocator.Used() == 3, "three slots in use");

    SlotAllocator capped{0x20000};
    Check(capped.Capacity() == MAX_SLOTS, "capacity is capped to 16-bit slots");

    SlotAllocator order{8};
    const uint32_t a = *order.Allocate();
    const uint32_t b = *order.Allocate();
    order.Release(a, 5);
    order.Release(b, 3);
    order.Reclaim(4);
    Check(order.HasPending(), "a release with an older tick waits behind the newer one");
    order.Reclaim(5);
    Check(!order.HasPending(), "both released once the newer tick is complete");
}

void TestImageSlots() {
    ImageSlots slots{3};
    const SlotLookup first = slots.Acquire(7, ImageKind::e2D);
    Check(first.slot == 1 && first.write, "a new view takes a slot and writes its descriptor");
    const SlotLookup again = slots.Acquire(7, ImageKind::e2D);
    Check(again.slot == 1 && !again.write, "the same kind is written once");
    const SlotLookup array = slots.Acquire(7, ImageKind::e2DArray);
    Check(array.slot == 1 && array.write, "another kind writes the same slot in its own array");
    const SlotLookup other = slots.Acquire(3, ImageKind::e2D);
    Check(other.slot == 2 && other.write, "another view takes another slot");
    const SlotLookup full = slots.Acquire(9, ImageKind::e2D);
    Check(full.slot == NULL_SLOT && !full.write && slots.Misses() == 1,
          "without a free slot, the null one and a miss");
    slots.Release(7, 20);
    const SlotLookup waiting = slots.Acquire(9, ImageKind::e2D);
    Check(waiting.slot == NULL_SLOT, "the released slot is not reused before the GPU is done");
    slots.Reclaim(20);
    const SlotLookup reused = slots.Acquire(9, ImageKind::e2D);
    Check(reused.slot == 1 && reused.write, "reused once the GPU is done");
    const SlotLookup reused_array = slots.Acquire(9, ImageKind::e2DArray);
    Check(reused_array.write, "a reused slot writes every kind again");
    Check(slots.SlotOf(7) == NULL_SLOT, "the erased view has no slot");
    slots.Release(1000, 30);
    Check(!slots.Allocator().HasPending(), "releasing an unknown view does nothing");
}

void TestSamplerSlots() {
    SamplerSlots slots{4};
    const SlotLookup aniso = slots.Acquire(5, SamplerVariant::Guest);
    const SlotLookup plain = slots.Acquire(5, SamplerVariant::DefaultAnisotropy);
    Check(aniso.write && plain.write && aniso.slot != plain.slot,
          "the host samplers of a guest sampler have their own slot");
    Check(!slots.Acquire(5, SamplerVariant::Guest).write, "a sampler is written once");
    slots.Release(5, 8);
    slots.Reclaim(8);
    const SlotLookup again = slots.Acquire(6, SamplerVariant::Guest);
    Check(again.write && (again.slot == aniso.slot || again.slot == plain.slot),
          "released sampler slots are reused once the GPU is done");
}

DeviceSupport Desktop() {
    return DeviceSupport{
        .sampled_image_update_after_bind = true,
        .partially_bound = true,
        .update_unused_while_pending = true,
        .sampled_image_array_non_uniform_indexing = true,
        .runtime_descriptor_array = true,
        .max_update_after_bind_sampled_images = 1048576,
        .max_update_after_bind_samplers = 1048576,
        .max_per_stage_update_after_bind_sampled_images = 1048576,
        .max_per_stage_update_after_bind_samplers = 1048576,
        .max_per_stage_update_after_bind_resources = 4294967295U,
        .max_update_after_bind_descriptors_in_all_pools = 4294967295U,
    };
}

void TestFallback() {
    Check(ParseMode(nullptr) == Mode::Auto, "no variable is auto");
    Check(ParseMode("0") == Mode::Off, "0 forces the old path");
    Check(ParseMode("1") == Mode::On, "1 asks for bindless");
    Check(ParseMode("") == Mode::Auto && ParseMode("2") == Mode::Auto &&
              ParseMode("10") == Mode::Auto,
          "other values are auto");

    const std::optional<Capacity> desktop = ChooseCapacity(Desktop());
    Check(desktop && desktop->images == WANTED_IMAGE_SLOTS &&
              desktop->samplers == WANTED_SAMPLER_SLOTS,
          "a desktop device takes the wanted sizes");
    Check(!Resolve(Mode::Off, Desktop()), "Off never uses bindless");
    Check(Resolve(Mode::On, Desktop()).has_value(), "On uses bindless on a capable device");

    const auto without = [](bool DeviceSupport::*feature) {
        DeviceSupport device = Desktop();
        device.*feature = false;
        return device;
    };
    for (bool DeviceSupport::*feature :
         {&DeviceSupport::sampled_image_update_after_bind, &DeviceSupport::partially_bound,
          &DeviceSupport::update_unused_while_pending,
          &DeviceSupport::sampled_image_array_non_uniform_indexing,
          &DeviceSupport::runtime_descriptor_array}) {
        Check(!Resolve(Mode::On, without(feature)), "a missing feature falls back, even when forced");
        Check(!Resolve(Mode::Auto, without(feature)), "a missing feature falls back");
    }

    DeviceSupport small = Desktop();
    small.max_per_stage_update_after_bind_sampled_images = 500000;
    const std::optional<Capacity> scaled = ChooseCapacity(small);
    Check(scaled && uint64_t{scaled->images} * NUM_IMAGE_KINDS + PER_DRAW_RESERVE <= 500000,
          "per-stage limits leave room for the per-draw set");

    DeviceSupport resources = Desktop();
    resources.max_per_stage_update_after_bind_resources = 200000;
    const std::optional<Capacity> limited = ChooseCapacity(resources);
    Check(limited && uint64_t{limited->images} * NUM_IMAGE_KINDS + limited->samplers +
                             PER_DRAW_RESERVE <= 200000,
          "the resource limit counts images and samplers");

    DeviceSupport set_limit = Desktop();
    set_limit.max_update_after_bind_sampled_images = 300000;
    const std::optional<Capacity> per_set = ChooseCapacity(set_limit);
    Check(per_set && uint64_t{per_set->images} * NUM_IMAGE_KINDS + PER_DRAW_RESERVE <= 300000,
          "per-set limits leave room for the per-draw set");

    // The minimum Vulkan allows: the pool must not take the whole device budget
    DeviceSupport pools = Desktop();
    pools.max_update_after_bind_descriptors_in_all_pools = 500000;
    const std::optional<Capacity> pooled = ChooseCapacity(pools);
    Check(pooled && uint64_t{pooled->images} * NUM_IMAGE_KINDS + pooled->samplers <=
                        500000 - 500000 / OTHER_POOLS_SHARE_DIVISOR,
          "the global pool fits the update-after-bind budget of all pools");
    pools.max_update_after_bind_descriptors_in_all_pools = 0;
    Check(!ChooseCapacity(pools), "no update-after-bind budget falls back");

    // Every graphics layout holds the global set: what it leaves bounds the per-draw sets
    const auto fits = [](const DeviceSupport& device) {
        const std::optional<Capacity> capacity = ChooseCapacity(device);
        if (!capacity) {
            return false;
        }
        const uint64_t room = PerDrawRoom(device, *capacity);
        const uint64_t images = uint64_t{capacity->images} * NUM_IMAGE_KINDS + room;
        const uint64_t samplers = uint64_t{capacity->samplers} + room;
        return room >= PER_DRAW_RESERVE &&
               images <= device.max_per_stage_update_after_bind_sampled_images &&
               images <= device.max_update_after_bind_sampled_images &&
               samplers <= device.max_per_stage_update_after_bind_samplers &&
               samplers <= device.max_update_after_bind_samplers &&
               uint64_t{capacity->images} * NUM_IMAGE_KINDS + capacity->samplers + room <=
                   device.max_per_stage_update_after_bind_resources;
    };
    pools.max_update_after_bind_descriptors_in_all_pools = 500000;
    Check(fits(Desktop()) && fits(small) && fits(resources) && fits(set_limit) && fits(pools),
          "the global set and the room left to a pipeline fit every limit");
    DeviceSupport moltenvk = Desktop();
    moltenvk.max_update_after_bind_sampled_images = 500000;
    moltenvk.max_per_stage_update_after_bind_sampled_images = 500000;
    moltenvk.max_update_after_bind_samplers = 500000;
    moltenvk.max_per_stage_update_after_bind_samplers = 500000;
    moltenvk.max_per_stage_update_after_bind_resources = 500000;
    moltenvk.max_update_after_bind_descriptors_in_all_pools = 1000000;
    Check(fits(moltenvk), "a 500000 descriptor device keeps room for direct tables");
    Check(PerDrawRoom(Desktop(), *desktop) == 1048576 - WANTED_IMAGE_SLOTS * NUM_IMAGE_KINDS,
          "the room is what the global set leaves");

    DeviceSupport tiny = Desktop();
    tiny.max_per_stage_update_after_bind_sampled_images = 8192;
    Check(!ChooseCapacity(tiny), "a device without room for enough slots falls back");
    DeviceSupport few_samplers = Desktop();
    few_samplers.max_update_after_bind_samplers = 256;
    Check(!ChooseCapacity(few_samplers), "too few samplers falls back");
}

void TestRecyclingFuzz() {
    std::mt19937 rng{1234};
    constexpr uint32_t CAPACITY = 64;
    ImageSlots slots{CAPACITY};
    // What each slot holds in each array, as the GPU will read it
    std::vector<std::array<int, NUM_IMAGE_KINDS>> descriptors(
        CAPACITY, std::array<int, NUM_IMAGE_KINDS>{});
    for (std::array<int, NUM_IMAGE_KINDS>& kinds : descriptors) {
        kinds.fill(-1);
    }
    struct Read {
        uint32_t slot;
        ImageKind kind;
        int view;
    };
    // Reads of work recorded at each tick, checked when the GPU runs it
    std::map<uint64_t, std::vector<Read>> pending;
    std::set<int> live_views;
    std::vector<int> erased;
    int next_view = 0;
    uint64_t tick = 1;
    uint64_t completed = 0;
    uint64_t draws = 0;
    uint64_t recycled = 0;
    uint64_t misses_before = 0;
    for (int step = 0; step < 200000; ++step) {
        const uint32_t action = rng() % 100;
        if (action < 55 || live_views.empty()) {
            int view;
            if (live_views.empty() || rng() % 8 == 0) {
                view = next_view++;
                live_views.insert(view);
            } else {
                std::set<int>::iterator it = live_views.begin();
                std::advance(it, rng() % live_views.size());
                view = *it;
            }
            const ImageKind kind = static_cast<ImageKind>(rng() % NUM_IMAGE_KINDS);
            const SlotLookup lookup = slots.Acquire(static_cast<uint32_t>(view), kind);
            if (lookup.slot == NULL_SLOT) {
                continue;
            }
            if (lookup.write) {
                // Written before the draw is recorded. A write over a descriptor a pending
                // draw reads would be a race.
                for (const std::pair<const uint64_t, std::vector<Read>>& work : pending) {
                    for (const Read& read : work.second) {
                        if (read.slot == lookup.slot && read.kind == kind && read.view != view) {
                            Check(false, "fuzz: a descriptor was rewritten under pending work");
                        }
                    }
                }
                descriptors[lookup.slot][static_cast<uint32_t>(kind)] = view;
            }
            Check(descriptors[lookup.slot][static_cast<uint32_t>(kind)] == view,
                  "fuzz: a draw reads the descriptor of its own view");
            pending[tick].push_back(Read{lookup.slot, kind, view});
            ++draws;
        } else if (action < 70) {
            std::set<int>::iterator it = live_views.begin();
            std::advance(it, rng() % live_views.size());
            const int view = *it;
            live_views.erase(it);
            slots.Release(static_cast<uint32_t>(view), tick);
        } else if (action < 85) {
            ++tick;
        } else {
            // The GPU completes some submitted ticks and runs their draws
            const uint64_t target = std::min<uint64_t>(tick - 1, completed + 1 + rng() % 3);
            for (std::map<uint64_t, std::vector<Read>>::iterator it = pending.begin();
                 it != pending.end() && it->first <= target;) {
                for (const Read& read : it->second) {
                    Check(descriptors[read.slot][static_cast<uint32_t>(read.kind)] == read.view,
                          "fuzz: the GPU reads the descriptor the draw was recorded with");
                }
                it = pending.erase(it);
            }
            if (target > completed) {
                completed = target;
            }
            const size_t before = slots.Allocator().PendingCount();
            slots.Reclaim(completed);
            recycled += before - slots.Allocator().PendingCount();
        }
        misses_before = slots.Misses();
    }
    Check(draws > 50000 && recycled > 1000, "fuzz: slots were recycled often enough");
    std::printf("recycling fuzz: %llu draws, %llu slots recycled, %llu misses\n",
                static_cast<unsigned long long>(draws), static_cast<unsigned long long>(recycled),
                static_cast<unsigned long long>(misses_before));
}

} // namespace

int main() {
    TestKinds();
    TestAllocator();
    TestImageSlots();
    {
        ImageSlots images{8};
        const uint32_t slot = images.Acquire(3, ImageKind::e2D).slot;
        struct Write {
            uint32_t binding;
            uint32_t slot;
        };
        std::vector<Write> writes{{0, slot}, {1, slot}, {NUM_IMAGE_KINDS, slot},
                                  {0, NULL_SLOT}, {1, slot + 1}};
        CancelImageWrites(writes, images.SlotOf(4));
        CancelImageWrites(writes, images.SlotOf(3));
        images.Release(3, 5);
        Check(writes.size() == 3 && writes[0].binding == NUM_IMAGE_KINDS &&
                  writes[1].slot == NULL_SLOT && writes[2].slot == slot + 1,
              "immediate delete cancels every pending kind and preserves unrelated writes");
    }
    TestSamplerSlots();
    TestFallback();
    TestRecyclingFuzz();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("bindless slot tests passed");
    return 0;
}
