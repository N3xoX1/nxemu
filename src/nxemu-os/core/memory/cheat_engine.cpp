// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <thread>
#include <nxemu-module-spec/base.h>
#include "yuzu_common/hex_util.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"
#include "core/hle/kernel/k_memory_block.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_process_page_table.h"
#include "core/hle/kernel/svc_types.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "core/memory/nce_cheat_instruction.h"

#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"

namespace Core::Memory {
namespace {
constexpr auto CHEAT_ENGINE_NS = std::chrono::nanoseconds{1000000000 / 12};

bool ContainsRange(const MemoryRegionExtents& region, VAddr address, u64 size) {
    return size != 0 && address >= region.base && size <= region.size &&
           address - region.base <= region.size - size &&
           size - 1 <= std::numeric_limits<u64>::max() - address;
}

enum class WriteTarget { Data, Code, Rejected };

WriteTarget ClassifyWrite(const Kernel::KPageTableBase& table, VAddr address, u64 size) {
    using Permission = Kernel::KMemoryPermission;
    using State = Kernel::KMemoryState;
    bool code = false;
    while (size != 0) {
        Kernel::KMemoryInfo info{};
        if (!table.QueryInfoLocked(info, address) || !ContainsRange({info.GetAddress(), info.GetSize()}, address, 1)) {
            return WriteTarget::Rejected;
        }
        const State state = info.GetState();
        if (True(info.GetPermission() & Permission::UserExecute)) {
            code = true;
        } else if (state == State::AliasCodeData || state == State::SharedCode || state == State::CodeOut ||
                   state == State::GeneratedCode || True(info.GetAttribute() & Kernel::KMemoryAttribute::Locked)) {
            // Code-memory objects and process mappings can alias executable physical pages.
            return WriteTarget::Rejected;
        } else if ((info.GetPermission() & Permission::UserWrite) != Permission::UserWrite &&
                   state != State::Code && state != State::AliasCode) {
            // Read-only module data (.rodata) is written like Atmosphere's debug writes, which
            // ignore page permissions. Other read-only memory is left alone.
            return WriteTarget::Rejected;
        }
        const u64 step = std::min<u64>(size, info.GetSize() - (address - info.GetAddress()));
        size -= step;
        if (size != 0) {
            address += step;
        }
    }
    return code ? WriteTarget::Code : WriteTarget::Data;
}

void InvalidateCode(Kernel::KProcess& process, VAddr address, u64 size) {
    std::array<const void*, Hardware::NUM_CPU_CORES> caches{};
    size_t count = 0;
    for (u32 core = 0; core < Hardware::NUM_CPU_CORES; ++core) {
        ICpuCore* const cpu = process.GetCpuCore(core);
        if (!cpu) {
            continue;
        }
        const void* const identity = cpu->InstructionCacheIdentity();
        if (std::find(caches.begin(), caches.begin() + count, identity) != caches.begin() + count) {
            continue;
        }
        caches[count++] = identity;
        cpu->InvalidateCacheRange(address, size);
    }
}
} // Anonymous namespace

StandardVmCallbacks::StandardVmCallbacks(System& system_, const CheatProcessMetadata& metadata_)
    : metadata{metadata_}, system{system_} {}

StandardVmCallbacks::~StandardVmCallbacks() {
    ReleaseProcess();
}

bool StandardVmCallbacks::BindProcess(Kernel::KProcess* process) {
    if (!process || bound_process || !process->Open()) {
        return false;
    }
    bound_process = process;
    const ICpuCore* const cpu = process->GetCpuCore(0);
    native_code = cpu == nullptr || cpu->GetBackend() == CpuBackend::Nce;
    {
        const Kernel::KScopedLightLock mapping_lock = process->GetKPageTable().GetBasePageTable().AcquireMappingLock();
        process->GetCoreMemory().WatchCheatCodeMappings(metadata.main_nso_extents.base,
                                                        metadata.main_nso_extents.size);
    }
    return true;
}

void StandardVmCallbacks::ReleaseProcess() {
    if (bound_process) {
        Kernel::KProcess* process = bound_process;
        bound_process = nullptr;
        process->Close();
    }
}

Kernel::KProcess* StandardVmCallbacks::LiveProcess() const {
    if (system.IsShuttingDown() || bound_process == nullptr ||
        bound_process != system.ApplicationProcess() ||
        bound_process->GetProcessId() != metadata.process_id ||
        bound_process->IsTerminatingOrTerminated()) {
        return nullptr;
    }
    return bound_process;
}

bool StandardVmCallbacks::IsMainCodeWord(const Kernel::KProcess& process, VAddr address) const {
    if ((address & 3) != 0 || !ContainsRange(metadata.main_nso_extents, address, sizeof(u32))) {
        return false;
    }
    Kernel::KMemoryInfo info{};
    if (!process.GetKPageTable().GetBasePageTable().QueryInfoLocked(info, address) ||
        !ContainsRange({info.GetAddress(), info.GetSize()}, address, sizeof(u32)) ||
        info.GetState() != Kernel::KMemoryState::Code || info.GetAttribute() != Kernel::KMemoryAttribute::None) {
        return false;
    }
    using Permission = Kernel::KMemoryPermission;
    const Permission permission = info.GetPermission();
    return (permission & Permission::UserReadExecute) == Permission::UserReadExecute &&
           (permission & Permission::UserWrite) != Permission::UserWrite;
}

bool StandardVmCallbacks::WriteCodeWord(Kernel::KProcess& process, VAddr address,
                                        u32 expected, u32 replacement) {
    if (!native_code) {
        return process.GetCoreMemory().WriteExclusive32(address, replacement, expected);
    }
#if defined(__APPLE__) && (defined(ARCHITECTURE_arm64) || defined(__aarch64__))
    const std::optional<VAddr> before = NceCheatBranchTarget(address, expected);
    const std::optional<VAddr> after = NceCheatBranchTarget(address, replacement);
    // NXEmu installs trampolines outside guest text. Checking both destinations prevents
    // modifying an existing trampoline branch or publishing a branch to emulator code.
    if ((before && !IsMainCodeWord(process, *before)) || (after && !IsMainCodeWord(process, *after))) {
        return false;
    }
    // A NOP or branch swapped for another can change while the game runs. Any other word waits for the game to
    // stop, and must be one the host runs as it is (a restored word ran before).
    if (!(before && after) && (!guest_stopped || (!restoring_code && !NceCheatWordRunsNatively(replacement)))) {
        return false;
    }
    return process.ExchangeNceCheatInstruction(address, expected, replacement);
#else
    return false;
#endif
}

std::optional<CheatCodeJournal::Word> StandardVmCallbacks::ReadCodeWord(
    Kernel::KProcess& process, VAddr address) const {
    if (!IsMainCodeWord(process, address)) {
        return std::nullopt;
    }
    // Avoid cached GPU pages, debug pages and non-contiguous mappings. The original
    // word is the already loaded image (including static NXPatch), not the game file.
    u8* const ptr = process.GetCoreMemory().TryGetPlainContiguousSpan(address, sizeof(u32));
    if (!ptr) {
        return std::nullopt;
    }
    const u32 value = std::atomic_ref(*reinterpret_cast<u32*>(ptr))
                          .load(std::memory_order_relaxed);
    return CheatCodeJournal::Word{reinterpret_cast<std::uintptr_t>(ptr), value,
                                  process.GetCoreMemory().GetCheatCodeMappingGeneration()};
}

void StandardVmCallbacks::RestoreCode(std::optional<std::span<const u32>> disabled) {
    if (code_journal.Empty()) {
        return;
    }
    Kernel::KProcess* process = LiveProcess();
    if (!process) {
        code_journal.Discard();
        return;
    }
    // Restored words may be any instruction: the game stops first (see WriteCodeWord). Restoring
    // runs once per cheat change, so a stop that failed earlier is tried again here.
    stop_failed = false;
    StopGuest();
    restoring_code = true;
    CheatCodeJournal::RestoreResult result{};
    {
        const Kernel::KScopedLightLock mapping_lock = process->GetKPageTable().GetBasePageTable().AcquireMappingLock();
        VAddr start{};
        VAddr end{};
        result = code_journal.RestoreOwners(
            [&](u32 id) { return !disabled || std::binary_search(disabled->begin(), disabled->end(), id); },
            [&](VAddr address) { return ReadCodeWord(*process, address); },
            [&](VAddr address, u32 expected, u32 replacement) {
                if (!WriteCodeWord(*process, address, expected, replacement)) {
                    return false;
                }
                if (native_code) {
                    return true; // ExchangeNceCheatInstruction synchronizes both host aliases.
                }
                if (start != end && address != end) {
                    InvalidateCode(*process, start, end - start);
                    start = end;
                }
                if (start == end) {
                    start = address;
                }
                end = address + sizeof(u32);
                return true;
            });
        if (start != end) {
            InvalidateCode(*process, start, end - start);
        }
    }
    restoring_code = false;
    if (result.skipped != 0) {
        LOG_WARNING(CheatEngine, "Skipped restoration of {} code words; restart may be needed",
                    result.skipped);
        warned_restore_failure = true;
    }
}

void StandardVmCallbacks::DiscardCode() {
    code_journal.Discard();
}

void StandardVmCallbacks::MemoryReadUnsafe(VAddr address, void* data, u64 size) {
    Kernel::KProcess* process = bound_process;
    if (!process || !IsAddressInRange(address, size) ||
        !process->GetCoreMemory().IsValidVirtualAddressRange(address, size) ||
        !process->GetCoreMemory().ReadBlock(address, data, size)) {
        std::memset(data, 0, size);
    }
}

void StandardVmCallbacks::MemoryWriteUnsafe(VAddr address, const void* data, u64 size) {
    Kernel::KProcess* process = bound_process;
    if (!process || !IsAddressInRange(address, size)) {
        return;
    }
    // A code write native code execution cannot make while the game runs stops it first, outside the mapping lock
    // a stopping thread may be waiting for, then the write starts over.
    if (!WriteLocked(*process, address, data, size)) {
        if (StopGuest()) {
            WriteLocked(*process, address, data, size);
        } else if (!warned_unsupported_code) {
            LOG_WARNING(CheatEngine, "Cheat code write of {} bytes at 0x{:X} skipped: the game could not be stopped", size,
                        address);
            warned_unsupported_code = true;
        }
    }
}

bool StandardVmCallbacks::WriteLocked(Kernel::KProcess& process, VAddr address, const void* data, u64 size) {
    Memory& memory = process.GetCoreMemory();
    const Kernel::KPageTableBase& table = process.GetKPageTable().GetBasePageTable();
    const Kernel::KScopedLightLock mapping_lock = table.AcquireMappingLock();
    if (!memory.IsValidVirtualAddressRange(address, size)) {
        return true;
    }
    const WriteTarget target = ClassifyWrite(table, address, size);
    if (target == WriteTarget::Data) {
        // Even a plain virtual page can alias GPU-owned physical memory.
        memory.WriteBlock(address, data, size);
        return true;
    }
#if defined(__APPLE__) && (defined(ARCHITECTURE_arm64) || defined(__aarch64__))
    constexpr bool native_code_writes = true;
#else
    constexpr bool native_code_writes = false; // WriteCodeWord refuses them: never stop the game for one
#endif
    if (target == WriteTarget::Code && native_code && native_code_writes && !guest_stopped &&
        !warned_restore_failure && NeedsGuestStop(process, address, data, size)) {
        return false;
    }
    // Past this point a native code write either has the game stopped or changes at most one NOP or branch word
    bool wrote_code = false;
    const bool success = target == WriteTarget::Code && !warned_restore_failure &&
        code_journal.Apply(address, data, size,
            [&](VAddr word) { return ReadCodeWord(process, word); },
            [&](VAddr word, u32 expected, u32 replacement) {
                const bool changed = WriteCodeWord(process, word, expected, replacement);
                wrote_code |= changed;
                return changed;
            }, cheat_owner);
    if (wrote_code && !native_code) {
        const VAddr first_word = address & ~u64{3};
        const VAddr last_word = (address + size - 1) & ~u64{3};
        InvalidateCode(process, first_word, last_word - first_word + sizeof(u32));
    }
    if (!success && target == WriteTarget::Code && native_code && guest_stopped) {
        // Refused even with the game stopped: do not stop it again for this write
        ForEachChangedCodeWord(process, address, data, size, [&](VAddr word, u32, u32 after) {
            refused_code_words.emplace(word, after);
            return true;
        });
    }
    if (!success && !warned_unsupported_code) {
        LOG_WARNING(CheatEngine, "Cheat write of {} bytes at 0x{:X} rejected: incompatible permission, mapping, backend or code conflict", size, address);
        warned_unsupported_code = true;
    }
    return true;
}

template <typename F>
bool StandardVmCallbacks::ForEachChangedCodeWord(Kernel::KProcess& process, VAddr address, const void* data,
                                                 u64 size, F&& f) const {
    const u8* const bytes = static_cast<const u8*>(data);
    for (u64 consumed = 0; consumed < size;) {
        const VAddr current = address + consumed;
        const VAddr aligned = current & ~u64{3};
        const std::optional<CheatCodeJournal::Word> before = ReadCodeWord(process, aligned);
        if (!before) {
            return false;
        }
        u32 after = before->value;
        const u64 offset = current - aligned;
        const u64 step = std::min<u64>(sizeof(u32) - offset, size - consumed);
        std::memcpy(reinterpret_cast<u8*>(&after) + offset, bytes + consumed, step);
        if (after != before->value && !f(aligned, before->value, after)) {
            return true;
        }
        consumed += step;
    }
    return true;
}

bool StandardVmCallbacks::NeedsGuestStop(Kernel::KProcess& process, VAddr address, const void* data, u64 size) const {
    // Words that would change to something other than a NOP or branch swapped for another, or more than one
    // changing word, which the running game could see half written. Not for a word refused before
    // with the game stopped, nor when a word is not main code (refused whatever the game does).
    bool changed = false;
    bool needs_stop = false;
    bool refused = false;
    const bool readable = ForEachChangedCodeWord(process, address, data, size, [&](VAddr word, u32 before, u32 after) {
        if (refused_code_words.contains({word, after})) {
            refused = true;
            return false;
        }
        if (changed || !NceCheatBranchTarget(word, before) || !NceCheatBranchTarget(word, after)) {
            needs_stop = true;
        }
        changed = true;
        return true;
    });
    return readable && !refused && needs_stop;
}

bool StandardVmCallbacks::StopGuest() {
    if (guest_stopped) {
        return true;
    }
    Kernel::KProcess* process = LiveProcess();
    if (!native_code || stop_failed || process == nullptr) {
        return false;
    }
    Kernel::KernelCore& kernel = system.Kernel();
    // Threads the game creates while it is stopped start suspended too
    process->SetCheatCodeStopped(true);
    guest_stopped = true;
    stopped_at = std::chrono::steady_clock::now();
    // Single core: the timing callback runs between the game's slices, so the game is not running now.
    if (!kernel.IsMulticore()) {
        return true;
    }
    // A suspended thread leaves its core at the next interrupt; one waiting in the kernel stays suspended.
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{250};
    for (;;) {
        bool running = false;
        {
            Kernel::KScopedSchedulerLock scheduler_lock{kernel};
            for (u32 core = 0; core < Hardware::NUM_CPU_CORES && !running; ++core) {
                const Kernel::KThread* const thread = kernel.Scheduler(core).GetSchedulerCurrentThread();
                running = thread != nullptr && thread->GetOwnerKProcess() == process;
            }
        }
        if (!running) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::yield();
    }
    ResumeGuest();
    stop_failed = true;
    LOG_WARNING(CheatEngine, "The game did not stop for a code write; code cheats wait for the next cheat change");
    return false;
}

void StandardVmCallbacks::ResetCodeRefusals() {
    refused_code_words.clear();
    stop_failed = false;
    warned_unsupported_code = false;
}

void StandardVmCallbacks::ResumeGuest() {
    if (!guest_stopped) {
        return;
    }
    guest_stopped = false;
    Kernel::KProcess* process = bound_process;
    if (process == nullptr) {
        return;
    }
    process->SetCheatCodeStopped(false);
    // Only when code cheats change (switched on or off), not every pass
    LOG_INFO(CheatEngine, "Code cheats written with the game stopped for {} us",
             std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - stopped_at).count());
}

