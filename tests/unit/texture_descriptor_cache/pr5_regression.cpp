// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <span>
#include <unordered_map>
#include <vector>

#include "yuzu_video_core/buffer_cache/uniform_stream_reuse.h"
#include "yuzu_video_core/texture_cache/attachment_dependencies.h"
#include "yuzu_video_core/texture_cache/descriptor_snapshot.h"
#include "yuzu_video_core/texture_cache/image_view_descriptor_index.h"

namespace {

struct Memory {
    std::array<uint8_t, 8192> bytes{};
    mutable uint32_t reads{};
    bool contiguous{};

    bool MatchesBlockUnsafe(uint64_t address, std::span<const uint8_t> expected) const {
        assert(address <= bytes.size() && expected.size() <= bytes.size() - address);
        return std::memcmp(bytes.data() + address, expected.data(), expected.size()) == 0;
    }

    void ReadBlockUnsafe(uint64_t address, void* dst, size_t size) const {
        assert(address <= bytes.size() && size <= bytes.size() - address);
        ++reads;
        std::memcpy(dst, bytes.data() + address, size);
    }

    // Keeps the reuse path on ReadBlockUnsafe, which counts reads
    const uint8_t* GetSpan(uint64_t address, size_t size) const {
        assert(address <= bytes.size() && size <= bytes.size() - address);
        return contiguous ? bytes.data() + address : nullptr;
    }
};

struct Runtime {
    struct StreamUniformRef {
        size_t allocation{};
    };
    uint64_t tick{1};
    std::vector<std::vector<uint8_t>> allocations;
    std::vector<StreamUniformRef> descriptors;

    std::span<uint8_t> BindMappedUniformBuffer(uint32_t size) {
        allocations.emplace_back(size);
        const StreamUniformRef ref{allocations.size() - 1};
        descriptors.push_back(ref);
        return allocations.back();
    }

    StreamUniformRef LastStreamUniformRef() const { return descriptors.back(); }
    void RebindStreamUniform(StreamUniformRef ref, uint32_t size) {
        assert(ref.allocation < allocations.size());
        assert(allocations[ref.allocation].size() == size);
        descriptors.push_back(ref);
    }
    uint64_t CurrentTick() const { return tick; }
};

struct UnsupportedRuntime {};

static_assert(sizeof(VideoCommon::UniformStreamReuse<Runtime>) < 512 * 1024);
static_assert(sizeof(VideoCommon::UniformStreamReuse<UnsupportedRuntime>) == 1);

void TestDescriptorSnapshot() {
    using VideoCommon::RefreshDescriptorSnapshot;
    for (const bool contiguous : {false, true}) {
        Memory memory;
        memory.contiguous = contiguous;
        std::vector<uint32_t> snapshot;
        std::vector<uint32_t> scratch;
        assert(RefreshDescriptorSnapshot(memory, 0, 1024, snapshot, scratch));
        assert(!RefreshDescriptorSnapshot(memory, 0, 1024, snapshot, scratch));

        // Guest memory can change without raising an invalidation on this draw.
        memory.bytes[4095] = 0xff;
        assert(RefreshDescriptorSnapshot(memory, 0, 1024, snapshot, scratch));
        assert(snapshot.back() == 0xff000000);
        assert(!RefreshDescriptorSnapshot(memory, 0, 1024, snapshot, scratch));
        assert(memory.reads == (contiguous ? 0u : 2u));

        // Moving the table, resizing it and switching to an empty prefix.
        assert(RefreshDescriptorSnapshot(memory, 4096, 1024, snapshot, scratch));
        assert(snapshot.back() == 0);
        assert(RefreshDescriptorSnapshot(memory, 4096, 512, snapshot, scratch));
        assert(RefreshDescriptorSnapshot(memory, 4096, 0, snapshot, scratch));
        assert(!RefreshDescriptorSnapshot(memory, 4096, 0, snapshot, scratch));
    }
}

void TestUniformReuse() {
    using VideoCommon::UniformStreamReuse;
    Memory memory;
    Runtime runtime;
    UniformStreamReuse<Runtime> reuse;
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 1);

