// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <span>
#include <vector>
#include "nxemu-video/video_settings.h"
#include "common/asserts.h"
#include "common/scope_exit.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/macro/macro_hle.h"
#include "yuzu_video_core/macro/indirect_draw_count.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace Tegra {

using Maxwell3D = Engines::Maxwell3D;

namespace {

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

    static void SetRegisters(Maxwell3D::Regs& regs, std::span<const RegisterWrite> writes) {
        for (const RegisterWrite& write : writes) {
            regs.reg_array[write.method] = write.value;
        }
    }

    void FrontWriteRegisters(std::span<const RegisterWrite> writes) {
        for (const RegisterWrite& write : writes) {
            maxwell3d.FrontWriteRegister(write.method, write.value);
        }
    }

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

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool ChangesDrawState() const override {
        return false;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool params_dirty) override {
        // Only the fallback leaves a register changed
        const Maxwell3D::Regs::PrimitiveTopology topology =
            static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[0]);
        if (extended && (!params_dirty || !IsTopologySafe(topology))) {
            maxwell3d.front_regs.global_base_instance_index = 0;
        }
    }

    std::span<const uint32_t> FrontEffectRegisters() const override {
        // The execute side checks the parameters again, and the indirect draw can fall back
        static constexpr std::array<uint32_t, 1> registers{
            MAXWELL3D_REG_INDEX(global_base_instance_index)};
        if constexpr (extended) {
            return registers;
        }
        return {};
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[0]);
        // The GPU reads the arguments as one range: arguments split over separate memory are
        // taken as the macro received them
        if (!maxwell3d.AnyParametersDirty() || !maxwell3d.IsMacroRangeContiguous(1, 4) ||
            !IsTopologySafe(topology)) {
            Fallback(parameters);
            return;
        }

        Engines::DrawManager::IndirectParams& params = maxwell3d.draw_manager->GetIndirectParams();
        params.is_byte_count = false;
        params.is_indexed = false;
        params.include_count = false;
        params.count_start_address = 0;
        params.indirect_start_address = maxwell3d.GetMacroAddress(1);
        params.buffer_size = 4 * sizeof(uint32_t);
        params.max_draw_counts = 1;
        params.stride = 0;

        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
        }

        params.instance_mask = maxwell3d.GetRegisterValue(0xD1B);
        const bool is_drawn = maxwell3d.draw_manager->DrawArrayIndirect(topology);
        params.instance_mask = 0xFFFFFFFF;

        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::None;
            maxwell3d.replace_table.clear();
        }
        if (!is_drawn) {
            Fallback(parameters);
        }
    }

