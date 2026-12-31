// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <numeric>
#include <queue>
#include <random>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../common/paired_benchmark.h"
#include "yuzu_shader_recompiler/frontend/ir/visit_queue.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/renderer_vulkan/compute_pipeline_table.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/shader_cache_index.h"
#include "yuzu_video_core/shader_code_scan.h"
#include "yuzu_video_core/renderer_vulkan/graphics_pipeline_key.h"
#include "yuzu_video_core/renderer_vulkan/pipeline_transitions.h"

namespace {
using Key = Vulkan::GraphicsPipelineCacheKey;
using PairedBench::Check;
using PairedBench::Compare;

// The former IR search used separate FIFO and visited containers.
struct ReferenceQueue {
    boost::container::small_vector<const size_t*, 2> visited;
    std::unique_ptr<std::unordered_set<const size_t*>> index;
    std::queue<const size_t*> pending;

    void Push(const size_t* node) {
        if (index) {
            if (!index->insert(node).second) return;
        } else {
            if (std::find(visited.begin(), visited.end(), node) != visited.end()) return;
            visited.push_back(node);
            if (visited.size() > 64) {
                index = std::make_unique<std::unordered_set<const size_t*>>();
                index->reserve(visited.size() * 2);
                index->insert(visited.begin(), visited.end());
            }
        }
        pending.push(node);
    }
    bool Empty() const { return pending.empty(); }
    const size_t* Pop() {
        const size_t* node = pending.front();
        pending.pop();
        return node;
    }
};

template <class Queue>
uint64_t Visit(const std::vector<size_t>& nodes, size_t repeats) {
    uint64_t sum = 0;
    for (size_t i = 0; i < repeats; ++i) {
        Queue queue;
        queue.Push(&nodes.front());
        while (!queue.Empty()) {
            const size_t n = *queue.Pop();
            sum = (sum * 31) + n + 1;
            if (2 * n + 2 < nodes.size()) queue.Push(&nodes[2 * n + 2]);
            if (2 * n + 1 < nodes.size()) queue.Push(&nodes[2 * n + 1]);
            if (n != 0) queue.Push(&nodes[(n - 1) / 2]);
        }
    }
    return sum;
}

void TestVisits(bool benchmark) {
    using Queue = Shader::IR::VisitQueue<size_t>;
    for (const size_t count : {1, 8, 16, 64, 65, 512}) {
        std::vector<size_t> nodes(count);
        std::iota(nodes.begin(), nodes.end(), 0);
        Check(Visit<Queue>(nodes, 1) == Visit<ReferenceQueue>(nodes, 1), "cyclic BFS order");
        Queue queue;
        for (size_t& n : nodes) queue.Push(&n);
        for (size_t& n : nodes) {
            Check(!queue.Empty() && queue.Pop() == &n, "FIFO promotion");
            queue.Push(&n);
        }
        Check(queue.Empty(), "visited after pop");
        if (benchmark) {
            const size_t repeats = 65536 / count;
            Compare("ir", count, repeats, [&] { return Visit<ReferenceQueue>(nodes, repeats); },
                    [&] { return Visit<Queue>(nodes, repeats); });
        }
    }
}

using ComputeKey = Vulkan::ComputePipelineCacheKey;
void TestCompute() {
    Vulkan::ComputePipelineTable<unsigned> table;
    ComputeKey key{};
    key.unique_hash = 42;
    Check(!table.Find(key), "compute miss");
    auto [slot, added] = table.Insert(key, std::make_unique<unsigned>(19));
    Check(added && table.Find(key) == &slot, "compute hit");
    for (unsigned i = 1; i < 2048; ++i) {
        ComputeKey variant = key;
        variant.cbuf_sizes[7] = i;
        table.Insert(variant, std::make_unique<unsigned>(i));
    }
    Check(table.Find(key) == &slot && **table.Find(key) == 19, "last dispatch survives rehash");
    auto [same, reinserted] = table.Insert(key, std::make_unique<unsigned>(99));
    Check(!reinserted && &same == &slot && *same == 19, "normalized duplicate");
    ComputeKey collision = key;
    collision.cbuf_sizes[7] = 9;
    Check(**table.Find(collision) == 9 && **table.Find(key) == 19, "compute collision");
    std::unique_ptr<unsigned> retired = table.Retire(key);
    Check(*retired == 19 && !table.Find(key), "retire last dispatch");
    table.Insert(key);
    Check(table.Find(key) && !*table.Find(key), "cached failure");
    table.Retire(key);
    table.Insert(key, std::make_unique<unsigned>(21));
    Check(**table.Find(key) == 21, "replacement");
    ComputeKey variant = key;
    variant.texture_table_size = 1;
    Check(!table.Find(variant), "descriptor table size");
    variant = key;
    variant.workgroup_size[2] = 4;
    Check(!table.Find(variant), "workgroup size");
}

void MeasureCompute() {
    Vulkan::ComputePipelineTable<unsigned> table;
    std::unordered_map<ComputeKey, std::unique_ptr<unsigned>> reference;
    std::array<ComputeKey, 128> keys{};
    std::mt19937_64 hashes{425};
    for (unsigned i = 0; i < keys.size(); ++i) {
        keys[i].unique_hash = hashes();
        table.Insert(keys[i], std::make_unique<unsigned>(i + 1));
        reference.try_emplace(keys[i], std::make_unique<unsigned>(i + 1));
    }
    std::vector<ComputeKey> trace(32768);
    for (const size_t run : {1, 4, 32, 32768}) {
        for (size_t i = 0; i < trace.size(); ++i) trace[i] = keys[(i / run) % keys.size()];
        Compare("compute", run, trace.size(), [&] {
            size_t sum = 0;
            for (const ComputeKey& k : trace) sum += *reference.find(k)->second;
            return sum;
        }, [&] {
            size_t sum = 0;
            for (const ComputeKey& k : trace) sum += **table.Find(k);
            return sum;
        });
    }
}

void TestDynamicState() {
    using Tracker = Vulkan::StateTracker;
    using Topology = VideoCommon::IR::Topology;
    namespace D = Vulkan::Dirty;
    Tracker tracker;
    tracker.ChangePrimitiveTopology(Topology::Lines);
    for (uint32_t bits = 0; bits < 32; ++bits) {
        const bool ext = bits & 1;
        const bool track = ext && (bits & 2);
        const Tracker::Flags mask = Tracker::DynamicMask(ext, bits & 2, bits & 4, bits & 8, bits & 16);
        Check(mask[D::Scissors] && mask[VideoCommon::Dirty::RescaleScissors] &&
              mask[D::DepthBias] && mask[VideoCommon::Dirty::DepthBiasGlobal] &&
              mask[D::BlendConstants] && mask[D::DepthBounds] && mask[D::LineWidth] &&
              mask[D::StencilProperties], "base dynamic state");
        Check(mask[D::CullMode] == ext && mask[D::DepthCompareOp] == ext &&
              mask[D::StateEnable] == ext && mask[D::FrontFace] == ext &&
              mask[D::StencilOp] == ext && mask[D::DepthBiasEnable] == track &&
              mask[D::LogicOp] == (ext && (bits & 4)) &&
              mask[D::Blending] == (ext && (bits & 8)) &&
              mask[D::VertexInput] == bool(bits & 16), "device-specific state");
        Check(!tracker.NeedsDynamicUpdate(mask, track, Topology::Lines) &&
              tracker.NeedsDynamicUpdate(mask, track, Topology::Points) == track,
              "topology change without register write");
    }
    Tracker::Flags mask = Tracker::DynamicMask(false, false, false, false, false);
    tracker.InvalidateDynamicState();
    Check(tracker.NeedsDynamicUpdate(mask, false, Topology::Lines) && tracker.TouchScissors() &&
          !tracker.TouchScissors(), "scissor invalidation");
    tracker.InvalidateCommandBufferState();
    Check(tracker.NeedsDynamicUpdate(mask, false, Topology::Lines), "command buffer reset");
    tracker.InvalidateState();
    Check(tracker.TouchDepthBias() && !tracker.TouchDepthBias(), "both depth bias flags");
}

// Repeatedly replace a single shader at a known address. The baseline
// measures just the former ownership vector (one erase_if per replacement).
// The new side also does the page lookup and address-map maintenance.
void MeasureRemoval(size_t count) {
    using Info = VideoCommon::ShaderInfo;
    std::vector<std::unique_ptr<Info>> storage;
    std::vector<const Info*> positions;
    VideoCommon::ShaderCacheIndex index;
    constexpr size_t stride = 1U << 14;
    for (size_t i = 0; i < count; ++i) {
        const Info info{i + 1, 64};
        storage.push_back(std::make_unique<Info>(info));
        positions.push_back(storage.back().get());
        index.Insert(i * stride, info);
    }
    std::mt19937 rng{91};
    std::array<size_t, 512> trace{};
    for (size_t& i : trace) i = rng() % count;
    Compare("replace", count, trace.size(), [&] {
        uint64_t sum = 0;
        for (size_t i : trace) {
            const Info* removed = positions[i];
            const Info info = *removed;
            std::erase_if(storage, [removed](const auto& ptr) { return ptr.get() == removed; });
            storage.push_back(std::make_unique<Info>(info));
            positions[i] = storage.back().get();
            sum += positions[i]->unique_hash;
        }
        Check(storage.size() == count, "ownership size");
        return sum;
    }, [&] {
        uint64_t sum = 0;
        for (size_t i : trace) {
            const DAddr addr = i * stride;
            const Info info = *index.Find(addr);
            index.Invalidate(addr, 8, [](DAddr, size_t) {});
            index.RemovePending();
            const auto [replacement, inserted] = index.Insert(addr, info);
            Check(inserted, "single-address replacement");
            sum += replacement->unique_hash;
        }
        return sum;
    });
}

void TestIndex() {
    VideoCommon::ShaderCacheIndex cache;
    constexpr DAddr page = 1 << 14;
    const auto [saved, added] = cache.Insert(page - 8, {17, page + 16});
    Check(added && saved->unique_hash == 17, "cross-page registration");
    Check(!cache.Insert(page - 8, {18, 8}).second, "duplicate registration");
    for (uint64_t i = 0; i < 2048; ++i) {
        cache.Insert(page * (i + 3), {i, 8});
    }
    Check(cache.Find(page - 8) == saved, "stable across rehash");
    cache.Insert(page, {20, 32});
    cache.Insert(page + 32, {21, 32});
    cache.Insert(page + 64, {22, 32});
    size_t count{}, bytes{};
    auto unmark = [&](DAddr, size_t size) {
        ++count;
        bytes += size;
    };
    cache.Invalidate(2 * page + 8, 8, unmark);
    Check(!cache.HasPending(), "exclusive range end");
    cache.Invalidate(page + 16, 48, unmark);
    cache.Invalidate(page - 8, 72, unmark);
    cache.Invalidate(2 * page, 8, unmark);
    Check(cache.HasPending() && count == 3 && bytes == page + 80, "unique unmark");
    Check(cache.Find(page - 8) == saved && saved->unique_hash == 17, "deferred lifetime");
    const std::shared_ptr<const VideoCommon::ShaderInfo> snapshot = cache.Snapshot(page - 8);
    cache.RemovePending();
    Check(snapshot && snapshot->unique_hash == 17 && !cache.Snapshot(page - 8),
          "draw snapshot survives removal");
    Check(!cache.HasPending() && !cache.Find(page - 8) && !cache.Find(page) &&
              !cache.Find(page + 32) && cache.Find(page + 64) && cache.Find(3 * page),
          "selective removal");
    Check(cache.Insert(page - 8, {19, 8}).second, "reuse after invalidation");
}

constexpr uint64_t BranchA = 0xE2400FFFFF87000FULL;
constexpr uint64_t BranchB = 0xE2400FFFFF07000FULL;
template <class Run>
void ForEachScan(Run run) {
    namespace Scan = VideoCommon::ShaderScan;
    run("scan", VideoCommon::FindShaderEnd);
    run("scan_portable", Scan::Portable);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    run("scan_neon", Scan::Neon);
#elif defined(__x86_64__) || defined(_M_X64)
    const Common::X64Simd::Kernel supported = Common::X64Simd::DetectKernel();
    if (supported != Common::X64Simd::Kernel::Sse2) run("scan_avx2", Scan::Avx2);
    if (supported == Common::X64Simd::Kernel::Avx512) run("scan_avx512", Scan::Avx512);
#endif
}

void TestScan(const char* name, VideoCommon::ShaderScan::Scan scan) {
    std::array<uint64_t, 514> code{};
    for (size_t i = 0; i < code.size(); ++i) {
        code[i] = BranchB ^ (1ULL << (i % 23));
    }
    for (size_t len = 0; len <= 512; ++len) {
        std::span<uint64_t> words = std::span{code}.subspan(1, len);
        Check(scan(words) == len, "scan miss");
        for (size_t i = 0; i < len; ++i) {
            uint64_t old = words[i];
            words[i] = (len & 1) ? BranchA : BranchB;
            Check(scan(words) == i, "scan position");
            words[i] = old;
        }
    }
    code[3] = BranchB;
    code[4] = BranchA;
    Check(scan(code) == 3, name);
    for (size_t i = 0; i < 64; ++i) {
        code.fill(BranchA ^ (1ULL << i));
        Check(scan(code) == (i == 23 ? 0 : code.size()), name);
    }
}

void MeasureScan(const char* name, VideoCommon::ShaderScan::Scan scan) {
    std::vector<std::array<uint64_t, 512>> blocks(512);
    std::mt19937 rng{23};
    for (std::array<uint64_t, 512>& block : blocks) {
        for (uint64_t& word : block) word = rng();
        if (rng() & 1) block[rng() % block.size()] = (rng() & 1) ? BranchA : BranchB;
    }
    Compare(name, 512, blocks.size(), [&] {
        size_t sum = 0;
        for (const std::array<uint64_t, 512>& block : blocks) {
            size_t i = 0;
            while (i < block.size() && block[i] != BranchA && block[i] != BranchB) ++i;
            sum += i;
        }
        return sum;
    }, [&] {
        size_t sum = 0;
        for (const std::array<uint64_t, 512>& block : blocks) sum += scan(block);
        return sum;
    });
}

struct Collision {
    unsigned id;
    size_t ShaderHash() const noexcept { return 1; }
    size_t Hash() const noexcept { return 7; }
    bool operator==(const Collision&) const = default;
};

void TestTransitions() {
    Vulkan::PipelineTransitions<Collision, unsigned> cache;
    std::array<Collision, 129> keys{};
    std::array<unsigned, 129> pipelines{};
    uint64_t* prefix{};
    for (unsigned i = 0; i < keys.size(); ++i) {
        keys[i].id = i;
        cache.Add(keys[i], keys[i], &pipelines[i]);
        Check(cache.Find(keys[i], prefix) == &pipelines[i], "primary key");
        *prefix = i + 1;
        Collision alias{512 + i};
        cache.Add(alias, keys[i], &pipelines[i]);
        Check(cache.Find(alias, prefix) == &pipelines[i] && *prefix == 0, "fresh alias memo");
        *prefix = 1024 + i;
    }
    for (unsigned i = 0; i < keys.size(); ++i) {
        Check(cache.Find({512 + i}, prefix) == &pipelines[i] && *prefix == 1024 + i, "alias lifetime");
        Check(cache.Find(keys[i], prefix) == &pipelines[i] && *prefix == i + 1, "primary memo");
    }
    Check(cache.Find({1000}, prefix) == nullptr, "colliding miss");

    // Begin with distinct shaders, then force promotion to full hashing
    // and a second resize while retaining the previous recipes.
    Vulkan::PipelineTransitions<Key, unsigned> mixed;
    std::vector<Key> states(pipelines.size());
    for (unsigned i = 0; i < states.size(); ++i) {
        states[i].unique_hashes[1] = std::min(i, 64U);
        states[i].state.point_size = i;
        mixed.Add(states[i], states[i], &pipelines[i]);
        Check(mixed.Find(states[i], prefix) == &pipelines[i], "mixed insertion");
        *prefix = i + 1;
    }
    for (unsigned i = 0; i < states.size(); ++i) {
        Key query = states[i];
        Check(mixed.Find(query, prefix) == &pipelines[i] && *prefix == i + 1, "mixed reindex");
        ++query.cbuf_sizes[0][0];
        Check(!mixed.Find(query, prefix), "mixed miss");
    }
}

void MeasureTransitions(size_t count, bool same_shader) {
    std::vector<Key> keys(count);
    std::vector<unsigned> pipelines(count);
    Vulkan::PipelineTransitions<Key, unsigned> indexed;
    std::mt19937_64 hashes{317};
    for (unsigned i = 0; i < count; ++i) {
        keys[i].unique_hashes[1] = same_shader ? 1 : hashes();
        keys[i].state.dynamic_vertex_input.Assign(1);
        keys[i].state.extended_dynamic_state_3_blend.Assign(1);
        keys[i].state.point_size = i;
        pipelines[i] = i + 1;
        indexed.Add(keys[i], keys[i], &pipelines[i]);
    }
    // Lookups always compare different objects, including on a hit.
    const std::vector<Key> queries = keys;
    const std::vector<Key> linear = keys;
    std::array<size_t, 32768> trace{};
    std::mt19937 rng{2511};
    for (size_t& i : trace) i = rng() % count;
    Compare(same_shader ? "state" : "shader", count, trace.size(), [&] {
        uint64_t sum{};
        for (size_t i : trace) {
            const std::vector<Key>::const_iterator it = std::find(linear.begin(), linear.end(), queries[i]);
            sum += pipelines[static_cast<size_t>(it - linear.begin())];
        }
        return sum;
    }, [&] {
        uint64_t sum{};
        uint64_t* prefix{};
        for (size_t i : trace) sum += *indexed.Find(queries[i], prefix);
        return sum;
    });
}
} // namespace

