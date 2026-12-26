// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "multi_level_page_table.inc"

namespace Common {
template class Common::MultiLevelPageTable<uint64_t>;
template class Common::MultiLevelPageTable<uint32_t>;
} // namespace Common
