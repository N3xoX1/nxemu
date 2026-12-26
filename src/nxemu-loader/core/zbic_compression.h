// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <cstdint>

namespace Common::Compression {

[[nodiscard]] bool IsZBIC(std::span<const uint8_t> src);

// Succeeds only if the frame produces exactly the caller's expected segment size.
[[nodiscard]] bool DecompressDataZBIC(std::span<uint8_t> dst, std::span<const uint8_t> src);

} // namespace Common::Compression