int main(int argc, char** argv) {
    TestCompute();
    TestDynamicState();
    TestIndex();
    ForEachScan(TestScan);
    TestTransitions();
    // Inactive tails must not affect aliasing or index selection.
    Key first{};
    first.state.dynamic_vertex_input.Assign(1);
    first.state.extended_dynamic_state_3_blend.Assign(1);
    Key other = first;
    other.state.attributes[0].raw = 0xff;
    Check(first == other && first.Hash() == other.Hash(), "inactive state");
    other.cbuf_sizes[4][17] = 4;
    Check(!(first == other), "constant buffer size");
    if (argc > 1 && std::string_view{argv[1]} == "--scan-only") {
        std::puts("case,count,before_ns,after_ns,speedup,checksum");
        ForEachScan(MeasureScan);
        return 0;
    }
    const bool benchmark = argc > 1 && std::string_view{argv[1]} == "--benchmark";
    if (benchmark) std::puts("case,count,before_ns,after_ns,speedup,checksum");
    TestVisits(benchmark);
    if (benchmark) {
        MeasureCompute();
        for (size_t count : {32, 512, 4096}) MeasureRemoval(count);
        ForEachScan(MeasureScan);
        for (size_t count : {1, 4, 16, 17, 32, 64, 128, 512}) {
            MeasureTransitions(count, false);
            MeasureTransitions(count, true);
        }
    }
}
