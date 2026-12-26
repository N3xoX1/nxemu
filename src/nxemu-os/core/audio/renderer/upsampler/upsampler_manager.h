// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <span>

#include "nxemu-audio/renderer/upsampler/upsampler_info.h"
#include <cstdint>

namespace AudioCore::Renderer {
/**
 * Manages and has utility functions for upsampler infos.
 */
class UpsamplerManager {
public:
    UpsamplerManager(uint32_t count, std::span<UpsamplerInfo> infos, std::span<int32_t> workbuffer);

    /**
     * Allocate a new UpsamplerInfo.
     *
     * @return The allocated upsampler, may be nullptr if alloc failed.
     */
    UpsamplerInfo* Allocate();

    /**
     * Free the given upsampler.
     *
     * @param info The upsampler to be freed.
     */
    void Free(UpsamplerInfo* info);

private:
    /// Maximum number of upsamplers in the buffer
    const uint32_t count;
    /// Upsamplers buffer
    std::span<UpsamplerInfo> upsampler_infos;
    /// Workbuffer for upsampling samples
    std::span<int32_t> workbuffer;
    /// Lock for allocate/free
    std::mutex lock{};
};

} // namespace AudioCore::Renderer
