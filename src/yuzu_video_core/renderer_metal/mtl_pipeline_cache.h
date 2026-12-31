// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <array>
#include <deque>
#include <filesystem>
#include <memory>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <pthread.h>

#include "common/unique_function.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_common/thread_worker.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/cbuf_size_dependencies.h"
#include "yuzu_video_core/completed_keys.h"
#include "yuzu_video_core/renderer_metal/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_metal/mtl_compute_pipeline.h"
#include "yuzu_video_core/renderer_metal/mtl_graphics_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/compute_pipeline_table.h"
#include "yuzu_video_core/renderer_vulkan/pipeline_transitions.h"
#include "yuzu_video_core/shader_cache.h"
#include "yuzu_video_core/stage_translation.h"

namespace VideoCore {
class ShaderNotify;
}

namespace VideoCommon {
class GuestPipelineRecorder;
}

namespace VideoCommon {
class MemoryUsageAccount;
}

namespace Metal {

class Device;
class Scheduler;

/// Key for a graphics pipeline, the shader hashes plus the baked state. Packed
/// because Hash() digests it bytewise and the shader cache writes it to disk the
/// same way. With padding two equal keys can hash differently.
#pragma pack(push, 1)
struct GraphicsPipelineCacheKey {
    std::array<uint64_t, 6> unique_hashes{};
    FixedPipelineState state{};
    /// Constant buffer reads an HLE macro turns into draw parameters, one bit per
    /// HLEReplacementAttributeType. The shader is compiled differently with them.
    uint32_t hle_replacements{};
    /// Bound cbuf byte sizes for banks queried by TexturePass (0 for non-dependent banks).
    std::array<std::array<uint32_t, 18>, 5> cbuf_sizes{};
    /// Guest texture/sampler pool limits when a stage queries ReadTexturePoolInfo().
    std::array<uint32_t, 2> texture_pool{};

    /// Bytewise: the key is packed, and memberwise comparison of the nested
    /// state showed up per draw.
    [[nodiscard]] bool operator==(const GraphicsPipelineCacheKey& other) const noexcept {
        return std::memcmp(this, &other, sizeof(*this)) == 0;
    }

    [[nodiscard]] size_t Hash() const noexcept;
    [[nodiscard]] size_t ShaderHash() const noexcept;
};
#pragma pack(pop)

static_assert(std::has_unique_object_representations_v<GraphicsPipelineCacheKey>,
              "The graphics key is hashed and serialized bytewise, so it must not have padding");

/// Same packing requirement as the graphics key, hashed over sizeof(*this) and
/// read from the disk cache straight into the struct.
#pragma pack(push, 1)
struct ComputePipelineCacheKey {
    uint64_t unique_hash{};
    uint32_t shared_memory_size{};
    std::array<uint32_t, 3> workgroup_size{};
    std::array<uint32_t, 8> cbuf_sizes{};
    uint32_t texture_table_size{};

    [[nodiscard]] bool operator==(const ComputePipelineCacheKey&) const noexcept = default;

    [[nodiscard]] size_t Hash() const noexcept;
};
#pragma pack(pop)

static_assert(std::has_unique_object_representations_v<ComputePipelineCacheKey>,
              "The compute key is hashed and serialized bytewise, so it must not have padding");

} // namespace Metal

namespace std {

template <>
struct hash<Metal::GraphicsPipelineCacheKey> {
    size_t operator()(const Metal::GraphicsPipelineCacheKey& key) const noexcept {
        return key.Hash();
    }
};

template <>
struct hash<Metal::ComputePipelineCacheKey> {
    size_t operator()(const Metal::ComputePipelineCacheKey& key) const noexcept {
        return key.Hash();
    }
};

} // namespace std

