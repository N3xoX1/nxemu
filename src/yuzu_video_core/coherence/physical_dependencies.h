// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Lot 2: Unified physical memory dependency tracker and independent ordered reference oracle.
//
// Shared by Vulkan and Metal through Coherence::Manager. Tracks canonical physical byte intervals
// (resolving SMMU multi-mapping aliases), resource identities and versions, image subresources,
// unknown extents, mapping generations, queues, timelines, and command classes.
//
// Tracking is opt-in. The normal renderer keeps its existing synchronization.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yuzu_video_core/lifetime/resource_lifetime.h"

namespace VideoCommon::Coherence {

enum class ResourceDomain : std::uint8_t {
    Raw = 0,
    Buffer = 1,
    Image = 2,
    Query = 3,
};

enum class CommandClass : std::uint8_t {
    Draw = 0,
    DrawIndirect = 1,
    DrawTexture = 2,
    Clear = 3,
    Compute = 4,
    ComputeIndirect = 5,
    BufferCopy = 6,
    BufferClear = 7,
    ImageCopy = 8,
    ImageTransfer = 9,
    Blit = 10,
    InlineUpload = 11,
    Query = 12,
    CpuWrite = 13,
    CpuReadback = 14,
    Barrier = 15,
    MappingChange = 16,
    ResourceRetire = 17,
    Count = 18,
};

enum class AccessIntent : std::uint8_t {
    Read = 0,
    Write = 1,
    ReadWrite = 2,
};

/// Distinguishes a proven full overwrite of [begin, end) from a conservative possible/partial
/// shader, attachment, masked, or unknown write. Contract §18: never discard prior contents on
/// the strength of a possible write.
enum class WriteCertainty : std::uint8_t {
    ProvenFull = 0,
    PossiblePartial = 1,
};

enum class AccessStage : std::uint8_t {
    VertexInput = 0,
    Indirect = 1,
    Uniform = 2,
    Storage = 3,
    Texture = 4,
    RenderTarget = 5,
    DepthStencil = 6,
    TransformFeedback = 7,
    Compute = 8,
    Transfer = 9,
    Query = 10,
    Predicate = 11,
    Host = 12,
    Count = 13,
};

enum class ImageAspectBits : std::uint8_t {
    All = 0,
    Color = 1u << 0,
    Depth = 1u << 1,
    Stencil = 1u << 2,
};

/// Exact mip/layer/aspect subresource bounds for same-image dependency precision.
/// When `level_count == 0 || layer_count == 0 || is_3d`, bounds cover the whole image conservatively.
struct ImageSubresource {
    std::uint16_t base_level = 0;
    std::uint16_t level_count = 0;
    std::uint16_t base_layer = 0;
    std::uint16_t layer_count = 0;
    std::uint8_t aspect_mask = 0;
    bool is_3d = false;

    [[nodiscard]] constexpr bool HasBounds() const noexcept {
        return level_count != 0 && layer_count != 0 && !is_3d;
    }

    [[nodiscard]] constexpr bool Overlaps(const ImageSubresource& other) const noexcept {
        if (!HasBounds() || !other.HasBounds()) {
            return true;
        }
        if (aspect_mask != 0 && other.aspect_mask != 0 && (aspect_mask & other.aspect_mask) == 0) {
            return false;
        }
        const std::uint32_t a_lvl_end = static_cast<std::uint32_t>(base_level) + level_count;
        const std::uint32_t b_lvl_end =
            static_cast<std::uint32_t>(other.base_level) + other.level_count;
        if (base_level >= b_lvl_end || other.base_level >= a_lvl_end) {
            return false;
        }
        const std::uint32_t a_lay_end = static_cast<std::uint32_t>(base_layer) + layer_count;
        const std::uint32_t b_lay_end =
            static_cast<std::uint32_t>(other.base_layer) + other.layer_count;
        return base_layer < b_lay_end && other.base_layer < a_lay_end;
    }

    /// True iff this subresource completely covers `other` (safe to trim/overwrite `other`).
    [[nodiscard]] constexpr bool Covers(const ImageSubresource& other) const noexcept {
        if (!HasBounds()) {
            return true;
        }
        if (!other.HasBounds()) {
            return false;
        }
        if (aspect_mask != 0) {
            if (other.aspect_mask == 0 || (other.aspect_mask & ~aspect_mask) != 0) {
                return false;
            }
        }
        const std::uint32_t a_lvl_end = static_cast<std::uint32_t>(base_level) + level_count;
        const std::uint32_t b_lvl_end =
            static_cast<std::uint32_t>(other.base_level) + other.level_count;
        const std::uint32_t a_lay_end = static_cast<std::uint32_t>(base_layer) + layer_count;
        const std::uint32_t b_lay_end =
            static_cast<std::uint32_t>(other.base_layer) + other.layer_count;
        return base_level <= other.base_level && a_lvl_end >= b_lvl_end &&
               base_layer <= other.base_layer && a_lay_end >= b_lay_end;
    }

    [[nodiscard]] constexpr bool operator==(const ImageSubresource&) const noexcept = default;
};

/// Canonical identity of a resource and view through which physical bytes were accessed.
struct ResourceRef {
    ResourceDomain domain = ResourceDomain::Raw;
    std::uint64_t id = 0;
    std::uint64_t version = 0;
    std::uint64_t mapping_gen = 0;
    std::uint64_t address_space = 0;
    std::uint64_t device_addr = 0;
    constexpr bool operator==(const ResourceRef&) const noexcept = default;
};

/// Canonical physical byte interval [begin, end).
struct PhysicalInterval {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;

    [[nodiscard]] constexpr bool Valid() const noexcept {
        return begin < end;
    }

    [[nodiscard]] constexpr bool operator==(const PhysicalInterval&) const noexcept = default;

    [[nodiscard]] constexpr std::uint64_t Size() const noexcept {
        return end > begin ? end - begin : 0;
    }

    [[nodiscard]] constexpr bool Overlaps(const PhysicalInterval& other) const noexcept {
        return begin < other.end && other.begin < end;
    }

    [[nodiscard]] constexpr bool Shares4KiBPage(const PhysicalInterval& other) const noexcept {
        if (!Valid() || !other.Valid()) {
            return false;
        }
        return (begin >> 12) <= ((other.end - 1) >> 12) &&
               (other.begin >> 12) <= ((end - 1) >> 12);
    }

    [[nodiscard]] static constexpr PhysicalInterval FromAddressSize(std::uint64_t address,
                                                                    std::uint64_t bytes) noexcept {
        if (bytes == 0 || address > std::numeric_limits<std::uint64_t>::max() - bytes) {
            return {0, 0};
        }
        return {address, address + bytes};
    }
};

struct ByteRange {
    std::uint64_t offset = 0;
    std::uint64_t size = 0;

