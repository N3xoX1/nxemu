// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/maxwell_3d.h"

#include <vector>

namespace Tegra::Engines {

/// Decode side: turns the methods that draw and clear into complete commands
class DrawManager {
public:
    explicit DrawManager(Maxwell3D& maxwell3d);

    void ProcessMethodCall(uint32_t method, uint32_t argument);

    void Clear(uint32_t layer_count);

    /// Draws the instances counted since the first one. Call it before something they must not
    /// see, and at the end of a macro.
    void DrawDeferred();

private:
    using PrimitiveTopology = Maxwell3D::Regs::PrimitiveTopology;
    enum class DrawMode : uint32_t { General = 0, Instance, InlineIndex };

    void DrawBegin();
    void DrawEnd(uint32_t instance_count = 1, bool force_draw = false);
    void DrawIndexSmall(uint32_t argument);
    void DrawArrayInstanced(PrimitiveTopology topology, uint32_t first, uint32_t count, bool subsequent);
    void DrawIndexed(PrimitiveTopology draw_topology, uint32_t first, uint32_t count, uint32_t instance_count);

    /// The topology of a draw, which a register can replace
    PrimitiveTopology Topology(PrimitiveTopology draw_topology) const;

    Maxwell3D& maxwell3d;
    PrimitiveTopology topology{};
    DrawMode draw_mode{};
    bool draw_indexed{};
    uint32_t instance_count{};
    std::vector<uint32_t> inline_indices;
};
} // namespace Tegra::Engines
