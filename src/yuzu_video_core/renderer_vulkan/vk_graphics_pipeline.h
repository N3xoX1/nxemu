// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_shader_recompiler/vtg_as_compute.h"
#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/descriptor_lookup.h"
#include "yuzu_video_core/renderer_vulkan/numeric_type_variants.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/pointer_windows.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_runtime_texture_set.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
class ShaderNotify;
}

namespace Vulkan {

struct GraphicsPipelineCacheKey {
    std::array<uint64_t, 6> unique_hashes;
    std::array<std::array<uint32_t, 18>, 5> cbuf_sizes;
    /// Texture and sampler table sizes, zero unless a shader indexes them with runtime handles
    std::array<uint32_t, 2> texture_pool;
    FixedPipelineState state;

    size_t Hash() const noexcept;

    bool operator==(const GraphicsPipelineCacheKey& rhs) const noexcept;

    bool operator!=(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }

    [[nodiscard]] bool EqualsWithoutCbufSizes(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return unique_hashes == rhs.unique_hashes && texture_pool == rhs.texture_pool &&
               std::memcmp(&state, &rhs.state, state.Size()) == 0;
    }

    [[nodiscard]] bool HasNonZeroCbufSizes() const noexcept {
        for (const std::array<uint32_t, 18>& stage : cbuf_sizes) {
            for (const uint32_t s : stage) {
                if (s != 0) {
                    return true;
                }
            }
        }
        return false;
    }

    size_t Size() const noexcept {
        return sizeof(unique_hashes) + sizeof(cbuf_sizes) + sizeof(texture_pool) + state.Size();
    }
};
static_assert(std::has_unique_object_representations_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<GraphicsPipelineCacheKey>);

} // namespace Vulkan

namespace std {
template <>
struct hash<Vulkan::GraphicsPipelineCacheKey> {
    size_t operator()(const Vulkan::GraphicsPipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};
} // namespace std

namespace Vulkan {

class BindlessHeap;
class Device;
class PipelineStatistics;
class RenderPassCache;
class RescalingPushConstant;
class RenderAreaPushConstant;
class Scheduler;

class StagingBufferPool;
class VtgIndirectPass;

/// Memory for the buffers shared between the stages of the draws running as compute
class VtgScratchAllocator {
public:
    explicit VtgScratchAllocator(const Device& device, Scheduler& scheduler,
                                 StagingBufferPool& staging_pool);

    /// Returns a buffer and the offset of a region that lives until the tick following the
    /// current one completes
    [[nodiscard]] std::pair<VkBuffer, VkDeviceSize> Allocate(VkDeviceSize size);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;
    VkDeviceSize alignment;
    std::vector<StagingBufferRef> chunks;
    VkBuffer buffer{};
    VkDeviceSize base{};
    VkDeviceSize capacity{};
    VkDeviceSize used{};
    uint64_t tick{};
};

/// Vertex and geometry stages of a pipeline running as compute before the draw
struct VtgPipelineInfo {
    static constexpr size_t VERTEX = 0;
    static constexpr size_t GEOMETRY = 1;
    static constexpr size_t NUM_COMPUTE_STAGES = 2;

    std::array<vk::ShaderModule, NUM_COMPUTE_STAGES> modules;
    /// Shader information of each stage, including the storage buffers added to it
    std::array<Shader::Info, NUM_COMPUTE_STAGES> infos;
    Shader::VtgVertexBindings vertex_bindings;
    Shader::VtgGeometryBindings geometry_bindings;
    Shader::VtgTopology topology{};
    /// Words of a vertex written by each stage
    uint32_t vertex_stride{};
    uint32_t geometry_stride{};
    VtgScratchAllocator* scratch{};
    StagingBufferPool* staging_pool{};
    /// Prepares draws whose arguments the guest GPU wrote
    VtgIndirectPass* indirect_pass{};
    /// Only the vertex stage runs as compute, to write what transform feedback captures on hosts
    /// without it. The pipeline draws with its own shaders.
    bool is_transform_feedback{};
    Shader::VtgTransformFeedback transform_feedback;
};

class GraphicsPipeline {
    static constexpr size_t NUM_STAGES = Tegra::Engines::Maxwell3D::Regs::MaxShaderStage;

public:
    explicit GraphicsPipeline(
        Scheduler& scheduler, BufferCache& buffer_cache, TextureCache& texture_cache,
        vk::PipelineCache& pipeline_cache, VideoCore::ShaderNotify* shader_notify,
        const Device& device, DescriptorPool& descriptor_pool,
        RuntimeTextureSets& runtime_texture_sets,
        GuestDescriptorQueue& guest_descriptor_queue, NativePipelineBuildQueue* worker_thread,
        PipelineStatistics* pipeline_statistics, RenderPassCache& render_pass_cache,
        const GraphicsPipelineCacheKey& key, std::array<vk::ShaderModule, NUM_STAGES> stages,
        const std::array<const Shader::Info*, NUM_STAGES>& infos, bool rasterizes_lines,
        std::unique_ptr<VtgPipelineInfo> vtg_info = nullptr, bool urgent_build = false);
    ~GraphicsPipeline();