    // Same bytes at another guest address reuse the same staging allocation.
    assert(reuse.Bind(runtime, memory, 0, 0, 200, 128));
    assert(runtime.allocations.size() == 1);
    assert(runtime.descriptors.back().allocation == 0);

    // Each changed value needs its own snapshot. After two misses, avoid more memcmps.
    memory.bytes[0] = 1;
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 2);
    memory.bytes[0] = 2;
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 3);
    memory.bytes[0] = 3;
    assert(!reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 3);
    const std::span<uint8_t> fallback = runtime.BindMappedUniformBuffer(128);
    memory.ReadBlockUnsafe(0, fallback.data(), fallback.size());
    assert(runtime.allocations.size() == 4 && runtime.allocations.back()[0] == 3);

    // A submitted command buffer changes the tick: no stale descriptor may be reused.
    ++runtime.tick;
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 5);
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 128));
    assert(runtime.allocations.size() == 5);

    // Different stages/sizes never share snapshots by accident.
    assert(reuse.Bind(runtime, memory, 1, 0, 0, 128));
    assert(runtime.allocations.size() == 6);
    assert(reuse.Bind(runtime, memory, 0, 0, 0, 64));
    assert(runtime.allocations.size() == 7);

    // A newly created buffer cache starts empty, even on an identical runtime tick.
    UniformStreamReuse<Runtime> second_cache;
    assert(second_cache.Bind(runtime, memory, 0, 0, 0, 64));
    assert(runtime.allocations.size() == 8);

    const auto count = runtime.allocations.size();
    assert(!reuse.Bind(runtime, memory, 0, 0, 0, 4097));
    assert(!reuse.Bind(runtime, memory, 0, 18, 0, 16));
    assert(runtime.allocations.size() == count);
    UniformStreamReuse<UnsupportedRuntime> unsupported;
    UnsupportedRuntime other;
    assert(!unsupported.Bind(other, memory, 0, 0, 0, 16));

#ifdef _WIN32
    _putenv_s("NXEMU_UNIFORM_STREAM_REUSE", "0");
#else
    setenv("NXEMU_UNIFORM_STREAM_REUSE", "0", 1);
#endif
    UniformStreamReuse<Runtime> disabled;
    assert(!disabled.Bind(runtime, memory, 0, 0, 0, 128));
#ifdef _WIN32
    _putenv_s("NXEMU_UNIFORM_STREAM_REUSE", "");
#else
    unsetenv("NXEMU_UNIFORM_STREAM_REUSE");
#endif
}