u64 StandardVmCallbacks::HidKeysDown() {
    u64 keys = 0;
    for (size_t index = 0; index < 8; ++index) {
        const HID::EmulatedController* controller = system.HIDCore().GetEmulatedControllerByIndex(index);
        if (controller->IsConnected()) {
            keys |= static_cast<u64>(controller->GetNpadButtons().raw);
        }
    }
    const HID::EmulatedController* handheld = system.HIDCore().GetEmulatedController(NpadIdType::Handheld);
    if (handheld->IsConnected()) {
        keys |= static_cast<u64>(handheld->GetNpadButtons().raw);
    }
    return keys & static_cast<u64>(HID::NpadButton::All);
}

void StandardVmCallbacks::PauseProcess() {
    Kernel::KProcess* process = LiveProcess();
    if (process && !owns_process_pause) {
        owns_process_pause = process->SetActivity(Kernel::Svc::ProcessActivity::Paused).IsSuccess();
    }
}

void StandardVmCallbacks::ResumeProcess() {
    ReleaseOwnedPause();
}

void StandardVmCallbacks::ReleaseOwnedPause() {
    // Never resume a process which was already suspended by another subsystem
    // when the cheat attempted to pause it. The owner must serialize independent
    // process-activity controls; the kernel exposes only one process suspend flag.
    if (!owns_process_pause) {
        return;
    }
    owns_process_pause = false;
    Kernel::KProcess* process = LiveProcess();
    if (process) {
        process->SetActivity(Kernel::Svc::ProcessActivity::Runnable);
    }
}

