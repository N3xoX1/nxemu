// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/shader_profile_runtime.h"
#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <cstdint>
#include "yuzu_common/thread_worker.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/cbuf_size_dependencies.h"
#include "yuzu_video_core/renderer_vulkan/async_pipeline_build.h"
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/shader_cache.h"
#include "yuzu_video_core/shader_profile_prebuild.h"
#include "yuzu_video_core/pipeline_cache_store.h"

namespace Core {
class System;
}

namespace Shader::IR {
struct Program;
}

namespace VideoCore {
class ShaderNotify;
}

namespace Vulkan {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

struct ComputePipelineCacheKey {
    uint64_t unique_hash;
    uint32_t shared_memory_size;
    std::array<uint32_t, 3> workgroup_size;
    std::array<uint32_t, 8> cbuf_sizes;
    uint32_t texture_table_size;
    uint32_t reserved;

    size_t Hash() const noexcept;

    bool operator==(const ComputePipelineCacheKey& rhs) const noexcept;

    bool operator!=(const ComputePipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }
};
static_assert(std::has_unique_object_representations_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<ComputePipelineCacheKey>);

} // namespace Vulkan

namespace std {

template <>
struct hash<Vulkan::ComputePipelineCacheKey> {
    size_t operator()(const Vulkan::ComputePipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};

} // namespace std

namespace Vulkan {

class ComputePipeline;
class GuestPipelineRecipeProbe;
class GuestPipelineRecorder;
class DescriptorPool;
class Device;
class PipelineStatistics;
class RenderPassCache;
class Scheduler;
class StagingBufferPool;

using VideoCommon::ShaderInfo;

struct ShaderPools {
    void ReleaseContents() {
        flow_block.ReleaseContents();
        block.ReleaseContents();
        inst.ReleaseContents();
    }

    Shader::ObjectPool<Shader::IR::Inst> inst{8192};
    Shader::ObjectPool<Shader::IR::Block> block{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block{32};
};

class PipelineCache : public VideoCommon::ShaderCache {
public:
    explicit PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, const Device& device,
                           Scheduler& scheduler, DescriptorPool& descriptor_pool,
                           GuestDescriptorQueue& guest_descriptor_queue,
                           RenderPassCache& render_pass_cache, BufferCache& buffer_cache,
                           TextureCache& texture_cache, VideoCore::ShaderNotify& shader_notify_,
                           StagingBufferPool& staging_pool);
    ~PipelineCache();

    void WaitForBuilds();
    void RecordDiagnosticFrame();

    [[nodiscard]] GraphicsPipeline* CurrentGraphicsPipeline(bool is_indirect = false);

    /// See StateTracker::DynamicGroups
    [[nodiscard]] VideoCommon::IR::GroupMask DynamicGroups() const {
        return dynamic_groups;
    }

    [[nodiscard]] const DynamicFeatures& Features() const {
        return dynamic_features;
    }

    void SetBeforeBlockingLookup(std::function<void()>&& callback) {
        before_blocking_lookup = std::move(callback);
    }

    /// Waits for the pipeline of the current draw when CurrentGraphicsPipeline skipped it only
    /// because its build had not finished. Returns null otherwise.
    [[nodiscard]] GraphicsPipeline* WaitForCurrentGraphicsPipeline();

    /// True when the last CurrentGraphicsPipeline skipped a pipeline whose build has not finished
    [[nodiscard]] bool SkippedUnfinished() const noexcept {
        return skipped_unfinished;
    }

    [[nodiscard]] ComputePipeline* CurrentComputePipeline(const VideoCommon::IR::ComputeCommand& command);

    [[nodiscard]] bool NeedsGuestRegisters() const noexcept {
        return guest_recipe_probe != nullptr || guest_recipe_recorder != nullptr;
    }

    void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity = {}, std::string_view game_path = {}, std::string_view game_context = {}, VideoCore::ShaderImportRequest* import = nullptr);

private:
    struct PendingGraphicsPipeline {
        GraphicsPipelineCacheKey key;
        GraphicsEnvironments environments;
        AsyncPipelineBuild<GraphicsPipeline> build;
        NativePipelineBuildQueue::Handle request;
    };

