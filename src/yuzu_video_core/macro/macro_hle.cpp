// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "nxemu-video/video_settings.h"
#include "common/asserts.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/macro/macro_hle.h"
#include "yuzu_video_core/macro/indirect_draw_count.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace Tegra {

using Maxwell3D = Engines::Maxwell3D;

namespace {

using Topology = Maxwell3D::Regs::PrimitiveTopology;
using VideoCommon::IR::IndirectArgs;
using VideoCommon::IR::LowerArrayDraw;
using VideoCommon::IR::LowerIndexedDraw;

bool IsTopologySafe(Maxwell3D::Regs::PrimitiveTopology topology) {
    switch (topology) {
    case Maxwell3D::Regs::PrimitiveTopology::Points:
    case Maxwell3D::Regs::PrimitiveTopology::Lines:
    case Maxwell3D::Regs::PrimitiveTopology::LineLoop:
    case Maxwell3D::Regs::PrimitiveTopology::LineStrip:
    case Maxwell3D::Regs::PrimitiveTopology::Triangles:
    case Maxwell3D::Regs::PrimitiveTopology::TriangleStrip:
    case Maxwell3D::Regs::PrimitiveTopology::TriangleFan:
    case Maxwell3D::Regs::PrimitiveTopology::LinesAdjacency:
    case Maxwell3D::Regs::PrimitiveTopology::LineStripAdjacency:
    case Maxwell3D::Regs::PrimitiveTopology::TrianglesAdjacency:
    case Maxwell3D::Regs::PrimitiveTopology::TriangleStripAdjacency:
    case Maxwell3D::Regs::PrimitiveTopology::Patches:
        return true;
    case Maxwell3D::Regs::PrimitiveTopology::Quads:
    case Maxwell3D::Regs::PrimitiveTopology::QuadStrip:
    case Maxwell3D::Regs::PrimitiveTopology::Polygon:
    default:
        return false;
    }
}

GPUVAddr ParameterAddress(const std::vector<uint32_t>& parameters) {
    return (GPUVAddr{parameters[0]} << 32) | parameters[1];
}

class HLEMacroImpl : public CachedMacro {
public:
    explicit HLEMacroImpl(Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {}

protected:
    struct RegisterWrite {
        uint32_t method;
        uint32_t value;
    };

    void WriteRegisters(std::span<const RegisterWrite> writes) {
        for (const RegisterWrite& write : writes) {
            maxwell3d.FrontWriteRegister(write.method, write.value);
        }
    }

    Maxwell3D& maxwell3d;
};

/// Shaders take the draw parameters from the draw while the macro runs it, not from the uniform
/// buffer the guest macro fills
class HostDrawParameters {
public:
    using Type = VideoCommon::IR::DrawParameter;

