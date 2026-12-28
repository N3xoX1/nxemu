// SPDX-License-Identifier: GPL-2.0-or-later
// Guest accesses to pages the GPU holds: synchronized reads, and the thunks the fault handler
// installs when a neighbour keeps the host page closed.
#include "cpu_halt_reason.h"
#include "nce/read_thunk.h"
#include "nce/store_thunk.h"
#include "patch/runtime_code_patch.h"
#include "runtime_fixture.h"
#include <functional>
#include <mach/mach.h>
#include <mach/mach_vm.h>

using namespace NceTest;
using namespace oaknut::util;
namespace {
constexpr uint64_t Text = Base + 0x300000, TextSize = 0x4000, Arena = Text + TextSize, ArenaSize = 0x4000;
constexpr uint64_t Island = Base + 0x200000, Pages = Base + 0x400000, Stack = Base + 0xf00000;
constexpr uint64_t PageSize = TrackedHostPage::PageSize, TableSize = 1ULL << 30;
constexpr uint32_t EverySvc = 0xFFFF;

// Maps the same memory at a guest address, and at an address the host can always write to.
uint8_t* MapGuest(uint64_t guest, uint64_t size, vm_prot_t guest_access) {
    mach_port_t entry{};
    memory_object_size_t entry_size = size;
    Check(mach_make_memory_entry_64(mach_task_self(), &entry_size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_ALL,
        &entry, MACH_PORT_NULL) == KERN_SUCCESS, "memory entry");
    mach_vm_address_t canonical{}, alias = guest;
    Check(mach_vm_map(mach_task_self(), &canonical, size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
        VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE) == KERN_SUCCESS, "canonical mapping");
    Check(mach_vm_map(mach_task_self(), &alias, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, 0, FALSE,
        guest_access, VM_PROT_ALL, VM_INHERIT_NONE) == KERN_SUCCESS, "guest mapping");
    mach_port_deallocate(mach_task_self(), entry);
    return reinterpret_cast<uint8_t*>(canonical);
}

uint64_t* NewTable() {
    mach_vm_address_t table{};
    Check(mach_vm_map(mach_task_self(), &table, TableSize, TableSize - 1, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL,
        0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE) == KERN_SUCCESS, "page table");
    return reinterpret_cast<uint64_t*>(table);
}

bool IsBranch(uint32_t word) { return (word & 0xfc000000u) == 0x14000000u; }

// A guest program next to the tracked host page. All guest pages start with zeros the GPU does not hold.
struct Guest {
    System system;
    Process process;
    TrackedHostPage pages;
    std::vector<uint32_t> words;

