// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/hle/service/nvnflinger/buffer_item.h"

namespace Service::android {

class GraphicBufferTable {};

inline void BufferItem::Serialize(SaveState::Archive&, GraphicBufferTable&) {}

} // namespace Service::android