    [[nodiscard]] constexpr bool operator==(const ByteRange&) const noexcept = default;
};

/// Computes the conservative [offset, offset + size) byte range accessed by a non-indexed,
/// non-indirect, non-instanced vertex buffer binding. Falls back to [0, vb_size) on any
/// invalid, empty, overflowing, or out-of-bounds configuration.
[[nodiscard]] constexpr ByteRange NarrowVertexBufferRange(
    std::uint64_t vb_size, std::uint32_t stride, std::uint32_t first_vertex,
    std::uint32_t vertex_count, std::uint32_t min_attr_offset,
    std::uint32_t max_attr_extent) noexcept {
    if (vb_size == 0 || vertex_count == 0 || min_attr_offset >= max_attr_extent) {
        return {0, vb_size};
    }
    const std::uint64_t last_vertex =
        static_cast<std::uint64_t>(first_vertex) + vertex_count - 1;
    if (stride != 0 &&
        last_vertex > (std::numeric_limits<std::uint64_t>::max() - max_attr_extent) / stride) {
        return {0, vb_size};
    }
    const std::uint64_t start =
        static_cast<std::uint64_t>(first_vertex) * stride + min_attr_offset;
    const std::uint64_t finish = last_vertex * stride + max_attr_extent;
    if (start >= vb_size || finish <= start) {
        return {0, vb_size};
    }
    const std::uint64_t clamped_end = std::min<std::uint64_t>(vb_size, finish);
    return {start, clamped_end - start};
}

// Block-linear 1D/2D mips are consecutive inside each layer. Preserve the
// intervening bytes for multi-layer views, including all inter-layer padding.
[[nodiscard]] inline PhysicalInterval ImageByteBounds(
    std::uint64_t bytes, std::uint64_t stride, std::uint32_t layers,
    std::span<const std::uint32_t> offsets, ImageSubresource sub) noexcept {
    const PhysicalInterval whole{0, bytes};
    const std::uint32_t last = sub.base_level + sub.level_count;
    const std::uint32_t end_layer = sub.base_layer + sub.layer_count;
    if (!sub.HasBounds() || last > offsets.size() || end_layer > layers ||
        layers == 0 || bytes == 0 || offsets.front() != 0) {
        return whole;
    }
    if (layers == 1) {
        stride = bytes;
    } else if (stride == 0 || bytes / layers != stride || bytes % layers != 0) {
        return whole;
    }
    for (std::size_t i = 1; i < offsets.size(); ++i) {
        if (offsets[i] <= offsets[i - 1] || offsets[i] >= stride) {
            return whole;
        }
    }
    return {sub.base_layer * stride + offsets[sub.base_level],
            (end_layer - 1) * stride + (last == offsets.size() ? stride : offsets[last])};
}

enum class ExecutionDomain : std::uint8_t {
    Gpu = 0,
    Host = 1,
};

struct CommandDescriptor {
    CommandClass kind = CommandClass::Draw;
    std::uint64_t tick = 0;
    QueueId queue = QueueId::Graphics;
    std::uint32_t pass_id = 0;
    std::uint64_t mapping_gen = 0;
    std::uint64_t gpu_mapping_gen = 0;
    std::uint64_t address_space = 0;
};

struct CommandRecord {
    std::uint64_t serial = 0;
    CommandClass kind = CommandClass::Draw;
    ExecutionDomain domain = ExecutionDomain::Gpu;
    std::uint64_t tick = 0;
    std::uint64_t host_seq = 0;
    std::uint64_t retention_tick = 0;
    QueueId queue = QueueId::Graphics;
    std::uint32_t pass_id = 0;
    std::uint64_t mapping_gen = 0;
    std::uint64_t gpu_mapping_gen = 0;
    std::uint64_t address_space = 0;
    bool ordering_uncertain = false;
};

struct PhysicalAccess {
    PhysicalInterval range{};
    AccessIntent intent = AccessIntent::Read;
    AccessStage stage = AccessStage::Transfer;
    ResourceRef resource{};
    ImageSubresource subresource{};
    WriteCertainty write_certainty = WriteCertainty::ProvenFull;
};

/// Result of resolving dependencies for one completed command.
struct CommandHazardSummary {
    static constexpr std::size_t kTrackedQueues = 4;

    std::uint64_t serial = 0;
    bool has_raw = false;
    bool has_war = false;
    bool has_waw = false;
    bool has_intra_rw = false;
    bool has_alias = false;
    bool has_cross_tick = false;
    bool has_cross_queue = false;
    bool used_chunk_summary = false;
    // A negative alias/tick result is not proof of independence for an unknown extent.
    bool has_unknown = false;
    bool producer_sets_complete = true;
    // True when >= 1 proven-ordered same-queue partial-write group hit saturation and folded
    // older producers into its FIFO ordering frontier (ordering preserved, identities incomplete).
    bool has_transitive_frontier = false;
    // A graphics tick is a retention fence, not a proof of host visibility.
    bool has_host_dependency = false;
    bool pending_host_publication = false;
    std::uint64_t latest_raw_producer = 0;
    std::uint64_t latest_war_producer = 0;
    std::uint64_t latest_waw_producer = 0;
    std::uint32_t raw_producer_count = 0;
    std::uint64_t raw_producer_hash = 0;
    std::uint32_t waw_producer_count = 0;
    std::uint64_t waw_producer_hash = 0;
    std::array<std::uint64_t, kTrackedQueues> latest_war_by_queue{};
    std::uint8_t war_queue_mask = 0;
};

struct DependencyStats {
    static constexpr std::size_t kClassCount = static_cast<std::size_t>(CommandClass::Count);

    std::uint64_t total_commands = 0;
    std::array<std::uint64_t, kClassCount> commands_by_class{};
    std::array<std::uint64_t, kClassCount> exact_commands_by_class{};
    std::array<std::uint64_t, kClassCount> unknown_commands_by_class{};
    std::array<std::uint64_t, kClassCount> oracle_checked_by_class{};
    std::array<std::uint64_t, kClassCount> oracle_mismatches_by_class{};
    std::uint64_t total_accesses = 0;
    std::uint64_t read_accesses = 0;
    std::uint64_t write_accesses = 0;
    std::uint64_t unknown_reads = 0;
    std::uint64_t unknown_writes = 0;

    std::uint64_t raw_hazards = 0;
    std::uint64_t war_hazards = 0;
    std::uint64_t waw_hazards = 0;
    std::uint64_t intra_command_rw = 0;
    std::uint64_t cross_tick_hazards = 0;
    std::uint64_t cross_queue_hazards = 0;
    std::uint64_t cross_pass_hazards = 0;
    std::uint64_t alias_hazards = 0;
    std::uint64_t page_only_false_deps = 0;
    std::uint64_t subresource_disjoint_avoided = 0;

    // Lifetime & mapping invariants (I3, I4, I5).
    std::uint64_t mapping_changes = 0;
    std::uint64_t stale_mapping_accesses = 0;
    std::uint64_t resource_retirements = 0;
    std::uint64_t lifetime_violations = 0;
    std::uint64_t stale_version_accesses = 0;

    // Diagnostic distances. Confirmed (proven byte-overlap) and possible (unknown-extent)
    // first consumers are tracked separately so unknown accesses never distort scheduling metrics.
    std::uint64_t first_consumers_recorded = 0;
    std::uint64_t possible_first_consumers_recorded = 0;
    std::uint64_t compute_with_writes = 0;
    std::uint64_t compute_first_read_consumer = 0;
    std::uint64_t compute_first_waw_consumer = 0;
    std::uint64_t compute_immediate_consumer = 0; // first confirmed conflict is the very next command
    std::uint64_t compute_delayed_consumer = 0;   // >= 1 intervening command before confirmed conflict
    std::uint64_t compute_independent_cmds_sum = 0;
    std::uint64_t compute_same_submission_consumer = 0;
    std::uint64_t compute_cross_submission_consumer = 0;
    std::uint64_t compute_possible_first_read_consumer = 0;
    std::uint64_t compute_possible_first_waw_consumer = 0;
    std::uint64_t compute_confirmed_after_unknown = 0;

    std::uint64_t transfer_commands = 0;
    std::uint64_t adjacent_independent_transfers = 0;
    std::uint64_t adjacent_dependent_transfers = 0;