    struct ForeignGraphics {
        GraphicsPipelineCacheKey key;
        std::vector<VideoCommon::FileEnvironment> environments;
        std::string record_id;
        std::shared_ptr<GraphicsPipeline> pipeline;
    };
    struct ForeignCompute {
        ComputePipelineCacheKey key;
        VideoCommon::FileEnvironment environment;
        std::string record_id;
        std::unique_ptr<ComputePipeline> pipeline;
    };
    bool TryReuseGraphics();
    ComputePipeline* TryReuseCompute(const VideoCommon::IR::ComputeCommand& command,
                                     ComputePipelineCacheKey& key, const ShaderInfo* shader);
    // First draw of a synthetic pipeline, through whichever key reaches it: confirms it with the live answers to
    // its environments' questions, storing them as a recorded record, or retires it. False when retired: the
    // draw then builds its own pipeline.
    // By value: retiring erases the cache entries that own it.
    bool CheckSyntheticGraphics(std::shared_ptr<GraphicsPipeline> pipeline);
    // False when the compute pipeline of key was retired.
    bool CheckSyntheticCompute(const VideoCommon::IR::ComputeCommand& command,
                               const ComputePipelineCacheKey& key, const ShaderInfo* shader);
    void StoreObservedRecord(std::string key, std::vector<std::string> environments);
    void CountSynthetic(const char* mismatch, uint64_t key_hash);
    void AssociateForeignRecord(std::string record_id);
    static ComputePipelineCacheKey WithoutSizes(ComputePipelineCacheKey key);

    bool ShouldWaitForAsyncPipeline() const noexcept;
    bool QueueGraphicsPipeline(const GraphicsPipelineCacheKey& key);
    void FinishGraphicsPipeline(const GraphicsPipelineCacheKey& key);
    bool WithdrawGraphicsPipeline(const std::shared_ptr<PendingGraphicsPipeline>& job);
    void FinalizeReadyGraphicsPipelines();
    void SerializeGraphicsEnvironments(const GraphicsPipelineCacheKey& key,
                                       GraphicsEnvironments& environments);

    [[nodiscard]] bool CanReuseLastLookup(VideoCommon::IR::Topology topology,
                                          bool host_draw_parameters) const;
    [[nodiscard]] GraphicsPipeline* LookupGraphicsPipeline();

    [[nodiscard]] GraphicsPipeline* CurrentGraphicsPipelineSlowPath();

    [[nodiscard]] GraphicsPipeline* BuiltPipeline(GraphicsPipeline* pipeline) noexcept;

    /// Clears the constant buffer and texture pool sizes the key's shaders do not depend on
    void NormalizeCbufSizes(GraphicsPipelineCacheKey& key) const;
    [[nodiscard]] GraphicsPipelineCacheKey Normalized(GraphicsPipelineCacheKey key) const;

    /// Key of the pending build whose translation tells which sizes the current key keeps
    [[nodiscard]] static GraphicsPipelineCacheKey WithoutSizes(GraphicsPipelineCacheKey key);

    [[nodiscard]] bool HasUnknownSizes(const GraphicsPipelineCacheKey& key) const;

    /// Builds the pipeline of the current draw. An urgent build goes before every queued one.
    std::shared_ptr<GraphicsPipeline> CreateGraphicsPipeline(bool urgent = false);

    std::unique_ptr<GraphicsPipeline> CreateGraphicsPipeline(
        ShaderPools& pools, const GraphicsPipelineCacheKey& key,
        std::span<Shader::Environment* const> envs, PipelineStatistics* statistics,
        bool build_in_parallel, const std::function<bool()>* skip_build = nullptr,
        vk::PipelineCache* driver_cache = nullptr, bool is_numeric_variant = false);

    std::unique_ptr<GraphicsPipeline> BuildGraphicsNumericVariant(
        const GraphicsPipelineCacheKey& key);

    std::unique_ptr<ComputePipeline> CreateComputePipeline(
        const VideoCommon::IR::ComputeCommand& command, const ComputePipelineCacheKey& key,
        const ShaderInfo* shader);

