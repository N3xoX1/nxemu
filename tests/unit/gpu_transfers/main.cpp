// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <random>
#include <string_view>
#include <vector>

#include "../../common/paired_benchmark.h"
#include "yuzu_video_core/buffer_cache/copy_ranges.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/engines/execution_mask.h"
#include "yuzu_video_core/engines/register_changes.h"
#include "yuzu_video_core/buffer_writes.h"
#include "yuzu_video_core/command_stream.h"
#include "yuzu_video_core/renderer_metal/texel_view_cache.h"
#include "yuzu_video_core/texel_view_key.h"
#include "yuzu_video_core/texture_cache/image_view_info.h"
#include "yuzu_video_core/view_cache.h"

namespace {
using PairedBench::Check;
using PairedBench::Compare;
using Writes = VideoCommon::BufferWrites<uint64_t>;

using VideoCommon::BufferCopy;
using VideoCommon::ExtendCopy;
template <size_t Size>
using Page = VideoCommon::CommandPage<void(uint64_t*, uint64_t*), Size>;

namespace Changes = Tegra::Engines::RegisterChanges;

void CheckRegisterKernel(const char* name, Changes::Compare compare, bool benchmark) {
    std::array<uint32_t, 18> a{}, b{};
    for (uint32_t mask = 0; mask <= 0xffff; ++mask) {
        for (uint32_t j = 0; j < 16; ++j) {
            b[j + 2] = a[j + 1] ^ ((mask >> j & 1) << (j * 2 + 1));
        }
        Check(compare(a.data() + 1, b.data() + 2) == mask, name);
    }
    if (!benchmark) return;
    std::vector<uint32_t> words(16384);
    std::mt19937 rng{514};
    for (uint32_t& word : words) word = (rng() & 7) ? 0 : rng();
    const auto run = [&](Changes::Compare fn) {
        uint64_t sum = 0;
        for (size_t pass = 0; pass < 16; ++pass) {
            std::atomic_signal_fence(std::memory_order_seq_cst);
            for (size_t i = 0; i < words.size(); i += 16) sum += fn(words.data() + i, a.data());
        }
        return sum;
    };
    Compare(name, 16, words.size(), [&] { return run(Changes::Portable); },
            [&] { return run(compare); });
}

void TestRegisters(bool benchmark) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    CheckRegisterKernel("regs_neon", Changes::Neon, benchmark);
#elif defined(__x86_64__) || defined(_M_X64)
    CheckRegisterKernel("regs_sse2", Changes::Sse2, benchmark);
#endif
    Tegra::Engines::ExecutionMask methods;
    std::bitset<65535> linear;
    std::mt19937 rng{907};
    for (size_t i = 0; i < methods.size(); ++i) {
        if (rng() % 179 == 0) {
            methods[i] = true;
            linear[i] = true;
        }
    }
    for (size_t n : {1, 4, 16, 64, 256}) {
        std::vector<size_t> positions(8192);
        for (size_t& pos : positions) pos = rng() % (methods.size() - n + 1);
        const auto scan = [&](size_t i) {
            size_t j = 0;
            while (j < n && !linear[i + j]) ++j;
            return j;
        };
        for (size_t pos : positions) Check(scan(pos) == methods.PlainCount(pos, n), "method run");
        if (!benchmark) continue;
        Compare("methods", n, positions.size(), [&] {
            size_t sum = 0;
            for (size_t pos : positions) sum += scan(pos);
            return sum;
        }, [&] {
            size_t sum = 0;
            for (size_t pos : positions) sum += methods.PlainCount(pos, n);
            return sum;
        });
    }
}

void TestCopies() {
    constexpr uint64_t page = 4 << 20;
    BufferCopy last{0, 256, page};
    for (size_t i = 1; i < 16; ++i) {
        Check(ExtendCopy(last, {i * page, i * page + 256, page}), "merge tracker pages");
    }
    const uint64_t largest = 16 * page;
    Check(last.src_offset == 0 && last.dst_offset == 256 && last.size == largest, "merged copy");
    Check(!ExtendCopy(last, {largest + 4, largest + 256, 64}), "source hole");
    Check(!ExtendCopy(last, {largest, largest + 320, 64}), "staging padding");
    Check(!ExtendCopy(last, {largest - 4, largest + 252, 64}), "overlap");
    Check(!ExtendCopy(last, {largest, largest + 256, 0}), "empty");
    last = {~uint64_t{0} - 63, 0, 64};
    Check(!ExtendCopy(last, {0, 64, 64}), "offset wrap");
}