    std::uint64_t barriers_total = 0;
    std::uint64_t barriers_without_hazard = 0;

    // Independent ordered reference oracle cross-check counters.
    std::uint64_t oracle_checked_commands = 0;
    std::uint64_t oracle_window_resets = 0;
    std::uint64_t oracle_excluded_cross_window = 0;
    std::uint64_t oracle_missed_raw = 0;
    std::uint64_t oracle_missed_war = 0;
    std::uint64_t oracle_missed_waw = 0;
    std::uint64_t oracle_false_pos_raw = 0;
    std::uint64_t oracle_false_pos_war = 0;
    std::uint64_t oracle_false_pos_waw = 0;
    std::uint64_t oracle_producer_mismatch = 0;

    // Memory / table health.
    std::size_t live_entries = 0;
    std::size_t peak_live_entries = 0;
    std::size_t live_pages = 0;
    std::size_t live_large_entries = 0;
    std::size_t memory_bytes = 0;
    std::size_t peak_memory_bytes = 0;
    std::uint64_t prune_calls = 0;
    std::uint64_t pruned_entries = 0;
};

[[nodiscard]] const char* CommandClassName(CommandClass kind) noexcept;

/// Translates a contiguous SMMU device-memory range [device_addr, device_addr + size) into
/// coalesced canonical physical byte spans using `device_memory.GetPhysicalRawAddressFromDAddr`.
/// Returns false if any page in the range is unmapped or if `device_addr + size` overflows.
template <typename DeviceMemory, typename OnSpanFn>
[[nodiscard]] inline bool TranslateDeviceToPhysicalSpans(const DeviceMemory& device_memory,
                                                         std::uint64_t device_addr,
                                                         std::uint64_t size,
                                                         OnSpanFn&& on_span) {
    constexpr std::uint64_t kPageSize = 4096;
    constexpr std::uint64_t kPageMask = kPageSize - 1;
    if (size == 0 || device_addr > std::numeric_limits<std::uint64_t>::max() - size) {
        return false;
    }
    const std::uint64_t end = device_addr + size;
    if (size <= kPageSize - (device_addr & kPageMask)) {
        const std::uint64_t phys = device_memory.GetPhysicalRawAddressFromDAddr(device_addr);
        if (phys == 0 || phys > std::numeric_limits<std::uint64_t>::max() - size) {
            return false;
        }
        on_span(PhysicalInterval{phys, phys + size}, device_addr);
        return true;
    }

    bool all_mapped = true;
    std::uint64_t run_phys_begin = 0;
    std::uint64_t run_phys_end = 0;
    std::uint64_t run_dev_begin = 0;
    std::uint64_t cursor = device_addr;
    while (cursor < end) {
        const std::uint64_t piece_size = std::min(end - cursor, kPageSize - (cursor & kPageMask));
        const std::uint64_t piece_end = cursor + piece_size;
        const std::uint64_t phys = device_memory.GetPhysicalRawAddressFromDAddr(cursor);
        if (phys == 0 || phys > std::numeric_limits<std::uint64_t>::max() - piece_size) {
            all_mapped = false;
            if (run_phys_begin < run_phys_end) {
                on_span(PhysicalInterval{run_phys_begin, run_phys_end}, run_dev_begin);
                run_phys_begin = 0;
                run_phys_end = 0;
            }
        } else if (run_phys_begin < run_phys_end && phys == run_phys_end) {
            run_phys_end += piece_size;
        } else {
            if (run_phys_begin < run_phys_end) {
                on_span(PhysicalInterval{run_phys_begin, run_phys_end}, run_dev_begin);
            }
            run_phys_begin = phys;
            run_phys_end = phys + piece_size;
            run_dev_begin = cursor;
        }
        cursor = piece_end;
    }
    if (run_phys_begin < run_phys_end) {
        on_span(PhysicalInterval{run_phys_begin, run_phys_end}, run_dev_begin);
    }
    return all_mapped;
}

/// Translates a GPU virtual range [gpu_addr, gpu_addr + size) through GMMU + SMMU into coalesced
/// physical byte spans. Handles multi-segment GMMU mappings without giving up unless a page is
/// genuinely unmapped or the GMMU mapping generation changed during translation.
template <typename GpuMemory, typename DeviceMemory, typename OnSpanFn>
[[nodiscard]] inline bool TranslateGuestToPhysicalSpans(const GpuMemory& gpu_memory,
                                                        const DeviceMemory& device_memory,
                                                        std::uint64_t gpu_addr, std::uint64_t size,
                                                        std::uint64_t expected_gpu_gen,
                                                        OnSpanFn&& on_span) {
    if (size == 0 || gpu_addr > std::numeric_limits<std::uint64_t>::max() - size) {
        return false;
    }
    if (gpu_memory.MappingGeneration() != expected_gpu_gen) {
        return false;
    }
    std::uint64_t cursor = gpu_addr;
    const std::uint64_t end = gpu_addr + size;
    bool all_mapped = true;
    while (cursor < end) {
        const std::uint64_t remaining = end - cursor;
        const std::uint64_t cont = gpu_memory.MaxContinuousRange(cursor, remaining);
        if (cont == 0) {
            all_mapped = false;
            constexpr std::uint64_t kGpuPageMask = 4095;
            const std::uint64_t next_page = (cursor | kGpuPageMask) + 1;
            if (next_page <= cursor || next_page >= end) {
                break;
            }
            cursor = next_page;
            continue;
        }
        const std::uint64_t step = cont < remaining ? cont : remaining;
        const std::optional<std::uint64_t> dev_addr = gpu_memory.GpuToCpuAddress(cursor);
        if (!dev_addr) {
            all_mapped = false;
        } else if (!TranslateDeviceToPhysicalSpans(device_memory, *dev_addr, step, on_span)) {
            all_mapped = false;
        }
        cursor += step;
    }
    return all_mapped && gpu_memory.MappingGeneration() == expected_gpu_gen;
}

/// Independent brute-force ordered reference oracle for validating `PhysicalDependencyTracker`.
/// Keeps an append-only command log with zero spatial indexing or interval trimming, computing exact
/// byte-level RAW, WAR, WAW, and latest-producer answers from first principles.
class OrderedReferenceOracle {
public:
    struct RecordedAccess {
        PhysicalAccess access;
        bool unknown = false;
    };

    struct RecordedCommand {
        CommandRecord info;
        bool completed = false;
        std::vector<RecordedAccess> reads;
        std::vector<RecordedAccess> writes;
    };

    void PruneCompleted(const TimelinePoint& completed);
    void PruneHostCompleted(std::uint64_t completed_host_seq);

    // Check identities, including intermediate producers with the same count and maximum.
    bool IncludesProducers(std::span<const std::uint64_t> raw,
                           std::span<const std::uint64_t> waw, std::uint64_t offset);
    bool ProducersSubsetOfExpected(std::span<const std::uint64_t> raw,
                                   std::span<const std::uint64_t> waw,
                                   std::uint64_t offset);

    void Reset() {
        m_commands.clear();
        m_raw.clear();
        m_waw.clear();
    }

    [[nodiscard]] std::size_t CommandCount() const noexcept {
        return m_commands.size();
    }

    CommandHazardSummary EvaluateAndAppend(const CommandRecord& cmd,
                                           std::span<const RecordedAccess> reads,
                                           std::span<const RecordedAccess> writes);

private:
    static bool AccessesOverlap(const PhysicalAccess& a, const PhysicalAccess& b) noexcept;
    static bool WriteSubsumes(const PhysicalAccess& writer, const PhysicalAccess& older) noexcept;