    std::unique_ptr<ComputePipeline> CreateComputePipeline(ShaderPools& pools,
                                                           const ComputePipelineCacheKey& key,
                                                           Shader::Environment& env,
                                                           PipelineStatistics* statistics,
                                                           bool build_in_parallel,
                                                           vk::PipelineCache* driver_cache = nullptr, bool is_numeric_variant = false);

    std::unique_ptr<ComputePipeline> BuildComputeNumericVariant(
        const ComputePipelineCacheKey& key, const VideoCommon::IR::ComputeCommand& command);

    /// Returns whether the file now holds what the cache does
    bool SerializeVulkanPipelineCache(const std::filesystem::path& filename,
                                      const vk::PipelineCache& pipeline_cache, uint32_t cache_version);

    vk::PipelineCache LoadVulkanPipelineCache(const std::filesystem::path& filename,
                                              uint32_t expected_cache_version);

    const Device& device;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;
    VtgScratchAllocator vtg_scratch;
    DescriptorPool& descriptor_pool;
    std::unique_ptr<VtgIndirectPass> vtg_indirect_pass;
    GuestDescriptorQueue& guest_descriptor_queue;
    RenderPassCache& render_pass_cache;
    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    VideoCore::ShaderNotify& shader_notify;
    bool use_asynchronous_shaders{};
    bool large_texture_arrays_in_table{};
    bool urgent_graphics_build{};
    bool skipped_unfinished{};
    std::function<void()> before_blocking_lookup = [] {};
    bool wait_for_current_draw{};
    bool current_draw_indirect{};
    bool use_vulkan_pipeline_cache{};
    /// The driver has a disk cache of its own. The pipelines built ahead are left to it: in ours,
    /// they would take 500 MB of memory and 2 s of each start in Tears of the Kingdom.
    bool driver_keeps_pipelines{};

    GraphicsPipelineCacheKey graphics_key{};
    /// graphics_key.state before MaskUnusedState
    FixedPipelineState::MaskedFields unmasked_fields{};
    GraphicsPipeline* current_pipeline{};
    // State of the last full lookup, valid while no register of the key changes
    GraphicsPipeline* fast_lookup_pipeline{};
    const Tegra::Engines::Maxwell3D* fast_lookup_engine{};
    VideoCommon::IR::Topology fast_lookup_topology{};
    bool fast_lookup_host_draw_parameters{};
    uint64_t fast_lookup_revision{};
    // Channel and draw inputs of the last FixedPipelineState refresh, to skip rebuilding it when
    // only shaders changed
    const Tegra::Engines::Maxwell3D* fixed_state_engine{};
    VideoCommon::IR::Topology fixed_state_topology{};
    bool fixed_state_host_draw_parameters{};
    CbufSizeDependencies cbuf_size_dependencies;
    GraphicsCbufSizeState<5, 18> graphics_cbuf_size_state;

    using ComputeCache = std::unordered_map<ComputePipelineCacheKey, std::unique_ptr<ComputePipeline>>;
    using GraphicsCache = std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<GraphicsPipeline>>;
    ComputeCache compute_cache;
    // Shared: an HLE macro key without replacements maps to the pipeline of its non-HLE twin.
    GraphicsCache graphics_cache;
    /// HLE macro keys translated without any constant buffer replacement. The hint only changes
    /// generated code through those replacements, so these match their non-HLE twin.
    std::unordered_set<GraphicsPipelineCacheKey> hle_unreplaced_keys;

