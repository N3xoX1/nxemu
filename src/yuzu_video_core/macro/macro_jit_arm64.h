// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "yuzu_video_core/macro/macro.h"

namespace Tegra {

namespace Engines {
class Maxwell3D;
}

class MacroJITArm64 final : public MacroEngine {
public:
    explicit MacroJITArm64(Engines::Maxwell3D& maxwell3d_);

protected:
    std::unique_ptr<CachedMacro> Compile(const std::vector<uint32_t>& code) override;

private:
    Engines::Maxwell3D& maxwell3d;
};

} // namespace Tegra
