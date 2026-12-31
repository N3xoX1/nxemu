// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the Vulkan and Metal buffer runtimes share: the ring of prefetched uniforms, the copies kept
// for differential readbacks, the choice of path of an upload and the index conversions.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>
#include <vector>

#include "yuzu_video_core/buffer_cache/index_expansion.h"
#include "yuzu_video_core/buffer_cache/readback_shadow.h"
#include "yuzu_video_core/buffer_cache/uniform_prefetch_ring.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition);                      \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

using namespace VideoCommon;

namespace {

struct Timeline {
    uint64_t done{};
    uint64_t known{};
    void Refresh() {
        known = done;
    }
    bool IsFree(uint64_t tick) const {
        return tick <= known;
    }
};

void TestRing() {
    constexpr uint32_t size = 4096;
    UniformPrefetchRing<size> ring;
    Timeline timeline;
    uint32_t offset{};
    uint8_t* pointer{};
    CHECK(!ring.Allocate(64, offset, pointer, timeline)); // No memory

    std::vector<uint8_t> memory(size);
    ring.Initialize(memory, 64);
    CHECK(!ring.Allocate(0, offset, pointer, timeline));
    CHECK(!ring.Allocate(size / 8 + 1, offset, pointer, timeline));

    // Every allocation is aligned, whole, and overwrites nothing the GPU may still read
    std::mt19937 random{1};
    std::vector<uint64_t> owner(size); // Tick that last reads each byte
    uint64_t tick = 1;
    uint32_t refused = 0;
    for (int step = 0; step < 200000; ++step) {
        const uint32_t bytes = 1 + random() % (size / 8);
        if (ring.Allocate(bytes, offset, pointer, timeline)) {
            CHECK(offset % 64 == 0 && offset + bytes <= size && pointer == memory.data() + offset);
            for (uint32_t i = 0; i < bytes; ++i) {
                CHECK(owner[offset + i] <= timeline.done);
                owner[offset + i] = tick;
            }
        } else {
            ++refused;
            timeline.done = std::max(timeline.done, tick - 1);
        }
        if (random() % 3 == 0) {
            ring.Release(ring.Position(), tick);
            if (random() % 2 == 0) {
                ++tick;
            }
        }
        if (random() % 16 == 0 && timeline.done + 1 < tick) {
            ++timeline.done;
        }
    }
    CHECK(refused != 0 && refused < 150000);
}

void TestShadowBudget() {
    const std::shared_ptr<ReadbackShadowBudget> budget =
        std::make_shared<ReadbackShadowBudget>(uint64_t{16} * 1000);
    CHECK(budget->Fits(1000) && !budget->Fits(1001));
    {
        std::optional<ReadbackShadowLease> first = ReadbackShadowLease::Take(budget, 600);
        CHECK(first && !budget->Fits(401) && budget->Fits(400));
        CHECK(!ReadbackShadowLease::Take(budget, 401));
        const ReadbackShadow<int> shadow{std::move(*first), 7};
        CHECK(shadow.lease.Bytes() == 600 && !budget->Fits(401)); // Moved, not given back
    }
    CHECK(budget->Fits(1000));

    constexpr uint64_t mib = uint64_t{1} << 20;
    CHECK(SuitsDifferentialReadback({0, 0, mib}, mib));
    CHECK(!SuitsDifferentialReadback({0, 0, mib - 4}, mib));
    CHECK(!SuitsDifferentialReadback({2, 0, mib}, 2 * mib));
    CHECK(!SuitsDifferentialReadback({0, 0, 8 * mib + 4}, 16 * mib));
    CHECK(!SuitsDifferentialReadback({0, 0, mib}, 128 * mib + 1));
    CHECK(IsWordCopy({4, 8, 12}) && !IsWordCopy({4, 8, 13}) && !IsWordCopy({4, 9, 12}));
}

struct UsedBuffer {
    UsageTracker tracker{1 << 16};
    uint64_t SizeBytes() const {
        return 1 << 16;
    }
    bool IsRegionUsed(uint64_t offset, uint64_t size) const {
        return tracker.IsUsed(offset, size);
    }
};

void TestMoveAhead() {
    UsedBuffer buffer;
    buffer.tracker.Track(8192, 256);
    const std::vector<IR::BufferCopy> clear{{0, 0, 4096}, {4096, 16384, 4096}};
    const std::vector<IR::BufferCopy> used{{0, 0, 4096}, {4096, 8192, 64}};
    const std::vector<IR::BufferCopy> outside{{0, (1 << 16) - 64, 128}};
    CHECK(CanMoveUploadAhead(buffer, clear));
    CHECK(!CanMoveUploadAhead(buffer, used));
    CHECK(!CanMoveUploadAhead(buffer, outside));
}

/// The conversion as the shaders of both backends write it, one output index at a time.
uint32_t Reference(IndexExpansion expansion, uint32_t at, uint32_t count, bool last) {
    static constexpr uint32_t quads[]{0, 1, 2, 0, 2, 3};
    static constexpr uint32_t strips[]{0, 1, 3, 0, 3, 2};
    static constexpr uint32_t last_quads[]{0, 1, 3, 1, 2, 3};
    static constexpr uint32_t last_strips[]{0, 1, 3, 2, 0, 3};
    switch (expansion) {
    case IndexExpansion::Quads:
        return at / 6 * 4 + (last ? last_quads : quads)[at % 6];
    case IndexExpansion::QuadStrip:
        return at / 6 * 2 + (last ? last_strips : strips)[at % 6];
    case IndexExpansion::TriangleFan:
        return at % 3 == 0 ? 0 : at / 3 + at % 3;
    case IndexExpansion::LineLoop:
        return at % count;
    default:
        return at;
    }
}

template <typename T>
void TestExpansion(IndexExpansion expansion, uint32_t count) {
    std::mt19937 random{count};
    std::vector<uint8_t> bytes(count * sizeof(T) + 1);
    std::vector<T> indices(count);
    for (T& index : indices) {
        index = static_cast<T>(random());
    }
    std::memcpy(bytes.data() + 1, indices.data(), count * sizeof(T)); // Unaligned on purpose
    const uint32_t total = static_cast<uint32_t>(ExpandedIndexCount(expansion, count));
    for (bool last : {false, true}) {
        std::vector<uint32_t> out(total + 1, 0xDEADBEEF);
        ExpandGuestIndices(expansion, last, bytes.data() + 1, sizeof(T), count, 5, out.data());
        for (uint32_t i = 0; i < total; ++i) {
            const uint32_t from = Reference(expansion, i, count, last);
            CHECK(from < count && out[i] == indices[from] + 5u);
        }
        CHECK(out[total] == 0xDEADBEEF);
    }
}

void TestIndices() {
    for (const IndexExpansion expansion :
         {IndexExpansion::None, IndexExpansion::Quads, IndexExpansion::QuadStrip,
          IndexExpansion::TriangleFan, IndexExpansion::LineLoop}) {
        for (uint32_t count = 0; count < 40; ++count) {
            TestExpansion<uint8_t>(expansion, count);
            TestExpansion<uint16_t>(expansion, count);
            TestExpansion<uint32_t>(expansion, count);
        }
    }
    CHECK(ExpandedIndexCount(IndexExpansion::TriangleFan, 0xFFFFFFFF) == 12884901879u);

    const std::vector<uint8_t> narrow{0, 3, 0xFE, 0xFF, 3};
    std::vector<uint16_t> wide(5);
    WidenIndices(narrow, false, 0xFF, wide.data());
    CHECK((wide == std::vector<uint16_t>{0, 3, 0xFE, 0xFF, 3}));
    WidenIndices(narrow, true, 3, wide.data());
    CHECK((wide == std::vector<uint16_t>{0, 0xFFFF, 0xFE, 0xFF, 0xFFFF}));
}

} // namespace

int main() {
    TestRing();
    TestShadowBudget();
    TestMoveAhead();
    TestIndices();
    std::puts("PASS");
}
