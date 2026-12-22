#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/upload_order_tracker.h"

namespace {

using Tracker = Vulkan::UploadOrderTracker<std::uint64_t>;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

void TestRanges() {
    Tracker tracker;
    Check(!tracker.Overlaps(1, 0, 64), "nothing overlaps an empty tracker");
    tracker.Add(1, 64, 128);
    Check(!tracker.Overlaps(1, 0, 64), "a range that ends where another begins");
    Check(!tracker.Overlaps(1, 128, 192), "a range that begins where another ends");
    Check(tracker.Overlaps(1, 127, 129), "one byte in common");
    Check(tracker.Overlaps(1, 0, 256), "a range around another");
    Check(!tracker.Overlaps(2, 64, 128), "the same range of another buffer");
    Check(!tracker.Overlaps(1, 100, 100), "an empty range");

    // A gap between two ranges stays free until it is written
    tracker.Add(1, 256, 320);
    Check(!tracker.Overlaps(1, 128, 256), "the gap is free");
    tracker.Add(1, 128, 256);
    Check(tracker.Overlaps(1, 200, 201), "the filled gap is written");
    Check(!tracker.Overlaps(1, 320, 384), "the end does not move");

    tracker.Reset();
    Check(!tracker.Overlaps(1, 64, 128), "a reset forgets the writes");
    tracker.Add(1, 0, 4);
    Check(!tracker.Overlaps(1, 64, 128), "ranges from before a reset do not come back");
}

// Compares with one flag per block, with overlapping writes too: copies of one upload can overlap
void TestFuzz() {
    constexpr std::size_t Blocks = 256;
    constexpr std::uint64_t BlockSize = 16;
    std::mt19937 random{974};
    Tracker tracker;
    std::map<std::uint64_t, std::vector<bool>> written;
    for (int step = 0; step < 400'000; ++step) {
        if (random() % 512 == 0) {
            tracker.Reset();
            written.clear();
        }
        // More buffers than the first hash table holds, with handles that look like addresses
        const std::uint64_t handle = 0x1000 + std::uint64_t{random() % 200} * 0x40;
        const std::size_t begin = random() % Blocks;
        const std::size_t end = begin + random() % (Blocks - begin + 1) % 24;
        std::vector<bool>& blocks = written.try_emplace(handle, Blocks, false).first->second;
        bool expected = false;
        for (std::size_t block = begin; block < end; ++block) {
            expected |= blocks[block];
        }
        if (tracker.Overlaps(handle, begin * BlockSize, end * BlockSize) != expected) {
            Check(false, "the tracker agrees with one flag per block");
            return;
        }
        if (random() % 3 != 0) {
            tracker.Add(handle, begin * BlockSize, end * BlockSize);
            for (std::size_t block = begin; block < end; ++block) {
                blocks[block] = true;
            }
        }
    }
}

} // namespace

int main() {
    TestRanges();
    TestFuzz();
    if (failures == 0) {
        std::puts("upload order tests passed");
    }
    return failures == 0 ? 0 : 1;
}
