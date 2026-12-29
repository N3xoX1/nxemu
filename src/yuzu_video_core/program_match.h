// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <exception>
#include <span>
#include <vector>

#include <cstdint>
#include "yuzu_video_core/shader_environment.h"

namespace VideoCommon {

/// True when a pipeline translated before from source is also right for the live program: the same
/// code, and the same answers to all that its translation asked.
[[nodiscard]] inline bool MatchesLiveProgram(ShaderProfile::ProgramEquivalence& programs,
                                             const FileEnvironment& source,
                                             GenericEnvironment& live) {
    live.SetQueryRecording(false);
    try {
        return source.HasReusableProgramLayout() &&
               programs.MatchDigest(source.ProgramDigest(), source.ProgramBytes(),
                                    live.CachedProgram()) &&
               source.ReuseProof().Matches(live, source.StartAddress() != live.StartAddress() &&
                                                     source.ReusableAt(live.StartAddress()));
    } catch (const std::exception&) {
        return false;
    }
}

/// The same for the programs of a draw. sources holds only the stages with a hash.
template <size_t NumPrograms>
[[nodiscard]] bool MatchesLivePrograms(ShaderProfile::ProgramEquivalence& programs,
                                       std::span<const FileEnvironment> sources,
                                       const std::array<uint64_t, NumPrograms>& hashes,
                                       std::array<GraphicsEnvironment, NumPrograms>& live) {
    size_t index{};
    for (size_t slot = 0; slot < NumPrograms; ++slot) {
        if (hashes[slot] != 0 && (index == sources.size() ||
                                  !MatchesLiveProgram(programs, sources[index++], live[slot]))) {
            return false;
        }
    }
    return index == sources.size();
}

/// The stages of the programs of a draw as a mask. The first two programs are both vertex.
template <size_t NumPrograms>
[[nodiscard]] constexpr uint32_t GraphicsStageMask(const std::array<uint64_t, NumPrograms>& hashes) noexcept {
    uint32_t mask{};
    for (size_t index = 0; index < NumPrograms; ++index) {
        if (hashes[index] != 0) {
            mask |= 1U << (index == 0 ? 0 : index - 1);
        }
    }
    return mask;
}

} // namespace VideoCommon
