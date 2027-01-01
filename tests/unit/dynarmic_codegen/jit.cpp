// SPDX-License-Identifier: GPL-2.0-or-later
// Guest programs through the code the JIT emits for returns, pairs of vector registers, barriers,
// masks, linked blocks and exclusive accesses, on x64 and on ARM.

#include "cpu_halt_reason.h"
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

namespace {
using namespace Dynarmic;
using namespace Dynarmic::A64;

constexpr std::uint32_t SVC_0 = 0xD4000001;
constexpr std::uint32_t N_FLAG = 0x80000000;
constexpr std::uint32_t Z_FLAG = 0x40000000;

void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

using Program = std::vector<std::uint32_t>;

const Program RECURSION{
    0x94000002, // bl    f
    SVC_0,
    0xB40000C0, // f: cbz x0, end
    0xF81F0FFE, // str   x30, [sp, #-16]!
    0xD1000400, // sub   x0, x0, #1
    0x97FFFFFD, // bl    f
    0xF84107FE, // ldr   x30, [sp], #16
    0x91000421, // add   x1, x1, #1
    0xD65F03C0, // end: ret
};

const Program PAIRS{
    0x2D400400, // ldp   s0, s1, [x0]
    0xD50339BF, // dmb   ishld
    0x6DC08C02, // ldp   d2, d3, [x0, #8]!
    0x1E632844, // fadd  d4, d2, d3
    0x6D020804, // stp   d4, d2, [x0, #32]
    0xD5033ABF, // dmb   ishst
    0x2D060C00, // stp   s0, s3, [x0, #48]
    0xD5033BBF, // dmb   ish
    0x2CC21805, // ldp   s5, s6, [x0], #16
    0x9E670027, // fmov  d7, x1
    0x6D031407, // stp   d7, d5, [x0, #48]
    SVC_0,
};

const Program MASKS{
    0x92407C22, // and   x2, x1, #0xffffffff
    0x92407823, // and   x3, x1, #0x7fffffff
    0x927C6C24, // and   x4, x1, #0xfffffff0
    0x92401C25, // and   x5, x1, #0xff
    0x92403C26, // and   x6, x1, #0xffff
    0x92610027, // and   x7, x1, #0x80000000
    0x92607C28, // and   x8, x1, #0xffffffff00000000
    0x927CEC29, // and   x9, x1, #0xfffffffffffffff0
    0x12103C2A, // and   w10, w1, #0xffff0000
    0xF2407C2B, // ands  x11, x1, #0xffffffff
    0xD53B420C, // mrs   x12, nzcv
    0xF261002D, // ands  x13, x1, #0x80000000
    0xD53B420E, // mrs   x14, nzcv
    0x7201002F, // ands  w15, w1, #0x80000000
    0xD53B4210, // mrs   x16, nzcv
    SVC_0,
};

constexpr std::size_t LINKED_ADD = 3;
const Program LINKED_BLOCKS{
    0x91000400, // loop: add x0, x0, #1
    0x14000002, // b     next
    0xD4000021, // svc   #1
    0x91002800, // next: add x0, x0, #10
    0xF1000421, // subs  x1, x1, #1
    0x54FFFF61, // b.ne  loop
    SVC_0,
};

const Program INCREMENT{
    0xC85F7C01, // loop: ldxr x1, [x0]
    0x91000421, // add   x1, x1, #1
    0xC8027C01, // stxr  w2, x1, [x0]
    0x35FFFFA2, // cbnz  w2, loop
    0x885FFCA4, // second: ldaxr w4, [x5]
    0x11000484, // add   w4, w4, #1
    0x8802FCA4, // stlxr w2, w4, [x5]
    0x35FFFFA2, // cbnz  w2, second
    0xC87F1D06, // third: ldxp x6, x7, [x8]
    0x910004C6, // add   x6, x6, #1
    0xD10004E7, // sub   x7, x7, #1
    0xC8221D06, // stxp  w2, x6, x7, [x8]
    0x35FFFF82, // cbnz  w2, third
    0xF1000463, // subs  x3, x3, #1
    0x54FFFE41, // b.ne  loop
    SVC_0,
};

const Program UNPAIRED{
    0xC85F7C01, // ldxr  x1, [x0]
    0xC8027CA1, // stxr  w2, x1, [x5]   another address
    0xC8037C01, // stxr  w3, x1, [x0]   nothing reserved any more
    0xC85F7C01, // ldxr  x1, [x0]
    0xD5033F5F, // clrex
    0xC8047C01, // stxr  w4, x1, [x0]
    SVC_0,
};

constexpr std::uint64_t RETURN_LOOP = 12;
constexpr std::uint64_t BRANCH_LOOP = 20;
/// Calls itself x0 times, which leaves only the address of `loop` in the return stack.
const Program ENDLESS{
    0xB4000080, // f: cbz x0, end
    0xD1000400, // sub   x0, x0, #1
    0x97FFFFFE, // bl    f
    0xF9400041, // loop: ldr x1, [x2]
    0xD65F03C0, // end: ret
    0xF9400041, // other: ldr x1, [x2]
    0xD61F0060, // br    x3
};

constexpr std::uint32_t RETURN_LOOP_A32 = 16;
const Program ENDLESS_A32{
    0xE3500000, // f: cmp r0, #0
    0x0A000002, // beq   end
    0xE2400001, // sub   r0, r0, #1
    0xEBFFFFFB, // bl    f
    0xE5921000, // loop: ldr r1, [r2]
    0xE12FFF1E, // end: bx lr
};

/// Guest addresses are offsets in the data; code is at 0 in its own space.
struct Environment final : UserCallbacks {
    Jit* jit{};
    Program code;
    std::uint8_t* data{};
    bool stopped{};

