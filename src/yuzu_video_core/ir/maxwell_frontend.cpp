// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_frontend.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

#include "module_common/log.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/word_stream.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/ir_stats.h"
#include "yuzu_video_core/ir/maxwell_checks.h"

namespace VideoCommon::IR {
namespace {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

/// Makes the blocks a BlockSender asks for
struct RegisterLowering {
    const LoweringSource& source;

    template <typename Block>
    void Lower(Block& block) {
        IR::Lower(source, block);
    }
    template <typename Block>
    std::uint32_t LowerParts(std::uint32_t parts, Block& block, StateChanges& changes) {
        return IR::LowerParts(source, parts, block, changes);
    }
    template <typename Block>
    bool StaysOff(const Block& sent) const {
        if constexpr (std::is_same_v<Block, TransformFeedbackBlock>) {
            return source.regs.transform_feedback_enabled == 0 && sent.enable == 0;
        } else {
            return false;
        }
    }
};

constexpr char MAXWELL_FRONTEND{};

class RegisterChecker final : public StateChecker {
public:
    RegisterChecker(const MaxwellRegs& regs_, ProgramTable& program_table_)
        : regs{regs_}, program_table{program_table_} {}

    /// The blocks are the ones of the registers, and the changes tell everything that differs from
    /// the last checked ones
    void Check(const BlockTypes& blocks, const StateChanges& changes) override {
        const LoweringSource source{regs, program_table, program_names};
        const auto check = [&]<std::size_t Kind>() {
            using Block = std::tuple_element_t<Kind, BlockTypes>;
            const Block& block = std::get<Kind>(blocks);
            Block expected;
            std::memset(&expected, 0, sizeof(expected));
            Lower(source, expected);
            if (std::memcmp(&expected, &block, sizeof(Block)) != 0) {
                CountBlockMismatch(static_cast<BlockKind>(Kind));
            }
            // The backend took the changes at the last draw: these are the ones since then
            Block& last = std::get<Kind>(checked);
            if (!changes.Covers(ChangesBetween(last, block))) {
                CountMissedChanges(static_cast<BlockKind>(Kind));
            }
            std::memcpy(&last, &block, sizeof(Block));
        };
        [&]<std::size_t... Kinds>(std::index_sequence<Kinds...>) {
            (check.template operator()<Kinds>(), ...);
        }(std::make_index_sequence<NumBlockKinds>{});
        const KindMask different = CompareWithRegisters(regs, blocks, program_table);
        for (unsigned kinds = different; kinds != 0; kinds &= kinds - 1) {
            ReportBackendMismatch(static_cast<BlockKind>(std::countr_zero(kinds)));
        }
    }

    void Reset() override {
        // The first blocks have all their groups in the changes
        checked = {};
        program_names = {};
    }

    const void* Frontend() const override {
        return &MAXWELL_FRONTEND;
    }

    const MaxwellRegs& regs;

private:
    ProgramTable& program_table;
    BlockTypes checked{};
    ProgramNames program_names;
};

} // namespace

RegisterUseTable DecodeRegisterUses() {
    struct Storage {
        std::array<std::uint8_t, Maxwell::NUM_REGS> indices;
        std::array<RegisterUse, 256> uses; ///< the first one is 0
    };
    static const Storage storage = [] {
        Storage table{};
        const std::array<RegisterUse, Maxwell::NUM_REGS> uses = LoweredRegisterUses();
        std::size_t count = 1;
        for (std::size_t method = 0; method < Maxwell::NUM_REGS; ++method) {
            std::size_t index = 0;
            while (index < count && table.uses[index] != uses[method]) {
                ++index;
            }
            ASSERT(index < table.uses.size());
            table.uses[index] = uses[method];
            table.indices[method] = static_cast<std::uint8_t>(index);
            count = std::max(count, index + 1);
        }
        return table;
    }();
    return {storage.indices.data(), storage.uses.data()};
}

bool DecodeFrontend::Emit(const MaxwellRegs& regs, KindMask build, RegisterUse written,
                          Tegra::Engines::WordStream& stream) {
    DecodeStats& d = DECODE_STATS;
    const ScopedTimer timer{d.emit_time, COLLECT_STATS ? d.emits.Get() : 1ULL};
    const LoweringSource source{regs, program_table, program_names};
    // A header, then the words of the sender
    std::uint32_t* const entry = stream.Reserve(1 + BlockSender::MaxWords(build));
    std::uint32_t* const end = sender.Send(RegisterLowering{source}, build, written, entry + 1);
    if (end == entry + 1) {
        return false;
    }
    entry[0] = StreamKindBlocks | static_cast<std::uint32_t>(end - entry - 1) << 8;
    stream.Commit(end);
    if (COLLECT_STATS) [[unlikely]] {
        d.emits.Add();
    }
    return true;
}

void CheckAgainstRegisters(GraphicsState& state, const MaxwellRegs& regs) {
    state.SetChecker(std::make_unique<RegisterChecker>(regs, state.Programs()));
}

const MaxwellRegs* RegistersOf(const GraphicsState& state) {
    const StateChecker* const checker = state.Checker();
    // The emulator has no RTTI
    if (checker == nullptr || checker->Frontend() != &MAXWELL_FRONTEND) {
        return nullptr;
    }
    return &static_cast<const RegisterChecker*>(checker)->regs;
}

} // namespace VideoCommon::IR
