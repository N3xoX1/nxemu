// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstring>
#include <limits>
#include <vector>
#include "core/memory/cheat_code_journal.h"
#include "core/memory/nce_cheat_instruction.h"

using namespace Core::Memory;

int main() {
    // AArch64 exchangeable branches are decoded at the live instruction address.
    constexpr uint64_t pc = 0x1000;
    assert(NceCheatBranchTarget(pc, 0xd503201f) == pc); // NOP
    assert(NceCheatBranchTarget(pc, 0x14000001) == pc + 4); // B forward
    assert(NceCheatBranchTarget(pc, 0x17ffffff) == pc - 4); // B backward
    assert(NceCheatBranchTarget(pc, 0x94000004) == pc + 16); // BL
    assert(NceCheatBranchTarget(pc, 0x54ffffe0) == pc - 4); // B.EQ
    assert(NceCheatBranchTarget(pc, 0x34000040) == pc + 8); // CBZ
    assert(NceCheatBranchTarget(pc, 0x37000040) == pc + 8); // TBNZ
    assert(!NceCheatBranchTarget(0, 0x17ffffff));
    assert(!NceCheatBranchTarget(std::numeric_limits<uint64_t>::max() - 3, 0x14000001));
    assert(!NceCheatBranchTarget(pc, 0x52800023)); // MOV
    assert(!NceCheatBranchTarget(pc, 0xd65f03c0)); // RET
    assert(!NceCheatBranchTarget(pc, 0xd40000e1)); // SVC

    // Words written with the game stopped run natively unless the patcher would have rewritten them.
    assert(NceCheatWordRunsNatively(0x52800023)); // MOV
    assert(NceCheatWordRunsNatively(0xb9000020)); // STR
    assert(NceCheatWordRunsNatively(0x1e2703e0)); // FMOV
    assert(NceCheatWordRunsNatively(0xd65f03c0)); // RET
    assert(NceCheatWordRunsNatively(0xd503201f)); // NOP
    assert(NceCheatWordRunsNatively(0xd5033bbf)); // DMB ISH
    assert(NceCheatWordRunsNatively(0xd53b4200)); // MRS X0, NZCV
    assert(!NceCheatWordRunsNatively(0xd40000e1)); // SVC
    assert(!NceCheatWordRunsNatively(0xd4200000)); // BRK
    assert(!NceCheatWordRunsNatively(0xd53bd060)); // MRS X0, TPIDRRO_EL0
    assert(!NceCheatWordRunsNatively(0xd53be040)); // MRS X0, CNTPCT_EL0
    assert(!NceCheatWordRunsNatively(0xc85ffc20)); // LDAXR
    assert(!NceCheatWordRunsNatively(0x885f7c20)); // LDXR W0

    CheatCodeJournal journal;
    std::vector<uint32_t> mem(CheatCodeJournal::MaxWords + 2, 0x11223344);
    std::uintptr_t mapping = 1;
    uint64_t generation = 1;
    constexpr uint64_t no_address = std::numeric_limits<uint64_t>::max();
    uint64_t missing = no_address;
    uint64_t replace_during_write = no_address;
    std::size_t writes = 0;
    const auto read = [&](uint64_t a) -> std::optional<CheatCodeJournal::Word> {
        if (a == missing || (a & 3) || a / 4 >= mem.size()) return std::nullopt;
        return CheatCodeJournal::Word{mapping + a, mem[a / 4], generation};
    };
    const auto write = [&](uint64_t address, uint32_t expected, uint32_t replacement) {
        uint32_t& word = mem[address / 4];
        if (address == replace_during_write) {
            word ^= 1;
        }
        if (word != expected) {
            return false;
        }
        word = replacement;
        ++writes;
        return true;
    };
    const auto apply = [&](uint64_t a, const void* p, uint64_t n) {
        return journal.Apply(a, p, n, read, write);
    };
    const auto restore = [&] { return journal.Restore(read, write); };
    const uint32_t original = 0x11223344, a = 0x55667788, b = 0x99aabbcc;
    assert(apply(0, &original, 4) && writes == 0 && journal.Empty());
    assert(apply(0, &a, 4));
    assert(apply(0, &b, 4));
    assert(mem[0] == b);
    CheatCodeJournal::RestoreResult result = restore();
    assert(result.restored == 1 && result.skipped == 0 && mem[0] == original);
    // A subword and an unaligned 8-byte write can overlap up to three instructions.
    const uint8_t byte = 0xff;
    const uint64_t wide = 0x11225566778899aa;
    assert(apply(1, &byte, 1));
    assert(apply(3, &wide, 8));
    result = restore();
    assert(result.restored == 3 && result.skipped == 0);
    assert(mem[0] == original && mem[1] == original && mem[2] == original);
    // A write straddling a guest page checks all three words before touching the first.
    missing = 0x1000;
    assert(!apply(0xfff, &wide, 8) && mem[0xffc / 4] == original && journal.Empty());
    missing = no_address;
    assert(apply(0xfff, &wide, 8));
    result = restore();
    assert(result.restored == 3 && mem[0xffc / 4] == original && mem[0x1000 / 4] == original);
    // A conflicting external write is never silently adopted or overwritten.
    assert(apply(0, &a, 4));
    mem[0] = b;
    assert(!apply(0, &a, 4));
    result = restore();
    assert(result.skipped == 1 && mem[0] == b && journal.Empty());
    mem[0] = original;
    assert(apply(0, &a, 4));
    mem[0] = b;
    assert(!apply(0, &a, 4));
    mem[0] = a; // A previously observed conflict must remain tainted.
    result = restore();
    assert(result.skipped == 1 && mem[0] == a);
    mem[0] = original;
    // The same guest address can have a different backing mapping.
    assert(apply(0, &a, 4));
    ++mapping;
    result = restore();
    assert(result.skipped == 1 && mem[0] == a);
    mem[0] = original;
    // Preflight rejects the entire write if any covered word cannot be read.
    missing = 4;
    std::size_t before = writes;
    assert(!apply(3, &wide, 8) && writes == before && journal.Empty());
    missing = std::numeric_limits<uint64_t>::max();
    assert(!apply(std::numeric_limits<uint64_t>::max(), &a, 4));
    assert(!apply(0, &a, 0));
    assert(!apply(0, &a, 9));
    // A remap can recycle the same host pointer.
    assert(apply(0, &a, 4));
    ++generation;
    result = restore();
    assert(result.skipped == 1 && mem[0] == a);
    mem[0] = original;
    // A writer changing a word between preflight and CAS must not be overwritten.
    replace_during_write = 4;
    assert(!apply(3, &wide, 8));
    replace_during_write = no_address;
    result = restore();
    assert(result.restored == 1 && result.skipped == 0);
    assert(mem[0] == original && mem[1] == (original ^ 1) && mem[2] == original);
    mem[1] = original;
    // The same check applies between the restoration read and CAS.
    assert(apply(0, &a, 4));
    replace_during_write = 0;
    result = restore();
    assert(result.skipped == 1 && mem[0] == (a ^ 1));
    replace_during_write = no_address;
    mem[0] = original;
    // Stop discards the journal without touching the departing process.
    assert(apply(0, &a, 4));
    before = writes;
    journal.Discard();
    assert(restore().restored == 0 && writes == before && mem[0] == a);
    mem[0] = original;
    // Toggling one cheat preserves the last writes of the other owners, even
    // when a later write declared the same value and needed no hardware store.
    assert(journal.Apply(0, &a, 4, read, write, 7));
    assert(journal.Apply(0, &a, 4, read, write, 8));
    assert(journal.Apply(1, &byte, 1, read, write, 9));
    result = journal.RestoreOwners([](uint32_t id) { return id == 7; }, read, write);
    assert(result.restored == 1 && mem[0] == 0x5566ff88);
    result = journal.RestoreOwners([](uint32_t id) { return id == 9; }, read, write);
    assert(result.restored == 1 && mem[0] == a);
    result = journal.RestoreOwners([](uint32_t id) { return id == 8; }, read, write);
    assert(result.restored == 1 && mem[0] == original && journal.Empty());

    // Bounded allocation: no write beyond capacity, existing entries remain usable.
    for (std::size_t i = 0; i < CheatCodeJournal::MaxWords; ++i) {
        assert(apply(i * 4, &a, 4));
    }
    before = writes;
    assert(!apply(CheatCodeJournal::MaxWords * 4, &a, 4) && writes == before);
    assert(apply(0, &b, 4));
    result = restore();
    assert(result.restored == CheatCodeJournal::MaxWords && result.skipped == 0);
    assert(mem[0] == original && mem[CheatCodeJournal::MaxWords - 1] == original);
}