    GraphicsPipeline& operator=(GraphicsPipeline&&) noexcept = delete;
    GraphicsPipeline(GraphicsPipeline&&) noexcept = delete;

    GraphicsPipeline& operator=(const GraphicsPipeline&) = delete;
    GraphicsPipeline(const GraphicsPipeline&) = delete;

    void AddTransition(GraphicsPipeline* transition, const GraphicsPipelineCacheKey& transition_key);

    /// Registers the other key served by this pipeline, so both stay on the fast path of Next.
    void SetSharedKey(const GraphicsPipelineCacheKey& shared_key_) noexcept {
        shared_key = shared_key_;
        shared_key_sig = ShaderSig(shared_key_);
        shared_key_has_cbuf_sizes = shared_key_.HasNonZeroCbufSizes();
        has_shared_key = true;
        shared_recipe_prefix = 0;
    }

    /// Configures a draw. Reads the bindings an earlier draw of this pipeline published and
    /// replaces only the parts that changed since (see bindings/draw_bindings.h).
    /// Returns the pipeline used for the draw (this or a numeric-type variant), or null on failure.
    [[nodiscard]] GraphicsPipeline* Configure(bool is_indexed, bool is_indirect);

    using NumericVariantBuilder =
        std::function<std::unique_ptr<GraphicsPipeline>(const GraphicsPipelineCacheKey&)>;

    [[nodiscard]] bool HasNumericTypeBindings() const noexcept {
        return numeric_variants != nullptr;
    }

    void SetNumericVariantBuilder(NumericVariantBuilder builder) {
        if (numeric_variants) {
            numeric_variants->builder = std::move(builder);
        }
    }

    void MarkNumericVariant() noexcept {
        if (numeric_variants) {
            numeric_variants->is_variant = true;
        }
    }

    /// After the draw is recorded: while nothing else is, the pipeline and the descriptor set of
    /// the published bindings stay bound
    void EndDraw() noexcept;

    /// recipe_prefix: the recipe recorder's memo for the matched key, valid until the next call.
    [[nodiscard]] GraphicsPipeline* Next(const GraphicsPipelineCacheKey& current_key,
                                         bool current_has_cbuf_sizes,
                                         uint64_t*& recipe_prefix) noexcept {
        const uint64_t sig = ShaderSig(current_key);
        const auto keys_match = [&](const GraphicsPipelineCacheKey& lhs,
                                    bool lhs_has_cbuf_sizes) noexcept {
            if (!lhs_has_cbuf_sizes && !current_has_cbuf_sizes) [[likely]] {
                return lhs.EqualsWithoutCbufSizes(current_key);
            }
            return lhs == current_key;
        };
        if (key_sig == sig && keys_match(key, key_has_cbuf_sizes)) {
            recipe_prefix = &key_recipe_prefix;
            return this;
        }
        if (has_shared_key && shared_key_sig == sig &&
            keys_match(shared_key, shared_key_has_cbuf_sizes)) {
            recipe_prefix = &shared_recipe_prefix;
            return this;
        }
        const size_t count = transition_sigs.size();
        for (size_t i = 0; i < count; ++i) {
            if (transition_sigs[i] == sig &&
                keys_match(transition_keys[i], transition_has_cbuf_sizes[i] != 0)) {
                recipe_prefix = &transition_recipe_prefixes[i];
                return transitions[i];
            }
        }
        return nullptr;
    }

    /// Helps build a queued pipeline if the shared compiler limit has a free slot
    void BuildIfQueued();

