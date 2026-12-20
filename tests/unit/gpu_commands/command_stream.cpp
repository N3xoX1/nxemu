// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include <memory>
#include <utility>

#include "yuzu_video_core/command_stream.h"
#include "yuzu_video_core/ir/buffer_access.h"

namespace {
using VideoCommon::IR::BufferCopy;
constexpr BufferCopy first{0, 64, 32};
constexpr BufferCopy adjacent{16, 96, 8};
constexpr BufferCopy overlap{95, 31, 64};
constexpr BufferCopy crossing{4095, 0, 2};
constexpr BufferCopy same_page{128, 256, 32};
static_assert(!first.Source().Conflicts(same_page.Destination()));
static_assert(first.Source().CoveringPages(4096, 8192).Conflicts(same_page.Destination()));
static_assert(crossing.Source().CoveringPages(4096, 8192).size == 8192);
static_assert(crossing.Source().CoveringPages(4096, 5000).size == 5000);
static_assert(!crossing.Source().CoveringPages(4096, 4096).Valid());
static_assert(!first.Source().CoveringPages(0, 4096).Valid());
static_assert(BufferCopy{UINT64_MAX - 1, 0, 1}.Source().CoveringPages(4096, UINT64_MAX).size == 4095);
static_assert(first.Destination().Fits(96));
static_assert(!first.Destination().Fits(95));
static_assert(!first.Source().Conflicts(adjacent.Source()));
static_assert(!first.Destination().Conflicts(adjacent.Destination()));
static_assert(first.Destination().Conflicts(overlap.Source()));
static_assert(first.Source().Conflicts(overlap.Destination()));
static_assert(first.Destination().Conflicts(overlap.Destination()));
static_assert(first.Source().Conflicts(BufferCopy{0, 0, 0}.Destination()));
static_assert(first.Source().Conflicts(BufferCopy{0, UINT64_MAX - 1, 4}.Destination()));
} // namespace

void Check(bool, const char*);

static void TestBufferCommands() {
    using Page = VideoCommon::CommandPage<void(unsigned*, unsigned*), 256>;
    VideoCommon::CommandRing<Page> ring;
    unsigned next{};
    unsigned uploads{};
    struct alignas(32) Draw {
        unsigned index;
        void operator()(unsigned* count, unsigned* uploaded) const {
            Check(reinterpret_cast<std::uintptr_t>(this) % alignof(Draw) == 0, "aligned operands");
            Check((*count)++ == index, "FIFO after ring wrap and growth");
            *uploaded += 2;
        }
    };
    for (unsigned i = 0; i < 128; ++i) {
        std::unique_ptr<Page> page = std::make_unique<Page>();
        Draw draw{i};
        Check(page->Record(draw), "first command fits");
        ring.Push(std::move(page));
        if (i < 25) {
            ring.Pop()->Execute({&next, &uploads});
        }
    }
    while (!ring.Empty()) {
        ring.Pop()->Execute({&next, &uploads});
    }
    Check(next == 128 && uploads == 256, "both command buffers reach the handler");

    std::shared_ptr<unsigned> owner = std::make_shared<unsigned>();
    {
        Page page;
        unsigned written{};
        for (;;) {
            const long before = owner.use_count();
            auto call = [token = owner](unsigned*, unsigned*) { ++*token; };
            if (!page.Record(call)) {
                Check(owner.use_count() == before + 1, "failed append preserves ownership");
                call(nullptr, nullptr);
                break;
            }
            ++written;
        }
        page.Execute({&next, &uploads});
        Check(written && *owner == written + 1 && owner.use_count() == 1 && page.Empty(),
              "full page executes and releases each command once");
        auto abandoned = [token = owner](unsigned*, unsigned*) { Check(false, "discarded command"); };
        Check(page.Record(abandoned), "reuse a drained page");
    }
    Check(owner.use_count() == 1, "abandoned page destroys captures without executing them");
}

