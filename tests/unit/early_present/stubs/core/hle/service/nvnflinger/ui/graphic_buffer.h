// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include "core/hle/service/nvdrv/nvdata.h"

namespace Service::android {

/// Only tells which frame it holds
class GraphicBuffer {
public:
    explicit GraphicBuffer(uint32_t id_) : id{id_} {}

    const uint32_t id;

    uint32_t BufferId() const {
        return id;
    }
    uint32_t Offset() const {
        return 0;
    }
    PixelFormat ExternalFormat() const {
        return PixelFormat{};
    }
    uint32_t Width() const {
        return 1280;
    }
    uint32_t Height() const {
        return 720;
    }
    uint32_t Stride() const {
        return 1280;
    }
};

} // namespace Service::android
