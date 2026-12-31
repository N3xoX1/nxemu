// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "yuzu_video_core/engines/ampere_qmd.h"
#include "yuzu_video_core/macro/macro_turing.h"

namespace Tegra {

/// State that the channels of a Switch 2 process share: one uploads macros for all of them, and a compute launch
/// can depend on launches of other channels.
struct AmpereContext {
    TuringMacroEngine graphics_macros;
    TuringMacroEngine compute_macros;
    QmdScheduler qmds;
};

/// State of one channel, used by its 3D and compute engines
struct AmpereChannel {
    explicit AmpereChannel(AmpereContext& context_) : context{context_} {}

    AmpereContext& context;
    TuringMacroInterpreter::DataRam data_ram{};
};

} // namespace Tegra