    std::vector<RecordedCommand> m_commands;
    std::vector<std::uint64_t> m_raw;
    std::vector<std::uint64_t> m_waw;
    std::vector<std::uint8_t> m_membership;
};

/// Unified physical memory dependency tracker shared across Vulkan and Metal.
class PhysicalDependencyTracker {
public:
    static constexpr std::uint64_t kPageBits = 12;
    static constexpr std::uint64_t kPageSize = std::uint64_t{1} << kPageBits;
    static constexpr std::uint64_t kSmallSpanThreshold = 64 * 1024; // <= 16 x 4 KiB pages
    static constexpr std::uint64_t kSuperBits = 18;                 // 256 KiB superpages
    static constexpr std::uint64_t kMediumSpanThreshold = 4 * 1024 * 1024; // <= 16 x 256 KiB
    static constexpr std::uint64_t kMegaBits = 22;                  // 4 MiB megapages
    static constexpr std::uint64_t kLargeSpanThreshold = 64 * 1024 * 1024; // <= 16 x 4 MiB

    PhysicalDependencyTracker();
    ~PhysicalDependencyTracker() {
        SetEnabled(false);
    }

    PhysicalDependencyTracker(const PhysicalDependencyTracker&) = delete;
    PhysicalDependencyTracker& operator=(const PhysicalDependencyTracker&) = delete;