    HostDrawParameters(Maxwell3D& maxwell3d_, std::span<const std::pair<uint32_t, Type>> parameters)
        : maxwell3d{maxwell3d_} {
        maxwell3d.graphics.parameter_source = VideoCommon::IR::DrawParameterSource::Host;
        for (const auto& [offset, type] : parameters) {
            maxwell3d.graphics.draw_parameters.emplace(
                VideoCommon::IR::DrawParameterTable::Key(0, offset), type);
        }
    }
    ~HostDrawParameters() {
        maxwell3d.graphics.parameter_source = VideoCommon::IR::DrawParameterSource::Guest;
        maxwell3d.graphics.draw_parameters.clear();
    }
    HostDrawParameters(const HostDrawParameters&) = delete;
    HostDrawParameters& operator=(const HostDrawParameters&) = delete;

private:
    Maxwell3D& maxwell3d;
};

/*
 * @note: these macros have two versions, a normal and extended version, with the extended version
 * also assigning the base vertex/instance.
 */
template <bool extended>
class HLE_DrawArraysIndirect final : public HLEMacroImpl {
public:
    explicit HLE_DrawArraysIndirect(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 5;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    void FrontEffects(const std::vector<uint32_t>&) override {
        if constexpr (extended) {
            maxwell3d.front_regs.global_base_instance_index = 0;
        }
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        std::optional<HostDrawParameters> host_parameters;
        if constexpr (extended) {
            static constexpr std::array replaced{
                std::pair{0x640U, HostDrawParameters::Type::BaseInstance}};
            host_parameters.emplace(maxwell3d, replaced);
        }
        const Topology topology = static_cast<Topology>(parameters[0]);
        const uint32_t instance_mask = maxwell3d.GetMacroRegisters().instance_mask;
        // The GPU reads the arguments as one range: arguments split over separate memory are
        // taken as the macro received them
        if (maxwell3d.AnyParametersDirty() && maxwell3d.IsMacroRangeContiguous(1, 4) &&
            IsTopologySafe(topology)) {
            const IndirectArgs indirect{
                .is_byte_count = false,
                .is_indexed = false,
                .include_count = false,
                .count_start_address = 0,
                .indirect_start_address = maxwell3d.GetMacroAddress(1),
                .buffer_size = 4 * sizeof(uint32_t),
                .max_draw_counts = 1,
                .stride = 0,
                .instance_mask = instance_mask,
            };
            if (maxwell3d.BackDrawIndirect(LowerArrayDraw(topology, 0, 0, 0, 0), indirect)) {
                return;
            }
        }
        maxwell3d.RefreshParameters();
        const uint32_t vertex_first = parameters[3];
        const uint32_t vertex_count = parameters[1];
        if (!IsTopologySafe(topology) &&
            static_cast<size_t>(maxwell3d.GetMaxCurrentVertices()) <
                static_cast<size_t>(vertex_first) + static_cast<size_t>(vertex_count)) {
            ASSERT_MSG(false, "Faulty draw!");
            return;
        }
        maxwell3d.BackDraw(LowerArrayDraw(topology, vertex_first, vertex_count, parameters[4],
                                          instance_mask & parameters[2]));
    }
};

/*
 * @note: these macros have two versions, a normal and extended version, with the extended version
 * also assigning the base vertex/instance.
 */
template <bool extended>
class HLE_DrawIndexedIndirect final : public HLEMacroImpl {
public:
    explicit HLE_DrawIndexedIndirect(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 6;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    void FrontEffects(const std::vector<uint32_t>&) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.vertex_id_base = 0x0;
        regs.global_base_vertex_index = 0x0;
        regs.global_base_instance_index = 0x0;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        std::optional<HostDrawParameters> host_parameters;
        if constexpr (extended) {
            static constexpr std::array replaced{
                std::pair{0x640U, HostDrawParameters::Type::BaseVertex},
                std::pair{0x644U, HostDrawParameters::Type::BaseInstance}};
            host_parameters.emplace(maxwell3d, replaced);
        }
        const Topology topology = static_cast<Topology>(parameters[0]);
        const Maxwell3D::MacroRegisters& registers = maxwell3d.GetMacroRegisters();
        // The GPU reads the arguments as one range: arguments split over separate memory are
        // taken as the macro received them
        if (maxwell3d.AnyParametersDirty() && maxwell3d.IsMacroRangeContiguous(1, 5) &&
            IsTopologySafe(topology)) {
            const uint32_t estimate = static_cast<uint32_t>(maxwell3d.EstimateIndexBufferSize());
            const IndirectArgs indirect{
                .is_byte_count = false,
                .is_indexed = true,
                .include_count = false,
                .count_start_address = 0,
                .indirect_start_address = maxwell3d.GetMacroAddress(1),
                .buffer_size = 5 * sizeof(uint32_t),
                .max_draw_counts = 1,
                .stride = 0,
                .instance_mask = registers.instance_mask,
            };
            if (maxwell3d.BackDrawIndirect(
                    LowerIndexedDraw(topology, registers.index_buffer, 0, estimate, 0, 0, 0),
                    indirect)) {
                return;
            }
        }
        maxwell3d.RefreshParameters();
        maxwell3d.BackDraw(LowerIndexedDraw(topology, registers.index_buffer, parameters[3],
                                            parameters[1], parameters[4], parameters[5],
                                            registers.instance_mask & parameters[2]));
    }
};

class HLE_MultiDrawIndexedIndirectCount final : public HLEMacroImpl {
public:
    explicit HLE_MultiDrawIndexedIndirectCount(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 5;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        maxwell3d.FrontMemoryWrite(maxwell3d.front_regs.const_buffer.Address() + DrawIndexOffset,
                                   sizeof(uint32_t));
        return true;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    /// The macro of the guest gives each draw its index through the constant buffer, then clears
    /// the vertex base. The host indirect draw leaves the registers the same way. Without a draw
    /// nothing goes to the constant buffer; a count the GPU may have written is not read here.
    void FrontEffects(const std::vector<uint32_t>& parameters) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.vertex_id_base = 0;
        const bool is_empty = parameters[4] == 0 && maxwell3d.AreFrontParametersFinal();
        if (parameters[0] < parameters[1] && !is_empty) {
            regs.const_buffer.offset = DrawIndexOffset + sizeof(uint32_t);
        }
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const uint32_t start_indirect = parameters[0];
        const uint32_t end_indirect = parameters[1];
        if (start_indirect >= end_indirect) {
            // Nothing to do.
            return;
        }
        static constexpr std::array replaced{
            std::pair{0x640U, HostDrawParameters::Type::BaseVertex},
            std::pair{0x644U, HostDrawParameters::Type::BaseInstance},
            std::pair{DrawIndexOffset, HostDrawParameters::Type::DrawIndex}};
        const Topology topology = static_cast<Topology>(parameters[2]);
        if (!IsTopologySafe(topology)) {
            // Only the two bases come from the draw: its index is in the constant buffer
            const HostDrawParameters host_parameters{maxwell3d, std::span{replaced}.first(2)};
            DrawEach(parameters);
            return;
        }

        const uint32_t padding = parameters[3]; // padding is in words

        // size of each indirect segment
        const uint32_t indirect_words = 5 + padding;
        const uint32_t stride = indirect_words * sizeof(uint32_t);
        const std::size_t draw_count = end_indirect - start_indirect;
        const std::optional<uint32_t> known_count = KnownMultiDrawCount(maxwell3d.AnyParametersDirty(),
                                                     start_indirect, end_indirect, parameters[4]);
        if (known_count && *known_count == 0) {
            return;
        }
        const uint32_t estimate = IndexCount(parameters, indirect_words, draw_count);
        const IndirectArgs indirect{
            .is_byte_count = false,
            .is_indexed = true,
            // MoltenVK implements an indirect count by interrupting the render pass
            // for a compute conversion. A CPU-known count can use ordinary indirect
            // draws without a readback or that conversion. GPU-written arguments
            // retain the original indirect-count path.
            .include_count = !known_count.has_value(),
            .count_start_address = maxwell3d.GetMacroAddress(4),
            .indirect_start_address = maxwell3d.GetMacroAddress(5),
            .buffer_size = stride * draw_count,
            .max_draw_counts = known_count ? *known_count : draw_count,
            .stride = stride,
        };
        bool is_drawn;
        {
            const HostDrawParameters host_parameters{maxwell3d, replaced};
            is_drawn = maxwell3d.BackDrawIndirect(
                LowerIndexedDraw(topology, maxwell3d.GetMacroRegisters().index_buffer, 0, estimate,
                                 0, 0, 0),
                indirect);
        }
        if (!is_drawn) {
            const HostDrawParameters host_parameters{maxwell3d, std::span{replaced}.first(2)};
            DrawEach(parameters);
        }
    }

private:
    static constexpr uint32_t DrawIndexOffset = 0x648;

