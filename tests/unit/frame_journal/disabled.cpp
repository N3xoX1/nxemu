// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// For the tests of code that has parts of the frame journal: it is off there
#include "yuzu_video_core/frame_log.h"

namespace VideoCommon::FrameLog {

void Begin(FrameTime) {}
void End(FrameTime) {}

} // namespace VideoCommon::FrameLog