    [[nodiscard]] bool IsBuilt() const noexcept {
        return is_built.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsFailed() const noexcept {
        return build_complete.load(std::memory_order_acquire) && !IsBuilt();
    }

    [[nodiscard]] VkPipelineStageFlags ImageWriteStages() const noexcept {
        return image_write_stages;
    }

    [[nodiscard]] bool CanGroupDraws() const noexcept {
        return !reads_draw_id && !writes_storage && !captures_outputs && !xfb && !vtg;
    }

    /// True when the shaders write to buffers or images, on top of the render targets.
    [[nodiscard]] bool WritesStorage() const noexcept {
        return writes_storage;
    }

    template <typename Spec>
    static GraphicsPipeline* ConfigureSpec(GraphicsPipeline* pl, bool is_indexed, bool is_indirect,
                                           bool reject_on_mismatch) {
        return pl->ConfigureImpl<Spec>(is_indexed, is_indirect, reject_on_mismatch);
    }

    /// Whether a pipeline of this key takes its topology from the draw: list and strip topologies
    /// of the same class then translate to the same pipeline, so a draw can use the pipeline of
    /// its twin key (TopologyTwin)
    [[nodiscard]] static bool UsesDynamicTopology(const GraphicsPipelineCacheKey& key) noexcept;

    /// The key of the same draw with the other topology of its class (list for strip and strip for
    /// list), for a key that UsesDynamicTopology
    [[nodiscard]] static GraphicsPipelineCacheKey TopologyTwin(GraphicsPipelineCacheKey key) noexcept;

    /// Returns true when the pipeline takes its topology from the draw
    [[nodiscard]] bool HasDynamicTopology() const noexcept {
        return dynamic_topology;
    }

    /// Drawn with vkCmdDrawMeshTasksEXT: the stages are Switch 2 task and mesh programs
    [[nodiscard]] bool IsMesh() const noexcept {
        return is_mesh;
    }

    /// Returns true when the vertex and geometry stages run as compute before the draw
    [[nodiscard]] bool IsVtgAsCompute() const noexcept {
        return vtg != nullptr;
    }

    /// Returns true when the vertex stage runs as compute to write what transform feedback captures
    [[nodiscard]] bool IsTransformFeedbackEmulated() const noexcept {
        return xfb != nullptr;
    }

    /// Sets the number of instances of the next draw, zero when its vertex stage cannot run as
    /// compute
    void SetVtgInstanceCount(uint32_t instance_count) noexcept;

    /// Returns true when the stages running as compute can take the arguments of a single
    /// non-indexed draw from GPU memory
    [[nodiscard]] bool CanDrawVtgIndirect() const noexcept;

    /// Makes the next draw read its arguments from the bound indirect buffer, with the mask the
    /// guest macro applies to the instance count
    void SetVtgIndirect(bool indirect, uint32_t instance_mask) noexcept;

    /// Index buffer, its offset and the number of indices drawing the output of the stages
    /// running as compute. The count is zero when there is nothing to draw.
    [[nodiscard]] std::tuple<VkBuffer, VkDeviceSize, uint32_t> VtgDraw() const noexcept;

    /// Indexed indirect command drawing the output of the stages, when the last draw read its
    /// arguments from GPU memory. The index buffer is the one of VtgDraw.
    [[nodiscard]] std::optional<std::pair<VkBuffer, VkDeviceSize>> VtgIndirectDraw()
        const noexcept;

    void SetEngine(Tegra::Engines::Maxwell3D* maxwell3d_, Tegra::MemoryManager* gpu_memory_) {
        maxwell3d = maxwell3d_;
        gpu_memory = gpu_memory_;
    }

    /// The draw to configure for
    void SetBlocks(const VideoCommon::IR::DrawBlocks& blocks) noexcept {
        ir_draw = &blocks;
    }

private:
    template <typename Spec>
    GraphicsPipeline* ConfigureImpl(bool is_indexed, bool is_indirect, bool reject_on_mismatch);

    GraphicsPipeline* ConfigureVtg(bool is_indexed, bool is_indirect, bool reject_on_mismatch);

    [[nodiscard]] GraphicsPipeline* ConfigureSelf(bool is_indexed, bool is_indirect,
                                                  bool reject_on_mismatch);
    [[nodiscard]] bool NumericTypesMatch(
        std::span<const VideoCommon::ImageViewInOut> views) const noexcept;
    [[nodiscard]] GraphicsPipeline* ResolveNumericVariant(
        std::span<const VideoCommon::ImageViewInOut> views);
    void ForwardDrawState(GraphicsPipeline& target) const noexcept;

    /// Runs the vertex stage as compute to write what transform feedback captures
    void ConfigureTransformFeedback(bool is_indexed);

    // State of the draw
    [[nodiscard]] bool HasLinkedSamplers() const;
    [[nodiscard]] bool HasLowerLeftOrigin() const;
    [[nodiscard]] VkExtent2D GuestRenderArea() const;
    [[nodiscard]] Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology DrawTopology() const;
    /// Viewport 0 when it only moves and scales, so clip space x and y are the screen ones
    [[nodiscard]] std::optional<VkViewport> PlainViewport() const;

    /// Returns the color attachments the draw writes
    [[nodiscard]] uint32_t ColorWriteMask() const;

    void RequestRenderPass();

    void UpdateRuntimeTextureTable(const VideoCommon::RuntimeTextureTable& table);
    void ConfigureDraw(const RescalingPushConstant& rescaling,
                       const RenderAreaPushConstant& render_are);

    enum class TextureRefresh { Same, Changed, Failed };

    /// Configures the draw from the published bindings. False when they can't be kept: the draw
    /// is configured in full, nothing having been recorded.
    [[nodiscard]] bool ConfigurePublished(bool is_indexed, bool is_indirect);
    /// Keeps the read-only buffer bindings of the last draw when its storage descriptors and the
    /// buffers they bind did not change
    [[nodiscard]] bool ReuseReadOnlyBuffers(uint64_t tick);
    /// Calls func with the address and words of each storage buffer descriptor, in binding order,
    /// while it returns true
    template <typename Func>
    bool ForEachStorageDescriptor(Func&& func) const;
    /// Reads the texture handles again and resolves the views and samplers that may have changed
    [[nodiscard]] TextureRefresh RefreshTextures(bool prepare_all, bool resolve_all);
    [[nodiscard]] bool ReadTextureHandles();
    [[nodiscard]] VideoCommon::Bindings::Stamp CurrentStamp() const;
    /// The bindings resolved by a draw stay valid until a signal says otherwise
    [[nodiscard]] bool CanPublish() const noexcept;
    /// @p pre_content_signal and @p pre_content_version are the buffer content signal and version
    /// before the draw bound anything
    void PublishBindings(
        const std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>&
            rescaling,
        uint64_t resolved_view_content, uint64_t pre_content_signal, uint64_t pre_content_version);
    /// A uniform copied or read in place does not see what the draw itself writes to its range,
    /// unlike one bound from its host buffer: the next draw binds it again. Called only when the
    /// content signal moved while the draw was configured. @p rebound holds the watched slots the
    /// draw bound (the others count as copied). Returns true when such a uniform was found, the
    /// published buffer content stamp must then precede the writes.
    [[nodiscard]] bool ExpireWrittenEphemeralUniforms(uint64_t pre_content_version,
                                                      uint64_t rebound) noexcept;
    void UnpublishBindings() noexcept {
        if (published) {
            published->valid = false;
        }
    }
    [[nodiscard]] uint64_t BindlessMisses() const noexcept;

    [[nodiscard]] static constexpr uint64_t ShaderSig(const GraphicsPipelineCacheKey& k) noexcept {
        return k.unique_hashes[1] ^ (k.unique_hashes[5] * 0x9e3779b97f4a7c15ULL);
    }

    void PushInputAttachments();
    void InitBindlessNullDescriptors();

    void BindStorageBuffers(size_t stage);
    /// Reads the pointer tables of the pipeline's stages and groups what they point to into the
    /// pointer windows
    void UpdatePointerWindows();
    void BindTextureBuffers(size_t stage, const VideoCommon::ImageViewInOut*& views_it);

    /// Reads the pixel local textures of the fragment stage from the color attachments they
    /// sample when the draw allows it, unbinding their views. Returns the shader selectors.
    uint32_t SelectAttachmentReads(std::span<VideoCommon::ImageViewInOut> views);

    VkDescriptorSet WorkerDescriptorSet(const void* data, uint64_t tick);

    void MakePipeline(VkRenderPass render_pass);

    void Validate();

    struct DrawCache {
        boost::container::small_vector<VideoCommon::ImageViewInOut, 8> descriptor_views;
        boost::container::small_vector<VideoCommon::SamplerId, 8> descriptor_samplers;
        boost::container::small_vector<uint32_t, 8> sampler_handles;
        boost::container::small_vector<uint32_t, 8> cached_view_indices;
        boost::container::small_vector<VideoCommon::ImageViewId, 8> cached_view_ids;
        boost::container::small_vector<uint32_t, 8> cached_sampler_handles;
        boost::container::small_vector<VideoCommon::SamplerId, 8> cached_samplers;

        /// Guest bytes holding the texture handles of a pipeline with large descriptor arrays
        struct HandleRange {
            uint8_t stage{};
            uint8_t bank{};
            uint32_t offset{};
            uint32_t size{};
            size_t snapshot_offset{};
        };
        /// Descriptors pushed by an earlier draw, with the state they were resolved from
        struct LargeCacheEntry {
            bool valid{};
            bool via_header{};
            bool rescaling_active{};
            uint64_t lru_use{};
            uint64_t cbuf_hash{};
            uint64_t runtime_table_epoch{};
            uint64_t image_view_epoch{};
            uint64_t frame_tick{};
            uint64_t cpu_modified_epoch{};
            uint64_t structure_epoch{};
            uint64_t alias_dirty_epoch{};
            uint64_t runtime_table_version{};
            uint32_t max_tic{};
            uint32_t max_tsc{};
            boost::container::small_vector<VideoCommon::ImageViewInOut, 8> rt_views;
            /// Sampled images that need a sync when one of their aliases is written
            boost::container::small_vector<VideoCommon::ImageId, 4> aliased_images;
            std::vector<uint8_t> cbuf_bytes;
            std::array<std::vector<DescriptorUpdateEntry>, NUM_STAGES> stage_entries;
            std::vector<VkDescriptorImageInfo> texture_table;
            std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>
                rescaling{};
            VideoCommon::RenderTargets render_targets{};
        };
        struct LargeCache {
            static constexpr size_t SLOTS = 16;
            static constexpr size_t MAX_BYTES = 128 * 1024;
            bool supported{};
            boost::container::small_vector<HandleRange, 8> ranges;
            size_t total_bytes{};
            uint64_t lru_clock{};
            std::array<LargeCacheEntry, SLOTS> entries;
            using DependencyViews = std::array<std::vector<VideoCommon::ImageViewInOut>, SLOTS>;
            std::unique_ptr<DependencyViews> dependency_views;
        };
        /// Allocated only by pipelines that use it
        std::unique_ptr<LargeCache> large_cache;
    };

    /// Bindings resolved by a draw, kept compact and updated in place on the GPU thread.
    struct PublishedBindings {
        /// Signals at the time the set was resolved
        VideoCommon::Bindings::Stamp stamp;
        VideoCommon::Bindings::WatchedVersions uniforms;
        /// Descriptor entries in the order of the descriptor set (inline for <= 32 entries)
        boost::container::small_vector<DescriptorUpdateEntry, 32> entries;
        /// Bitmask of watched uniform slots that used ephemeral per-tick memory
        uint64_t streamed_uniform_mask{};
        std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS> rescaling{};
        /// Record epoch after the last draw that bound the published set
        uint64_t bound_record_epoch{};
        /// TextureCache::RenderTargetsGeneration after that draw: a clear may look up other
        /// targets without leaving them dirty
        uint64_t bound_rt_generation{};
        /// TextureCache::AliasSyncCount when render targets were last marked
        uint64_t alias_sync_count{};
        /// Read-only storage and texture buffers of the last draw that resolved them, with the
        /// buffer binding signal and submission tick of that draw
        BufferCache::ReadOnlyBufferUses read_only_buffers;
        /// Guest storage buffer descriptors of those buffers: where they are and the words read
        struct StorageDescriptor {
            GPUVAddr address;
            uint64_t gpu_addr;
            uint32_t size;
        };
        boost::container::small_vector<StorageDescriptor, 8> storage_descriptors;
        uint64_t read_only_binding_signal{};
        uint64_t read_only_tick{};
        bool read_only_buffers_valid{};
        bool valid{};
    };

    static constexpr uint8_t INVALID_STAGE_SLOT = 0xFF;
    static inline const CompactStageInfo EMPTY_STAGE_INFO{};

    [[nodiscard]] const CompactStageInfo& StageInfo(size_t stage) const noexcept {
        const uint8_t slot = stage_slots[stage];
        return slot != INVALID_STAGE_SLOT ? stage_infos[slot] : EMPTY_STAGE_INFO;
    }

    DrawCache& EnsureDrawCache() {
        if (!draw_cache) [[unlikely]] {
            draw_cache = std::make_unique<DrawCache>();
            draw_cache->descriptor_views.resize(num_image_elements - num_runtime_image_elements);
            draw_cache->descriptor_samplers.resize(num_textures);
            draw_cache->sampler_handles.resize(num_textures);
        }
        return *draw_cache;
    }

    struct NumericVariants : NumericTypeVariantCache<GraphicsPipeline> {
        NumericVariantBuilder builder;
    };

    // --- Hot per-draw fields (packed in the leading cache lines) ---
    uint64_t key_sig{};
    uint64_t shared_key_sig{};
    // One memo per key this pipeline matches, each tied to that key's words.
    uint64_t key_recipe_prefix{};
    uint64_t shared_recipe_prefix{};
    Tegra::Engines::Maxwell3D* maxwell3d{};
    const VideoCommon::IR::DrawBlocks* ir_draw{};
    Tegra::MemoryManager* gpu_memory{};
    /// Allocated by the first draw that publishes
    std::unique_ptr<PublishedBindings> published;
    /// Allocated only when a shader queries a texture's numeric type from its binding
    std::unique_ptr<NumericVariants> numeric_variants;

    const Device& device;
    TextureCache& texture_cache;
    BufferCache& buffer_cache;
    Scheduler& scheduler;
    GuestDescriptorQueue& guest_descriptor_queue;
    GraphicsPipeline* (*configure_func)(GraphicsPipeline*, bool, bool, bool){};
    // Used only by the GPU thread; lazily allocated on first draw so warmed-up pipelines pay 0 B.
    std::unique_ptr<DrawCache> draw_cache;
    const std::vector<VideoCommon::ImageViewInOut>* dependency_cache_hit{};
    uint32_t enabled_stage_mask{};
    uint8_t fragment_color_write_mask{};
    bool is_mesh{};
    bool has_shared_key{};
    bool key_has_cbuf_sizes{};
    bool shared_key_has_cbuf_sizes{};
    bool binds_only_uniform_buffers{};
    /// Storage and texture buffers are only read, from guest descriptors: draws that resolve them
    /// to the same unchanged ranges keep the last recorded bindings
    bool reuses_read_only_buffers{};
    /// No binding is written by the draw or changes with each draw
    bool has_stable_bindings{};
    bool has_dimensions_queries{};

    std::atomic_bool is_built{false};
    std::atomic_bool build_complete{false};
    bool uses_push_descriptor{false};
    bool dynamic_topology{};
    /// Native transform feedback: the capture buffers are resolved at each draw
    bool captures_outputs{};
    bool reads_draw_id{};
    bool writes_storage{};
    /// A stage searches storage buffer windows over memory reached through loaded pointers
    bool uses_pointer_windows{};
    bool uses_texture_table{};
    /// The global set the bindless textures of the pipeline read, or null
    BindlessHeap* bindless_heap{};
    /// Index of the per-draw set: 1 behind the global set of bindless pipelines
    uint32_t descriptor_set_index{};
    uint32_t bindless_size{};
    const bool rasterizes_lines;
    // Used only by the GPU thread: the topology the last draw set while this pipeline was bound
    VkPrimitiveTopology bound_topology{};
    VkPipelineStageFlags image_write_stages{};
    size_t num_descriptor_entries{};
    std::array<uint32_t, 5> enabled_uniform_buffer_masks{};
    /// First descriptor entry of the uniform buffers and of the images of each stage, and the one
    /// past its images; the same for every draw of the pipeline
    std::array<uint32_t, NUM_STAGES> uniform_entries{};
    std::array<uint32_t, NUM_STAGES> image_entries{};
    std::array<uint32_t, NUM_STAGES> image_entries_end{};
    std::array<uint8_t, NUM_STAGES> stage_slots{INVALID_STAGE_SLOT, INVALID_STAGE_SLOT,
                                           INVALID_STAGE_SLOT, INVALID_STAGE_SLOT,
                                           INVALID_STAGE_SLOT};
    std::vector<CompactStageInfo> stage_infos;
    /// Compact flat list of only the constant buffer slots this pipeline reads (typically 3-8)
    VideoCommon::Bindings::WatchedSlotTable watched_slots;
    vk::PipelineLayout pipeline_layout;
    vk::DescriptorUpdateTemplate descriptor_update_template;
    vk::Pipeline pipeline;
    DescriptorAllocator descriptor_allocator;
    std::vector<uint64_t> transition_sigs;
    std::vector<uint8_t> transition_has_cbuf_sizes;
    std::vector<GraphicsPipeline*> transitions;
    std::vector<uint64_t> transition_recipe_prefixes;

    // --- Cold fields (key storage, build-time state, rare paths) ---
    const GraphicsPipelineCacheKey key;
    GraphicsPipelineCacheKey shared_key;
    std::vector<GraphicsPipelineCacheKey> transition_keys;
    vk::PipelineCache& pipeline_cache;
    VideoCommon::UniformBufferSizes uniform_buffer_sizes{};
    uint32_t num_textures{};
    uint32_t num_image_elements{};
    std::unique_ptr<DrawDescriptorCache<VideoCommon::SamplerId>> sampler_lookup;
    /// Texture signals the views and samplers of the draw cache were resolved at; no view is kept
    /// across draws when the tables are not tracked
    uint64_t cached_view_binding{};
    uint64_t cached_view_content{};
    std::array<uint32_t, NUM_STAGES> handle_cbuf_masks{};

    // Pixel local texture reads of the fragment stage in selector order, and their views
    boost::container::static_vector<Shader::PixelLocalRead, Shader::MAX_PIXEL_LOCAL_READS>
        attachment_read_kinds;
    std::array<size_t, Shader::MAX_PIXEL_LOCAL_READS> attachment_read_views{};
    uint32_t attachment_reads{Shader::Backend::SPIRV::NO_ATTACHMENT_READS};

    vk::DescriptorSetLayout descriptor_set_layout;
    // A one-entry template per scalar uniform, indexed by its descriptor payload offset.
    std::vector<vk::DescriptorUpdateTemplate> uniform_templates;
    vk::DescriptorUpdateTemplate small_descriptor_update_template;
    std::vector<VkDescriptorUpdateTemplateEntry> large_image_entries;

    // Texture and sampler tables indexed by runtime handles, bound as descriptor set 1.
    // Runtime-only tables retain an immutable descriptor set across submissions.
    uint32_t runtime_image_count{};
    uint32_t runtime_sampler_count{};
    uint32_t num_runtime_image_elements{};
    std::vector<uint8_t> runtime_table_scales;
    uint64_t runtime_table_version{};
    /// Set 1 shared with the pipelines that declare the same runtime tables, when there is one
    RuntimeTextureSet* runtime_texture_set{};
    vk::DescriptorSetLayout texture_table_set_layout;
    DescriptorAllocator texture_table_allocator;
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 4> texture_table_bindings;
    // Used only by the GPU thread
    std::vector<VkDescriptorImageInfo> texture_table_scratch;
    std::shared_ptr<const std::vector<VkDescriptorImageInfo>> texture_table_data;
    uint64_t texture_table_tick{};
    uint64_t texture_table_version{};
    // Used only by the scheduler worker
    VkDescriptorSet texture_table_set{};
    size_t texture_table_set_index{};
    uint64_t texture_table_set_version{};
    VkDescriptorSet texture_table_bound_set{};

    /// The ranges bound for this draw and the words the shaders read
    VideoCommon::PointerWindows pointer_windows{};
    VideoCommon::PointerWindowBuilder pointer_window_builder;
    std::array<uint8_t, Maxwell::NumVertexAttributes> vertex_attribute_components{};
    VertexInputMapping vertex_input_mapping;

    std::array<vk::ShaderModule, NUM_STAGES> spv_modules;
    // Full compile-time Shader::Info array; released as soon as native pipeline creation finishes.
    std::unique_ptr<std::array<Shader::Info, NUM_STAGES>> build_stage_infos;
    std::condition_variable build_condvar;
    std::mutex build_mutex;
    NativePipelineBuildQueue* build_queue{};
    NativePipelineBuildQueue::Handle queued_build;

    struct VtgState;
    std::unique_ptr<VtgState> vtg;

    struct XfbState;
    std::unique_ptr<XfbState> xfb;
};

} // namespace Vulkan
