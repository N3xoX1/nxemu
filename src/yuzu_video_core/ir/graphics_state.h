// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// All that the GPU thread knows about the draws of one channel, whatever frontend makes them.
//
// A frontend (Maxwell, Ampere, NVN) sends blocks and commands, and tells what it binds. The backend
// and the caches only see this class: they never see an engine or its registers. A frontend goes
// through these steps on the GPU thread:
//   Apply()                what a BlockSender (block_sender.h) wrote on the decode side
//   BindConstantBuffer()   and the other setters below, when they change
//   OnDraw()               then RasterizerInterface::Draw(), then OnDrawEnd()

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace VideoCommon::IR {

/// Called once per presented frame on the GPU thread: reports and clears the frame's stream
void OnFrame();

struct ConstantBuffer {
    GpuAddress address;
    std::uint32_t size;
    bool enabled;
};
using StageConstantBuffers = std::array<ConstantBuffer, MaxConstantBuffers>;

/// What the backend still has to set. It reads and clears this, a frontend only adds to it.
struct DirtyState {
    using Flags = std::bitset<std::numeric_limits<std::uint8_t>::max()>;

    Flags flags;
    bool pipeline_key_changed{true};
    /// What changed since the recipe recorder looked, among the groups in the pipeline key of any
    /// device. It clears them.
    GroupMask recipe_changes{~GroupMask{}};

    /// Nothing the backend set before is known to be right
    void SetAll() {
        flags.set();
        pipeline_key_changed = true;
        recipe_changes = ~GroupMask{};
    }
};

/// Constant buffer words that shaders take from the draw instead, for a frontend that replaces the
/// guest code that fills them. It holds at most a few entries and is set and cleared on every such
/// draw, so a hash map costs too much.
class DrawParameterTable {
public:
    using value_type = std::pair<std::uint64_t, DrawParameter>;

    static constexpr std::uint64_t Key(std::uint32_t bank, std::uint32_t offset) {
        return std::uint64_t{bank} << 32 | offset;
    }

    void emplace(std::uint64_t key, DrawParameter value);
    void clear() noexcept {
        count = 0;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return count;
    }
    [[nodiscard]] const value_type* begin() const noexcept {
        return entries.data();
    }
    [[nodiscard]] const value_type* end() const noexcept {
        return entries.data() + count;
    }
    [[nodiscard]] const value_type* find(std::uint64_t key) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (entries[i].first == key) {
                return &entries[i];
            }
        }
        return end();
    }

private:
    std::array<value_type, 8> entries{};
    std::size_t count = 0;
};

/// Verify mode: checks the state of a draw against what the frontend made it from
class StateChecker {
public:
    virtual ~StateChecker() = default;
    /// @param blocks  The current blocks
    /// @param changes What the backend was not told yet
    virtual void Check(const BlockTypes& blocks, const StateChanges& changes) = 0;
    /// The blocks are sent again from scratch
    virtual void Reset() = 0;
    /// Tells whose checker it is: an address that only its frontend gives
    [[nodiscard]] virtual const void* Frontend() const = 0;
};

/// Aligned: the decode thread writes next to it
class alignas(64) GraphicsState {
public:
    GraphicsState();
    ~GraphicsState();
    GraphicsState(const GraphicsState&) = delete;
    GraphicsState& operator=(const GraphicsState&) = delete;

    // Frontend

    /// Blocks written by a BlockSender. `words` starts after the header of the frontend.
    void Apply(const std::uint32_t* words, std::uint32_t count);

    /// Forgets the blocks, the frontend sends all of them again (e.g. capture restore)
    void Reset();

    /// A draw is about to run with the current blocks
    void OnDraw(const DrawArgs& args, std::span<const std::uint8_t> inline_indices = {});

    /// The same for a draw the GPU reads the arguments of from a buffer
    void OnIndirectDraw(const DrawArgs& args, const IndirectArgs& indirect);

    /// The draw returned: its inline indices go away
    void OnDrawEnd() {
        draw_blocks.command.inline_indices = {};
    }

    /// The backend is about to use the current state without a draw: verify mode checks it
    void Update();

    /// The rasterizer has to be told too, see RasterizerInterface::BindGraphicsUniformBuffer
    void BindConstantBuffer(std::size_t stage, std::uint32_t slot, const ConstantBuffer& buffer) {
        ConstantBuffer& bound = constant_buffers[stage][slot];
        const bool resized = bound.enabled != buffer.enabled || bound.size != buffer.size;
        // Some shaders depend on the sizes. When the pipeline stays the same, this is only one
        // more buffer to bind.
        dirty.pipeline_key_changed |= resized;
        if (resized || bound.address != buffer.address) {
            uniform_signals.Rebind(stage, slot, buffer.enabled);
        }
        bound = buffer;
    }

    /// After the state was replaced as a whole (a restored capture): nothing published before
    /// stays valid
    void InvalidateBindingSignals();

    void SetChecker(std::unique_ptr<StateChecker> checker_) {
        checker = std::move(checker_);
    }

    // Backend

    /// What changed since the last call, for the blocks and the index buffer
    StateChanges TakeChanges() {
        return std::exchange(changes, StateChanges{});
    }
    [[nodiscard]] bool HasChanges() const {
        return changes.groups != 0;
    }

    /// The current state, with the arguments of the last draw. It stays at the same place for the
    /// life of the channel.
    [[nodiscard]] const DrawBlocks& Blocks() const {
        return draw_blocks;
    }

    /// Programs of this channel, the decode side names them in the same table
    ProgramTable& Programs() {
        return program_table;
    }

    /// Null but in verify mode
    [[nodiscard]] const StateChecker* Checker() const {
        return checker.get();
    }

    DirtyState dirty;
    /// Do shaders read the draw parameters from the draw, with `draw_parameters` telling which
    DrawParameterSource parameter_source{DrawParameterSource::Guest};
    /// Raised by what changes memory or bindings in ways the frontend does not declare: published
    /// bindings are resolved again after it
    Bindings::LocalSignal undeclared_effects;
    /// Binding and content versions of the constant buffer slots of this channel
    Bindings::UniformSignals uniform_signals;
    /// Bound at the last draw, change them with BindConstantBuffer
    std::array<StageConstantBuffers, MaxShaderStages> constant_buffers{};
    DrawParameterTable draw_parameters;
    /// At the last draw, query or barrier
    FeedbackState feedback{};
    Predicate predicate{};

private:
    const std::uint32_t* ApplyKind(std::size_t kind, const std::uint32_t* next);

    StateChanges changes{};
    /// The index range in draw_blocks is the one the backend was told about last
    bool index_range_known = false;
    BlockIds id_source;
    DrawBlocks draw_blocks{};
    /// The blocks sent last, draw_blocks points to them
    BlockTypes blocks{};
    ProgramTable program_table;
    std::unique_ptr<StateChecker> checker;
};

} // namespace VideoCommon::IR
