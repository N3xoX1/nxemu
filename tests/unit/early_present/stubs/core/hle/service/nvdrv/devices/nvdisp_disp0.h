// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "core/hle/service/nvnflinger/hwc_layer.h"

namespace Service::Nvidia::Devices {

/// Writes down what it shows
class nvdisp_disp0 {
public:
    void Composite(std::span<const Nvnflinger::HwcLayer> layers, uint32_t, float,
                   bool early = false) {
        shown.push_back(layers.front().buffer_handle);
        steps += !early;
    }
    void OnEarlyFrameAcquired() {
        ++steps;
    }
    void CancelPendingComposite() {}

    std::vector<uint32_t> shown;
    int steps{}; ///< Of the game
};

} // namespace Service::Nvidia::Devices