private:
    void Fallback(const std::vector<uint32_t>& parameters) {
        SCOPE_EXIT {
            if (extended) {
                maxwell3d.engine_state = Maxwell3D::EngineHint::None;
                maxwell3d.replace_table.clear();
            }
        };
        maxwell3d.RefreshParameters();
        const uint32_t instance_count = (maxwell3d.GetRegisterValue(0xD1B) & parameters[2]);

        Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[0]);
        const uint32_t vertex_first = parameters[3];
        const uint32_t vertex_count = parameters[1];

        if (!IsTopologySafe(topology) &&
            static_cast<size_t>(maxwell3d.GetMaxCurrentVertices()) <
                static_cast<size_t>(vertex_first) + static_cast<size_t>(vertex_count)) {
            ASSERT_MSG(false, "Faulty draw!");
            return;
        }

        const uint32_t base_instance = parameters[4];
        if constexpr (extended) {
            maxwell3d.regs.global_base_instance_index = base_instance;
            maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
        }

        maxwell3d.draw_manager->DrawArray(topology, vertex_first, vertex_count, base_instance,
                                          instance_count);

        if constexpr (extended) {
            maxwell3d.regs.global_base_instance_index = 0;
            maxwell3d.engine_state = Maxwell3D::EngineHint::None;
            maxwell3d.replace_table.clear();
        }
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

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool ChangesDrawState() const override {
        return false;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    void FrontEffects(const std::vector<uint32_t>&, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.vertex_id_base = 0x0;
        regs.global_base_vertex_index = 0x0;
        regs.global_base_instance_index = 0x0;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[0]);
        // The GPU reads the arguments as one range: arguments split over separate memory are
        // taken as the macro received them
        if (!maxwell3d.AnyParametersDirty() || !maxwell3d.IsMacroRangeContiguous(1, 5) ||
            !IsTopologySafe(topology)) {
            Fallback(parameters);
            return;
        }

        const uint32_t estimate = static_cast<uint32_t>(maxwell3d.EstimateIndexBufferSize());
        const uint32_t element_base = parameters[4];
        const uint32_t base_instance = parameters[5];
        maxwell3d.regs.vertex_id_base = element_base;
        maxwell3d.regs.global_base_vertex_index = element_base;
        maxwell3d.regs.global_base_instance_index = base_instance;
        maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseVertex);
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x644, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
        }
        Engines::DrawManager::IndirectParams& params = maxwell3d.draw_manager->GetIndirectParams();
        params.is_byte_count = false;
        params.is_indexed = true;
        params.include_count = false;
        params.count_start_address = 0;
        params.indirect_start_address = maxwell3d.GetMacroAddress(1);
        params.buffer_size = 5 * sizeof(uint32_t);
        params.max_draw_counts = 1;
        params.stride = 0;
        maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        params.instance_mask = maxwell3d.GetRegisterValue(0xD1B);
        const bool is_drawn = maxwell3d.draw_manager->DrawIndexedIndirect(topology, 0, estimate);
        params.instance_mask = 0xFFFFFFFF;
        maxwell3d.regs.vertex_id_base = 0x0;
        maxwell3d.regs.global_base_vertex_index = 0x0;
        maxwell3d.regs.global_base_instance_index = 0x0;
        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::None;
            maxwell3d.replace_table.clear();
        }
        if (!is_drawn) {
            Fallback(parameters);
        }
    }

private:
    void Fallback(const std::vector<uint32_t>& parameters) {
        maxwell3d.RefreshParameters();
        const uint32_t instance_count = (maxwell3d.GetRegisterValue(0xD1B) & parameters[2]);
        const uint32_t element_base = parameters[4];
        const uint32_t base_instance = parameters[5];
        maxwell3d.regs.vertex_id_base = element_base;
        maxwell3d.regs.global_base_vertex_index = element_base;
        maxwell3d.regs.global_base_instance_index = base_instance;
        maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseVertex);
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x644, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
        }

        maxwell3d.draw_manager->DrawIndex(
            static_cast<Tegra::Maxwell3D::Regs::PrimitiveTopology>(parameters[0]), parameters[3],
            parameters[1], element_base, base_instance, instance_count);

        maxwell3d.regs.vertex_id_base = 0x0;
        maxwell3d.regs.global_base_vertex_index = 0x0;
        maxwell3d.regs.global_base_instance_index = 0x0;
        if constexpr (extended) {
            maxwell3d.engine_state = Maxwell3D::EngineHint::None;
            maxwell3d.replace_table.clear();
        }
    }
};

class HLE_MultiLayerClear final : public HLEMacroImpl {
public:
    explicit HLE_MultiLayerClear(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 1;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool ChangesDrawState() const override {
        // It writes clear_surface and clears, like the clear_surface method: both are declared
        return false;
    }

    bool ReleasesDrawLocks() const override {
        return true;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        maxwell3d.front_regs.clear_surface.raw = parameters[0];
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        ASSERT(parameters.size() == 1);

        const Maxwell3D::Regs::ClearSurface clear_params{parameters[0]};
        const uint32_t rt_index = clear_params.RT;
        const uint32_t num_layers = maxwell3d.regs.rt[rt_index].depth;
        ASSERT(clear_params.layer == 0);

        maxwell3d.regs.clear_surface.raw = clear_params.raw;
        maxwell3d.draw_manager->Clear(num_layers);
    }
};

class HLE_MultiDrawIndexedIndirectCount final : public HLEMacroImpl {
public:
    explicit HLE_MultiDrawIndexedIndirectCount(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 5;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        constexpr uint32_t FallbackDrawIndexOffset = 0x648;
        maxwell3d.FrontMemoryWrite(
            maxwell3d.front_regs.const_buffer.Address() + FallbackDrawIndexOffset, sizeof(uint32_t));
        return true;
    }

