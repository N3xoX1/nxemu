// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_common/thread_worker.h"
#include "common/cityhash.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/shader_profile_journal.h"
#include "yuzu_video_core/shader_profile_runtime.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_set>
#include <utility>

namespace Vulkan
{
// Records the state each pipeline of a game is drawn with, from the GPU IR blocks. The state is
// kept from draw to draw and only the groups that changed are read again. Draws with inputs seen
// lately are recognized by a non-cryptographic hash; resource SHA-256 and file I/O run on the
// cache worker.
class GuestPipelineRecorder
{
    using Entry = VideoCommon::ShaderProfile::Journal::Entry;
    using GroupMask = VideoCommon::IR::GroupMask;
    struct StageSample {
        uint64_t* total{};
        std::chrono::steady_clock::time_point start{};
        StageSample(bool enabled, uint64_t& sum) : total(enabled ? &sum : nullptr) {
            if (total) start = std::chrono::steady_clock::now();
        }
        ~StageSample() {
            if (total) *total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now()-start).count();
        }
    };

public:
    using Prefix = std::array<uint32_t, 104>;

    GuestPipelineRecorder(std::filesystem::path path_, Common::ThreadWorker & writer_) :
        path(std::move(path_)), writer(writer_)
    {
        // Only digests are kept: the journal on disk holds the recipes themselves.
        const VideoCommon::ShaderProfile::Journal::ScanResult saved = VideoCommon::ShaderProfile::Journal::Scan(path, [&](const Entry & entry) {
            recorded.insert(VideoCommon::ShaderProfile::Journal::EntryDigest(entry));
        });
        loaded_recipes = recorded.size();
        pending_writes.reserve(BatchEntries);
        if (saved.incomplete_tail) std::filesystem::resize_file(path, saved.valid_bytes);
        if (!std::filesystem::exists(path) || std::filesystem::file_size(path) == 0)
        {
            std::ofstream out(path, std::ios::binary);
            out << VideoCommon::ShaderProfile::Journal::Magic;
            if (!out) throw std::runtime_error("Cannot initialize guest recipe journal");
        }
        if (const char* option=std::getenv("NXEMU_RECIPE_RECORD_TIMING"))
            timing=*option && std::string_view(option)!="0";
        if (const char * output = std::getenv("NXEMU_RECIPE_RECORD_REPORT"); output && *output)
        {
            report_path = std::filesystem::u8path(output);
            timing = true;
        }
        if (timing) write_metrics = std::make_shared<VideoCommon::ShaderProfile::Journal::WriteMetrics>();
        // NXEMU_RECIPE_SAMPLE=1 observes every frame; NXEMU_RECIPE_QUIET sets the quiet frames before sampling.
        if (const char* option=std::getenv("NXEMU_RECIPE_SAMPLE"); option && *option)
            sample_period=std::max(1,std::atoi(option));
        if (const char* option=std::getenv("NXEMU_RECIPE_QUIET"); option && *option)
            quiet_limit=static_cast<uint32_t>(std::max(0,std::atoi(option)));
    }
    static void MarkFailed(const std::filesystem::path & target) noexcept
    {
        try
        {
            std::filesystem::path marker = target;
            marker += ".failed";
            std::ofstream out(marker, std::ios::binary | std::ios::trunc);
            out << "Incomplete recording; see renderer log. Clear the local cache to start again.\n";
        }
        catch (...)
        {
        }
    }
    // False during a frame that is not sampled: only new programs are observed
    bool IsObserving() const noexcept { return !skip_frame && !failed; }
    // source: the channel the blocks come from.
    // changes: the groups that changed since the last call for this source, which keeps them
    // until the recorder reads them and clears them. Skipped frames leave them there.
    // prefix_memo: storage that the caller keeps for these exact key prefix words,
    // zero until the recorder fills it; or null when there is none.
    // vertex_inputs: the mask the key's vertex attribute types went through
    // (FixedPipelineState::MaskUnusedState), all bits when no attribute was masked.
    template <typename Key>
    void Observe(const void* source, const VideoCommon::IR::DrawBlocks& blocks, GroupMask& changes,
                 const Key & key, const DynamicFeatures & features,
                 uint64_t* prefix_memo = nullptr, uint64_t vertex_inputs = ~0ULL) noexcept
    {
        static_assert(offsetof(Key, state) == sizeof(Prefix));
        ObserveBlocks(source, blocks, changes,
                      [&key](Prefix& words) { std::memcpy(words.data(), &key, sizeof(words)); },
                      &key.state, features, prefix_memo, vertex_inputs);
    }
    // The same without a Vulkan FixedPipelineState to compare with. fill_prefix writes the portable
    // prefix words (unique_hashes + cbuf_sizes + texture_pool), and only runs when they are needed.
    // Returns true only when a new recipe was recorded, with its projected state in recorded_state.
    template <typename FillPrefix>
    bool ObservePrefix(const void* source, const VideoCommon::IR::DrawBlocks& blocks,
                       GroupMask& changes, FillPrefix && fill_prefix,
                       const DynamicFeatures & features, uint64_t* prefix_memo = nullptr,
                       FixedPipelineState* recorded_state = nullptr) noexcept
    {
        return ObserveBlocks(source, blocks, changes, fill_prefix, nullptr, features, prefix_memo,
                             ~0ULL, recorded_state);
    }
    // Called once per compute pipeline and session; the journal keeps first use.
    void ObserveCompute(std::span<const uint32_t, VideoCommon::ShaderProfile::Journal::ComputeWords> key) noexcept
    {
        if (failed) return;
        try
        {
            Entry entry{};
            entry[0] = VideoCommon::ShaderProfile::Journal::ComputeFlag;
            std::copy(key.begin(), key.end(), entry.begin() + 1);
            const VideoCommon::ShaderProfile::Journal::Digest digest = VideoCommon::ShaderProfile::Journal::EntryDigest(entry);
            if (recorded.contains(digest)) return;
            Record(entry, digest);
        }
        catch (const std::exception & e)
        {
            failed = true;
            writer.QueueWork([target = path] { MarkFailed(target); });
            LOG_ERROR(Render_Vulkan, "Automatic guest recipe recorder stopped: {}", e.what());
        }
    }
    // Word 0 of a graphics entry: the dynamic features its key was projected with.
    static uint32_t FeatureBits(const DynamicFeatures& features) noexcept {
        return (features.has_extended_dynamic_state ? 1U : 0U) |
            (features.has_extended_dynamic_state_2 ? 2U : 0U) |
            (features.has_extended_dynamic_state_2_extra ? 4U : 0U) |
            (features.has_extended_dynamic_state_3_blend ? 8U : 0U) |
            (features.has_extended_dynamic_state_3_enables ? 16U : 0U) |
            (features.has_dynamic_vertex_input ? 32U : 0U) |
            (features.has_vertex_stride_workaround ? 64U : 0U);
    }
private:
    template <typename FillPrefix>
    bool ObserveBlocks(const void* source, const VideoCommon::IR::DrawBlocks& blocks,
                       GroupMask& changes, FillPrefix && fill_prefix,
                       const FixedPipelineState* expected_state, const DynamicFeatures& features,
                       uint64_t* prefix_memo, uint64_t vertex_inputs,
                       FixedPipelineState* recorded_state = nullptr) noexcept
    {
        if (failed) return false;
        // Once no recipe has been new for a while, only one random frame in sample_period
        // is observed. Draws through a transition seen for the first time are always
        // observed, with the rest of their frame.
        const uint64_t known_prefix = prefix_memo ? *prefix_memo : 0;
        if (skip_frame && known_prefix && channel == source) return false;
        const VideoCommon::IR::DrawArgs& args = blocks.command.args;
        const bool same_draw = channel == source && args.topology == last_topology &&
                               args.host_draw_parameters == last_host_draw_parameters;
        if (same_draw && changes == 0 && known_prefix && known_prefix == last_prefix_id) return false;
        const StageSample measured(timing, elapsed_ns);
        if (timing) ++calls;
        try
        {
            if (!same_draw || changes != 0) {
                RefreshState(blocks, channel == source ? changes : ~GroupMask{});
                changes = 0;
                channel = source;
                last_topology = args.topology;
                last_host_draw_parameters = args.host_draw_parameters;
            }
            Prefix prefix;
            if (known_prefix) {
                last_prefix_id = known_prefix;
            } else {
                // It usually comes with new content, whose state variants show up in the same
                // frame, so the rest of this frame is observed. Between known pipelines it rarely
                // holds a new recipe, so only a recorded recipe restarts full observation.
                ++new_transitions;
                skip_frame = false;
                fill_prefix(prefix);
                last_prefix_id = Hash(prefix.data(), sizeof(prefix)) | 1;
                if (prefix_memo) *prefix_memo = last_prefix_id;
            }
            const uint32_t feature_bits = FeatureBits(features);
            const uint64_t fingerprint = Fingerprint(feature_bits);
            const size_t slot = SeenSlot(fingerprint);
            if (seen[slot] == fingerprint || seen[slot ^ 1] == fingerprint) return false;

            if (known_prefix) fill_prefix(prefix);
            FixedPipelineState projected = state.Project(features);
            if (expected_state) {
                FixedPipelineState expected{projected};
                expected.MaskUnusedState(vertex_inputs);
                if (expected != *expected_state)
                    throw std::runtime_error("Automatic guest recipe projection mismatch");
            }
            Entry entry;
            static_assert(1 + GuestPipelineState::WordCount + std::tuple_size_v<Prefix> ==
                          std::tuple_size_v<Entry>);
            entry[0] = feature_bits;
            state.WriteWords(std::span<uint32_t, GuestPipelineState::WordCount>(entry.data() + 1, GuestPipelineState::WordCount));
            std::copy(prefix.begin(), prefix.end(), entry.begin() + 1 + GuestPipelineState::WordCount);
            const VideoCommon::ShaderProfile::Journal::Digest digest = VideoCommon::ShaderProfile::Journal::EntryDigest(entry);
            const bool duplicate = recorded.contains(digest);
            if (duplicate) {
                ++duplicate_entries;
            } else {
                Record(entry, digest);
                Discovery();
                if (failed) return false;
                if (recorded_state) *recorded_state = projected;
            }
            // Two ways per set: the newest replaces the older one.
            seen[slot ^ 1] = seen[slot];
            seen[slot] = fingerprint;
            return !duplicate;
        }
        catch (const std::exception & e)
        {
            failed = true;
            writer.QueueWork([target = path] { MarkFailed(target); });
            LOG_ERROR(Render_Vulkan, "Automatic guest recipe recorder stopped: {}", e.what());
            return false;
        }
    }
    static uint64_t Hash(const void* data, size_t size) noexcept {
        return Common::CityHash64(static_cast<const char*>(data), size);
    }
    /// Reads the groups that changed, and what comes from the arguments of the draw
    void RefreshState(const VideoCommon::IR::DrawBlocks& blocks, GroupMask groups) noexcept {
        using VideoCommon::IR::GroupBit;
        using VideoCommon::IR::StateGroup;
        state.Refresh(blocks, groups);
        const FixedPipelineState& s = state.complete;
        const char* const bytes = reinterpret_cast<const char*>(&s);
        constexpr size_t Attributes = offsetof(FixedPipelineState, attributes);
        constexpr size_t Strides = offsetof(FixedPipelineState, vertex_strides);
        constexpr size_t Capture = offsetof(FixedPipelineState, xfb_state);
        state_hashes[0] = Hash(bytes, Attributes);
        if ((groups & GroupBit(StateGroup::VertexInput)) != 0)
            state_hashes[1] = Hash(bytes + Attributes, Strides - Attributes);
        state_hashes[2] = Hash(bytes + Strides, Capture - Strides) ^ state.enabled_vertex_streams;
        state_hashes[3] = s.xfb_enabled != 0 ? Hash(bytes + Capture, sizeof(s) - Capture) : 0;
    }
    // Never zero, so an empty slot never matches. A 64-bit collision can only skip
    // recording one recipe, never change a recorded one.
    uint64_t Fingerprint(uint32_t feature_bits) const noexcept {
        const std::array<uint64_t, 6> inputs{state_hashes[0], state_hashes[1], state_hashes[2],
                                        state_hashes[3], last_prefix_id, feature_bits};
        return Hash(inputs.data(), sizeof(inputs)) | 1;
    }
    static constexpr size_t SeenSlots = 16384;
    static size_t SeenSlot(uint64_t fingerprint) noexcept { return (fingerprint >> 20) & (SeenSlots - 1); }
    // Keeps a new entry's digest and queues its frame. Throws when the journal is full.
    void Record(const Entry& entry, const VideoCommon::ShaderProfile::Journal::Digest& digest)
    {
        if (recorded.size() >= VideoCommon::ShaderProfile::Journal::MaxEntries)
            throw std::runtime_error("Automatic guest recipe journal is full");
        {
            StageSample measured(timing, dedup_wall_ns);
            recorded.insert(digest);
        }
        StageSample measured(timing, enqueue_wall_ns);
        if (writer_failed->load(std::memory_order_relaxed)) {
            failed = true;
            return;
        }
        pending_writes.push_back(entry);
        if (pending_writes.size() == BatchEntries) Flush();
    }
    void Discovery() noexcept {
        if (quiet_frames >= quiet_limit) ++wakes;
        quiet_frames = 0;
        skip_frame = false;
    }
public:
    // Called on the GPU thread once per presented frame.
    void EndFrame() noexcept {
        if (quiet_frames < quiet_limit) ++quiet_frames;
        ++frames;
        // The observed frame is drawn at random, so a variant that recurs in step with a
        // fixed period is still seen.
        sample_state ^= sample_state << 13;
        sample_state ^= sample_state >> 7;
        sample_state ^= sample_state << 17;
        skip_frame = sample_period > 1 && quiet_frames >= quiet_limit && sample_state % sample_period != 0;
        if (skip_frame) ++skipped_frames;
        Flush();
    }
    // Called on the GPU thread at frame boundaries and before shutdown drain.
    // Existing independently checked journal frames retain their exact layout.
    void Flush() noexcept {
        if (pending_writes.empty()) return;
        try {
            std::vector<VideoCommon::ShaderProfile::Journal::Entry> batch = std::move(pending_writes);
            pending_writes = {};
            pending_writes.reserve(BatchEntries);
            writer.QueueWork([target = path, batch = std::move(batch), metrics = write_metrics, write_failed = writer_failed] {
                try
                {
                    const VideoCommon::ShaderProfile::Runtime::CpuSample before = metrics ? VideoCommon::ShaderProfile::Runtime::ThreadCpu() : VideoCommon::ShaderProfile::Runtime::CpuSample{};
                    VideoCommon::ShaderProfile::Journal::AppendBatch(target, batch, metrics.get());
                    if (metrics)
                    {
                        const VideoCommon::ShaderProfile::Runtime::CpuSample after = VideoCommon::ShaderProfile::Runtime::ThreadCpu();
                        if (before.time_available && after.time_available && after.ns >= before.ns)
                        {
                            metrics->cpu_ns += after.ns - before.ns;
                            ++metrics->cpu_samples;
                        }
                        if (before.cycles_available && after.cycles_available && after.cycles >= before.cycles)
                        {
                            metrics->cpu_cycles += after.cycles - before.cycles;
                            ++metrics->cycle_samples;
                        }
                    }
                }
                catch (const std::exception & e)
                {
                    write_failed->store(true, std::memory_order_relaxed);
                    MarkFailed(target);
                    LOG_ERROR(Render_Vulkan, "Guest recipe journal: {}", e.what());
                }
            });
        } catch (const std::exception& error) {
            failed = true;
            MarkFailed(path);
            LOG_ERROR(Render_Vulkan, "Guest recipe batch stopped: {}", error.what());
        }
    }
    ~GuestPipelineRecorder()
    {
        Flush();
        writer.WaitForRequests();
        failed = failed || writer_failed->load(std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "Automatic guest recipes: total_unique={} loaded={} new={} failed={} measured_observations={} observer_wall_ns={} frames={} skipped_frames={} wakes={} new_transitions={}", recorded.size(), loaded_recipes, recorded.size()-loaded_recipes, failed, calls, elapsed_ns, frames, skipped_frames, wakes, new_transitions);
        // All writer work is drained before this recorder is destroyed. Observer
        // time is elapsed steady-clock time, not per-thread CPU accounting.
        if (!report_path.empty() && write_metrics) try
            {
                const VideoCommon::ShaderProfile::Journal::WriteMetrics & m = *write_metrics;
                std::ofstream out(report_path, std::ios::binary | std::ios::trunc);
                out << "{\"schema\":4,\"observer_timing_enabled\":true,\"observer_scope\":\"Observe only\",\"unique_recipes\":" << recorded.size()
                    << ",\"loaded_recipes\":" << loaded_recipes << ",\"new_recipes\":" << recorded.size()-loaded_recipes
                    << ",\"duplicate_entries\":" << duplicate_entries
                    << ",\"dedup_wall_ns\":" << dedup_wall_ns << ",\"enqueue_wall_ns\":" << enqueue_wall_ns
                    << ",\"failed\":" << failed << ",\"observed_draws\":" << calls << ",\"observer_wall_ns\":" << elapsed_ns
                    << ",\"observer_mean_ns_per_observation\":" << (calls?elapsed_ns/calls:0)
                    << ",\"worker_batches\":" << m.batches << ",\"worker_frames\":" << m.frames << ",\"worker_frame_bytes\":" << m.bytes
                    << ",\"worker_encoding_ns\":" << m.encoding_ns << ",\"worker_io_ns\":" << m.io_ns
                    << ",\"worker_cpu_ns\":" << m.cpu_ns << ",\"worker_cpu_samples\":" << m.cpu_samples
                    << ",\"worker_cpu_cycles\":" << m.cpu_cycles << ",\"worker_cycle_samples\":" << m.cycle_samples << "}";
                out.flush();
                if (!out) LOG_WARNING(Render_Vulkan, "Cannot write guest recording cost report");
            }
            catch (const std::exception & e)
            {
                LOG_WARNING(Render_Vulkan, "Guest recording cost report: {}", e.what());
            }
    }

private:
    static constexpr size_t BatchEntries = 32;
    std::vector<Entry> pending_writes;
    std::shared_ptr<std::atomic_bool> writer_failed{std::make_shared<std::atomic_bool>(false)};
    std::filesystem::path path;
    Common::ThreadWorker & writer;
    // Digests of every recorded recipe instead of every recipe in full (about 220 MB for 140k).
    std::unordered_set<VideoCommon::ShaderProfile::Journal::Digest, VideoCommon::ShaderProfile::Journal::DigestHash> recorded;
    // The state of the last observed draw, and hashes of its parts
    GuestPipelineState state{};
    std::array<uint64_t, 4> state_hashes{};
    uint64_t last_prefix_id{};
    const void* channel{};
    VideoCommon::IR::Topology last_topology{};
    uint8_t last_host_draw_parameters{};
    std::array<uint64_t, SeenSlots> seen{};
    uint64_t calls{}, elapsed_ns{}, loaded_recipes{}, duplicate_entries{}, dedup_wall_ns{}, enqueue_wall_ns{};
    bool failed{};
    bool timing{};
    uint32_t sample_period{8};
    uint32_t quiet_limit{240};
    uint32_t quiet_frames{};
    bool skip_frame{};
    uint64_t frames{}, skipped_frames{}, wakes{}, new_transitions{};
    uint64_t sample_state{0x9e3779b97f4a7c15ULL};
    std::filesystem::path report_path;
    std::shared_ptr<VideoCommon::ShaderProfile::Journal::WriteMetrics> write_metrics;
};
} // namespace Vulkan