namespace Metal {

/// Whether attachment 0 blends against a second source colour. Shared with the
/// rasterizer, it changes the fragment shader's declared outputs so both the
/// recompiler and the pipeline key need it.
[[nodiscard]] bool ComputeAttachment0DualSourceBlend(
    const VideoCommon::IR::TargetsBlock& targets, const VideoCommon::IR::BlendBlock& blend);

/// How the shader has to declare a vertex input, given what the vertex
/// descriptor will hand it. The rasterizer calls this while building the
/// pipeline key, see the definition for why the two have to agree.
[[nodiscard]] Shader::AttributeType AttributeTypeOf(
    const VideoCommon::IR::VertexInputBlock::Attribute& attribute);

/// Compiles and caches Metal pipelines from guest shader programs. Shaped like
/// the Vulkan pipeline cache. Its Shader::Profile turns off capabilities Metal
/// doesn't have, which makes the recompiler emit its emulation paths.
class PipelineCache : public VideoCommon::ShaderCache {
public:
    explicit PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory, const Device& device,
                           Scheduler& scheduler, VideoCore::ShaderNotify& shader_notify);
    ~PipelineCache();

    void SetWaitingForScene(bool waiting);

    using CanSkipDrawFn = bool (*)(void*);

    /// Pipeline for the current graphics state, null while it's still compiling
    /// or if the compile failed. @p can_skip_fn is invoked only on a cache miss
    /// (or unbuilt pipeline) to decide whether the current draw may be skipped.
    [[nodiscard]] GraphicsPipeline* CurrentGraphicsPipeline(CanSkipDrawFn can_skip_fn = nullptr,
                                                            void* can_skip_ctx = nullptr);

    /// True when the last CurrentGraphicsPipeline skipped a pipeline whose build had not
    /// finished yet.
    [[nodiscard]] bool SkippedUnfinished() const noexcept {
        return skipped_unfinished;
    }

    /// Null when @p pipeline is still compiling and we can skip the draw instead
    /// of waiting on it. See use_asynchronous_shaders.
    [[nodiscard]] GraphicsPipeline* BuiltPipeline(GraphicsPipeline* pipeline,
                                                  CanSkipDrawFn can_skip_fn = nullptr,
                                                  void* can_skip_ctx = nullptr) const noexcept;

    /// Returns the pipeline for the current compute state, or null.
    [[nodiscard]] ComputePipeline* CurrentComputePipeline(const VideoCommon::IR::ComputeCommand& command);

    void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback,
                           std::string_view content_identity, std::string_view game_path,
                           std::string_view game_context, VideoCore::ShaderImportRequest* import);

    void SetMemoryUsageAccount(VideoCommon::MemoryUsageAccount* account) noexcept {
        memory_usage = account;
    }

    void EndFrame() noexcept;

    [[nodiscard]] DepthStencilCache& GetDepthStencilCache() noexcept {
        return depth_stencil_cache;
    }

    /// State the rasterizer fills in before asking for a pipeline.
    void SetGraphicsState(const FixedPipelineState& state) {
        if (graphics_state == state) {
            return;
        }
        graphics_state = state;
        ++graphics_state_generation;
    }
    [[nodiscard]] const FixedPipelineState& GraphicsState() const noexcept {
        return graphics_state;
    }

