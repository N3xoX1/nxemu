// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The common staging buffer pool with the rules of each backend, driven at random. Memory lent to
// a caller must not be lent again or freed before the GPU has completed the commands that use it.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <vector>

#include "yuzu_video_core/staging_buffer_pool.h"

namespace {

constexpr size_t STREAM_BYTES = size_t{64} << 10;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition && failures++ < 20) {
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

enum class Usage : uint32_t { DeviceLocal, Upload, Download, Stream };

class Semaphore {
public:
    uint64_t KnownGpuTick() const noexcept {
        return known;
    }
    void Refresh() noexcept {
        known = std::max(known, completed);
    }

    uint64_t known = 0;
    uint64_t completed = 0;
};

class Scheduler {
public:
    uint64_t CurrentTick() const noexcept {
        return current;
    }
    bool IsFree(uint64_t tick) const noexcept {
        return semaphore.known >= tick;
    }
    uint64_t Flush() {
        return current++;
    }
    void Wait(uint64_t tick) {
        semaphore.completed = std::max(semaphore.completed, tick);
        semaphore.Refresh();
    }
    void Finish() {
        Wait(Flush());
    }
    Semaphore& GetMasterSemaphore() const noexcept {
        return semaphore;
    }

    uint64_t current = 1;
    mutable Semaphore semaphore;
};

struct Block {
    explicit Block(size_t size_) : size{size_} {}
    size_t size;
};

struct Ref {
    const Block* block;
    size_t offset;
    size_t size;
    Usage usage;
    uint32_t log2_level;
    uint64_t index;
};

constexpr uint64_t NOT_RECORDED = std::numeric_limits<uint64_t>::max();

/// Memory the test holds, and the tick of the last command that uses it
struct Loan {
    Ref ref;
    size_t used;
    bool deferred;
    uint64_t tick = NOT_RECORDED;
};

struct World {
    std::vector<Loan> loans;
    size_t live_bytes = 0;
    size_t max_live_bytes = 0;
    size_t allocations = 0;
    size_t frees_this_frame = 0;
    size_t refused = 0;
    const Scheduler* scheduler = nullptr;
};
World world;

/// What the GPU has completed, whether the scheduler knows about it yet or not
bool IsInUse(const Loan& loan) {
    return loan.deferred || loan.tick == NOT_RECORDED ||
           loan.tick > world.scheduler->semaphore.completed;
}

struct BlockDeleter {
    void operator()(const Block* block) const {
        for (const Loan& loan : world.loans) {
            Check(loan.ref.block != block || !IsInUse(loan), "freed a buffer still in use");
        }
        delete block;
    }
};
using Buffer = std::unique_ptr<const Block, BlockDeleter>;

struct VulkanRules {
    using Mutex = VideoCommon::NullMutex;
    static constexpr uint64_t TICK_MARGIN = 0;
    static constexpr uint64_t IDLE_FRAMES = 60;
    static constexpr uint64_t LARGE_IDLE_FRAMES = 30;
    static constexpr size_t MAX_FREES_PER_FRAME = std::numeric_limits<size_t>::max();
};

struct MetalRules {
    using Mutex = std::mutex;
    static constexpr uint64_t TICK_MARGIN = 1;
    static constexpr uint64_t IDLE_FRAMES = 36;
    static constexpr uint64_t LARGE_IDLE_FRAMES = 30;
    static constexpr size_t MAX_FREES_PER_FRAME = 3;
};

template <typename Rules>
struct Traits : Rules {
    using Buffer = ::Buffer;
    using Ref = ::Ref;
    using Usage = ::Usage;
    using Scheduler = ::Scheduler;
};

template <typename Rules>
class Pool final : public VideoCommon::StagingBufferPool<Pool<Rules>, Traits<Rules>> {
    using Base = VideoCommon::StagingBufferPool<Pool<Rules>, Traits<Rules>>;
    friend Base;

public:
    explicit Pool(Scheduler& scheduler) : Base{scheduler} {
        this->SetStreamBuffer(Buffer{new Block{STREAM_BYTES}}, stream_memory, STREAM_BYTES);
    }

    const Block* StreamBlock() const {
        return this->GetStream().get();
    }

    bool integrated = false;

private:
    Buffer Allocate(size_t bytes, Usage, std::span<uint8_t>& mapped) {
        if (world.live_bytes + bytes > world.max_live_bytes) {
            ++world.refused;
            return nullptr;
        }
        world.live_bytes += bytes;
        ++world.allocations;
        mapped = {};
        return Buffer{new Block{bytes}};
    }
    void OnFree(Buffer& buffer) {
        world.live_bytes -= buffer->size;
        ++world.frees_this_frame;
    }
    Ref MakeRef(const Buffer& buffer, size_t offset, std::span<uint8_t> mapped, Usage usage, uint32_t log2,
                uint64_t index) {
        return {buffer.get(), offset, mapped.empty() ? buffer->size : mapped.size(),
                usage,        log2,   index};
    }
    [[noreturn]] void ThrowOutOfMemory(size_t, Usage) {
        std::fprintf(stderr, "FAIL: out of memory\n");
        std::exit(1);
    }
    bool SharesSystemMemory() const {
        return integrated;
    }

    std::vector<uint8_t> stream_memory = std::vector<uint8_t>(STREAM_BYTES);
};

template <typename Rules>
class Run {
public:
    Run(uint32_t seed, bool integrated) : random{seed} {
        world.scheduler = &scheduler;
        pool.integrated = integrated;
        // The first runs out of memory, the second goes over the budget
        world.max_live_bytes = size_t{integrated ? 1024u : 40u} << 20;
        max_size_log2 = integrated ? 26 : 22;
    }

    size_t BudgetSubmits() const {
        return budget_submits;
    }

    void Go(size_t steps) {
        for (size_t step = 0; step < steps; ++step) {
            Step();
        }
        EndAll();
        Check(streamed > steps / 20, "the stream buffer was hardly used");
        // Nothing is asked for: everything ends up freed, a few buffers per frame
        for (size_t frame = 0; frame < 4096; ++frame) {
            Frame();
        }
        Check(world.live_bytes == 0, "idle buffers are kept for ever");
    }

private:
    size_t Pick(size_t count) {
        return std::uniform_int_distribution<size_t>{0, count - 1}(random);
    }

    void Step() {
        switch (Pick(16)) {
        default:
            Take(1 + Pick(STREAM_BYTES / 16), Usage::Upload, false);
            break;
        case 9:
            Take(size_t{1} << (max_size_log2 - Pick(12)), static_cast<Usage>(Pick(4)), false);
            break;
        case 10:
            Take(1 + Pick(size_t{1} << 20), Usage::Download, true);
            break;
        case 11:
            // At a pass boundary, with commands not recorded yet when the backend allows it
            if (Rules::TICK_MARGIN == 0 || flushed_since_request) {
                RecordAll();
            }
            scheduler.Flush();
            flushed_since_request = true;
            break;
        case 12:
            CompleteSome();
            break;
        case 13:
            GiveBack();
            break;
        case 14:
            Frame();
            break;
        case 15:
            if (Pick(200) == 0) {
                // Out of memory: the caller may hold loans it has not recorded yet
                pool.ReleaseMemory();
            } else if (pool.IsOverBudget()) {
                RecordAll();
                pool.SubmitAndRelease();
                ++budget_submits;
            }
            break;
        }
        if (Pick(3) == 0) {
            RecordAll();
        }
    }

    void Take(size_t size, Usage usage, bool deferred) {
        if (deferred_bytes > (size_t{16} << 20)) {
            return;
        }
        // Room for it once the GPU has completed everything recorded
        if (unrecorded_bytes > (size_t{4} << max_size_log2)) {
            RecordAll();
        }
        const Ref ref = pool.Request(size, usage, deferred);
        DropCompleted();
        Check(ref.size >= size, "lent less than asked for");
        const bool is_stream = ref.block == pool.StreamBlock();
        Check(!is_stream || (!deferred && ref.offset % 256 == 0), "bad stream loan");
        Check(ref.offset + ref.size <= (is_stream ? STREAM_BYTES : ref.block->size),
              "lent memory past the end of the buffer");
        for (const Loan& loan : world.loans) {
            const bool overlaps = loan.ref.block == ref.block &&
                                  loan.ref.offset < ref.offset + size &&
                                  ref.offset < loan.ref.offset + loan.used;
            Check(!overlaps, "lent memory still in use");
        }
        world.loans.push_back({ref, size, deferred});
        streamed += is_stream;
        deferred_bytes += deferred ? ref.size : 0;
        unrecorded_bytes += is_stream ? 0 : ref.size;
        if (!has_unrecorded) {
            has_unrecorded = true;
            flushed_since_request = false;
        }
    }

    void RecordAll() {
        for (Loan& loan : world.loans) {
            if (loan.tick == NOT_RECORDED) {
                loan.tick = scheduler.CurrentTick();
            }
        }
        has_unrecorded = false;
        flushed_since_request = false;
        unrecorded_bytes = 0;
    }

    void DropCompleted() {
        std::erase_if(world.loans, [](const Loan& loan) { return !IsInUse(loan); });
    }

    void CompleteSome() {
        const uint64_t last = scheduler.current - 1;
        const uint64_t pending = last - scheduler.semaphore.completed;
        scheduler.semaphore.completed += Pick(pending + 1);
        if (Pick(2) == 0) {
            scheduler.semaphore.Refresh();
        }
        DropCompleted();
    }

    void GiveBack() {
        RecordAll();
        for (Loan& loan : world.loans) {
            if (!loan.deferred || Pick(2) == 0) {
                continue;
            }
            deferred_bytes -= loan.ref.size;
            loan.deferred = false;
            if (loan.tick <= scheduler.semaphore.completed && Pick(2) == 0) {
                pool.FreeCompleted(loan.ref);
            } else {
                pool.FreeDeferred(loan.ref);
            }
        }
        DropCompleted();
    }

    void Frame() {
        world.frees_this_frame = 0;
        pool.TickFrame();
        Check(world.frees_this_frame <= Rules::MAX_FREES_PER_FRAME, "freed too much in a frame");
    }

    void EndAll() {
        RecordAll();
        for (Loan& loan : world.loans) {
            if (loan.deferred) {
                pool.FreeDeferred(loan.ref);
                loan.deferred = false;
            }
        }
        scheduler.Flush();
        scheduler.Finish();
        DropCompleted();
        Check(world.loans.empty(), "loans left");
    }

    std::mt19937 random;
    Scheduler scheduler;
    Pool<Rules> pool{scheduler};
    size_t max_size_log2 = 0;
    size_t streamed = 0;
    size_t budget_submits = 0;
    size_t deferred_bytes = 0;
    size_t unrecorded_bytes = 0;
    bool has_unrecorded = false;
    bool flushed_since_request = false;
};

} // Anonymous namespace

int main() {
    size_t budget_submits = 0;
    const auto go = [&budget_submits](auto&& run) {
        run.Go(20000);
        budget_submits += run.BudgetSubmits();
    };
    for (uint32_t seed = 1; seed <= 40; ++seed) {
        go(Run<VulkanRules>{seed, seed % 2 == 0});
        go(Run<MetalRules>{seed, seed % 2 == 0});
    }
    std::printf("%zu allocations, %zu refused, %zu submissions to stay within the budget\n",
                world.allocations, world.refused, budget_submits);
    Check(world.refused != 0, "the pool never ran out of memory");
    Check(budget_submits != 0, "the pool never went over the budget");
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::puts("staging pool model: all checks passed");
    return 0;
}
