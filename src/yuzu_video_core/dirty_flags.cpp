// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstddef>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/dirty_flags.h"

namespace VideoCommon::Dirty {

using Tegra::Engines::Maxwell3D;

void SetGroupFlags(GroupFlags& table, IR::StateGroup group, std::initializer_list<int> flags) {
    for (const int flag : flags) {
        table[static_cast<std::size_t>(group)][flag] = true;
    }
}

GroupFlags CommonGroupFlags() {
    GroupFlags table{};
    for (int i = 0; i < static_cast<int>(IR::TargetsBlock::MaxColors); ++i) {
        SetGroupFlags(table,
                      static_cast<IR::StateGroup>(static_cast<int>(IR::StateGroup::Color0) + i),
                      {RenderTargets, ColorBuffer0 + i});
    }
    SetGroupFlags(table, IR::StateGroup::Depth, {RenderTargets, ZetaBuffer});
    // A changed clip can select a different physical mip even with unchanged RT registers.
    SetGroupFlags(table, IR::StateGroup::RenderArea, {RenderTargets, RenderTargetControl});
    SetGroupFlags(table, IR::StateGroup::OutputSlots, {RenderTargets, RenderTargetControl});
    SetGroupFlags(table, IR::StateGroup::VertexBuffers, {VertexBuffers});
    SetGroupFlags(table, IR::StateGroup::Programs, {Shaders});
    SetGroupFlags(table, IR::StateGroup::IndexBuffer, {IndexBuffer});
    return table;
}

void TakeChangesFromBlocks(Maxwell3D::DirtyState& dirty) {
    dirty.UpdateRegisterEffects();
}

} // namespace VideoCommon::Dirty