    /// Number of indices the draws can read from the start of the index buffer
    uint32_t IndexCount(const std::vector<uint32_t>& parameters, uint32_t indirect_words, std::size_t draw_count) {
        // The draws are parameters of the macro, when the guest wrote them they tell how far
        // the indices go, the size of the vertex buffers tells nothing about it
        static constexpr std::size_t FIRST_DRAW = 5;
        uint64_t exact{};
        bool is_complete{true};
        for (std::size_t draw = 0; draw < draw_count; ++draw) {
            const std::size_t base = FIRST_DRAW + draw * indirect_words;
            if (base + 2 >= parameters.size()) {
                is_complete = false;
                break;
            }
            exact = std::max(exact, uint64_t{parameters[base]} + parameters[base + 2]);
        }
        const uint64_t limit = maxwell3d.IndexBufferLayoutSize();
        const uint64_t clamped = std::min(exact, limit);
        if (is_complete && videoSettings.use_calculated_index_bounds && !maxwell3d.AnyParametersDirty()) {
            return static_cast<uint32_t>(clamped);
        }
        // The draws may have been written by the GPU, the parameters can't be trusted
        return static_cast<uint32_t>(std::max<uint64_t>(clamped, maxwell3d.EstimateIndexBufferSize()));
    }

    /// Draws with the arguments read on the CPU
    void DrawEach(const std::vector<uint32_t>& parameters) {
        maxwell3d.RefreshParameters();
        const uint32_t start_indirect = parameters[0];
        const uint32_t end_indirect = parameters[1];
        if (start_indirect >= end_indirect) {
            // Nothing to do.
            return;
        }
        const Topology topology = static_cast<Topology>(parameters[2]);
        const uint32_t padding = parameters[3];
        const std::size_t max_draws = parameters[4];

        const uint32_t indirect_words = 5 + padding;
        const std::size_t first_draw = start_indirect;
        const std::size_t effective_draws = end_indirect - start_indirect;
        const std::size_t last_draw = start_indirect + std::min(effective_draws, max_draws);

        const Maxwell3D::MacroRegisters& registers = maxwell3d.GetMacroRegisters();
        for (std::size_t index = first_draw; index < last_draw; index++) {
            const std::size_t base = index * indirect_words + 5;
            if (base + 4 >= parameters.size()) {
                LOG_ERROR(HW_GPU, "Indirect draw {} is past the {} macro parameters", index,
                          parameters.size());
                break;
            }
            const uint32_t draw_index = static_cast<uint32_t>(index);
            maxwell3d.BackConstBufferData(registers.const_buffer + DrawIndexOffset,
                                          {&draw_index, 1});
            maxwell3d.BackDraw(LowerIndexedDraw(topology, registers.index_buffer,
                                                parameters[base + 2], parameters[base],
                                                parameters[base + 3], parameters[base + 4],
                                                parameters[base + 1]));
        }
    }
};

class HLE_DrawIndirectByteCount final : public HLEMacroImpl {
public:
    explicit HLE_DrawIndirectByteCount(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 3;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.draw.begin = parameters[0];
        regs.draw_auto_stride = parameters[1];
        regs.draw_auto_byte_count = parameters[2];
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const bool force = maxwell3d.Rasterizer().HasDrawTransformFeedback();
        const Topology topology = static_cast<Topology>(parameters[0] & 0xFFFFU);
        if (force || (maxwell3d.AnyParametersDirty() && IsTopologySafe(topology))) {
            const IndirectArgs indirect{
                .is_byte_count = true,
                .is_indexed = false,
                .include_count = false,
                .count_start_address = 0,
                .indirect_start_address = maxwell3d.GetMacroAddress(2),
                .buffer_size = 4,
                .max_draw_counts = 1,
                .stride = parameters[1],
            };
            if (maxwell3d.BackDrawIndirect(LowerArrayDraw(topology, 0, 0, 0, 0), indirect)) {
                return;
            }
        }
        maxwell3d.RefreshParameters();
        const uint32_t stride = parameters[1];
        if (stride == 0) {
            return;
        }
        maxwell3d.BackDraw(LowerArrayDraw(static_cast<Topology>(parameters[0] & 0xFFFFU), 0,
                                          parameters[2] / stride, 0, 1));
    }
};

/// A macro that never needs the GPU thread: decode runs it, as register writes and commands
class HLEWriteMacro : public HLEMacroImpl {
public:
    using HLEMacroImpl::HLEMacroImpl;