    bool FrontEffectsUseParameters() const override {
        return false;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        // Only the fallback leaves registers changed. A safe topology can still fall back when
        // the indirect draw fails, see FrontEffectRegisters.
        const Maxwell3D::Regs::PrimitiveTopology topology =
            static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[2]);
        if (IsTopologySafe(topology)) {
            return;
        }
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.vertex_id_base = 0x0;
        const uint32_t start_indirect = parameters[0];
        const uint32_t end_indirect = parameters[1];
        if (start_indirect >= end_indirect) {
            return;
        }
        const std::size_t last_draw =
            start_indirect + std::min<std::size_t>(end_indirect - start_indirect, parameters[4]);
        if (last_draw <= start_indirect) {
            return;
        }
        // CallMethod(0x8e3, 0x648) then CallMethod(0x8e4, index) for each draw
        regs.reg_array[0x8e3] = 0x648 + 4;
        regs.reg_array[0x8e4] = static_cast<uint32_t>(last_draw - 1);
    }

    std::span<const uint32_t> FrontEffectRegisters() const override {
        static constexpr std::array<uint32_t, 3> registers{MAXWELL3D_REG_INDEX(vertex_id_base), 0x8e3,
                                                      0x8e4};
        return registers;
    }

    bool FrontKeepsEffectRegisters(const std::vector<uint32_t>& parameters) const override {
        // The indirect draw of a safe topology leaves them, only the fallback changes them. A
        // backend that can reject the draw falls back even for a safe topology.
        return parameters.size() > 2 &&
               IsTopologySafe(static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[2])) &&
               maxwell3d.Rasterizer().SupportsNativeIndexedIndirect();
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[2]);
        if (!IsTopologySafe(topology)) {
            Fallback(parameters);
            return;
        }

        const uint32_t start_indirect = parameters[0];
        const uint32_t end_indirect = parameters[1];
        if (start_indirect >= end_indirect) {
            // Nothing to do.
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
        maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        Engines::DrawManager::IndirectParams& params = maxwell3d.draw_manager->GetIndirectParams();
        params.is_byte_count = false;
        params.is_indexed = true;
        // MoltenVK implements an indirect count by interrupting the render pass
        // for a compute conversion. A CPU-known count can use ordinary indirect
        // draws without a readback or that conversion. GPU-written arguments
        // retain the original indirect-count path.
        params.include_count = !known_count.has_value();
        params.count_start_address = maxwell3d.GetMacroAddress(4);
        params.indirect_start_address = maxwell3d.GetMacroAddress(5);
        params.buffer_size = stride * draw_count;
        params.max_draw_counts = known_count ? *known_count : draw_count;
        params.stride = stride;
        maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
        maxwell3d.SetHLEReplacementAttributeType(
            0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseVertex);
        maxwell3d.SetHLEReplacementAttributeType(
            0, 0x644, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
        maxwell3d.SetHLEReplacementAttributeType(0, 0x648,
                                                 Maxwell3D::HLEReplacementAttributeType::DrawID);
        const bool is_drawn = maxwell3d.draw_manager->DrawIndexedIndirect(topology, 0, estimate);
        maxwell3d.engine_state = Maxwell3D::EngineHint::None;
        maxwell3d.replace_table.clear();
        if (!is_drawn) {
            Fallback(parameters);
        }
    }

private:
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

    void Fallback(const std::vector<uint32_t>& parameters) {
        SCOPE_EXIT {
            // Clean everything.
            maxwell3d.regs.vertex_id_base = 0x0;
            maxwell3d.engine_state = Maxwell3D::EngineHint::None;
            maxwell3d.replace_table.clear();
        };
        maxwell3d.RefreshParameters();
        const uint32_t start_indirect = parameters[0];
        const uint32_t end_indirect = parameters[1];
        if (start_indirect >= end_indirect) {
            // Nothing to do.
            return;
        }
        const Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[2]);
        const uint32_t padding = parameters[3];
        const std::size_t max_draws = parameters[4];

        const uint32_t indirect_words = 5 + padding;
        const std::size_t first_draw = start_indirect;
        const std::size_t effective_draws = end_indirect - start_indirect;
        const std::size_t last_draw = start_indirect + std::min(effective_draws, max_draws);

        for (std::size_t index = first_draw; index < last_draw; index++) {
            const std::size_t base = index * indirect_words + 5;
            if (base + 4 >= parameters.size()) {
                LOG_ERROR(HW_GPU, "Indirect draw {} is past the {} macro parameters", index,
                          parameters.size());
                break;
            }
            const uint32_t base_vertex = parameters[base + 3];
            const uint32_t base_instance = parameters[base + 4];
            maxwell3d.regs.vertex_id_base = base_vertex;
            maxwell3d.engine_state = Maxwell3D::EngineHint::OnHLEMacro;
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x640, Maxwell3D::HLEReplacementAttributeType::BaseVertex);
            maxwell3d.SetHLEReplacementAttributeType(
                0, 0x644, Maxwell3D::HLEReplacementAttributeType::BaseInstance);
            maxwell3d.BackCallMethod(0x8e3, 0x648, true);
            maxwell3d.BackCallMethod(0x8e4, static_cast<uint32_t>(index), true);
            maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
            maxwell3d.draw_manager->DrawIndex(topology, parameters[base + 2], parameters[base],
                                              base_vertex, base_instance, parameters[base + 1]);
        }
    }
};