struct Collision {
    size_t value;
    size_t Hash() const { return 31; }
    bool operator==(const Collision&) const = default;
};

void TestViews() {
    VideoCommon::ViewCache<Collision> views;
    for (size_t pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < 300; ++i) {
            Check(views.Find(Collision{i}) == i, "view miss");
            views.Add({i});
            for (size_t j = 0; j <= i; ++j) {
                Check(views.Find(Collision{j}) == j, "collision or growth");
            }
        }
        views.Add({20});
        Check(views.Find(Collision{20}) == 20, "first matching ID");
        views.Clear();
        Check(views.Size() == 0 && views.Find(Collision{20}) == 0, "rescale");
    }
}

void TestBoundedViews(bool benchmark) {
    using Key = VideoCommon::TexelViewKey;
    struct View : Key {
        uint64_t handle;
    };
    Metal::TexelViewCache<uint64_t> cache;
    std::vector<View> linear;
    std::mt19937 rng{205};
    const auto lookup = [&](const Key& key) -> uint64_t {
        const std::vector<View>::iterator it = std::find(linear.begin(), linear.end(), key);
        if (it == linear.end()) return 0;
        if (it != linear.begin()) std::rotate(linear.begin(), it, it + 1);
        return linear.front().handle;
    };
    for (uint64_t i = 1; i < 8192; ++i) {
        const Key key{static_cast<uint32_t>(rng() % 96) * 4096, 4096, {}};
        const uint64_t expected = lookup(key);
        const uint64_t* hit = cache.Find(key);
        Check((hit ? *hit : 0) == expected, "bounded view hit or miss");
        if (!hit) {
            uint64_t retired = 0;
            cache.Insert(key, i, [&](uint64_t value) { retired = value; });
            Check(retired == (linear.size() == 64 ? linear.back().handle : 0), "LRU victim");
            if (retired) linear.pop_back();
            linear.insert(linear.begin(), {key, i});
        }
    }
    if (!benchmark) return;
    std::vector<Key> queries;
    for (size_t i = 0; i < 16384; ++i) queries.push_back(linear[rng() % linear.size()]);
    Compare("bounded_views", linear.size(), queries.size(), [&] {
        uint64_t sum = 0;
        for (const Key& key : queries) sum += lookup(key);
        return sum;
    }, [&] {
        uint64_t sum = 0;
        for (const Key& key : queries) sum += *cache.Find(key);
        return sum;
    });
}

struct TestBufferView : VideoCommon::TexelViewKey {
    // Match the two owned buffer views, keeping handles out of key comparisons.
    std::array<uint64_t, 4> handles{};
};

template <class Key>
void MeasureViews(const char* label, size_t count, Key make_key, bool benchmark) {
    using T = decltype(make_key(0));
    using View = std::conditional_t<std::is_same_v<T, VideoCommon::TexelViewKey>, TestBufferView, T>;
    VideoCommon::ViewCache<View> views;
    std::vector<View> linear;
    for (size_t i = 0; i < count; ++i) {
        linear.push_back(View{make_key(i)});
        views.Add(linear.back());
    }
    std::mt19937 rng{91};
    std::vector<T> queries;
    for (size_t i = 0; i < 8192; ++i) {
        const size_t index = rng() % (count * 2);
        queries.push_back(make_key(index));
        Check(views.Find(queries.back()) == std::min(count, index), "view lookup");
    }
    if (!benchmark) return;
    Compare(label, count, queries.size(), [&] {
        size_t sum = 0;
        for (const T& q : queries) {
            sum += std::find(linear.begin(), linear.end(), q) - linear.begin();
        }
        return sum;
    }, [&] {
        size_t sum = 0;
        for (const T& q : queries) sum += views.Find(q);
        return sum;
    });
}