    void SetEnabled(bool enabled) noexcept {
        const bool prev = m_enabled.exchange(enabled, std::memory_order_acq_rel);
        if (prev != enabled) {
            if (enabled) {
                s_enabled_count.fetch_add(1, std::memory_order_acq_rel);
            } else {
                s_enabled_count.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }

    [[nodiscard]] bool Enabled() const noexcept {
        return m_enabled.load(std::memory_order_relaxed);
    }

    /// True iff at least one PhysicalDependencyTracker instance is currently enabled.
    /// Allows leaf mapping paths (e.g. GMMU PTE mutations) to skip synchronization completely
    /// when dependency tracking is disabled.
    [[nodiscard]] static bool AnyEnabled() noexcept {
        return s_enabled_count.load(std::memory_order_relaxed) != 0;
    }

    /// Enables live cross-checking against the independent `OrderedReferenceOracle`.
    /// When `oracle_window_commands > 0`, resets both oracle and shadow check periodically so
    /// live game captures stay fast while validating every command inside each window.
    void SetOracleEnabled(bool enabled, std::size_t oracle_window_commands = 0) {
        std::scoped_lock lock{m_mutex};
        m_oracle_enabled = enabled;
        m_oracle_window_commands = oracle_window_commands;
        m_oracle_window_start_serial = m_next_serial + 1;
        m_oracle.Reset();
        m_shadow_tracker.reset();
        if (enabled && oracle_window_commands != 0) {
            m_shadow_tracker = std::make_unique<PhysicalDependencyTracker>();
            m_shadow_tracker->SetEnabled(true);
            m_shadow_tracker->m_exact_unknown_sets = true;
        }
    }

    void Reset();

    /// Helpers normally share their parent. A tentative draw/dispatch instead gives
    /// nested operations their own scope so uploads survive a dropped draw.
    /// Returns true if this call opened a new command scope (caller must call `EndCommand`).
    bool BeginCommand(const CommandDescriptor& desc, bool tentative = false);
    void AbortCommand();

    // A callback owns a copy until it publishes or is discarded. No tracker
    // pointer in its deleter: callbacks may outlive their rasterizer on teardown.
    using Publication = std::shared_ptr<const std::uint8_t>;
    [[nodiscard]] Publication BeginHostPublication();

    // A timestamped report has two independently validated destinations.
    void PublishQuery(std::uint64_t value_phys, std::uint64_t timestamp_phys,
                      bool timestamped, std::uint64_t tick, std::uint16_t skip_mask = 0);

    void AddPhysicalAccess(const PhysicalAccess& access);
    void AddUnknownAccess(AccessIntent intent, AccessStage stage, ResourceRef resource = {});

    template <typename DeviceMemory>
    void AddDeviceAccess(const DeviceMemory& device_memory, std::uint64_t device_addr,
                         std::uint64_t size, AccessIntent intent, AccessStage stage,
                         ResourceRef resource = {}, ImageSubresource subresource = {},
                         WriteCertainty write_certainty = WriteCertainty::ProvenFull) {
        if (!Enabled() || size == 0 || !HasActiveRecording()) {
            return;
        }
        std::unique_lock<std::mutex> guard;
        std::uint64_t map_gen = resource.mapping_gen;
        if constexpr (requires { device_memory.TryLockDependencyMapping(); }) {
            guard = device_memory.TryLockDependencyMapping();
            if (!guard) {
                AddUnknownAccess(intent, stage, resource);
                return;
            }
            map_gen = device_memory.DependencyMappingRevision();
        } else if (size > kPageSize && map_gen == 0) {
            map_gen = ActiveMappingGen();
        }
        if (size > kPageSize && map_gen != 0 &&
            TryAddCachedDeviceAccess(&device_memory, device_addr, size, map_gen, intent, stage,
                                     resource, subresource, write_certainty)) {
            return;
        }
        if (size > kPageSize && map_gen != 0) {
            std::vector<CachedSpan> spans;
            spans.reserve(4);
            const bool all_mapped = TranslateDeviceToPhysicalSpans(
                device_memory, device_addr, size,
                [&](PhysicalInterval phys, std::uint64_t dev_base) {
                    spans.push_back(CachedSpan{phys, dev_base});
                });
            if (guard.owns_lock()) {
                guard.unlock();
            }
            StoreAndAddCachedDeviceAccess(&device_memory, device_addr, size, map_gen, all_mapped,
                                          std::move(spans), intent, stage, resource, subresource,
                                          write_certainty);
            return;
        }
        CachedSpan first{};
        bool have_first = false;
        std::vector<CachedSpan> extra;
        const bool all_mapped = TranslateDeviceToPhysicalSpans(
            device_memory, device_addr, size,
            [&](PhysicalInterval phys, std::uint64_t dev_base) {
                if (!have_first) {
                    first = CachedSpan{phys, dev_base};
                    have_first = true;
                } else {
                    extra.push_back(CachedSpan{phys, dev_base});
                }
            });
        if (guard.owns_lock()) {
            guard.unlock();
        }
        const auto publish_span = [&](const CachedSpan& span) {
            ResourceRef ref = resource;
            ref.device_addr = span.dev_base;
            AddPhysicalAccess(PhysicalAccess{
                .range = span.phys,
                .intent = intent,
                .stage = stage,
                .resource = ref,
                .subresource = subresource,
                .write_certainty = write_certainty,
            });
        };
        if (have_first) {
            publish_span(first);
        }
        for (const CachedSpan& span : extra) {
            publish_span(span);
        }
        if (!all_mapped || !have_first) {
            AddUnknownAccess(intent, stage, resource);
        }
    }

    template <typename GpuMemory, typename DeviceMemory>
    void AddGuestAccess(const GpuMemory& gpu_memory, const DeviceMemory& device_memory,
                        std::uint64_t gpu_addr, std::uint64_t size, AccessIntent intent,
                        AccessStage stage, ResourceRef resource = {},
                        ImageSubresource subresource = {},
                        WriteCertainty write_certainty = WriteCertainty::ProvenFull) {
        if (!Enabled() || size == 0 || !HasActiveRecording()) {
            return;
        }
        // Acquire non-blocking leaf read locks on GMMU and SMMU around PTE translation,
        // then release them before appending to the thread-local command recording buffer.
        std::uint64_t gen = 0;
        const auto stable = [&] {
            if constexpr (requires { gpu_memory.DependencyMappingStable(gen); }) {
                return gpu_memory.DependencyMappingStable(gen);
            } else {
                return gpu_memory.MappingGeneration() == gen;
            }
        };
        CachedSpan first{};
        bool have_first = false;
        std::vector<CachedSpan> extra;
        bool mapped = false;
        const auto translate_under_smmu = [&]() -> bool {
            std::unique_lock<std::mutex> guard;
            if constexpr (requires { device_memory.TryLockDependencyMapping(); }) {
                guard = device_memory.TryLockDependencyMapping();
                if (!guard) {
                    return false;
                }
            }
            gen = gpu_memory.MappingGeneration();
            if (!stable()) {
                return false;
            }
            mapped = TranslateGuestToPhysicalSpans(
                gpu_memory, device_memory, gpu_addr, size, gen,
                [&](PhysicalInterval phys, std::uint64_t base) {
                    if (!have_first) {
                        first = CachedSpan{phys, base};
                        have_first = true;
                    } else {
                        extra.push_back(CachedSpan{phys, base});
                    }
                });
            if (!stable()) {
                mapped = false;
                have_first = false;
                extra.clear();
            }
            return true;
        };
        bool locked_and_stable = false;
        if constexpr (requires { gpu_memory.TryLockDependencyMapping(); }) {
            auto gmmu_guard = gpu_memory.TryLockDependencyMapping();
            if (gmmu_guard) {
                locked_and_stable = translate_under_smmu();
            }
        } else {
            locked_and_stable = translate_under_smmu();
        }
        if (!locked_and_stable) {
            AddUnknownAccess(intent, stage, resource);
            return;
        }
        const std::uint64_t active_gpu_gen = ActiveGpuMappingGen();
        if (!stable() || (active_gpu_gen != 0 && active_gpu_gen != gen)) {
            AddUnknownAccess(intent, stage, resource);
            return;
        }
        const auto append = [&](const CachedSpan& span) {
            ResourceRef ref = resource;
            ref.device_addr = span.dev_base;
            AddPhysicalAccess(PhysicalAccess{
                .range = span.phys, .intent = intent, .stage = stage, .resource = ref,
                .subresource = subresource, .write_certainty = write_certainty,
            });
        };
        if (have_first) {
            append(first);
        }
        for (const CachedSpan& span : extra) {
            append(span);
        }
        if (!mapped || !have_first) {
            AddUnknownAccess(intent, stage, resource);
        }
    }

    /// Commits the open command, evaluates exact RAW/WAR/WAW/first-consumer dependencies,
    /// cross-checks the independent oracle if enabled, and returns the hazard summary.
    CommandHazardSummary EndCommand();

    /// Counts guest barriers with no intervening access. This does not prove API visibility.
    void RecordBarrier(std::uint64_t tick, QueueId queue = QueueId::Graphics,
                       std::uint32_t pass_id = 0, std::uint64_t mapping_gen = 0);

    /// Records a mapping change (Map / Unmap / Remap) for Invariant I3 & I5 tracking.
    void RecordMappingChange(std::uint64_t new_mapping_gen);

    /// Validates resource retirement against Invariant I4 and marks (domain, id, version) retired.
    void RecordResourceRetire(ResourceDomain domain, std::uint64_t id, std::uint64_t version,
                              const TimelinePoint& retire_point,
                              const TimelinePoint& completed_point);

    /// Notifies a render-pass boundary (increments internal pass counter when caller passes 0).
    std::uint32_t NextPassId() noexcept {
        std::uint32_t next_pass = 0;
        {
            std::scoped_lock lock{m_mutex};
            m_last_command = {};
            next_pass = ++m_pass_counter;
            m_pass_counter_atomic.store(next_pass, std::memory_order_release);
        }
        UpdateActivePassId(next_pass);
        return next_pass;
    }

    [[nodiscard]] std::uint32_t CurrentPassId() const noexcept {
        std::scoped_lock lock{m_mutex};
        return m_pass_counter;
    }

    /// An unknown sentinel covers the queried range conservatively on its queue.
    struct LiveSpanOwner {
        PhysicalInterval range{};
        CommandRecord cmd{};
        ResourceRef resource{};
        ImageSubresource subresource{};
        WriteCertainty write_certainty = WriteCertainty::ProvenFull;
        AccessStage stage{};
        bool unknown = false;
        bool transitive_frontier = false;
    };

    /// Reclaims live entries belonging to commands whose submission tick on their queue has
    /// completed (`completed.Get(queue) >= cmd.tick`), bounding memory for Lot 3/4 runtime mode.
    /// Oracle mode retains completed commands as overwrite history only.
    std::size_t PruneCompleted(const TimelinePoint& completed);
    std::size_t PruneHostCompleted(std::uint64_t completed_host_seq);
    [[nodiscard]] std::uint64_t CurrentHostPublicationSeq() const noexcept {
        std::scoped_lock lock{m_mutex};
        return m_next_host_seq;
    }
    void CollectRetiredResources(const TimelinePoint& completed);

    /// Index live entries by queue and submission tick, including pre-existing entries.
    void SetPruneOnComplete(bool enabled);

    [[nodiscard]] bool PruneOnCompleteEnabled() const noexcept {
        return m_prune_on_complete.load(std::memory_order_relaxed);
    }

    /// Records a periodic per-frame memory/entry snapshot for plateau diagnostics.
    void RecordFrameSample();

    /// Returns an estimate of live heap memory currently held by this tracker (0 when disabled).
    [[nodiscard]] std::size_t EstimateMemoryBytes() const;

    /// Returns all active writers whose surviving owned interval overlaps `range`, sorted by
    /// (range.begin, cmd.serial). Enables multi-producer verification beyond latest_raw_producer.
    [[nodiscard]] std::vector<LiveSpanOwner> QueryLiveProducers(const PhysicalInterval& range);

    /// Returns all active readers whose surviving interval overlaps `range`, sorted by
    /// (cmd.queue, cmd.serial, range.begin). Enables cross-queue multi-reader WAR verification.
    [[nodiscard]] std::vector<LiveSpanOwner> QueryLiveReaders(const PhysicalInterval& range);

    [[nodiscard]] DependencyStats GetStats() const;
    [[nodiscard]] std::string FormatReport() const;

private:
    friend struct TlsRecorderState;

    enum class SpatialTier : std::uint8_t {
        Page = 0,
        Super = 1,
        Mega = 2,
        Huge = 3,
    };

    static constexpr std::size_t kMaxExactPartialProducers = 64;
    static constexpr std::uint32_t kNoGroup = std::numeric_limits<std::uint32_t>::max();

    static constexpr std::size_t kHostLane = CommandHazardSummary::kTrackedQueues;
    static constexpr std::size_t kTotalLanes = CommandHazardSummary::kTrackedQueues + 1;

    struct PartialMember {
        std::uint64_t serial = 0;
        std::uint64_t tick = 0;
        std::uint64_t host_seq = 0;
        std::uint64_t retention_tick = 0;
        std::uint32_t pass_id = 0;
        CommandClass kind = CommandClass::Draw;
        bool unconsumed = true;
    };

    struct PartialGroup {
        std::vector<PartialMember> members;
        std::vector<std::uint64_t> serials;
        std::uint64_t indexed_tick = 0;
        std::uint64_t compressed_max_tick = 0;
        std::uint64_t compressed_max_host_seq = 0;
        std::uint64_t compressed_sample_tick = 0;
        std::uint32_t compressed_sample_pass = 0;
        std::uint64_t sample_tick = 0;
        std::uint32_t sample_pass = 0;
        std::uint32_t distinct_count = 0;
        std::uint64_t distinct_hash = 0;
        std::uint32_t first_unconsumed = 0;
        bool compressed = false;
        bool compressed_indefinite_tick = false;
        bool compressed_indefinite_host = false;
        bool compressed_has_host = false;
        bool compressed_mixed_tick = false;
        bool compressed_mixed_pass = false;
        bool any_host = false;
        bool mixed_tick = false;
        bool mixed_pass = false;
    };

    struct LiveEntry {
        PhysicalAccess access{};
        CommandRecord cmd{};
        std::uint64_t last_seen_query = 0;
        bool active = false;
        bool unconsumed = false;
        SpatialTier tier = SpatialTier::Page;
        std::uint32_t tick_slot = 0;
        std::uint32_t group_id = kNoGroup;
    };

    struct ProducerTrack {
        CommandClass kind = CommandClass::Draw;
        ExecutionDomain domain = ExecutionDomain::Gpu;
        std::uint64_t tick = 0;
        std::uint64_t host_seq = 0;
        std::uint64_t retention_tick = 0;
        QueueId queue = QueueId::Graphics;
        bool proven_consumed = false;
        bool possible_consumed = false;
        bool affected_by_unknown_before_proven = false;
    };

    struct ResourceKey {
        ResourceDomain domain = ResourceDomain::Raw;
        std::uint64_t id = 0;

        [[nodiscard]] bool operator==(const ResourceKey&) const noexcept = default;
    };

    struct ResourceKeyHash {
        [[nodiscard]] std::size_t operator()(const ResourceKey& k) const noexcept {
            const std::uint64_t x = (k.id * 0x9e3779b97f4a7c15ull) ^
                                    static_cast<std::uint64_t>(k.domain);
            return static_cast<std::size_t>(x ^ (x >> 32));
        }
    };

    struct ResourceLife {
        std::uint64_t retired_version = 0;
        bool has_retired_version = false;
        TimelinePoint last_use{};
        TimelinePoint retire_point{};
        std::uint64_t newest_version = 0;
        bool untracked_queue = false;
        bool queued = false;
    };

    struct PendingAccess {
        PhysicalAccess access{};
        bool unknown = false;
    };

    struct PageBucket {
        static constexpr std::uint16_t kDirty = 1u << 0;
        static constexpr std::uint16_t kHasImage = 1u << 1;
        static constexpr std::uint16_t kHasUnconsumed = 1u << 2;
        static constexpr std::uint16_t kMultiResource = 1u << 3;
        static constexpr std::uint16_t kMixedTick = 1u << 4;
        static constexpr std::uint16_t kMixedPass = 1u << 5;
        static constexpr std::uint16_t kSingleSerial = 1u << 6;
        static constexpr std::uint16_t kHasCompressed = 1u << 7;
        static constexpr std::uint16_t kHasHost = 1u << 8;

        std::vector<std::uint32_t> entries;
        std::vector<std::uint64_t> serials;
        std::uint32_t latest_entry_id = 0;
        std::uint16_t flags = kDirty;
        // Exclusive upper bound relative to this page. Removals can leave it
        // conservatively high until the page is empty. Fits in existing padding.
        std::uint16_t end_offset = 0;
    };

    struct PageChunk {
        static constexpr std::uint64_t kPagesPerChunkShift = kSuperBits - kPageBits; // 6
        static constexpr std::size_t kPagesPerChunk = std::size_t{1} << kPagesPerChunkShift; // 64
        static constexpr std::uint64_t kPageOffsetMask = kPagesPerChunk - 1;

        std::uint64_t occupied_mask = 0;
        std::array<std::int8_t, kPagesPerChunk> slot_index{};
        std::vector<std::uint8_t> slot_page_off;
        std::vector<PageBucket> buckets;
        bool summary_dirty = true;
        bool has_image_entry = false;
        bool has_unconsumed = false;
        bool has_multiple_resources = false;
        bool mixed_tick = false;
        bool mixed_pass = false;
        bool has_compressed = false;
        bool has_host = false;
        std::vector<std::uint64_t> serials;
        std::uint32_t distinct_count = 0;
        std::uint64_t distinct_hash = 0;
        std::uint8_t queue_mask = 0;
        std::uint64_t max_serial = 0;
        CommandRecord latest_cmd{};
        std::array<CommandRecord, CommandHazardSummary::kTrackedQueues> latest_cmd_by_queue{};
        PhysicalAccess sample_access{};

        PageChunk() noexcept {
            slot_index.fill(-1);
        }

        [[nodiscard]] bool Empty() const noexcept {
            return occupied_mask == 0;
        }

        [[nodiscard]] PageBucket* FindPage(std::uint64_t page_key) noexcept {
            const std::int8_t slot = slot_index[page_key & kPageOffsetMask];
            return slot >= 0 ? &buckets[static_cast<std::size_t>(slot)] : nullptr;
        }

        [[nodiscard]] const PageBucket* FindPage(std::uint64_t page_key) const noexcept {
            const std::int8_t slot = slot_index[page_key & kPageOffsetMask];
            return slot >= 0 ? &buckets[static_cast<std::size_t>(slot)] : nullptr;
        }

        [[nodiscard]] PageBucket& GetOrCreatePage(std::uint64_t page_key, bool& created) {
            const std::uint8_t off = static_cast<std::uint8_t>(page_key & kPageOffsetMask);
            std::int8_t& slot = slot_index[off];
            if (slot >= 0) {
                created = false;
                return buckets[static_cast<std::size_t>(slot)];
            }
            created = true;
            slot = static_cast<std::int8_t>(buckets.size());
            occupied_mask |= (std::uint64_t{1} << off);
            slot_page_off.push_back(off);
            return buckets.emplace_back();
        }

        void ErasePage(std::uint64_t page_key) noexcept {
            const std::uint8_t off = static_cast<std::uint8_t>(page_key & kPageOffsetMask);
            const std::int8_t slot = slot_index[off];
            if (slot < 0) {
                return;
            }
            const std::size_t idx = static_cast<std::size_t>(slot);
            const std::size_t last = buckets.size() - 1;
            if (idx != last) {
                const std::uint8_t moved_off = slot_page_off[last];
                buckets[idx] = std::move(buckets[last]);
                slot_page_off[idx] = moved_off;
                slot_index[moved_off] = slot;
            }
            buckets.pop_back();
            slot_page_off.pop_back();
            slot_index[off] = -1;
            occupied_mask &= ~(std::uint64_t{1} << off);
        }

        [[nodiscard]] std::uint64_t RangeMask(std::uint64_t chunk_key, std::uint64_t first_page,
                                              std::uint64_t last_page) const noexcept {
            const std::uint64_t chunk_first_page = chunk_key << kPagesPerChunkShift;
            const std::uint64_t chunk_last_page = chunk_first_page + kPageOffsetMask;
            const std::uint64_t lo =
                first_page > chunk_first_page ? (first_page - chunk_first_page) : 0;
            const std::uint64_t hi =
                last_page < chunk_last_page ? (last_page - chunk_first_page) : kPageOffsetMask;
            std::uint64_t mask = occupied_mask;
            if (hi < kPageOffsetMask) {
                mask &= (std::uint64_t{1} << (hi + 1)) - 1;
            }
            mask &= (~std::uint64_t{0} << lo);
            return mask;
        }
    };

    struct LiveSerialRef {
        std::uint64_t tick = 0;
        std::uint64_t host_seq = 0;
        std::uint64_t retention_tick = 0;
        std::uint32_t count = 0;
        std::uint32_t pass_id = 0;
        CommandClass kind = CommandClass::Draw;
        ExecutionDomain domain = ExecutionDomain::Gpu;
        QueueId queue = QueueId::Graphics;

        [[nodiscard]] CommandRecord ToRecord(std::uint64_t serial) const noexcept {
            return CommandRecord{
                .serial = serial,
                .kind = kind,
                .domain = domain,
                .tick = tick,
                .host_seq = host_seq,
                .retention_tick = retention_tick,
                .queue = queue,
                .pass_id = pass_id,
            };
        }
    };

    struct SpatialIndex {
        std::map<std::uint64_t, PageChunk> page_chunks; // Tier 0 (<= 64 KiB) grouped by 256 KiB
        std::map<std::uint64_t, std::vector<std::uint32_t>> super_buckets; // Tier 1 (256 KiB)
        std::map<std::uint64_t, std::vector<std::uint32_t>> mega_buckets;  // Tier 2 (4 MiB)
        std::vector<std::uint32_t> huge_entries;                           // Tier 3 (> 64 MiB)
        std::size_t page_count = 0;

        [[nodiscard]] bool Empty() const noexcept {
            return page_chunks.empty() && super_buckets.empty() && mega_buckets.empty() &&
                   huge_entries.empty();
        }

        void Clear() {
            page_chunks.clear();
            super_buckets.clear();
            mega_buckets.clear();
            huge_entries.clear();
            page_count = 0;
        }
    };

    // Index helpers (caller holds m_mutex).
    std::uint32_t AllocEntry(const PhysicalAccess& access, const CommandRecord& cmd);
    std::uint32_t AllocEntryWithGroup(const PhysicalAccess& access, const CommandRecord& cmd,
                                      const PartialGroup& group);
    void FreeEntry(std::uint32_t entry_id);
    void IndexEntry(std::uint32_t entry_id);
    void UnindexEntry(std::uint32_t entry_id);
    void MarkEntryDirty(std::uint32_t entry_id);
    void IncrementSerialRef(std::map<std::uint64_t, LiveSerialRef>& serial_map,
                            const CommandRecord& cmd, bool is_writer);
    void DecrementSerialRef(std::map<std::uint64_t, LiveSerialRef>& serial_map,
                            std::uint64_t serial, bool is_writer);
    [[nodiscard]] bool HasAnyLiveHostWriterLocked() const noexcept;
    [[nodiscard]] bool HasAnyLiveHostReaderLocked() const noexcept;
    [[nodiscard]] static std::size_t LaneForCommand(const CommandRecord& cmd) noexcept {
        if (cmd.domain == ExecutionDomain::Host) {
            return kHostLane;
        }
        return std::min(static_cast<std::size_t>(cmd.queue),
                        CommandHazardSummary::kTrackedQueues - 1);
    }
    [[nodiscard]] static QueueId RetentionQueueForCommand(const CommandRecord& cmd) noexcept {
        return cmd.domain == ExecutionDomain::Host ? QueueId::Graphics : cmd.queue;
    }
    [[nodiscard]] static std::uint64_t RetentionTickForCommand(const CommandRecord& cmd) noexcept {
        return cmd.domain == ExecutionDomain::Host ? cmd.retention_tick : cmd.tick;
    }
    std::uint32_t AllocPartialGroup();
    void FreePartialGroup(std::uint32_t group_id);
    static void RefreshPartialGroupSummary(PartialGroup& g);
    [[nodiscard]] std::uint64_t EntryIndexedTickLocked(const LiveEntry& e) const noexcept;
    void UnlinkTickLocked(std::uint32_t id, QueueId queue, std::uint64_t tick);
    bool TryAppendPartialProducerLocked(const PhysicalAccess& access, const CommandRecord& cmd);
    [[nodiscard]] bool IsEntryCompletedLocked(const LiveEntry& e,
                                              const TimelinePoint& completed) const noexcept;
    template <typename CompressedDoneFn, typename MemberDoneFn>
    std::size_t PrunePartialGroupByLocked(std::uint32_t entry_id,
                                          CompressedDoneFn&& compressed_done,
                                          MemberDoneFn&& member_done);
    std::size_t PrunePartialGroupLocked(std::uint32_t entry_id, const TimelinePoint& completed);
    std::size_t PrunePartialGroupHostLocked(std::uint32_t entry_id,
                                            std::uint64_t completed_host_seq);
    SpatialIndex& IndexForAccess(const PhysicalAccess& access) noexcept {
        if (access.intent == AccessIntent::Write) {
            return access.write_certainty == WriteCertainty::ProvenFull ? m_write_index
                                                                        : m_partial_write_index;
        }
        return m_read_index;
    }
    void GatherOverlappingEntries(SpatialIndex& index, const PhysicalInterval& range,
                                  std::vector<std::uint32_t>& out);
    void RefreshPageBucketSummary(PageBucket& bucket);
    void RefreshPageChunkSummary(PageChunk& chunk);
    void ClearIndexedEntries();

    static bool AccessesOverlap(const PhysicalAccess& a, const PhysicalAccess& b) noexcept;
    static bool WriteSubsumes(const PhysicalAccess& writer, const PhysicalAccess& older) noexcept;
    static bool ReadSubsumes(const PhysicalAccess& newer, const PhysicalAccess& older) noexcept;
    static bool IsAliasConflict(const PhysicalAccess& producer,
                                const PhysicalAccess& consumer) noexcept;
    struct CachedSpan {
        PhysicalInterval phys{};
        std::uint64_t dev_base = 0;
    };

    [[nodiscard]] bool HasActiveRecording() const noexcept;
    [[nodiscard]] std::uint64_t ActiveMappingGen() const noexcept;
    [[nodiscard]] std::uint64_t ActiveGpuMappingGen() const noexcept;
    void UpdateActivePassId(std::uint32_t pass_id) noexcept;
    void MarkCurrentOrderingUncertain(bool uncertain) noexcept;
    void AddUnknownAccessLocked(AccessIntent intent, AccessStage stage, ResourceRef resource);
    bool TryAddCachedDeviceAccess(const void* translator, std::uint64_t device_addr, std::uint64_t size,
                                  std::uint64_t map_gen, AccessIntent intent, AccessStage stage,
                                  const ResourceRef& resource, const ImageSubresource& subresource,
                                  WriteCertainty write_certainty);
    void StoreAndAddCachedDeviceAccess(const void* translator, std::uint64_t device_addr, std::uint64_t size,
                                       std::uint64_t map_gen, bool all_mapped,
                                       std::vector<CachedSpan> spans, AccessIntent intent,
                                       AccessStage stage, const ResourceRef& resource,
                                       const ImageSubresource& subresource,
                                       WriteCertainty write_certainty);
    [[nodiscard]] std::size_t EstimateMemoryBytesLocked() const noexcept;

    void InsertUnknownWriterSentinelLocked(std::size_t lane, const CommandRecord& cmd);
    void RecordFirstConsumer(std::uint64_t producer_serial, const CommandRecord& consumer,
                             bool is_read, bool confirmed);
    void TouchResourceUse(const ResourceRef& ref, const CommandRecord& cmd);
    void ApplyWriteTrim(std::uint32_t entry_id, const PhysicalInterval& cut);
    CommandHazardSummary CommitActiveCommandLocked();

    static inline std::atomic<std::uint32_t> s_enabled_count{0};

    const std::uint64_t m_instance_id = 0;
    std::atomic<bool> m_enabled{false};
    std::atomic<bool> m_prune_on_complete{false};
    std::atomic<std::uint64_t> m_reset_epoch{1};
    // Packs (interleave_epoch << 16) | active_recording_threads for lock-free interleave detection.
    std::atomic<std::uint64_t> m_recorder_state{0};
    std::atomic<std::uint32_t> m_pass_counter_atomic{1};
    std::atomic<std::uint64_t> m_latest_mapping_gen_atomic{0};
    mutable std::mutex m_mutex;

    std::uint64_t m_next_serial = 0;
    std::uint64_t m_next_host_seq = 0;
    std::uint64_t m_latest_full_write_serial = 0;
    std::uint32_t m_pass_counter = 1;
    std::uint64_t m_query_epoch = 0;
    std::uint64_t m_latest_mapping_gen = 0;
    Publication m_publications;
    std::uint64_t m_graphics_completed = 0;

    // Staging buffers used only inside EndCommand() under m_mutex.
    CommandRecord m_active_command{};
    std::vector<PendingAccess> m_pending_reads;
    std::vector<PendingAccess> m_pending_writes;

    // Split ordered hierarchical physical spatial indices (ProvenFull Write vs PossiblePartial
    // Write vs Read). Homogeneous pages retain the complete list of serials.
    std::vector<LiveEntry> m_entries;
    std::vector<std::uint32_t> m_free_entries;
    std::vector<PartialGroup> m_partial_groups;
    std::vector<std::uint32_t> m_free_partial_groups;
    std::size_t m_compressed_group_count = 0;
    std::size_t m_compressed_host_group_count = 0;
    std::size_t m_live_host_writer_serials = 0;
    std::size_t m_live_host_reader_serials = 0;
    using TickIndex = std::map<std::uint64_t, std::vector<std::uint32_t>>;
    std::array<TickIndex, kMaxLifetimeQueues> m_entries_by_tick;
    void IndexTick(std::uint32_t id, QueueId queue, std::uint64_t tick);
    std::size_t m_live_entry_count = 0;
    SpatialIndex m_write_index;         // ProvenFull writes
    SpatialIndex m_partial_write_index; // PossiblePartial writes
    SpatialIndex m_read_index;          // Reads
    // Reference-counted active serials for O(1) unknown-extent RAW/WAR/WAW resolution.
    std::map<std::uint64_t, LiveSerialRef> m_live_writer_serials;
    std::array<std::map<std::uint64_t, LiveSerialRef>, kTotalLanes>
        m_live_reader_serials_by_lane;
    std::vector<std::uint32_t> m_query_scratch;
    std::vector<std::uint32_t> m_trim_scratch;
    std::vector<std::uint64_t> m_seen_raw_scratch;
    std::vector<std::uint64_t> m_seen_waw_scratch;

    std::array<std::vector<CommandRecord>, kTotalLanes> m_unknown_writers;
    std::array<std::vector<CommandRecord>, kTotalLanes> m_unknown_readers;
    std::unordered_set<std::uint64_t> m_unknown_writer_serials;

    // First-consumer and adjacent-transfer / barrier readiness tracking.
    std::unordered_map<std::uint64_t, ProducerTrack> m_writers;
    std::vector<std::uint64_t> m_unconsumed_possible_writers;
    CommandRecord m_last_command{};
    bool m_pending_memory_access = false;
    bool m_exact_unknown_sets = false;

    // Resource lifetime / version tracking (I4).
    std::unordered_map<ResourceKey, ResourceLife, ResourceKeyHash> m_resource_life;
    std::vector<ResourceKey> m_pending_retirements;
    void CollectRetiredResourcesLocked(const TimelinePoint& completed);
    void ConsumeUnknown(const CommandRecord& consumer, bool is_read);
    // Retain a bounded diagnostic history after the last in-flight use completes.
    struct RetiredVersion {
        ResourceKey key{};
        std::uint64_t version = 0;
    };
    static constexpr std::size_t kRetiredSlots = 4096;
    std::vector<RetiredVersion> m_retired_versions;

    // Independent ordered reference oracle (optional verification cross-check).
    bool m_oracle_enabled = false;
    std::size_t m_oracle_window_commands = 0;
    std::uint64_t m_oracle_window_start_serial = 1;
    OrderedReferenceOracle m_oracle;
    std::unique_ptr<PhysicalDependencyTracker> m_shadow_tracker;

    struct FrameMemorySample {
        std::uint64_t frame = 0;
        std::size_t live_entries = 0;
        std::size_t memory_bytes = 0;
    };
    std::uint64_t m_frame_counter = 0;
    std::vector<FrameMemorySample> m_frame_samples;

    DependencyStats m_stats{};
};

/// RAII scope opening a command on a `PhysicalDependencyTracker`.
/// Zero cost when the tracker is null or disabled.
class ScopedDependencyCommand {
public:
    ScopedDependencyCommand() noexcept = default;

    ScopedDependencyCommand(PhysicalDependencyTracker* tracker, const CommandDescriptor& desc)
        : m_tracker(tracker) {
        if (m_tracker != nullptr && m_tracker->Enabled()) [[unlikely]] {
            m_owns = m_tracker->BeginCommand(desc);
        }
    }

    void Begin(PhysicalDependencyTracker* tracker, const CommandDescriptor& desc) {
        m_tracker = tracker;
        if (m_tracker != nullptr && m_tracker->Enabled()) [[unlikely]] {
            m_owns = m_tracker->BeginCommand(desc);
        }
    }

    void BeginTentative(PhysicalDependencyTracker* tracker, const CommandDescriptor& desc) {
        m_tracker = tracker;
        m_owns = tracker && tracker->BeginCommand(desc, true);
        m_tentative = m_owns;
    }

    void Commit() {
        if (m_owns) [[unlikely]] {
            (void)m_tracker->EndCommand();
            m_owns = false;
        }
    }

    ~ScopedDependencyCommand() {
        if (m_owns && m_tentative) [[unlikely]] {
            m_tracker->AbortCommand();
        } else {
            Commit();
        }
    }

    ScopedDependencyCommand(const ScopedDependencyCommand&) = delete;
    ScopedDependencyCommand& operator=(const ScopedDependencyCommand&) = delete;

    [[nodiscard]] bool Active() const noexcept {
        return m_tracker != nullptr && m_tracker->Enabled();
    }

    [[nodiscard]] bool Owns() const noexcept {
        return m_owns;
    }

private:
    PhysicalDependencyTracker* m_tracker = nullptr;
    bool m_owns = false;
    bool m_tentative = false;
};

/// Allocates a globally unique, never-recycled 64-bit resource identity for coherence tracking.
[[nodiscard]] std::uint64_t NextResourceUid() noexcept;

/// Active process-level dependency tracker hook used by IR verification reporting.
[[nodiscard]] std::string ActiveDependencyReport();
void SetActiveDependencyTracker(PhysicalDependencyTracker* tracker) noexcept;
void ClearActiveDependencyTracker(PhysicalDependencyTracker* expected) noexcept;

} // namespace VideoCommon::Coherence
