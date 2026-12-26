// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "frontend/emu_window.h"
#include "yuzu_video_core/capture.h"
#include "yuzu_video_core/renderer_null/renderer_null.h"

namespace Null {

RendererNull::RendererNull(Core::Frontend::EmuWindow& emu_window, Tegra::GPU& gpu)
    : RendererBase(emu_window), m_gpu(gpu), m_rasterizer(gpu) {}

RendererNull::~RendererNull() = default;

void RendererNull::Composite(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (framebuffers.empty()) {
        return;
    }

    m_gpu.RendererFrameEndNotify();
    render_window.OnFrameDisplayed();
}

std::vector<uint8_t> RendererNull::GetAppletCaptureBuffer() {
    return std::vector<uint8_t>(VideoCore::Capture::TiledSize);
}

} // namespace Null