class HLE_DrawIndirectByteCount final : public HLEMacroImpl {
public:
    explicit HLE_DrawIndirectByteCount(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 3;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.draw.begin = parameters[0];
        regs.draw_auto_stride = parameters[1];
        regs.draw_auto_byte_count = parameters[2];
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        const bool force = maxwell3d.Rasterizer().HasDrawTransformFeedback();

        Maxwell3D::Regs::PrimitiveTopology topology = static_cast<Maxwell3D::Regs::PrimitiveTopology>(parameters[0] & 0xFFFFU);
        if (!force && (!maxwell3d.AnyParametersDirty() || !IsTopologySafe(topology))) {
            Fallback(parameters);
            return;
        }
        Engines::DrawManager::IndirectParams& params = maxwell3d.draw_manager->GetIndirectParams();
        params.is_byte_count = true;
        params.is_indexed = false;
        params.include_count = false;
        params.count_start_address = 0;
        params.indirect_start_address = maxwell3d.GetMacroAddress(2);
        params.buffer_size = 4;
        params.max_draw_counts = 1;
        params.stride = parameters[1];
        maxwell3d.regs.draw.begin = parameters[0];
        maxwell3d.regs.draw_auto_stride = parameters[1];
        maxwell3d.regs.draw_auto_byte_count = parameters[2];

        if (!maxwell3d.draw_manager->DrawArrayIndirect(topology)) {
            Fallback(parameters);
        }
    }

private:
    void Fallback(const std::vector<uint32_t>& parameters) {
        maxwell3d.RefreshParameters();

        maxwell3d.regs.draw.begin = parameters[0];
        maxwell3d.regs.draw_auto_stride = parameters[1];
        maxwell3d.regs.draw_auto_byte_count = parameters[2];
        if (maxwell3d.regs.draw_auto_stride == 0) {
            return;
        }

        maxwell3d.draw_manager->DrawArray(
            maxwell3d.regs.draw.topology, 0,
            maxwell3d.regs.draw_auto_byte_count / maxwell3d.regs.draw_auto_stride, 0, 1);
    }
};