private:
    /// Arena pools for one translation. Released between pipelines.
    using ShaderPools = VideoCommon::ShaderPools;

    /// Full off-thread graphics translation + compilation job (IR -> SPIR-V -> MSL -> PSO).
    struct PendingGraphicsPipeline {
        GraphicsPipelineCacheKey key;
        std::string portable_key;
        GraphicsEnvironments environments;
        std::unique_ptr<GraphicsPipeline> pipeline;
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> claimed{false};
        /// Worker that claimed the build, set before its claim.
        std::atomic<pthread_t> builder{};
        bool done{false};
    };

    [[nodiscard]] bool CanSkipCurrentDraw() const noexcept;
    [[nodiscard]] bool CanReuseLastLookup(
        VideoCommon::IR::Topology topology,
        uint32_t hle_replacements) const noexcept;
    [[nodiscard]] bool QueueGraphicsPipeline(const GraphicsPipelineCacheKey& key,
                                             std::string portable_key);
    void DrainCompletedGraphicsPipelines();
    /// @p key is taken by value: callers may pass the key stored in the pending_graphics node
    /// this erases.
    void FinishPendingGraphics(GraphicsPipelineCacheKey key);
    void SerializeGraphicsPipeline(const GraphicsPipelineCacheKey& key,
                                   GraphicsEnvironments& environments,
                                   std::string portable_key = {},
                                   std::shared_ptr<std::string> portable_id = {});
    [[nodiscard]] std::string CapturePortableGraphicsKey(const GraphicsPipelineCacheKey& key) const;
    void AssociatePortableRecord(const std::string& record_id);
    void AliasPortableRecord(std::shared_ptr<std::string> source_id, std::string new_key);
    void ImportProfile(const std::filesystem::path& store, const std::filesystem::path& base_dir,
                       uint64_t title_id, std::string_view content_identity, std::string_view game_path,
                       std::string_view game_context, std::stop_token stop_loading,
                       const VideoCore::DiskResourceLoadCallback& callback,
                       VideoCore::ShaderImportRequest& request);
    bool TryImportedGraphics(const GraphicsPipelineCacheKey& key);
    ComputePipeline* TryImportedCompute(const VideoCommon::IR::ComputeCommand& command,
                                        const ComputePipelineCacheKey& key,
                                        const VideoCommon::ShaderInfo& shader);
    struct ImportedPipelines;
    std::unique_ptr<ImportedPipelines> imported_pipelines;

    /// Adds a built pipeline to the caches. The loader runs it under its lock, before the game
    /// starts; afterwards only the GPU thread may.
    using Publish = Common::UniqueFunction<void>;
    /// Builds one stored pipeline on a worker. Its result is empty when there is nothing to add.
    using StoredBuild = Common::UniqueFunction<Publish>;
    struct BackgroundWarmup;
    std::unique_ptr<BackgroundWarmup> background_warmup;
    void StartBackgroundWarmup(std::deque<StoredBuild> builds);
    /// @p despite_pressure lets one build through while memory is nearly full
    void QueueBackgroundBuild(bool despite_pressure = false);
    void PublishBackgroundBuilds();
    void ResumeBackgroundWarmup() noexcept;
    [[nodiscard]] bool IsUnderMemoryPressure() const noexcept;
    std::filesystem::path portable_cache_filename;
    std::string capture_context;
    bool recording_enabled{false};
    std::unordered_set<ComputePipelineCacheKey> recorded_compute_keys;
    // Retained only for metal.bin-preloaded pipelines while portable recording is active,
    // and moved out on first observed use to seed missing vulkan.nxc records.
    std::unordered_map<const GraphicsPipeline*, std::vector<VideoCommon::FileEnvironment>>
        preloaded_graphics_envs;
    std::unordered_map<const ComputePipeline*, VideoCommon::FileEnvironment>
        preloaded_compute_envs;

    void NormalizeGraphicsCbufSizes(GraphicsPipelineCacheKey& key) const;
    void ObserveGraphicsEnvironments(const GraphicsPipelineCacheKey& key,
                                     const GraphicsEnvironments& environments,
                                     const GraphicsPipeline* pipeline);
    [[nodiscard]] static GraphicsPipelineCacheKey WithoutUnknownDependencies(
        GraphicsPipelineCacheKey key);

    /// build_in_parallel hands the MSL compile to the worker pool. False for the
    /// disk loader, it's already on a worker and needs the pipeline finished
    /// before it counts it as built.
    [[nodiscard]] std::unique_ptr<GraphicsPipeline> CreateGraphicsPipeline(
        ShaderPools& pools, const GraphicsPipelineCacheKey& key,
        const GraphicsEnvironments& envs, bool build_in_parallel = true,
        bool is_numeric_variant = false);

    [[nodiscard]] std::unique_ptr<GraphicsPipeline> BuildGraphicsNumericVariant(
        const GraphicsPipelineCacheKey& key);

    /// Builds a compute pipeline from @p env instead of the live registers,
    /// that's what lets the disk loader preload compute at all.
    /// build_in_parallel hands SPIRV-Cross + MSL + PSO creation to the worker pool.
    [[nodiscard]] std::unique_ptr<ComputePipeline> CreateComputePipeline(
        ShaderPools& pools, const ComputePipelineCacheKey& key, Shader::Environment& env,
        bool build_in_parallel = true, const VideoCommon::IR::ComputeCommand* command = nullptr,
        bool is_numeric_variant = false);

    [[nodiscard]] std::unique_ptr<ComputePipeline> BuildComputeNumericVariant(
        const ComputePipelineCacheKey& key, const VideoCommon::IR::ComputeCommand& command);

    const Device& device;
    Scheduler& scheduler;
    /// Drives the frontend's "Building N shader(s)" indicator. Pair every build,
    /// a MarkShaderBuilding with no MarkShaderComplete leaves the counter stuck
    /// above zero for the rest of the session.
    VideoCore::ShaderNotify& shader_notify;

    /// Whether a draw can be SKIPPED while its pipeline is still compiling
    /// instead of stalling the scheduler thread in WaitBuilt. Read once, we
    /// check it per draw and the setting must not change mid-session.
    const bool use_asynchronous_shaders;
    mutable bool skipped_unfinished{false};
    size_t live_background_workers{1};
    bool waiting_for_scene{};

    // Version stamped into the shader cache file. MUST be bumped whenever the
    // pipeline key layout or the translation changes. Entries are [env...][key]
    // with no length prefix, so a key that grew or shrank by one byte desyncs
    // the reader and every entry after it is parsed misaligned and preloaded
    // under a nonsense key. The guard in LoadPipelines only catches absurd
    // values, not plausible garbage.
    //
    // 2: tessellation domain state added to FixedPipelineState.
    // 3: constant_binding added to FixedPipelineState.
    // 4: depth_format/stencil_format removed from FixedPipelineState. Metal 4
    //    has no depth setter on the pipeline descriptor, so they only
    //    multiplied the pipeline count.
    // 5: VertexBinding gained `instanced`, an instanced stream at frequency
    //    zero is a third state a divisor alone can't express. A version-4 cache
    //    read through the new layout gives garbage strides and step functions,
    //    which draws as screen-wide smeared geometry, the exact bug the field
    //    was added to fix.
    // 6: hle_replacements added to the graphics key.
    // 7: unwritten texture descriptors no longer translate as 1D.
    // 8: direct bindless separate-sampler tables enabled (Set 1).
    // 9: cbuf_sizes and texture_pool/texture_table_size added to pipeline keys
    //    (matching Vulkan's CbufSizeDependencies).
    // 10: multi-word texture handles and loop-invariant predicate phis change
    //     translated descriptors.
    // 11: packed texture handles traced through addition and bit extraction.
    /// Byte size of the on-disk graphics key. A literal on purpose, see the
    /// static_assert below.
    static constexpr size_t GRAPHICS_KEY_SIZE = 1188;
    static constexpr uint32_t CACHE_VERSION = 11;

    /// Tripwire for the above, and it's a LITERAL on purpose. It used to be
    /// `48 + sizeof(FixedPipelineState)`, which is tautological, it tracked the
    /// struct it was meant to police. Adding a field there changed the on-disk
    /// layout in silence and every existing cache got misread. If this fires,
    /// bump CACHE_VERSION *and* the number, never just the number.
    static_assert(sizeof(GraphicsPipelineCacheKey) == GRAPHICS_KEY_SIZE,
                  "The graphics key layout changed - bump CACHE_VERSION above");

    std::filesystem::path pipeline_cache_filename;


    Shader::Profile profile;
    /// Render stages inline the global memory helpers: DontInline there makes
    /// TOTK flicker (seen through MoltenVK), only compute builds need it.
    Shader::Profile graphics_profile;
    Shader::HostTranslateInfo host_info;
    /// host_info with the storage buffer windows graphics stages search for global memory reached
    /// through loaded pointers
    Shader::HostTranslateInfo graphics_host_info;

    FixedPipelineState graphics_state{};

    GraphicsPipelineCacheKey graphics_key{};
    VideoCommon::CbufSizeDependencies cbuf_size_dependencies;
    VideoCommon::GraphicsCbufSizeState<5, 18> graphics_cbuf_size_state;

    ComputePipelineCacheKey compute_key{};

    GraphicsPipeline* current_graphics_pipeline{};

    /// Pipelines drawn right after a given one, so most draws find theirs without
    /// hashing the full key. Starts as a small linear list and automatically promotes
    /// to a shader-hash (then full-hash) index once outgoing transitions grow beyond 16.
    /// Entries of an unordered_map stay where they are, and graphics_cache never erases.
    using GraphicsTransitionTable =
        Vulkan::PipelineTransitions<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>>;
    std::unordered_map<const void*, GraphicsTransitionTable> graphics_transitions;
    const void* last_graphics_entry{};
    /// Bumped by SetGraphicsState. A lookup made at the current generation, with the
    /// same stages, answers the next one without comparing keys.
    uint64_t graphics_state_generation{1};
    uint64_t looked_up_generation{};

    // Fast-path state: skip RefreshStages and cbuf-size/key checks when no pipeline
    // register, shader, topology, channel, or cbuf-size dependency changed since last draw.
    GraphicsPipeline* fast_lookup_pipeline{};
    const void* fast_lookup_engine{};
    VideoCommon::IR::Topology fast_lookup_topology{};
    uint32_t fast_lookup_hle_replacements{};
    uint64_t fast_lookup_revision{};

    std::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>>
        graphics_cache;
    std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>
        pending_graphics;
    std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>
        pending_unknown_sizes;
    struct StageTranslationCache;
    std::unique_ptr<StageTranslationCache> stage_cache;
    VideoCommon::CompletedKeys<GraphicsPipelineCacheKey> completed_graphics;
    VideoCommon::GraphicsEnvironment::SnapshotCache snapshot_cache;

    Vulkan::ComputePipelineTable<ComputePipeline, ComputePipelineCacheKey> compute_cache;
    /// How many times we retried a kernel that failed to build. See
    /// CurrentComputePipeline, a build can fail just because the guest hasn't
    /// written the code yet and a later dispatch gets it right.
    std::unordered_map<ComputePipelineCacheKey, uint32_t> compute_failures;

    DepthStencilCache depth_stencil_cache;

    ShaderPools main_pools;

    /// Worker pool for shader translation and compilation, spawned with an 8 MiB
    /// stack so SPIRV-Cross runs inline without helper-thread hops.
    std::unique_ptr<ShaderWorkerPool> workers;

    /// Writes cache entries off the draw path, the caller is mid-frame. Declared
    /// last so the construction order matches the initialiser list.
    Common::StatefulThreadWorker<> serialization_thread;

    /// Flushes dirty Metal 4 archive(s) periodically once the worker pool goes idle.
    void MaybeFlushMetal4Archive(bool graphics_added, bool compute_added);
    /// Serialization-thread only, so these need no synchronisation.
    uint32_t graphics_pipelines_since_archive_flush{};
    uint32_t compute_pipelines_since_archive_flush{};
    std::chrono::steady_clock::time_point last_archive_flush{};
    /// Declared after serialization_thread so its destructor flushes before the worker exits.
    std::unique_ptr<VideoCommon::GuestPipelineRecorder> guest_recipe_recorder;
    VideoCommon::MemoryUsageAccount* memory_usage = nullptr;
};

} // namespace Metal
