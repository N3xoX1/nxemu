// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Writes the guest write journal when the guest crashes on memory, see
// yuzu_common/guest_write_journal.h

#pragma once

#include <span>
#include <string>

#include "yuzu_common/fs/fs_util.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/guest_write_journal.h"
#include "yuzu_common/logging/log.h"

namespace Core {

/// Dumps the journal with the given focus windows; at most 6 dumps a session
inline void DumpGuestWriteJournal(const char* reason,
                                  std::span<const Common::GuestWriteJournal::Focus> focus) {
    namespace J = Common::GuestWriteJournal;
    if (!J::Enabled()) {
        return;
    }
    const J::Ring& ring = J::GetRing();
    if (ring.header == nullptr) {
        return;
    }
    const uint32_t slot = ring.header->dumps.load();
    if (!J::TakeDumpSlot(6)) {
        return;
    }
    const auto dir = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir);
    const std::string path =
        Common::FS::PathToUTF8String(dir / ("guest_write_journal_" + std::to_string(slot) + ".txt"));
    std::string summary;
    const std::string focus_lines = J::Dump(path, focus, 0x400, 400, summary);
    LOG_CRITICAL(HW_Memory, "[diag] {}: {} -> {}", reason, summary, path);
    // The newest focus lines also go to the main log, for reports that only attach it
    size_t start = 0;
    size_t lines = 0;
    for (size_t pos = focus_lines.size(); pos > 0 && lines < 60; --pos) {
        if (focus_lines[pos - 1] == '\n' && pos != focus_lines.size()) {
            ++lines;
            start = pos;
        }
    }
    if (lines < 60) {
        start = 0;
    }
    size_t cursor = start;
    while (cursor < focus_lines.size()) {
        size_t end = focus_lines.find('\n', cursor);
        if (end == std::string::npos) {
            end = focus_lines.size();
        }
        LOG_CRITICAL(HW_Memory, "[diag] {}", focus_lines.substr(cursor, end - cursor));
        cursor = end + 1;
    }
}

} // namespace Core