class HLE_C713C83D8F63CCF3 final : public HLEMacroImpl {
public:
    explicit HLE_C713C83D8F63CCF3(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 1;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool ChangesDrawState() const override {
        return false;
    }

    bool LowerToWrites(const std::vector<uint32_t>& parameters) override {
        FrontWriteRegisters(Writes(maxwell3d.front_regs, parameters));
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        SetRegisters(maxwell3d.front_regs, Writes(maxwell3d.front_regs, parameters));
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        SetRegisters(maxwell3d.regs, Writes(maxwell3d.regs, parameters));
    }

private:
    static std::array<RegisterWrite, 4> Writes(const Maxwell3D::Regs& regs,
                                               const std::vector<uint32_t>& parameters) {
        const uint32_t address = regs.shadow_scratch[24];
        return {{
            {MAXWELL3D_REG_INDEX(const_buffer.size), 0x7000},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), (address >> 24) & 0xFF},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), address << 8},
            {MAXWELL3D_REG_INDEX(const_buffer.offset), (parameters[0] & 0x3FFFFFFF) << 2},
        }};
    }
};

class HLE_D7333D26E0A93EDE final : public HLEMacroImpl {
public:
    explicit HLE_D7333D26E0A93EDE(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 1;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool ChangesDrawState() const override {
        return false;
    }

    bool LowerToWrites(const std::vector<uint32_t>& parameters) override {
        FrontWriteRegisters(Writes(maxwell3d.front_regs, parameters));
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        SetRegisters(maxwell3d.front_regs, Writes(maxwell3d.front_regs, parameters));
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        SetRegisters(maxwell3d.regs, Writes(maxwell3d.regs, parameters));
    }

private:
    static std::array<RegisterWrite, 3> Writes(const Maxwell3D::Regs& regs,
                                               const std::vector<uint32_t>& parameters) {
        const size_t index = parameters[0];
        const auto scratch = [&regs, index](size_t base) {
            return index < regs.shadow_scratch.size() - base ? regs.shadow_scratch[base + index] : 0;
        };
        const uint32_t address = scratch(42);
        return {{
            {MAXWELL3D_REG_INDEX(const_buffer.size), scratch(47)},
            {MAXWELL3D_REG_INDEX(const_buffer.address_high), (address >> 24) & 0xFF},
            {MAXWELL3D_REG_INDEX(const_buffer.address_low), address << 8},
        }};
    }
};

class HLE_BindShader final : public HLEMacroImpl {
public:
    explicit HLE_BindShader(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 5;
    }

    bool ChangesDrawState() const override {
        // Games call it for every draw, most of the time with the program that is bound already.
        // Execute tells the changes.
        return false;
    }