void StandardVmCallbacks::DebugLog(u8 id, u64 value) {
    LOG_INFO(CheatEngine, "Cheat triggered DebugLog: ID '{:01X}' Value '{:016X}'", id, value);
}

bool StandardVmCallbacks::CommandLoggingEnabled() const {
    return Common::Log::GetClassLevel(LogClass::CheatEngine) <= LogLevel::Debug;
}

void StandardVmCallbacks::CommandLog(std::string_view data) {
    LOG_DEBUG(CheatEngine, "[DmntCheatVm]: {}",
              !data.empty() && data.back() == '\n' ? data.substr(0, data.size() - 1) : data);
}

bool StandardVmCallbacks::IsAddressInRange(VAddr address, u64 size) const {
    return ContainsRange(metadata.main_nso_extents, address, size) ||
           ContainsRange(metadata.heap_extents, address, size) ||
           ContainsRange(metadata.alias_extents, address, size) ||
           ContainsRange(metadata.aslr_extents, address, size);
}

CheatEngine::CheatEngine(System& system_, std::vector<CheatEntry> cheats_,
                         const std::array<u8, 0x20>& build_id, VAddr main_address, u64 main_size)
    : metadata{.main_nso_extents = {main_address, main_size}, .main_nso_build_id = build_id},
      callbacks{new StandardVmCallbacks(system_, metadata)},
      vm{std::unique_ptr<StandardVmCallbacks>(callbacks)}, cheats(std::move(cheats_)),
      next_cheat_id{static_cast<u32>(cheats.size())}, core_timing{system_.CoreTiming()}, system{system_} {}