    bool OnlyWrites() const override {
        return true;
    }

    void Execute(const std::vector<uint32_t>& parameters, uint32_t method) override = 0;
};

class HLE_MultiLayerClear final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 1;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        ASSERT(parameters.size() == 1);
        const Maxwell3D::Regs::ClearSurface clear_params{parameters[0]};
        ASSERT(clear_params.layer == 0);
        maxwell3d.FrontWriteRegister(MAXWELL3D_REG_INDEX(clear_surface), clear_params.raw);
        maxwell3d.draw_manager->Clear(maxwell3d.front_regs.rt[clear_params.RT].depth);
    }
};

class HLE_C713C83D8F63CCF3 final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 1;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const uint32_t address = maxwell3d.front_regs.shadow_scratch[24];
        const std::array<RegisterWrite, 4> writes{{
            {MAXWELL3D_REG_INDEX(const_buffer.size), 0x7000},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), (address >> 24) & 0xFF},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), address << 8},
            {MAXWELL3D_REG_INDEX(const_buffer.offset), (parameters[0] & 0x3FFFFFFF) << 2},
        }};
        WriteRegisters(writes);
    }
};

class HLE_D7333D26E0A93EDE final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 1;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const Maxwell3D::Regs& regs = maxwell3d.front_regs;
        const size_t index = parameters[0];
        const auto scratch = [&regs, index](size_t base) {
            return index < regs.shadow_scratch.size() - base ? regs.shadow_scratch[base + index] : 0;
        };
        const uint32_t address = scratch(42);
        const std::array<RegisterWrite, 3> writes{{
            {MAXWELL3D_REG_INDEX(const_buffer.size), scratch(47)},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), (address >> 24) & 0xFF},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), address << 8},
        }};
        WriteRegisters(writes);
    }
};