    uint32_t WrittenIrKinds() const override {
        return VideoCommon::IR::KindBit(VideoCommon::IR::BlockKind::Programs);
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    bool LowerToWrites(const std::vector<uint32_t>& parameters) override {
        if (parameters.size() < 5) {
            return false;
        }
        const uint32_t index = parameters[0];
        const uint32_t bind_group = parameters[3] & 0x7F;
        if (index >= NUM_PROGRAMS || bind_group >= Maxwell3D::Regs::MaxShaderStage) {
            return false;
        }
        if (parameters[1] == maxwell3d.front_regs.shadow_scratch[28 + index]) {
            // Bound already: games call the macro for every draw
            return true;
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
        FrontWriteRegisters(writes);
        maxwell3d.FrontCallMethod(
            static_cast<uint32_t>(MAXWELL3D_REG_INDEX(bind_groups[0].raw_config)) +
                bind_group * static_cast<uint32_t>(sizeof(Maxwell3D::Regs::BindGroup) / sizeof(uint32_t)),
            0x11);
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        const uint32_t index = parameters[0];
        if (!IsInBounds(regs, parameters)) {
            return;
        }
        if ((parameters[1] - regs.shadow_scratch[28 + index]) == 0) {
            return;
        }
        regs.pipelines[index & 0xF].offset = parameters[2];
        regs.shadow_scratch[28 + index] = parameters[1];
        regs.shadow_scratch[34 + index] = parameters[2];
        const uint32_t address = parameters[4];
        regs.const_buffer.size = 0x10000;
        regs.const_buffer.address_high = (address >> 24) & 0xFF;
        regs.const_buffer.address_low = address << 8;
        regs.bind_groups[parameters[3] & 0x7F].raw_config = 0x11;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        Maxwell3D::Regs& regs = maxwell3d.regs;
        const uint32_t index = parameters[0];
        if (!IsInBounds(regs, parameters)) {
            return;
        }
        if ((parameters[1] - regs.shadow_scratch[28 + index]) == 0) {
            return;
        }

        regs.pipelines[index & 0xF].offset = parameters[2];
        regs.shadow_scratch[28 + index] = parameters[1];
        regs.shadow_scratch[34 + index] = parameters[2];

        const uint32_t address = parameters[4];
        Maxwell3D::Regs::ConstantBuffer& const_buffer = regs.const_buffer;
        const_buffer.size = 0x10000;
        const_buffer.address_high = (address >> 24) & 0xFF;
        const_buffer.address_low = address << 8;

        const size_t bind_group_id = parameters[3] & 0x7F;
        Maxwell3D::Regs::BindGroup& bind_group = regs.bind_groups[bind_group_id];
        bind_group.raw_config = 0x11;
        maxwell3d.ProcessCBBind(bind_group_id);
    }

private:
    static bool IsInBounds(const Maxwell3D::Regs& regs, const std::vector<uint32_t>& parameters) {
        return parameters[0] < regs.shadow_scratch.size() - 34 &&
               (parameters[3] & 0x7F) < Maxwell3D::Regs::MaxShaderStage;
    }

    static constexpr uint32_t NUM_PROGRAMS = 6;
};

class HLE_SetRasterBoundingBox final : public HLEMacroImpl {
public:
    explicit HLE_SetRasterBoundingBox(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 1;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>&, bool) override {
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        const uint32_t raster_enabled = regs.conservative_raster_enable;
        const uint32_t scratch_data = regs.shadow_scratch[52];
        regs.raster_bounding_box.raw = parameters[0] & 0xFFFFF00F;
        regs.raster_bounding_box.pad.Assign(scratch_data & raster_enabled);
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        const uint32_t raster_mode = parameters[0];
        Maxwell3D::Regs& regs = maxwell3d.regs;
        const uint32_t raster_enabled = maxwell3d.regs.conservative_raster_enable;
        const uint32_t scratch_data = maxwell3d.regs.shadow_scratch[52];
        regs.raster_bounding_box.raw = raster_mode & 0xFFFFF00F;
        regs.raster_bounding_box.pad.Assign(scratch_data & raster_enabled);
    }
};

template <size_t base_size>
class HLE_ClearConstBuffer final : public HLEMacroImpl {
public:
    explicit HLE_ClearConstBuffer(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 3;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>& parameters, bool params_final) override {
        if (!params_final) {
            return false;
        }
        maxwell3d.FrontMemoryWrite(ParameterAddress(parameters), uint64_t{parameters[2]} * 4 * sizeof(uint32_t));
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.const_buffer.size = static_cast<uint32_t>(base_size);
        regs.const_buffer.address_high = parameters[0];
        regs.const_buffer.address_low = parameters[1];
        regs.const_buffer.offset = NumWords(parameters) * static_cast<uint32_t>(sizeof(uint32_t));
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();
        static constexpr std::array<uint32_t, base_size> zeroes{};
        Maxwell3D::Regs& regs = maxwell3d.regs;
        regs.const_buffer.size = static_cast<uint32_t>(base_size);
        regs.const_buffer.address_high = parameters[0];
        regs.const_buffer.address_low = parameters[1];
        regs.const_buffer.offset = 0;
        maxwell3d.ProcessCBMultiData(zeroes.data(), NumWords(parameters));
    }

private:
    /// The buffer is cleared by groups of 4 words, and has base_size of them at most
    static uint32_t NumWords(const std::vector<uint32_t>& parameters) {
        return static_cast<uint32_t>(std::min<uint64_t>(uint64_t{parameters[2]} * 4, base_size));
    }
};

class HLE_ClearMemory final : public HLEMacroImpl {
public:
    explicit HLE_ClearMemory(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 3;
    }

    uint32_t WrittenIrKinds() const override {
        return 0;
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>& parameters, bool params_final) override {
        if (!params_final) {
            return false;
        }
        maxwell3d.FrontMemoryWrite(ParameterAddress(parameters), parameters[2]);
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.upload.line_length_in = parameters[2];
        regs.upload.line_count = 1;
        regs.upload.dest.address_high = parameters[0];
        regs.upload.dest.address_low = parameters[1];
        regs.reg_array[MAXWELL3D_REG_INDEX(launch_dma)] = 0x1011;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();

        const uint32_t needed_memory = parameters[2] / sizeof(uint32_t);
        if (needed_memory > zero_memory.size()) {
            zero_memory.resize(needed_memory, 0);
        }
        Maxwell3D::Regs& regs = maxwell3d.regs;
        regs.upload.line_length_in = parameters[2];
        regs.upload.line_count = 1;
        regs.upload.dest.address_high = parameters[0];
        regs.upload.dest.address_low = parameters[1];
        maxwell3d.BackCallMethod(static_cast<size_t>(MAXWELL3D_REG_INDEX(launch_dma)), 0x1011, true);
        maxwell3d.BackCallMultiMethod(static_cast<uint32_t>(MAXWELL3D_REG_INDEX(inline_data)),
                                      zero_memory.data(), needed_memory);
    }

private:
    std::vector<uint32_t> zero_memory;
};

class HLE_TransformFeedbackSetup final : public HLEMacroImpl {
public:
    explicit HLE_TransformFeedbackSetup(Maxwell3D& maxwell3d_) : HLEMacroImpl(maxwell3d_) {}

    uint32_t ParameterCount() const override {
        return 2;
    }

    uint32_t WrittenIrKinds() const override {
        return VideoCommon::IR::KindBit(VideoCommon::IR::BlockKind::TransformFeedback);
    }

    bool Draws() const override {
        return false;
    }

    bool FrontMemoryWrites(const std::vector<uint32_t>& parameters, bool params_final) override {
        if (!params_final) {
            return false;
        }
        maxwell3d.FrontMemoryWrite(ParameterAddress(parameters), sizeof(uint32_t));
        return true;
    }

    void FrontEffects(const std::vector<uint32_t>& parameters, bool) override {
        Maxwell3D::Regs& regs = maxwell3d.front_regs;
        regs.transform_feedback_enabled = 1;
        for (Maxwell3D::Regs::TransformFeedback::Buffer& buffer : regs.transform_feedback.buffers) {
            buffer.start_offset = 0;
        }
        regs.upload.line_length_in = 4;
        regs.upload.line_count = 1;
        regs.upload.dest.address_high = parameters[0];
        regs.upload.dest.address_low = parameters[1];
        regs.reg_array[MAXWELL3D_REG_INDEX(launch_dma)] = 0x1011;
        regs.reg_array[MAXWELL3D_REG_INDEX(inline_data)] =
            regs.transform_feedback.controls[0].stride;
    }

    void Execute(const std::vector<uint32_t>& parameters, [[maybe_unused]] uint32_t method) override {
        maxwell3d.RefreshParameters();

        Maxwell3D::Regs& regs = maxwell3d.regs;
        regs.transform_feedback_enabled = 1;
        // This HLE write bypasses ProcessDirtyRegisters.
        maxwell3d.dirty.InvalidateShaderProfile();
        maxwell3d.dirty.pipeline_key_changed = true;
        regs.transform_feedback.buffers[0].start_offset = 0;
        regs.transform_feedback.buffers[1].start_offset = 0;
        regs.transform_feedback.buffers[2].start_offset = 0;
        regs.transform_feedback.buffers[3].start_offset = 0;

        regs.upload.line_length_in = 4;
        regs.upload.line_count = 1;
        regs.upload.dest.address_high = parameters[0];
        regs.upload.dest.address_low = parameters[1];
        maxwell3d.BackCallMethod(static_cast<size_t>(MAXWELL3D_REG_INDEX(launch_dma)), 0x1011, true);
        maxwell3d.BackCallMethod(static_cast<size_t>(MAXWELL3D_REG_INDEX(inline_data)),
                             regs.transform_feedback.controls[0].stride, true);

        maxwell3d.Rasterizer().RegisterTransformFeedback(regs.upload.dest.Address());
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