CheatEngine::~CheatEngine() {
    Stop();
}

void CheatEngine::Stop() {
    const std::scoped_lock stop_lock{stop_mutex};
    std::shared_ptr<Core::Timing::EventType> old_event;
    {
        std::scoped_lock lock{cheats_mutex};
        stopped = true;
        old_event = std::move(event);
    }
    // Do not hold cheats_mutex: an in-flight callback may need it to finish.
    if (old_event) {
        core_timing.UnscheduleEvent(old_event, Core::Timing::UnscheduleEventType::Wait);
    }
    // Stop is a lifetime boundary, not a live disable operation. Never touch memory
    // during process teardown. Reload({}) performs live global restoration instead.
    callbacks->DiscardCode();
    callbacks->ReleaseProcess();
}

void CheatEngine::Initialize() {
    std::scoped_lock lock{cheats_mutex};
    if (event || stopped || system.IsShuttingDown()) {
        return;
    }
    Kernel::KProcess* process = system.ApplicationProcess();
    if (!process || process->IsTerminatingOrTerminated()) {
        return;
    }
    metadata.process_id = process->GetProcessId();
    metadata.title_id = process->GetProgramId();
    const Kernel::KProcessPageTable& page_table = process->GetKPageTable();
    metadata.heap_extents = {
        .base = page_table.GetHeapRegionStart().GetValue(),
        .size = page_table.GetHeapRegionSize(),
    };
    metadata.aslr_extents = {
        .base = page_table.GetAliasCodeRegionStart().GetValue(),
        .size = page_table.GetAliasCodeRegionSize(),
    };
    metadata.alias_extents = {
        .base = page_table.GetAliasRegionStart().GetValue(),
        .size = page_table.GetAliasRegionSize(),
    };
    if (!callbacks->BindProcess(process)) {
        return;
    }
    event = Core::Timing::CreateEvent(
        "CheatEngine::FrameCallback::" + Common::HexToString(metadata.main_nso_build_id),
        [this](s64, std::chrono::nanoseconds ns_late) -> std::optional<std::chrono::nanoseconds> {
            FrameCallback(ns_late);
            return std::nullopt;
        });
    if (!vm.LoadProgram(cheats)) {
        // Drop only the rejected sections; disabled ones stay listed so they can be switched on.
        std::erase_if(cheats, [&](const CheatEntry& entry) {
            return entry.enabled && !vm.HasLoadedCheat(entry.cheat_id);
        });
        LOG_WARNING(CheatEngine, "Some or all cheat entries could not be loaded");
    }
    pending_reload = false;
    if (vm.GetProgramSize() != 0) {
        ScheduleNextLocked(CHEAT_ENGINE_NS);
    }
}