    std::unique_ptr<VideoCommon::ShaderProfile::Runtime::Report> runtime_report;
    VideoCommon::ShaderProfile::Runtime::QuarantinedKeys<GraphicsPipelineCacheKey> quarantined_graphics;
    VideoCommon::ShaderProfile::Runtime::QuarantinedKeys<ComputePipelineCacheKey> quarantined_compute;
    using ForeignGraphicsMap = std::unordered_map<GraphicsPipelineCacheKey,std::vector<std::shared_ptr<ForeignGraphics>>>;
    using ForeignComputeMap = std::unordered_map<ComputePipelineCacheKey,std::vector<std::shared_ptr<ForeignCompute>>>;
    ForeignGraphicsMap foreign_graphics;
    ForeignComputeMap foreign_compute;
    VideoCommon::ShaderProfile::ProgramEquivalence program_equivalence;
    uint64_t cross_version_accepted{},cross_version_rejected{};
    // Pipelines built from synthetic records keep their stored environments, with the questions their
    // translation asked, until their first draw. Graphics pipelines are known by object: aliases of other keys
    // (HLE and topology twins, narrower sizes) share them.
    struct SyntheticGraphics {
        std::vector<VideoCommon::StoredEnvironment> envs;
        std::vector<VideoCommon::ShaderProfile::AskedQuestions> questions;
    };
    struct SyntheticCompute {
        VideoCommon::StoredEnvironment env;
        VideoCommon::ShaderProfile::AskedQuestions questions;
    };
    using SyntheticGraphicsMap = std::unordered_map<const GraphicsPipeline*, SyntheticGraphics>;
    using SyntheticComputeMap = std::unordered_map<ComputePipelineCacheKey, SyntheticCompute>;
    SyntheticGraphicsMap synthetic_graphics;
    SyntheticComputeMap synthetic_compute;
    // Synthetic pipelines of plain keys: their translation never asked about HLE replacements, so an HLE draw
    // uses one only after its own translation finds none, whatever key or alias leads it there.
    std::unordered_set<const GraphicsPipeline*> hle_unproven;
    // Replaced synthetic pipelines stay alive: transitions of other pipelines may still point to them.
    std::vector<std::shared_ptr<GraphicsPipeline>> retired_graphics;
    std::vector<std::unique_ptr<ComputePipeline>> retired_compute;
    uint64_t synthetic_confirmed{}, synthetic_replaced{};
    std::map<std::string, uint64_t> synthetic_mismatches;

    ShaderPools main_pools;

    Shader::Profile profile;
    Shader::Profile vtg_profile;
    Shader::HostTranslateInfo host_info;
    /// host_info, plus the pointer windows only graphics pipelines bind
    Shader::HostTranslateInfo graphics_host_info;

    std::string capture_context;
    std::string cache_context;
    std::filesystem::path pipeline_cache_filename;

    std::filesystem::path vulkan_pipeline_cache_filename;
    vk::PipelineCache vulkan_pipeline_cache;
    vk::PipelineCache no_pipeline_cache; // always empty

    // Disk-cache loading only; runtime translation and native builds use runtime_builds.
    Common::ThreadWorker workers;
    Common::ThreadWorker serialization_thread;
    DynamicFeatures dynamic_features;
    VideoCommon::IR::GroupMask dynamic_groups{};
    std::unique_ptr<GuestPipelineRecipeProbe> guest_recipe_probe;
    std::unique_ptr<GuestPipelineRecorder> guest_recipe_recorder;
    VideoCommon::GraphicsEnvironment::SnapshotCache snapshot_cache;
    using PendingGraphicsMap = std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>;
    PendingGraphicsMap pending_graphics;
    // First pending build of each set of shaders whose constant buffer dependencies are unknown,
    // by its key without constant buffer and texture pool sizes. Translation is what reveals them.
    PendingGraphicsMap pending_unknown_sizes;
    std::mutex completed_mutex;
    std::vector<GraphicsPipelineCacheKey> completed_graphics;
    std::atomic_bool has_completed_graphics{};
    // Drained explicitly before the progressive inputs and Vulkan objects are released.
    NativePipelineBuildQueue runtime_builds;
    struct ProgressiveWarmup;
    std::unique_ptr<ProgressiveWarmup> progressive_warmup;

    /// The limit pipelines built ahead must keep to; null when the driver takes several at a time
    NativePipelineBuildQueue* SerialBuildLimit();

    /// Compiles a recipe for what the driver keeps of it, and drops the pipeline.
    VideoCommon::ShaderProfile::Built BuildAndDrop(const VideoCommon::ShaderProfile::Recipe& recipe);
    std::unique_ptr<VideoCommon::ShaderProfile::StaticPrebuild> game_shaders;
};

} // namespace Vulkan
