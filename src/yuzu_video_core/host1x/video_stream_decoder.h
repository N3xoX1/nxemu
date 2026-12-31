// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <nxemu-module-spec/video.h>

namespace Tegra::Host1x {

/// Null when there is no decoder for the stream, named like "video/vp9".
IVideoStreamDecoder* CreateVideoStreamDecoder(const char* mime_type);

} // namespace Tegra::Host1x