void CheatEngine::ScheduleNextLocked(std::chrono::nanoseconds delay) {
    if (!event || stopped || scheduled) {
        return;
    }
    scheduled = true;
    // One-shot event: nothing is scheduled while the VM is empty.
    core_timing.ScheduleEvent(delay, event);
}

void CheatEngine::Reload(std::vector<CheatEntry> reload_cheats) {
    std::scoped_lock lock{cheats_mutex};
    if (stopped) {
        return;
    }
    // A replacement may reuse IDs for different entries. Keep the current menu until
    // the VM has validated the new file and the previous journal has been restored.
    for (CheatEntry& entry : reload_cheats) {
        entry.cheat_id = next_cheat_id++;
    }
    pending_cheats = std::move(reload_cheats);
    replace_cheats = true;
    pending_reload = true;
    ScheduleNextLocked(CHEAT_ENGINE_NS);
}

void CheatEngine::VisitCheats(CheatEntryVisitor visitor, void * context) {
    std::scoped_lock lock{cheats_mutex};
    if (stopped) {
        return;
    }
    const std::vector<CheatEntry>& entries = pending_reload && !replace_cheats ? pending_cheats : cheats;
    for (const CheatEntry& entry : entries) {
        if (!entry.is_master) {
            visitor(entry.cheat_id, entry.source.c_str(), entry.definition.readable_name.c_str(), entry.enabled,
                    context);
        }
    }
}