    Guest(uint64_t* table, bool neighbour_held, const std::function<void(oaknut::VectorCodeGenerator&)>& emit) {
        pages.guest = Pages;
        pages.table = table;
        pages.canonical = MapGuest(Pages, TrackedHostPage::HostSize, VM_PROT_NONE);
        pages.neighbour_held = neighbour_held;
        for (uint64_t page = Pages; page < Pages + TrackedHostPage::HostSize; page += PageSize)
            table[page >> 12] = reinterpret_cast<uint64_t>(pages.canonical) - Pages;
        auto& memory = process.memory;
        memory.tracked = &pages;
        memory.fault_mode = Memory::FaultMode::Emulate;
        memory.redirect_begin = Text;
        memory.redirect_size = TextSize + ArenaSize;
        memory.redirect = MapGuest(Text, TextSize + ArenaSize, VM_PROT_READ | VM_PROT_EXECUTE);
        process.pages.atomic_table = reinterpret_cast<uint64_t>(table);
        process.RegisterNceThunkArena(Arena, ArenaSize);

        words.resize(0x80 / 4);
        oaknut::VectorCodeGenerator c(words);
        emit(c);
        c.SVC(0x42);
        words.resize(0x1000 / 4);
        RuntimeCodePatch patch(reinterpret_cast<const uint8_t*>(words.data()), 0x1000, process.pages.atomic_table, EverySvc);
        Check(patch.Relocate(Text, Island), "program relocation");
        std::memcpy(memory.redirect, words.data(), 0x1000);
        uint32_t count;
        const auto* changes = patch.GetTextChanges(&count);
        for (uint32_t i = 0; i < count; ++i) std::memcpy(memory.redirect + changes[i].offset, &changes[i].replacement, 4);
        const auto* handlers = patch.GetPostHandlers(&count);
        for (uint32_t i = 0; i < count; ++i) process.handlers.emplace(handlers[i].pc, handlers[i].target);
        const auto* restarts = patch.GetRestartPcs(&count);
        for (uint32_t i = 0; i < count; ++i) process.restarts.emplace(restarts[i].pc, restarts[i].target);
        Check(mprotect(reinterpret_cast<void*>(Island), patch.GetCodeSize(), PROT_READ | PROT_WRITE) == 0, "RW island");
        std::memcpy(reinterpret_cast<void*>(Island), patch.GetCode(), patch.GetCodeSize());
        Check(mprotect(reinterpret_cast<void*>(Island), patch.GetCodeSize(), PROT_READ | PROT_EXEC) == 0, "RX island");
        sys_icache_invalidate(reinterpret_cast<void*>(Text), 0x1000);
        sys_icache_invalidate(reinterpret_cast<void*>(Island), patch.GetCodeSize());
    }