void TestCommandStream() {
    TestBufferCommands();

    struct Batch {
        unsigned value;
        bool TryAppend(const Batch& next) {
            if (next.value != value + 1) {
                return false;
            }
            value = next.value;
            return true;
        }
        void operator()(unsigned* count, unsigned* result) const {
            ++*count;
            *result = 10 * *result + value;
        }
    };
    VideoCommon::CommandPage<void(unsigned*, unsigned*), 128> stream;
    unsigned count{};
    unsigned result{};
    Batch one{1}, two{2}, four{4}, five{5};
    Check(stream.RecordBatch(one) && stream.RecordBatch(two) && stream.RecordBatch(four),
          "merge adjacent compatible commands only");
    auto separator = [](unsigned*, unsigned* out) { *out *= 10; };
    Check(stream.Record(separator) && stream.RecordBatch(five), "intervening command splits batch");
    stream.Execute({&count, &result});
    Check(count == 3 && result == 2405, "batched commands keep order");
    Batch six{6};
    Check(stream.RecordBatch(six), "recycled page starts a fresh batch");
    stream.Execute({&count, &result});
    Check(count == 4 && result == 24056, "drained batch cannot be extended");

    struct VarHeader {
        std::uint64_t tag;
        std::uint32_t count;
        std::uint32_t pad{};
        bool CanAppend(const VarHeader& next) const noexcept {
            return tag == next.tag;
        }
        void operator()(unsigned* calls, unsigned* sum, const std::uint32_t* items,
                        size_t n) const {
            ++*calls;
            for (size_t i = 0; i < n; ++i) {
                *sum = *sum * 10 + items[i];
            }
        }
    };
    VideoCommon::CommandPage<void(unsigned*, unsigned*), 96> var_stream;
    unsigned var_calls{};
    unsigned var_sum{};
    Check(var_stream.RecordVariableBatch(VarHeader{1, 1}, std::uint32_t{1}, 3), "var first");
    Check(var_stream.RecordVariableBatch(VarHeader{1, 1}, std::uint32_t{2}, 3), "var second");
    Check(var_stream.RecordVariableBatch(VarHeader{1, 1}, std::uint32_t{3}, 3), "var third");
    // Reaches max_items=3 -> starts a new batch header in the same page.
    Check(var_stream.RecordVariableBatch(VarHeader{1, 1}, std::uint32_t{4}, 3), "var cap splits");
    // Different tag splits too; if page runs out of space, returns false without corrupting tail.
    const bool fit_other = var_stream.RecordVariableBatch(VarHeader{2, 1}, std::uint32_t{5}, 3);
    var_stream.Execute({&var_calls, &var_sum});
    if (fit_other) {
        Check(var_calls == 3 && var_sum == 12345, "variable batches preserve items and order");
    } else {
        Check(var_calls == 2 && var_sum == 1234, "page full leaves prior variable batches intact");
        Check(var_stream.RecordVariableBatch(VarHeader{2, 1}, std::uint32_t{5}, 3),
              "drained variable page accepts next batch");
        var_stream.Execute({&var_calls, &var_sum});
        Check(var_calls == 3 && var_sum == 12345, "variable batch resumes cleanly after drain");
    }

    // Metal passes a single mutable context across all pages in a batch.
    struct Encoder {
        Encoder() = default;
        Encoder(const Encoder&) = delete;
        unsigned value{};
    } encoder;
    using Page = VideoCommon::CommandPage<void(Encoder&), 128>;
    VideoCommon::CommandRing<Page> queue;
    std::unique_ptr<Page> page = std::make_unique<Page>();
    for (unsigned i = 0; i < 100; ++i) {
        auto draw = [index = std::make_unique<unsigned>(i)](Encoder& state) {
            Check(state.value++ == *index, "encoder state survives page boundaries");
        };
        if (!page->Record(draw)) {
            queue.Push(std::move(page));
            page = std::make_unique<Page>();
            Check(page->Record(draw), "move-only payload survives a failed append");
        }
    }
    const auto commit = [](Encoder& state) { state.value *= 2; };
    if (!page->Record(commit)) {
        queue.Push(std::move(page));
        page = std::make_unique<Page>();
        Check(page->Record(commit), "copy a const command to a fresh page");
    }
    queue.Push(std::move(page));
    while (!queue.Empty()) {
        queue.Pop()->Execute({encoder});
    }
    Check(encoder.value == 200, "encoder context is passed by reference");

    std::shared_ptr<unsigned> owner = std::make_shared<unsigned>();
    {
        VideoCommon::CommandRing<Page> pending;
        page = std::make_unique<Page>();
        auto abandoned = [token = owner](Encoder&) { ++*token; };
        Check(page->Record(abandoned), "record pending work");
        pending.Push(std::move(page));
    }
    Check(owner.use_count() == 1 && *owner == 0, "shutdown releases queued work without encoding");
}