bool CheatEngine::SetCheatEnabled(u32 id, bool enabled) {
    std::scoped_lock lock{cheats_mutex};
    if (stopped || replace_cheats) {
        return false;
    }
    const std::vector<CheatEntry>& entries = pending_reload ? pending_cheats : cheats;
    const std::vector<CheatEntry>::const_iterator item = std::find_if(entries.begin(), entries.end(),
                                   [id](const CheatEntry& entry) { return entry.cheat_id == id; });
    if (item == entries.end() || item->is_master) {
        return false;
    }
    if (item->enabled != enabled) {
        const size_t index = static_cast<size_t>(item - entries.begin());
        if (!pending_reload) {
            pending_cheats = cheats;
        }
        pending_cheats[index].enabled = enabled;
        pending_reload = true;
        ScheduleNextLocked(CHEAT_ENGINE_NS);
    }
    return true;
}

void CheatEngine::FrameCallback(std::chrono::nanoseconds ns_late) {
    {
        std::scoped_lock lock{cheats_mutex};
        if (stopped) {
            scheduled = false;
            return;
        }
        if (!callbacks->LiveProcess()) {
            stopped = true;
            scheduled = false;
            callbacks->DiscardCode();
            return;
        }
        if (pending_reload) {
            pending_reload = false;
            if (vm.LoadProgram(pending_cheats, true)) {
                callbacks->ResetCodeRefusals();
                if (replace_cheats) {
                    callbacks->RestoreCode();
                } else {
                    std::vector<u32> disabled;
                    for (const CheatEntry& entry : pending_cheats) {
                        if (!entry.enabled) {
                            disabled.push_back(entry.cheat_id);
                        }
                    }
                    std::sort(disabled.begin(), disabled.end());
                    if (!disabled.empty()) {
                        callbacks->RestoreCode(disabled);
                    }
                }
                callbacks->ReleaseOwnedPause();
                cheats = std::move(pending_cheats);
                LOG_INFO(CheatEngine, "Cheats reloaded ({} opcode words)", vm.GetProgramSize());
            } else {
                LOG_WARNING(CheatEngine, "Invalid cheat edit. The previous program remains active.");
            }
            pending_cheats.clear();
            replace_cheats = false;
        }
    }
    if (vm.GetProgramSize() != 0) {
        vm.Execute(metadata);
    }
    // A global disable, invalid program load or execution budget abort leaves no
    // active program. Ordinary data writes are intentionally not rolled back.
    if (vm.GetProgramSize() == 0) {
        callbacks->RestoreCode();
        callbacks->ReleaseOwnedPause();
    }
    // The game stopped only for the code writes of this pass
    callbacks->ResumeGuest();
    std::scoped_lock lock{cheats_mutex};
    scheduled = false;
    if (!stopped && callbacks->LiveProcess() && (pending_reload || vm.GetProgramSize() != 0)) {
        // Keep roughly the original 12 Hz cadence without replaying missed ticks.
        const std::chrono::nanoseconds late = ns_late > std::chrono::nanoseconds::zero() ? ns_late :
                          std::chrono::nanoseconds::zero();
        ScheduleNextLocked(CHEAT_ENGINE_NS - late % CHEAT_ENGINE_NS);
    }
}

} // namespace Core::Memory