class HLE_BindShader final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 5;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const uint32_t index = parameters[0];
        const uint32_t bind_group = parameters[3] & 0x7F;
        ASSERT_OR_EXECUTE(index < NUM_PROGRAMS && bind_group < Maxwell3D::Regs::MaxShaderStage,
                          { return; });
        if (parameters[1] == maxwell3d.front_regs.shadow_scratch[28 + index]) {
            // Bound already: games call the macro for every draw
            return;
        }
        const uint32_t address = parameters[4];
        const std::array<RegisterWrite, 6> writes{{
            {static_cast<uint32_t>(MAXWELL3D_REG_INDEX(pipelines) +
                              offsetof(Maxwell3D::Regs::Pipeline, offset) / sizeof(uint32_t)) +
                 index * static_cast<uint32_t>(sizeof(Maxwell3D::Regs::Pipeline) / sizeof(uint32_t)),
             parameters[2]},
            {static_cast<uint32_t>(MAXWELL3D_REG_INDEX(shadow_scratch)) + 28 + index, parameters[1]},
            {static_cast<uint32_t>(MAXWELL3D_REG_INDEX(shadow_scratch)) + 34 + index, parameters[2]},
            {MAXWELL3D_REG_INDEX(const_buffer.size), 0x10000},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), (address >> 24) & 0xFF},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), address << 8},
        }};
        WriteRegisters(writes);
        maxwell3d.FrontCallMethod(
            static_cast<uint32_t>(MAXWELL3D_REG_INDEX(bind_groups[0].raw_config)) +
                bind_group * static_cast<uint32_t>(sizeof(Maxwell3D::Regs::BindGroup) / sizeof(uint32_t)),
            0x11);
    }

private:
    static constexpr uint32_t NUM_PROGRAMS = 6;
};

class HLE_SetRasterBoundingBox final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 1;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const Maxwell3D::Regs& regs = maxwell3d.front_regs;
        Maxwell3D::Regs::RasterBoundingBox bounding_box = regs.raster_bounding_box;
        bounding_box.raw = parameters[0] & 0xFFFFF00F;
        bounding_box.pad.Assign(regs.shadow_scratch[52] & regs.conservative_raster_enable);
        maxwell3d.FrontWriteRegister(MAXWELL3D_REG_INDEX(raster_bounding_box), bounding_box.raw);
    }
};

template <size_t base_size>
class HLE_ClearConstBuffer final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 3;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        static constexpr std::array<uint32_t, base_size> zeroes{};
        const std::array<RegisterWrite, 4> writes{{
            {MAXWELL3D_REG_INDEX(const_buffer.size), static_cast<uint32_t>(base_size)},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), parameters[0]},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), parameters[1]},
            {MAXWELL3D_REG_INDEX(const_buffer.offset), 0},
        }};
        WriteRegisters(writes);
        const size_t words = std::min<size_t>(size_t{parameters[2]} * 4, zeroes.size());
        maxwell3d.FrontConstBufferData({zeroes.data(), words});
    }
};