void TestStream() {
    using Stream = Page<256>;
    std::shared_ptr<int> owner = std::make_shared<int>(17);
    {
        Stream stream;
        uint64_t main = 0, upload = 0;
        struct alignas(16) Aligned {
            uint64_t value;
            void operator()(uint64_t* dst, uint64_t*) const {
                Check((reinterpret_cast<uintptr_t>(this) & 15) == 0, "aligned command");
                *dst = value;
            }
        };
        Aligned initial{3};
        Check(stream.Record(initial), "first command");
        std::array<uint64_t, 4> regions{7, 9, 12, 14};
        auto copy = [owner, values = regions](uint64_t* dst, uint64_t* src) {
            Check(*dst == 3 && values.size() == 4 && values[0] == 7 && values[3] == 14,
                  "ordered region snapshot");
            *src = values[2] + *owner;
        };
        Check(stream.Record(copy), "record array");
        regions.fill(0);
        auto last = [p = std::make_unique<int>(13)](uint64_t* dst, uint64_t* src) { *dst = *src + *p; };
        Check(stream.Record(last), "move-only closure");
        std::array<uint64_t, 24> huge{};
        auto retry = [hold = owner, huge](uint64_t*, uint64_t*) { Check(false, "oversize"); };
        Check(!stream.Record(retry) && owner.use_count() == 3,
              "full page leaves the pending capture intact");
        stream.Execute({&main, &upload});
        Check(stream.Empty() && main == 42 && owner.use_count() == 2, "execute and destroy");
        auto add = [](uint64_t* dst, uint64_t*) { ++*dst; };
        size_t count = 0;
        while (stream.Record(add)) ++count;
        Check(count > 0 && !stream.Record(add), "chunk full");
        stream.Execute({&main, &upload});
        Check(main == 42 + count, "chunk reuse");
        auto fail = [owner](uint64_t*, uint64_t*) { throw 7; };
        auto skip = [owner](uint64_t*, uint64_t*) { Check(false, "discarded command ran"); };
        Check(stream.Record(fail) && stream.Record(skip), "failure sequence");
        try {
            stream.Execute({&main, &upload});
            Check(false, "throw propagated");
        } catch (int value) {
            Check(value == 7 && stream.Empty() && owner.use_count() == 2, "throw cleanup");
        }
        auto discard = [owner](uint64_t*, uint64_t*) { Check(false, "shutdown executed command"); };
        Check(stream.Record(discard), "pending at shutdown");
    }
    Check(owner.use_count() == 1, "shutdown destroys captures");
}

// Previous scheduler layout, one virtual call and a virtual destruction per record.
class LinkedStream {
    struct Command {
        virtual ~Command() = default;
        virtual void Execute(uint64_t*, uint64_t*) const = 0;
        Command* next = nullptr;
    };
    template <class F>
    struct Typed final : Command {
        explicit Typed(F&& fn_) : fn{std::move(fn_)} {}
        void Execute(uint64_t* a, uint64_t* b) const override { fn(a, b); }
        F fn;
    };
    alignas(16) std::byte bytes[32768];
    Command* first{};
    Command* last{};
    size_t used{};

public:
    template <class F>
    bool Record(F& fn) {
        using T = Typed<F>;
        used = Common::AlignUp(used, alignof(T));
        if (used + sizeof(T) > sizeof(bytes)) return false;
        T* current = new (bytes + used) T(std::move(fn));
        if (last) last->next = current;
        else first = current;
        last = current;
        used += sizeof(T);
        return true;
    }
    void ExecuteAll(uint64_t* main, uint64_t* upload) {
        while (first) {
            Command* command = first;
            first = first->next;
            command->Execute(main, upload);
            command->~Command();
        }
        last = nullptr;
        used = 0;
    }
};

template <class Stream>
uint64_t RunCommands(Stream& stream) {
    uint64_t a = 0, b = 0;
    for (size_t batch = 0; batch < 256; ++batch) {
        for (size_t i = 0; i < 256; ++i) {
            if (i % 3 == 0) {
                auto draw = [i, batch](uint64_t* x, uint64_t* y) { *x += *y ^ (batch + i); };
                Check(stream.Record(draw), "draw fits");
            } else {
                auto copy = [i](uint64_t* x, uint64_t* y) { *y += *x ^ i; };
                Check(stream.Record(copy), "copy fits");
            }
        }
        if constexpr (std::is_same_v<Stream, LinkedStream>) stream.ExecuteAll(&a, &b);
        else stream.Execute({&a, &b});
    }
    return a ^ b;
}

void MeasureCommands() {
    LinkedStream linked;
    Page<0x8000> packed;
    Compare("commands", 256, 256 * 256, [&] { return RunCommands(linked); },
            [&] { return RunCommands(packed); });
}

void TestWrites() {
    Writes writes;
    // The top hash bits collide for these distinct handles (inverse of the multiplier).
    constexpr uint64_t step = 0xf1de83e19937733dULL;
    static_assert(step * 0x9e3779b97f4a7c15ULL == 1);
    for (uint64_t stride : std::array<uint64_t, 3>{64, step, 0x100000000ULL}) {
        writes.Clear();
        writes.Mark(0);
        Check(!writes.Contains(0), "null write");
        for (uint64_t i = 1; i <= Writes::Limit; ++i) {
            Check(!writes.Contains(i * stride), "no false match before saturation");
            writes.Mark(i * stride);
            writes.Mark(i * stride);
            Check(writes.Contains(i * stride), "written buffer");
        }
        for (uint64_t i = 1; i <= Writes::Limit; ++i) {
            Check(writes.Contains(i * stride), "no missed dependency");
        }
        Check(!writes.Contains(1), "duplicate writes do not saturate");
        writes.Mark(1);
        Check(writes.Contains(7), "saturated context serializes");
        writes.Clear();
        Check(!writes.Contains(stride) && !writes.Contains(1), "context reset");
    }
    VideoCommon::BufferWrites<int*> pointers;
    int a{}, b{};
    pointers.Mark(&a);
    Check(pointers.Contains(&a) && !pointers.Contains(&b), "pointer handles");
}

