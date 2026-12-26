// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "core/memory/cheat_text_parser.h"
#include "core/memory/dmnt_cheat_vm.h"

using namespace Core::Memory;

namespace {
class TestCallbacks final : public DmntCheatVm::Callbacks {
public:
    void MemoryReadUnsafe(uint64_t, void* data, uint64_t size) override {
        std::memset(data, 0, size);
    }
    void MemoryWriteUnsafe(uint64_t address, const void* data, uint64_t size) override {
        uint64_t value{};
        std::memcpy(&value, data, size);
        writes.emplace_back(address, value);
        write_owners.push_back(owner);
    }
    uint64_t HidKeysDown() override {
        ++input_reads;
        return keys;
    }
    void PauseProcess() override {}
    void ResumeProcess() override {}
    void DebugLog(uint8_t id, uint64_t value) override {
        debug_log.emplace_back(id, value);
    }
    bool CommandLoggingEnabled() const override {
        return false;
    }
    void CommandLog(std::string_view) override {
        assert(false);
    }

    void BeginCheat(uint32_t id) override { owner = id; }

    uint32_t owner{};
    std::vector<uint32_t> write_owners;
    uint64_t keys{};
    size_t input_reads{};
    std::vector<std::pair<uint64_t, uint64_t>> writes;
    std::vector<std::pair<uint8_t, uint64_t>> debug_log;
};
} // namespace

int main() {
    std::unique_ptr<TestCallbacks> callbacks = std::make_unique<TestCallbacks>();
    TestCallbacks& output = *callbacks;
    DmntCheatVm vm(std::move(callbacks));
    CheatProcessMetadata metadata{};
    metadata.main_nso_extents.base = 0x1000;

    // A truncated store must not consume the next cheat's opcode or run any of the bad entry.
    assert(!vm.LoadProgram(ParseCheatText(
        "[truncated] 04000000 00000014 000000AA 04000000 00000018\n"
        "[valid] 08000000 00000020 12345678 9ABCDEF0")));
    vm.Execute(metadata);
    assert(output.writes.size() == 1);
    assert(output.writes[0].first == 0x1020 && output.writes[0].second == 0x123456789ABCDEF0);
    assert(output.input_reads == 0);
    assert(output.write_owners.back() == 2);

    // A malformed edit must leave the previous VM program active.
    output.writes.clear();
    assert(!vm.LoadProgram(ParseCheatText("[malformed edit] 04000000 00000014"), true));
    vm.Execute(metadata);
    assert(output.writes.size() == 1 && output.writes[0].first == 0x1020);

    // Keep registers shared with the master, even if the master appeared later in the file.
    output.writes.clear();
    assert(vm.LoadProgram(ParseCheatText(
        "[regular] 04010000 00000020 000000CC\n"
        "{master} 40010000 00000000 00000008")));
    vm.Execute(metadata);
    assert(output.writes.size() == 1 && output.writes[0].first == 0x1028);

    std::vector<CheatEntry> entries = ParseCheatText(
        "{master} 40010000 00000000 00000008\n"
        "[off] 04010000 00000010 00000001\n"
        "[on] 04010000 00000020 00000002");
    assert(entries.front().is_master);
    entries[1].enabled = false;
    output.writes.clear();
    assert(vm.LoadProgram(entries, true));
    vm.Execute(metadata);
    assert(output.writes.size() == 1 && output.writes[0].first == 0x1028);
    assert(output.write_owners.back() == 2);

    // Key-controlled outer branch and nested loops.
    output.writes.clear();
    assert(vm.LoadProgram(ParseCheatText(
        "[loop] 80000001 30020000 00000002 30030000 00000003 "
        "04000000 00000010 00000001 31030000 31020000 20000000")));
    vm.Execute(metadata);
    assert(output.writes.empty() && output.input_reads == 1);
    output.keys = 1;
    vm.Execute(metadata);
    assert(output.writes.size() == 6 && output.input_reads == 2);

    // The guest's explicit debug opcode is independent of verbose VM tracing.
    assert(vm.LoadProgram(ParseCheatText("[log] 40010000 00000000 0000002A FFF81410")));
    vm.Execute(metadata);
    assert(output.debug_log.size() == 1 && output.debug_log[0].first == 1 &&
           output.debug_log[0].second == 42);

    // A loop may parse successfully yet exceed the execution budget.
    output.writes.clear();
    assert(vm.LoadProgram(ParseCheatText(
        "[runaway] 30010000 FFFFFFFF 31010000\n"
        "[must not execute] 04000000 00000010 00000001")));
    vm.Execute(metadata);
    assert(vm.GetProgramSize() == 0 && output.writes.empty());
    vm.Execute(metadata);
    assert(output.writes.empty());

    // A loop started in a conditional cannot close after that conditional.
    assert(!vm.LoadProgram(ParseCheatText(
        "[crossed] 80000001 30010000 00000005 20000000 31010000")));
    assert(vm.GetProgramSize() == 0);
}
