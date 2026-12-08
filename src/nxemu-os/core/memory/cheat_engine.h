// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <utility>
#include <vector>
#include "yuzu_common/common_types.h"
#include "core/memory/cheat_code_journal.h"
#include "core/memory/dmnt_cheat_types.h"
#include "core/memory/dmnt_cheat_vm.h"

namespace Core {
class System;
}

namespace Kernel {
class KProcess;
}

namespace Core::Timing {
class CoreTiming;
struct EventType;
} // namespace Core::Timing

namespace Core::Memory {

class StandardVmCallbacks : public DmntCheatVm::Callbacks {
public:
    StandardVmCallbacks(System& system_, const CheatProcessMetadata& metadata_);
    ~StandardVmCallbacks() override;

    void MemoryReadUnsafe(VAddr address, void* data, u64 size) override;
    void MemoryWriteUnsafe(VAddr address, const void* data, u64 size) override;
    u64 HidKeysDown() override;
    void PauseProcess() override;
    void ResumeProcess() override;
    void DebugLog(u8 id, u64 value) override;
    bool CommandLoggingEnabled() const override;
    void CommandLog(std::string_view data) override;
    void BeginCheat(u32 id) override { cheat_owner = id; }

    // Called before scheduling, then exclusively on the timing callback (or after Stop waits).
    [[nodiscard]] bool BindProcess(Kernel::KProcess* process);
    void ReleaseProcess();
    [[nodiscard]] Kernel::KProcess* LiveProcess() const;
    // No filter restores the whole program. A filter restores only disabled owners.
    void RestoreCode(std::optional<std::span<const u32>> disabled = std::nullopt);
    void DiscardCode();
    void ReleaseOwnedPause();
    // With native code execution, a code write other than a NOP or branch swap is made with the game's threads
    // stopped: StopGuest suspends them and waits until none runs, ResumeGuest lets them go at the end of the pass.
    bool StopGuest();
    void ResumeGuest();
    // The cheat set changed: code words refused before and a failed stop may be tried again
    void ResetCodeRefusals();

private:
    bool IsAddressInRange(VAddr address, u64 size) const;

    bool IsMainCodeWord(const Kernel::KProcess& process, VAddr address) const;
    bool WriteCodeWord(Kernel::KProcess& process, VAddr address, u32 expected, u32 replacement);
    // False when the write needs the game stopped first (nothing written)
    bool WriteLocked(Kernel::KProcess& process, VAddr address, const void* data, u64 size);
    bool NeedsGuestStop(Kernel::KProcess& process, VAddr address, const void* data, u64 size) const;
    // Calls f(aligned address, current word, new word) for each word the write changes. False if a word
    // cannot be read as main code.
    template <typename F>
    bool ForEachChangedCodeWord(Kernel::KProcess& process, VAddr address, const void* data, u64 size,
                                F&& f) const;
    std::optional<CheatCodeJournal::Word> ReadCodeWord(Kernel::KProcess& process, VAddr address) const;

    const CheatProcessMetadata& metadata;
    Core::System& system;
    Kernel::KProcess* bound_process{};
    u32 cheat_owner{};
    bool native_code{true};
    bool warned_unsupported_code{};
    bool warned_restore_failure{};
    bool owns_process_pause{};
    bool guest_stopped{};
    bool stop_failed{};
    bool restoring_code{};
    // Code words (address, new value) a write refused with the game stopped. Kept until the cheat set
    // changes, so the game is not stopped again every pass for a write that cannot succeed.
    std::set<std::pair<VAddr, u32>> refused_code_words;
    std::chrono::steady_clock::time_point stopped_at;
    CheatCodeJournal code_journal;
};

// Class that encapsulates a CheatList and manages its interaction with memory and CoreTiming
class CheatEngine final {
public:
    CheatEngine(System& system_, std::vector<CheatEntry> cheats_,
                const std::array<u8, 0x20>& build_id, VAddr main_address, u64 main_size);
    ~CheatEngine();

    // Initialize once for a single application process; the owner must Stop before
    // tearing down that process or CoreTiming. Owner serializes Stop/destruction;
    // Stop must not run on the timing callback. Reload({}) is the live disable path.
    void Initialize();
    void Stop();

    void Reload(std::vector<CheatEntry> reload_cheats);
    void VisitCheats(CheatEntryVisitor visitor, void * context);
    bool SetCheatEnabled(u32 id, bool enabled);

private:
    void FrameCallback(std::chrono::nanoseconds ns_late);

    void ScheduleNextLocked(std::chrono::nanoseconds delay);

    CheatProcessMetadata metadata;
    StandardVmCallbacks* const callbacks; // owned by vm
    DmntCheatVm vm;

    std::mutex stop_mutex;
    std::mutex cheats_mutex;
    std::vector<CheatEntry> cheats;
    std::vector<CheatEntry> pending_cheats;
    bool pending_reload{};
    bool replace_cheats{};
    u32 next_cheat_id{};
    bool scheduled{};
    bool stopped{};

    std::shared_ptr<Core::Timing::EventType> event;
    Core::Timing::CoreTiming& core_timing;
    Core::System& system;
};

} // namespace Core::Memory