    void Run(CpuThreadContext& context) {
        context.pc = Text + 0x80;
        context.sp = Stack;
        Check(Resume(context) == CpuHaltReason::SupervisorCall, "program reaches its SVC");
        Check(context.sp == Stack, "sp preserved");
    }
    // The native state of an emulated core belongs to its host thread.
    CpuHaltReason Resume(CpuThreadContext& context) {
        Thread thread;
        thread.process = &process;
        thread.context = context;
        CpuHaltReason reason{};
        std::thread([&] {
            Core::ArmNce cpu(system, false, process, 0);
            cpu.Initialize();
            cpu.SetContext(thread.context);
            cpu.LockThread(&thread);
            reason = cpu.RunThread(&thread);
            cpu.UnlockThread(&thread);
            cpu.GetContext(thread.context);
        }).join();
        context = thread.context;
        return reason;
    }
    uint32_t Code(uint64_t pc) const {
        uint32_t word;
        std::memcpy(&word, process.memory.redirect + (pc - Text), 4);
        return word;
    }
    void SetCode(uint64_t pc, uint32_t word) {
        std::memcpy(process.memory.redirect + (pc - Text), &word, 4);
        sys_dcache_flush(process.memory.redirect + (pc - Text), 4);
        sys_icache_invalidate(reinterpret_cast<void*>(pc), 4);
    }
    size_t BranchesInstalled() const {
        size_t branches = 0;
        for (const auto& [pc, thunk] : process.thunks) branches += IsBranch(Code(pc));
        return branches;
    }
};

bool IsPrivateTrap(uint32_t word) {
    return Core::NCE::ReadThunk::IsTrap(word) || Core::NCE::StoreThunk::IsTrap(word);
}

std::vector<uint8_t> Pattern(uint8_t seed) {
    std::vector<uint8_t> data(PageSize);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(seed + i * 7 + (i >> 8));
    return data;
}
uint64_t Load(const std::vector<uint8_t>& data, size_t offset, size_t bytes) {
    uint64_t value = 0;
    std::memcpy(&value, data.data() + offset, bytes);
    return value;
}

// The first read brings the GPU's data back for the whole host page. The others do not fault.
void SynchronizedReads(uint64_t* table) {
    Guest guest(table, false, [](auto& c) {
        oaknut::Label loop;
        c.l(loop);
        c.LDR(X1, X20);
        c.LDR(X2, X21);
        c.SUBS(X19, X19, 1);
        c.B(oaknut::Cond::NE, loop);
    });
    const auto first = Pattern(1), second = Pattern(2);
    guest.pages.Hold(0, first);
    guest.pages.Hold(1, second);
    CpuThreadContext context{};
    context.r[19] = 1000; context.r[20] = Pages; context.r[21] = Pages + PageSize;
    guest.Run(context);
    Check(context.r[1] == Load(first, 0, 8) && context.r[2] == Load(second, 0, 8), "reads see the GPU's data");
    Check(guest.pages.reads == 1 && guest.pages.downloads == 2, "one fault synchronizes the host page");
    Check(guest.process.thunks.empty(), "no thunk for a host page that opens");
    std::puts("PASS: a read synchronizes the GPU's pages, then the host page stays open");
}

// Every kind of load the read thunk takes, with flags alive across them.
void ReadThunks(uint64_t* table) {
    constexpr size_t Sites = 11, At = 0x100;
    Guest guest(table, true, [](auto& c) {
        oaknut::Label loop;
        c.l(loop);
        c.SUBS(X19, X19, 1);
        c.LDRB(W1, X20, 1);
        c.LDRH(W2, X20, 2);
        c.LDR(W3, X20, 4);
        c.LDR(X4, X20, 8);
        c.LDUR(X5, X20, -8);
        c.LDR(X6, X20, X21);
        c.LDP(X7, X8, X20, 16);
        c.LDR(D1, X20, 0x20);
        c.LDR(S2, X20, 0x28);
        c.MOV(X9, X20);
        c.LDR(X9, X9, 0x30); // the destination is the base
        c.LDR(X0, X20, 0x38); // the scratch register of most thunks
        c.B(oaknut::Cond::NE, loop);
    });
    CpuThreadContext context{};
    const auto run = [&](const std::vector<uint8_t>& data) {
        context.r[19] = 1000; context.r[20] = Pages + At; context.r[21] = 0x40;
        context.v[1][1] = context.v[2][1] = ~0ULL;
        guest.Run(context);
        const auto at = [&](size_t offset, size_t bytes) { return Load(data, At + offset, bytes); };
        Check(context.r[1] == at(1, 1) && context.r[2] == at(2, 2) && context.r[3] == at(4, 4) && context.r[4] == at(8, 8), "sized loads");
        Check(context.r[5] == Load(data, At - 8, 8) && context.r[6] == at(0x40, 8), "unscaled and indexed loads");
        Check(context.r[7] == at(16, 8) && context.r[8] == at(24, 8), "pair load");
        Check(context.v[1][0] == at(0x20, 8) && context.v[2][0] == at(0x28, 4) && !context.v[1][1] && !context.v[2][1], "vector loads");
        Check(context.r[9] == at(0x30, 8) && context.r[0] == at(0x38, 8), "loads over the base and the scratch register");
        Check(context.r[19] == 0 && context.r[20] == Pages + At && context.r[21] == 0x40, "flags and operands preserved");
    };
    const auto first = Pattern(3), second = Pattern(4);
    guest.pages.Hold(0, first);
    run(first);
    Check(guest.process.thunks.size() == Sites && guest.BranchesInstalled() == Sites, "each load has its thunk");
    Check(guest.pages.reads == Sites && guest.pages.downloads == 1, "a load with its thunk does not fault");
    // The thunks must notice that the GPU has new data.
    guest.pages.Hold(0, second);
    run(second);
    Check(guest.pages.downloads == 2 && guest.pages.reads == Sites + 1, "a thunk asks for the GPU's new data once");
    Check(guest.process.thunks.size() == Sites, "no other thunk");
    std::printf("PASS: %zu kinds of loads through dynamic thunks, and new GPU data seen by them\n", Sites);
}

// A load on two guest pages, both held: canonical pages need not be contiguous, so it is never native.
void PageCrossingRead(uint64_t* table) {
    Guest guest(table, true, [](auto& c) { c.LDR(X1, X20); c.LDR(X2, X20); });
    const auto first = Pattern(5), second = Pattern(6);
    guest.pages.Hold(0, first);
    guest.pages.Hold(1, second);
    CpuThreadContext context{};
    context.r[20] = Pages + PageSize - 4;
    guest.Run(context);
    const uint64_t expected = Load(first, PageSize - 4, 4) | Load(second, 0, 4) << 32;
    Check(context.r[1] == expected && context.r[2] == expected, "both pages synchronized");
    Check(guest.pages.downloads == 2, "each page brought back once");
    std::puts("PASS: load across two pages the GPU holds");
}

void StoreThunks(uint64_t* table) {
    constexpr size_t Sites = 10, At = 0x200;
    Guest guest(table, true, [](auto& c) {
        oaknut::Label loop;
        c.l(loop);
        c.SUBS(X19, X19, 1);
        c.STRB(W1, X20, 1);
        c.STRH(W1, X20, 2);
        c.STR(W1, X20, 4);
        c.STR(X1, X20, 8);
        c.STR(XZR, X20, 16);
        c.STP(X1, X2, X20, 24);
        c.STR(D1, X20, 40);
        c.STR(D1, X20, X21);
        c.STP(Q1, Q2, X20, 64);
        c.DC(oaknut::DcOp::CVAC, X22);
        c.B(oaknut::Cond::NE, loop);
    });
    auto expected = Pattern(7);
    guest.pages.Hold(0, expected);
    guest.pages.Hold(1, Pattern(8));
    CpuThreadContext context{};
    context.r[1] = 0x1122334455667788; context.r[2] = 0x99aabbccddeeff00;
    context.v[1][0] = 0x0123456789abcdef; context.v[1][1] = 0xfedcba9876543210;
    context.v[2][0] = 0x0f1e2d3c4b5a6978; context.v[2][1] = 0x8796a5b4c3d2e1f0;
    const auto run = [&] {
        context.r[0] = 0x5555; context.r[19] = 1000; context.r[20] = Pages + At; context.r[21] = 0x80; context.r[22] = Pages + PageSize;
        guest.Run(context);
        Check(context.r[0] == 0x5555 && context.r[19] == 0 && context.r[20] == Pages + At && context.r[21] == 0x80, "flags and registers preserved");
        Check(!std::memcmp(guest.pages.canonical, expected.data(), PageSize), "stores land over the GPU's data, and nowhere else");
    };
    const auto put = [&](size_t offset, const void* value, size_t bytes) { std::memcpy(expected.data() + At + offset, value, bytes); };
    const uint64_t zero = 0;
    put(1, &context.r[1], 1); put(2, &context.r[1], 2); put(4, &context.r[1], 4); put(8, &context.r[1], 8);
    put(16, &zero, 8); put(24, &context.r[1], 16); put(40, &context.v[1], 8); put(0x80, &context.v[1], 8); put(64, &context.v[1], 32);
    run();
    Check(guest.process.thunks.size() == Sites && guest.BranchesInstalled() == Sites, "each store has its thunk");
    Check(guest.pages.write_leases == 1 && guest.pages.downloads == 1, "one write lease for the page");
    Check(!guest.pages.pending[1].empty(), "cache maintenance does not touch the GPU's page");
    Check(guest.process.memory.faults == 0, "no store emulated");
    // The GPU cache protects the page again: the next store must report it.
    guest.pages.Revoke(0, TrackedHostPage::Writable);
    run();
    Check(guest.pages.write_leases == 2, "a new lease after the GPU took the page back");
    std::printf("PASS: %zu kinds of stores through dynamic thunks, one report per write lease\n", Sites);
}

// Stops a thunk at each of its instructions in turn. Before it resumes, the page moves to other memory
// and another core writes to it: an access not done yet must see that, one already done must not run again.
void InterruptEachInstruction(uint64_t* table, const char* name, bool store, bool vector,
                              const std::function<void(oaknut::VectorCodeGenerator&)>& access) {
    constexpr uint64_t At = 0x108, Before = 0x1111111111111111, Other = 0x2222222222222222, Stored = 0x3333333333333333;
    Guest guest(table, true, access);
    auto& pages = guest.pages;
    const std::vector<uint8_t*> backings{pages.canonical, MapGuest(Pages + TrackedHostPage::HostSize, TrackedHostPage::HostSize, VM_PROT_NONE)};
    const auto value = [&] { uint64_t v; std::memcpy(&v, pages.canonical + At, 8); return v; };
    const auto start = [&](uint64_t access_bits) {
        pages.canonical = backings[0];
        pages.Entry(Pages).store((reinterpret_cast<uint64_t>(backings[0]) - Pages) | access_bits);
        for (auto* backing : backings) std::memcpy(backing + At, &Before, 8);
        CpuThreadContext context{};
        context.pc = Text + 0x80; context.sp = Stack;
        context.r[0] = 0x5555; context.r[20] = Pages + At - 8;
        context.r[1] = context.v[1][0] = store ? Stored : 0;
        return context;
    };
    // Installs the thunk.
    auto context = start(3);
    Check(guest.Resume(context) == CpuHaltReason::SupervisorCall && guest.process.thunks.size() == 1, name);
    const uint64_t thunk = guest.process.thunks.begin()->second, end = guest.process.arena_cursor;
    uint64_t exit = thunk;
    while (!IsBranch(guest.Code(exit))) exit += 4;
    size_t stops = 0;
    for (const uint64_t access_bits : {uint64_t(3), store ? uint64_t(1) : uint64_t(0)})
        for (uint64_t pc = thunk; pc < end; pc += 4) {
            const uint32_t original = guest.Code(pc);
            if (original == 0) break; // padding
            if (IsPrivateTrap(original)) { pc += 12; continue; } // followed by the access it stands for
            context = start(access_bits);
            guest.SetCode(pc, 0xD4200000); // brk #0
            auto reason = guest.Resume(context);
            guest.SetCode(pc, original);
            const bool stopped = reason != CpuHaltReason::SupervisorCall;
            // Not all instructions are on the way.
            const bool done = !stopped || pc == exit - 4 || pc == exit;
            if (stopped) {
                Check(reason == CpuHaltReason::PrefetchAbort, "stop in the thunk");
                ++stops;
                pages.canonical = backings[1];
                pages.Entry(Pages).store((reinterpret_cast<uint64_t>(backings[1]) - Pages) | (pages.Entry(Pages).load() & 3));
                std::memcpy(pages.canonical + At, &Other, 8);
                Check(guest.Resume(context) == CpuHaltReason::SupervisorCall, "resume in the thunk");
            }
            if (store) {
                Check(value() == (done && stopped ? Other : Stored), "store done once, on the page's current memory");
            } else {
                Check((vector ? context.v[1][0] : context.r[1]) == (done ? Before : Other), "load done once, from the page's current memory");
            }
            Check(context.sp == Stack && context.r[0] == 0x5555 && context.r[20] == Pages + At - 8, "sp, base and scratch register");
            if (store) Check(context.r[1] == Stored && context.v[1][0] == Stored, "stored registers");
        }
    Check(stops > 20, "stops on the native path and on the slow one");
    std::printf("PASS: %s stopped at %zu instructions of its thunk, page moved and written meanwhile\n", name, stops);
}

// Interrupts at random, on 4 cores, while the GPU keeps taking the pages back.
void InterruptedThunks(uint64_t* table) {
    constexpr uint64_t Iterations = 10000000;
    Guest guest(table, true, [](auto& c) {
        oaknut::Label loop;
        c.l(loop);
        c.LDR(X8, X20);
        c.ADD(X8, X8, 1);
        c.STR(X8, X20);
        c.SUBS(X19, X19, 1);
        c.B(oaknut::Cond::NE, loop);
    });
    std::vector<std::unique_ptr<CoreState>> cores;
    for (size_t i = 0; i < 4; ++i) cores.push_back(std::make_unique<CoreState>(guest.system, guest.process, i));
    const auto counter = [](size_t i) { return Pages + (i % 3) * PageSize + 0x80 * i; };
    std::atomic<uint64_t> interrupted{}, in_thunk{};
    std::atomic<bool> done{};
    std::vector<std::thread> workers;
    for (size_t i = 0; i < cores.size(); ++i) workers.emplace_back([&, i] {
        auto& core = *cores[i];
        core.cpu.Initialize();
        Thread thread;
        thread.process = &guest.process;
        thread.context.pc = Text + 0x80;
        thread.context.sp = Stack - i * 0x10000;
        const uint64_t sp = thread.context.sp;
        thread.context.r[0] = 0x11223344 + i;
        thread.context.r[19] = Iterations;
        thread.context.r[20] = counter(i);
        for (;;) {
            core.cpu.SetContext(thread.context);
            { std::scoped_lock lock(core.guard); core.current = &thread; core.cpu.LockThread(&thread); }
            const auto reason = core.cpu.RunThread(&thread);
            core.cpu.UnlockThread(&thread);
            { std::scoped_lock lock(core.guard); core.current = nullptr; }
            core.cpu.GetContext(thread.context);
            if (HasHaltReason(reason, CpuHaltReason::SupervisorCall)) break;
            Check(HasHaltReason(reason, CpuHaltReason::BreakLoop), "halt reason");
            ++interrupted;
            in_thunk += thread.context.pc >= Arena && thread.context.pc < Arena + ArenaSize;
        }
        Check(thread.context.sp == sp && thread.context.r[0] == 0x11223344 + i && thread.context.r[19] == 0, "registers and sp preserved");
    });
    std::thread gpu([&] {
        for (size_t n = 0; !done; ++n) {
            guest.pages.Revoke(n % 3, n % 2 ? TrackedHostPage::Writable : TrackedHostPage::Readable | TrackedHostPage::Writable);
            for (auto& core : cores) {
                std::scoped_lock lock(core->guard);
                if (core->current) core->cpu.SignalInterrupt(core->current);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });
    for (auto& worker : workers) worker.join();
    done = true;
    gpu.join();
    for (size_t i = 0; i < cores.size(); ++i) {
        uint64_t value;
        std::memcpy(&value, guest.pages.canonical + (counter(i) - Pages), 8);
        Check(value == Iterations, "no update lost");
    }
    Check(in_thunk != 0, "interrupts inside the thunks");
    std::printf("PASS: 4 cores, %llu interrupts, %llu inside a thunk, %llu write leases, no update lost\n",
                static_cast<unsigned long long>(interrupted.load()), static_cast<unsigned long long>(in_thunk.load()),
                static_cast<unsigned long long>(guest.pages.write_leases.load()));
}
}

int main() {
    Check(mmap(reinterpret_cast<void*>(Base), Size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON, -1, 0) == reinterpret_cast<void*>(Base), "guest mapping");
    uint64_t* const table = NewTable();
    SynchronizedReads(table);
    ReadThunks(table);
    PageCrossingRead(table);
    StoreThunks(table);
    InterruptEachInstruction(table, "LDR X", false, false, [](auto& c) { c.LDR(X1, X20, 8); });
    InterruptEachInstruction(table, "LDR D", false, true, [](auto& c) { c.LDR(D1, X20, 8); });
    InterruptEachInstruction(table, "STR X", true, false, [](auto& c) { c.STR(X1, X20, 8); });
    InterruptEachInstruction(table, "STR D", true, true, [](auto& c) { c.STR(D1, X20, 8); });
    InterruptedThunks(table);
}