void TestDescriptorReverseIndex() {
    VideoCommon::ImageViewDescriptorIndex<uint32_t, uint32_t> index;
    std::array<std::unordered_map<uint32_t, uint32_t>, 3> channels;
    const auto register_view = [&](size_t channel, uint32_t descriptor, uint32_t view) {
        const auto [it, inserted] = channels[channel].emplace(descriptor, view);
        assert(inserted);
        index.Register(view, channel, it->first);
    };
    register_view(0, 10, 5);
    register_view(0, 11, 5);
    register_view(1, 12, 5);
    register_view(1, 13, 6);
    register_view(2, 14, 7);

    const auto remove_view = [&](uint32_t view) {
        index.Invalidate(std::span<const uint32_t>{&view, 1}, [&](size_t channel, uint32_t descriptor, uint32_t removed) {
            auto& entries = channels[channel];
            auto it = entries.find(descriptor);
            if (it != entries.end() && it->second == removed) {
                entries.erase(it);
            }
        });
    };
    remove_view(5);
    assert(channels[0].empty());
    assert(channels[1].size() == 1 && channels[1].at(13) == 6);
    assert(channels[2].at(14) == 7);

    // The slot vector may recycle a removed view ID for a new descriptor.
    register_view(0, 15, 5);
    remove_view(5);
    assert(channels[0].empty());

    // Channel recycling must not leave references to the next channel's descriptors.
    index.ForgetChannel(1, channels[1]);
    channels[1].clear();
    channels[1].emplace(13, 42);
    remove_view(6);
    assert(channels[1].at(13) == 42);

    // Guard against a changed mapping even if its old reverse reference remains.
    channels[2][14] = 99;
    remove_view(7);
    assert(channels[2].at(14) == 99);

    // Dense/sparse mixtures and a many-view GC batch must match a full scan.
    for (uint32_t descriptor = 0; descriptor < 2000; ++descriptor) {
        const size_t channel = descriptor % channels.size();
        const uint32_t view = 100 + descriptor % 73;
        const auto [it, inserted] = channels[channel].emplace(1000 + descriptor, view);
        assert(inserted);
        index.Register(view, channel, it->first);
    }
    std::vector<uint32_t> removed;
    for (uint32_t id = 100; id < 173; id += 3) {
        removed.push_back(id);
    }
    assert(index.CountReferences(removed) > 0);
    index.Invalidate(removed, [&](size_t channel, uint32_t descriptor, uint32_t view) {
        auto& entries = channels[channel];
        auto it = entries.find(descriptor);
        if (it != entries.end() && it->second == view) {
            entries.erase(it);
        }
    });
    for (const auto& entries : channels) {
        for (const auto& [descriptor, view] : entries) {
            assert(std::find(removed.begin(), removed.end(), view) == removed.end());
        }
    }
    assert(index.CountReferences(removed) == 0);

    // The dense fallback deletes views with one forward scan, then only drops reverse keys.
    std::array<std::unordered_map<uint32_t, uint32_t>, 2> dense;
    VideoCommon::ImageViewDescriptorIndex<uint32_t, uint32_t> dense_index;
    for (uint32_t descriptor = 0; descriptor < 1000; ++descriptor) {
        const size_t channel = descriptor % dense.size();
        const uint32_t view = descriptor < 900 ? 200 : 201;
        const auto [it, inserted] = dense[channel].emplace(descriptor, view);
        assert(inserted);
        dense_index.Register(view, channel, it->first);
    }
    const uint32_t deleted = 200;
    assert(dense_index.HasDenseViews(std::span<const uint32_t>{&deleted, 1}));
    assert(dense_index.CountReferences(std::span<const uint32_t>{&deleted, 1}) == 0);
    for (auto& entries : dense) {
        std::erase_if(entries, [](const auto& item) { return item.second == 200; });
        assert(entries.size() == 50);
    }
    dense_index.ForgetViews(std::span<const uint32_t>{&deleted, 1});
    assert(dense_index.CountReferences(std::span<const uint32_t>{&deleted, 1}) == 0);
}

void TestAttachmentDependencies() {
    VideoCommon::AttachmentDependencies<uint32_t, 9> deps;
    assert(!deps.Reuse(0, 0));
    deps.Reset(1, 2, true);
    deps.targets[deps.count++] = 5;
    deps.Include(1);
    deps.Include(63);
    assert(deps.Reuse(1, 2) && deps.MayRead(1) && deps.MayRead(63));
    assert(!deps.MayRead(2) && deps.MayRead(65)); // collisions require the exact test
    assert(!deps.Reuse(2, 2) && !deps.Reuse(1, 3));
    deps.Invalidate();
    assert(!deps.Reuse(1, 2));
    deps.Reset(1, 2, false);
    assert(!deps.Reuse(1, 2) && deps.count == 0 && !deps.MayRead(63));
}

} // namespace

int main() {
    TestAttachmentDependencies();
    TestDescriptorSnapshot();
    TestUniformReuse();
    TestDescriptorReverseIndex();
}