class HLE_ClearMemory final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 3;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.FrontInlineUpload(ParameterAddress(parameters), parameters[2], nullptr);
    }
};

class HLE_TransformFeedbackSetup final : public HLEWriteMacro {
public:
    using HLEWriteMacro::HLEWriteMacro;

    uint32_t ParameterCount() const override {
        return 2;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        using Buffer = Maxwell3D::Regs::TransformFeedback::Buffer;
        maxwell3d.FrontWriteRegister(MAXWELL3D_REG_INDEX(transform_feedback_enabled), 1);
        for (size_t i = 0; i < Maxwell3D::Regs::NumTransformFeedbackBuffers; ++i) {
            const size_t offset = i * sizeof(Buffer) + offsetof(Buffer, start_offset);
            maxwell3d.FrontWriteRegister(
                static_cast<uint32_t>(MAXWELL3D_REG_INDEX(transform_feedback) + offset / sizeof(uint32_t)), 0);
        }
        const uint32_t stride = maxwell3d.front_regs.transform_feedback.controls[0].stride;
        maxwell3d.FrontInlineUpload(ParameterAddress(parameters), sizeof(uint32_t), &stride);
    }
};

} // Anonymous namespace

HLEMacro::HLEMacro(Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {
    builders.emplace(0x0D61FC9FAAC9FCADULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_DrawArraysIndirect<false>>(maxwell3d__);
                         }));
    builders.emplace(0x8A4D173EB99A8603ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_DrawArraysIndirect<true>>(maxwell3d__);
                         }));
    builders.emplace(0x771BB18C62444DA0ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_DrawIndexedIndirect<false>>(maxwell3d__);
                         }));
    builders.emplace(0x0217920100488FF7ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_DrawIndexedIndirect<true>>(maxwell3d__);
                         }));
    builders.emplace(0x3F5E74B9C9A50164ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_MultiDrawIndexedIndirectCount>(
                                 maxwell3d__);
                         }));
    builders.emplace(0xEAD26C3E2109B06BULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_MultiLayerClear>(maxwell3d__);
                         }));
    builders.emplace(0xC713C83D8F63CCF3ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_C713C83D8F63CCF3>(maxwell3d__);
                         }));
    builders.emplace(0xD7333D26E0A93EDEULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_D7333D26E0A93EDE>(maxwell3d__);
                         }));
    builders.emplace(0xEB29B2A09AA06D38ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_BindShader>(maxwell3d__);
                         }));
    builders.emplace(0xDB1341DBEB4C8AF7ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_SetRasterBoundingBox>(maxwell3d__);
                         }));
    builders.emplace(0x6C97861D891EDf7EULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_ClearConstBuffer<0x5F00>>(maxwell3d__);
                         }));
    builders.emplace(0xD246FDDF3A6173D7ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_ClearConstBuffer<0x7000>>(maxwell3d__);
                         }));
    builders.emplace(0xEE4D0004BEC8ECF4ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_ClearMemory>(maxwell3d__);
                         }));
    builders.emplace(0xFC0CF27F5FFAA661ULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_TransformFeedbackSetup>(maxwell3d__);
                         }));
    builders.emplace(0xB5F74EDB717278ECULL,
                     std::function<std::unique_ptr<CachedMacro>(Maxwell3D&)>(
                         [](Maxwell3D& maxwell3d__) -> std::unique_ptr<CachedMacro> {
                             return std::make_unique<HLE_DrawIndirectByteCount>(maxwell3d__);
                         }));
}

HLEMacro::~HLEMacro() = default;

std::unique_ptr<CachedMacro> HLEMacro::GetHLEProgram(uint64_t hash) const {
    const std::unordered_map<uint64_t, std::function<std::unique_ptr<CachedMacro>(Engines::Maxwell3D&)>>::const_iterator it = builders.find(hash);
    if (it == builders.end()) {
        return nullptr;
    }
    return it->second(maxwell3d);
}

} // namespace Tegra