    template <typename T>
    T Read(VAddr address) const {
        if constexpr (sizeof(T) <= 8) {
            return std::atomic_ref<T>{*reinterpret_cast<T*>(data + address)}.load();
        } else {
            T value;
            // Halves written by another core show in the compare-and-swap that follows
            value[0] = Read<std::uint64_t>(address);
            value[1] = Read<std::uint64_t>(address + 8);
            return value;
        }
    }
    template <typename T>
    void Write(VAddr address, T value) {
        std::memcpy(data + address, &value, sizeof(T));
    }
    template <typename T>
    bool Exchange(VAddr address, T value, T expected) {
        return std::atomic_ref<T>{*reinterpret_cast<T*>(data + address)}.compare_exchange_strong(
            expected, value);
    }

    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override {
        const std::size_t index = address / 4;
        return index < code.size() ? code[index] : SVC_0;
    }
    std::uint8_t MemoryRead8(VAddr a) override { return Read<std::uint8_t>(a); }
    std::uint16_t MemoryRead16(VAddr a) override { return Read<std::uint16_t>(a); }
    std::uint32_t MemoryRead32(VAddr a) override { return Read<std::uint32_t>(a); }
    std::uint64_t MemoryRead64(VAddr a) override { return Read<std::uint64_t>(a); }
    Vector MemoryRead128(VAddr a) override { return Read<Vector>(a); }
    void MemoryWrite8(VAddr a, std::uint8_t v) override { Write(a, v); }
    void MemoryWrite16(VAddr a, std::uint16_t v) override { Write(a, v); }
    void MemoryWrite32(VAddr a, std::uint32_t v) override { Write(a, v); }
    void MemoryWrite64(VAddr a, std::uint64_t v) override { Write(a, v); }
    void MemoryWrite128(VAddr a, Vector v) override { Write(a, v); }
    bool MemoryWriteExclusive32(VAddr a, std::uint32_t v, std::uint32_t e) override {
        return Exchange(a, v, e);
    }
    bool MemoryWriteExclusive64(VAddr a, std::uint64_t v, std::uint64_t e) override {
        return Exchange(a, v, e);
    }
    bool MemoryWriteExclusive128(VAddr a, Vector v, Vector e) override {
        // Every core pairs this address with a lock of its own
        while (pair_lock.test_and_set(std::memory_order_acquire)) {
        }
        const bool same = Read<Vector>(a) == e;
        if (same) {
            std::atomic_ref<std::uint64_t>{*reinterpret_cast<std::uint64_t*>(data + a)}.store(v[0]);
            std::atomic_ref<std::uint64_t>{*reinterpret_cast<std::uint64_t*>(data + a + 8)}.store(
                v[1]);
        }
        pair_lock.clear(std::memory_order_release);
        return same;
    }
    void InterpreterFallback(VAddr, std::size_t) override {
        Require(false, "unexpected interpreter fallback");
    }
    void CallSVC(std::uint32_t number) override {
        Require(number == 0, "a branch went to the wrong place");
        stopped = true;
        jit->HaltExecution(CpuHaltReason::SupervisorCall);
    }
    void ExceptionRaised(VAddr, Exception) override { Require(false, "unexpected exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }

    static inline std::atomic_flag pair_lock;
};

/// Runs guest code that never ends by itself: it stops at the first read, or when its time is up.
struct EndlessEnvironment final : UserCallbacks {
    Jit* jit{};
    bool halt_on_read{};
    std::uint64_t ticks{};

    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override {
        return address / 4 < ENDLESS.size() ? ENDLESS[address / 4] : SVC_0;
    }
    std::uint64_t MemoryRead64(VAddr) override {
        if (halt_on_read) {
            jit->HaltExecution(CpuHaltReason::BreakLoop);
        }
        return 0;
    }
    std::uint8_t MemoryRead8(VAddr) override { std::abort(); }
    std::uint16_t MemoryRead16(VAddr) override { std::abort(); }
    std::uint32_t MemoryRead32(VAddr) override { std::abort(); }
    Vector MemoryRead128(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr, std::uint32_t) override { std::abort(); }
    void MemoryWrite64(VAddr, std::uint64_t) override { std::abort(); }
    void MemoryWrite128(VAddr, Vector) override { std::abort(); }
    void InterpreterFallback(VAddr, std::size_t) override { std::abort(); }
    void CallSVC(std::uint32_t) override { std::abort(); }
    void ExceptionRaised(VAddr, Exception) override { std::abort(); }
    void AddTicks(std::uint64_t used) override { ticks -= std::min(ticks, used); }
    std::uint64_t GetTicksRemaining() override { return ticks; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

struct EndlessEnvironment32 final : A32::UserCallbacks {
    using Address = A32::VAddr;
    A32::Jit* jit{};
    bool halt_on_read{};
    std::uint64_t ticks{};

    std::optional<std::uint32_t> MemoryReadCode(Address address) override {
        return address / 4 < ENDLESS_A32.size() ? ENDLESS_A32[address / 4] : 0xEF000000;
    }
    std::uint32_t MemoryRead32(Address) override {
        if (halt_on_read) {
            jit->HaltExecution(CpuHaltReason::BreakLoop);
        }
        return 0;
    }
    std::uint8_t MemoryRead8(Address) override { std::abort(); }
    std::uint16_t MemoryRead16(Address) override { std::abort(); }
    std::uint64_t MemoryRead64(Address) override { std::abort(); }
    void MemoryWrite8(Address, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(Address, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(Address, std::uint32_t) override { std::abort(); }
    void MemoryWrite64(Address, std::uint64_t) override { std::abort(); }
    void InterpreterFallback(Address, std::size_t) override { std::abort(); }
    void CallSVC(std::uint32_t) override { std::abort(); }
    void ExceptionRaised(Address, A32::Exception) override { std::abort(); }
    void AddTicks(std::uint64_t used) override { ticks -= std::min(ticks, used); }
    std::uint64_t GetTicksRemaining() override { return ticks; }
};

/// Ends the test when the code under test does not come back.
class Watchdog {
public:
    explicit Watchdog(const char* message)
        : thread([this, message] {
              for (int i = 0; i < 1000 && !done; ++i) {
                  std::this_thread::sleep_for(std::chrono::milliseconds{10});
              }
              if (!done) {
                  std::fprintf(stderr, "FAIL: %s\n", message);
                  std::_Exit(1);
              }
          }) {}
    ~Watchdog() {
        done = true;
        thread.join();
    }

private:
    std::atomic<bool> done{};
    std::thread thread;
};

class Cpu {
public:
    Cpu(Program code, std::uint8_t* data, ExclusiveMonitor* monitor = nullptr,
        std::size_t processor_id = 0, bool local_monitor = false) {
        env.code = std::move(code);
        env.data = data;
        UserConfig config{};
        config.callbacks = &env;
        config.global_monitor = monitor;
        config.processor_id = processor_id;
        config.code_cache_size = 64 * 1024 * 1024;
        if (local_monitor) {
            config.unsafe_optimizations = true;
            config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        jit.emplace(config);
        env.jit = &*jit;
    }

    void Run() {
        env.stopped = false;
        jit->SetPC(0);
        while (!env.stopped) {
            jit->Run();
        }
        jit->ClearHalt(CpuHaltReason::SupervisorCall);
    }

    Environment env;
    std::optional<Jit> jit;
};

void TestReturns() {
    // Deeper than any return stack: the calls it lost must still return
    std::vector<std::uint8_t> stack(64 * 1024);
    Cpu cpu(RECURSION, stack.data());
    for (std::uint64_t depth = 0; depth < 200; ++depth) {
        for (int repeat = 0; repeat < 3; ++repeat) {
            cpu.jit->SetSP(stack.size());
            cpu.jit->SetRegister(0, depth);
            cpu.jit->SetRegister(1, 0);
            cpu.Run();
            Require(cpu.jit->GetRegister(1) == depth && cpu.jit->GetSP() == stack.size(),
                    "a nested call did not return to its caller");
        }
    }
}

void TestEndlessLoops() {
    for (const bool count_cycles : {false, true}) {
        const Watchdog watchdog(count_cycles ? "a loop of returns ran past its time"
                                             : "a loop of returns ignored a halt");
        EndlessEnvironment env;
        env.halt_on_read = !count_cycles;
        UserConfig config{};
        config.callbacks = &env;
        config.enable_cycle_counting = count_cycles;
        Jit jit{config};
        env.jit = &jit;
        for (const std::uint64_t depth : {0, 1, 7, 40}) {
            for (const std::uint64_t loop : {RETURN_LOOP, BRANCH_LOOP}) {
                env.ticks = 1000;
                jit.SetRegister(0, depth);
                jit.SetRegister(3, BRANCH_LOOP);
                jit.SetRegister(30, RETURN_LOOP);
                jit.SetPC(loop == RETURN_LOOP ? 0 : loop);
                jit.Run();
                Require(jit.GetPC() == loop, "an endless loop stopped at the wrong place");
            }
        }

        EndlessEnvironment32 env32;
        env32.halt_on_read = !count_cycles;
        A32::UserConfig config32{};
        config32.callbacks = &env32;
        config32.enable_cycle_counting = count_cycles;
        A32::Jit jit32{config32};
        env32.jit = &jit32;
        for (const std::uint32_t depth : {0, 1, 7, 40}) {
            env32.ticks = 1000;
            jit32.Regs()[0] = depth;
            jit32.Regs()[14] = RETURN_LOOP_A32;
            jit32.Regs()[15] = 0;
            jit32.SetCpsr(0x10);
            jit32.Run();
            Require(jit32.Regs()[15] == RETURN_LOOP_A32,
                    "an endless 32-bit loop stopped at the wrong place");
        }
    }
}

void TestPairs() {
    alignas(16) std::array<std::uint8_t, 128> data{};
    const double a = 1.1;
    const double b = -4.3;
    const std::array<std::uint32_t, 2> singles{0x11223344, 0x55667788};
    std::memcpy(data.data(), singles.data(), 8);
    std::memcpy(data.data() + 8, &a, 8);
    std::memcpy(data.data() + 16, &b, 8);
    Cpu cpu(PAIRS, data.data());
    for (std::size_t i = 0; i < 32; ++i) {
        cpu.jit->SetVector(i, {~std::uint64_t{0}, ~std::uint64_t{0}});
    }
    constexpr std::uint64_t PATTERN = 0x0123456789ABCDEF;
    cpu.jit->SetRegister(0, 0);
    cpu.jit->SetRegister(1, PATTERN);
    cpu.Run();

    const std::uint64_t a_bits = std::bit_cast<std::uint64_t>(a);
    const std::uint64_t b_bits = std::bit_cast<std::uint64_t>(b);
    const std::uint64_t sum = std::bit_cast<std::uint64_t>(a + b);
    const std::array<Vector, 8> expected{
        Vector{singles[0], 0}, Vector{singles[1], 0}, Vector{a_bits, 0}, Vector{b_bits, 0},
        Vector{sum, 0}, Vector{a_bits & 0xFFFFFFFF, 0}, Vector{a_bits >> 32, 0},
        Vector{PATTERN, 0}};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        Require(cpu.jit->GetVector(i) == expected[i],
                "a pair load left something else in a vector register");
    }
    const auto at = [&](std::size_t offset) {
        std::uint64_t value;
        std::memcpy(&value, data.data() + offset, 8);
        return value;
    };
    Require(cpu.jit->GetRegister(0) == 24, "ldp wrote back the wrong address");
    Require(at(40) == sum && at(48) == a_bits, "stp d, d wrote the wrong bytes");
    Require(at(56) == (std::uint64_t{singles[0]} | (b_bits & 0xFFFFFFFF) << 32),
            "stp s, s wrote the wrong bytes");
    Require(at(72) == PATTERN && at(80) == (a_bits & 0xFFFFFFFF), "stp after fmov wrote the wrong bytes");
}

void TestMasks() {
    std::array<std::uint8_t, 16> data{};
    Cpu cpu(MASKS, data.data());
    for (const std::uint64_t value :
         {std::uint64_t{0}, ~std::uint64_t{0}, std::uint64_t{0x80000000}, std::uint64_t{1} << 63,
          std::uint64_t{0xFFFFFFFF00000000}, std::uint64_t{0x123456789ABCDEF0},
          std::uint64_t{0xFEDCBA9876543210}}) {
        cpu.jit->SetRegister(1, value);
        cpu.Run();
        const auto check = [&](std::size_t reg, std::uint64_t mask) {
            Require(cpu.jit->GetRegister(reg) == (value & mask), "and with a mask is wrong");
        };
        check(2, 0xFFFFFFFF);
        check(3, 0x7FFFFFFF);
        check(4, 0xFFFFFFF0);
        check(5, 0xFF);
        check(6, 0xFFFF);
        check(7, 0x80000000);
        check(8, 0xFFFFFFFF00000000);
        check(9, 0xFFFFFFFFFFFFFFF0);
        check(10, 0xFFFF0000);
        check(11, 0xFFFFFFFF);
        check(13, 0x80000000);
        check(15, 0x80000000);
        const std::uint32_t low = static_cast<std::uint32_t>(value);
        const std::uint32_t sign = low & 0x80000000;
        // A 64-bit result with these masks is never negative
        Require(cpu.jit->GetRegister(12) == (low == 0 ? Z_FLAG : 0) &&
                    cpu.jit->GetRegister(14) == (sign == 0 ? Z_FLAG : 0) &&
                    cpu.jit->GetRegister(16) == (sign == 0 ? Z_FLAG : N_FLAG),
                "ands with a mask set the wrong flags");
    }
}

void TestLinkedBlocks() {
    std::array<std::uint8_t, 16> data{};
    Cpu cpu(LINKED_BLOCKS, data.data());
    constexpr std::uint64_t LOOPS = 5;
    for (std::uint32_t round = 0; round < 2000; ++round) {
        // Only the second block changes: the first has to follow it to its new code
        const std::uint32_t step = 1 + round % 4000;
        cpu.env.code[LINKED_ADD] = 0x91000000 | step << 10;
        if (round % 97 == 96) {
            cpu.jit->ClearCache();
        } else if (round % 2 == 0) {
            cpu.jit->InvalidateCacheRange(LINKED_ADD * 4, 4);
        } else {
            // The first block as well, on its own before the other
            cpu.jit->InvalidateCacheRange(0, 4);
            cpu.jit->InvalidateCacheRange(LINKED_ADD * 4, 4);
        }
        cpu.jit->SetRegister(0, 0);
        cpu.jit->SetRegister(1, LOOPS);
        cpu.Run();
        Require(cpu.jit->GetRegister(0) == LOOPS * (1 + step),
                "a linked block ran code that was invalidated");
    }
}

void TestExclusives(bool local_monitor) {
    constexpr std::size_t CORES = 4;
    constexpr std::uint64_t LOOPS = 20000;
    alignas(16) std::array<std::uint8_t, 512> data{};
    ExclusiveMonitor monitor{CORES};
    std::vector<std::thread> threads;
    for (std::size_t core = 0; core < CORES; ++core) {
        threads.emplace_back([&, core] {
            Cpu cpu(INCREMENT, data.data(), &monitor, core, local_monitor);
            cpu.jit->SetRegister(0, 0);
            cpu.jit->SetRegister(3, LOOPS);
            cpu.jit->SetRegister(5, 128);
            cpu.jit->SetRegister(8, 256);
            cpu.Run();
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    const auto at = [&](std::size_t offset) {
        std::uint64_t value;
        std::memcpy(&value, data.data() + offset, 8);
        return value;
    };
    constexpr std::uint64_t TOTAL = CORES * LOOPS;
    Require(at(0) == TOTAL && at(128) == TOTAL && at(256) == TOTAL && at(264) == 0 - TOTAL,
            "an exclusive write was lost");

    Cpu cpu(UNPAIRED, data.data(), &monitor, 0, local_monitor);
    cpu.jit->SetRegister(0, 0);
    cpu.jit->SetRegister(5, 128);
    cpu.Run();
    Require(cpu.jit->GetRegister(2) == 1 && cpu.jit->GetRegister(3) == 1 &&
                cpu.jit->GetRegister(4) == 1,
            "an exclusive write without its reservation succeeded");
}
} // namespace

int main() {
    TestReturns();
    TestEndlessLoops();
    TestPairs();
    TestMasks();
    TestLinkedBlocks();
    TestExclusives(false);
    TestExclusives(true);
    std::puts("dynarmic codegen tests passed");
    return 0;
}