void TestUsage() {
    constexpr size_t bytes = 4096 * 35;
    VideoCommon::UsageTracker usage{bytes};
    std::array<bool, bytes / 64> seen{};
    std::mt19937 rng{37};
    for (int frame = 0; frame < 128; ++frame) {
        usage.Reset();
        seen.fill(false);
        Check(!usage.IsUsed(0, bytes), "clear full range");
        for (size_t op = 0; op < 160; ++op) {
            const size_t start = rng() % bytes;
            const size_t size = std::min<size_t>(rng() % 9000, bytes - start);
            if (op % 5 == 0) {
                usage.Track(start, size);
                if (size) std::fill(seen.begin() + start / 64, seen.begin() + (start + size + 63) / 64, true);
            } else {
                const bool expected = size && std::any_of(seen.begin() + start / 64,
                    seen.begin() + (start + size + 63) / 64, [](bool bit) { return bit; });
                Check(usage.IsUsed(start, size) == expected, "usage oracle");
            }
        }
        usage.Track(bytes - 1, 1);
        Check(usage.IsUsed(bytes - 64, 1) && !usage.IsUsed(bytes, 0), "last block");
    }
}

void MeasureWrites(size_t count) {
    std::vector<uint64_t> linear;
    Writes writes;
    for (size_t i = 1; i <= count; ++i) {
        linear.push_back(i * 256);
        writes.Mark(linear.back());
    }
    std::vector<uint64_t> queries(32768);
    std::mt19937 rng{72};
    for (uint64_t& q : queries) q = (1 + rng() % (2 * count)) * 256;
    Compare("writes", count, queries.size(), [&] {
        size_t hits{};
        for (uint64_t q : queries) hits += std::find(linear.begin(), linear.end(), q) != linear.end();
        return hits;
    }, [&] {
        size_t hits{};
        for (uint64_t q : queries) hits += writes.Contains(q);
        return hits;
    });
}

void MeasureReset(size_t mib) {
    const size_t size = mib << 20;
    VideoCommon::UsageTracker tracker{size};
    std::vector<uint64_t> pages(size / 4096 + 1);
    constexpr size_t iterations = 512;
    Compare("reset_mib", mib, iterations, [&] {
        uint64_t sum = 0;
        for (size_t i = 0; i < iterations; ++i) {
            const size_t page = i % (size / 4096);
            pages[page] |= 1;
            std::atomic_signal_fence(std::memory_order_seq_cst);
            sum += pages[page];
            std::fill(pages.begin(), pages.end(), 0);
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        return sum;
    }, [&] {
        uint64_t sum = 0;
        for (size_t i = 0; i < iterations; ++i) {
            const size_t offset = (i * 4096) % size;
            tracker.Track(offset, 64);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            sum += tracker.IsUsed(offset, 64);
            tracker.Reset();
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        return sum;
    });
}
} // namespace

int main(int argc, char** argv) {
    TestCopies();
    TestViews();
    TestStream();
    TestWrites();
    TestUsage();
    const bool benchmark = argc > 1 && std::string_view{argv[1]} == "--benchmark";
    if (benchmark) {
        std::puts("case,count,before_ns,after_ns,speedup,checksum");
        MeasureCommands();
        for (size_t n : {1, 4, 16, 64}) MeasureWrites(n);
        for (size_t n : {1, 16, 128}) MeasureReset(n);
    }
    TestRegisters(benchmark);
    TestBoundedViews(benchmark);
    for (size_t n : {1, 8, 9, 16, 17, 64, 256}) {
        MeasureViews("image_views", n, [](uint32_t i) {
            VideoCommon::ImageViewInfo info{};
            info.range.base.layer = static_cast<int32_t>(i);
            return info;
        }, benchmark);
        MeasureViews("texel_views", n, [](uint32_t i) {
            return VideoCommon::TexelViewKey{i * 4096, 4096, {}};
        }, benchmark);
    }
}
