// SPDX-License-Identifier: GPL-2.0-or-later
// AArch64 loops. Each sample enters the x64 JIT once, after compilation.
#include "dynarmic/interface/A64/a64.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
using namespace Dynarmic::A64;
using namespace std::chrono;
constexpr std::uint32_t Svc = 0xd4000001;
constexpr std::uint32_t Sub = 0xd1000400; // sub x0,x0,#1
constexpr std::uint32_t Br1 = 0xd61f0020;
constexpr std::uint32_t Br2 = 0xd61f0040;
constexpr VAddr FarPC = (VAddr{1} << 32) + 0x2000;
constexpr std::uint32_t Clz = 0x6ea04820; // clz v0.4s,v1.4s
constexpr std::uint32_t Srshl = 0x4ea25420; // srshl v0.4s,v1.4s,v2.4s

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", message);
        std::exit(1);
    }
}

struct Environment final : UserCallbacks {
    std::map<VAddr, std::uint32_t> code;
    std::array<std::uint8_t, 4 * 4096> memory{};
    std::array<std::uint8_t, 6> dirty{};
    size_t compilations{}, stops{};
    std::vector<std::pair<VAddr, std::uint64_t>> writes;
    Jit* jit{};
    void Put(VAddr pc, std::initializer_list<std::uint32_t> ops) {
        for (std::uint32_t op : ops) {
            code[pc] = op;
            pc += 4;
        }
    }
    void Loop(VAddr pc, std::initializer_list<std::uint32_t> body) {
        Put(pc, body);
        const std::uint32_t n = static_cast<std::uint32_t>(body.size() + 1);
        Put(pc + body.size() * 4, {Sub, 0xb5000000U | ((-n & 0x7ffff) << 5), Svc}); // cbnz x0,pc
    }
    std::optional<std::uint32_t> MemoryReadCode(VAddr addr) override {
        Check(code.count(addr) != 0, "unexpected guest PC");
        return code.at(addr);
    }
    void OnCompilation(bool begin) override { compilations += begin; }
    void CallSVC(std::uint32_t) override {
        ++stops;
        jit->HaltExecution(CpuHaltReason::SupervisorCall);
    }
    void InterpreterFallback(VAddr, size_t) override { Check(false, "interpreter fallback"); }
    void ExceptionRaised(VAddr, Exception) override { Check(false, "guest exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
    std::uint8_t MemoryRead8(VAddr) override { std::abort(); }
    std::uint16_t MemoryRead16(VAddr) override { std::abort(); }
    std::uint32_t MemoryRead32(VAddr) override { std::abort(); }
    std::uint64_t MemoryRead64(VAddr) override { std::abort(); }
    Vector MemoryRead128(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr addr, std::uint32_t x) override { writes.emplace_back(addr, x); }
    void MemoryWrite64(VAddr addr, std::uint64_t x) override { writes.emplace_back(addr, x); }
    void MemoryWrite128(VAddr, Vector) override { std::abort(); }

    void Run(VAddr pc, size_t count) {
        const size_t previous = stops;
        jit->SetPC(pc);
        jit->SetRegister(0, count);
        jit->ClearHalt(CpuHaltReason::SupervisorCall);
        jit->Run();
        Check(stops == previous + 1 && jit->GetRegister(0) == 0, "loop termination");
    }

    void Measure(const char* label, VAddr pc, size_t count = 100000) {
        Run(pc, 4);
        const size_t initial = compilations;
        std::array<double, 9> ns{};
        for (double& sample : ns) {
            const steady_clock::time_point start = steady_clock::now();
            Run(pc, count);
            sample = duration<double, std::nano>(steady_clock::now() - start).count() / count;
        }
        Check(compilations == initial, "recompiled during hot loop");
        std::sort(ns.begin(), ns.end());
        std::printf("%-20s %.3f ns/iteration\n", label, ns[4]);
    }
};

template <typename T>
void CheckShifts(Environment& e, VAddr pc) {
    using U = std::make_unsigned_t<T>;
    using Lanes = std::array<U, 16 / sizeof(U)>;
    constexpr int width = 8 * sizeof(T);
    std::mt19937_64 rng{551};
    for (unsigned i = 0; i < 2048; ++i) {
        Lanes data{}, shifts{}, expected{};
        for (size_t j = 0; j < data.size(); ++j) {
            constexpr U top = U{1} << (width - 1);
            constexpr std::array<U, 6> boundaries{0, 1, static_cast<U>(top - 1), top,
                                                  static_cast<U>(top + 1), static_cast<U>(~U{0})};
            const U x = data[j] = i < 512 ? static_cast<U>(rng()) : boundaries[i / 256 - 2];
            shifts[j] = static_cast<U>((rng() & ~255ULL) | ((i + j) & 255));
            const int s = static_cast<std::int8_t>(shifts[j]);
            if (s >= 0) {
                expected[j] = s < width ? static_cast<U>(std::uint64_t{x} << s) : 0;
            } else if (-s <= width) {
                const U round = (x >> (-s - 1)) & 1;
                if (-s == width) {
                    expected[j] = std::is_unsigned_v<T> ? round : 0;
                } else {
                    expected[j] = static_cast<U>((static_cast<T>(x) >> -s) + round);
                }
            }
        }
        e.jit->SetVector(1, std::bit_cast<Vector>(data));
        e.jit->SetVector(2, std::bit_cast<Vector>(shifts));
        e.Run(pc, 0);
        Check(e.jit->GetVector(0) == std::bit_cast<Vector>(expected), "NEON rounding shift");
    }
}

// The block after MSR FPCR runs with the new rounding mode, whichever mode was compiled first, and
// with targets on both sides of the 32-bit immediate limit.
void CheckFpcrAfterMsr() {
    constexpr unsigned Nearest = 0, TowardZero = 0xC00000;
    for (const VAddr pc : {VAddr{0x19000}, VAddr{0x90000000}}) {
        for (const bool nearest_first : {true, false}) {
            Environment e;
            e.Put(pc, {0xd51b4403, 0x1e67c020, Svc}); // msr fpcr,x3 / frinti d0,d1
            UserConfig config{};
            config.callbacks = &e;
            config.enable_cycle_counting = false;
            Jit jit{config};
            e.jit = &jit;
            for (const bool nearest : {nearest_first, !nearest_first, nearest_first}) {
                jit.SetFpcr(0);
                jit.SetRegister(3, nearest ? Nearest : TowardZero);
                jit.SetVector(1, {std::bit_cast<std::uint64_t>(2.75), 0});
                e.Run(pc, 0);
                Check(std::bit_cast<double>(jit.GetVector(0)[0]) == (nearest ? 3.0 : 2.0),
                      "rounding mode after MSR FPCR");
            }
        }
    }
}

void Test(bool benchmark, bool dump, bool limit_neon) {
    Environment e;
    e.Loop(0x1000, {0x910004e7}); // add x7,x7,#1
    e.Put(0x2000, {Sub, 0xb4000040, Br1, Svc}); // cbz x0,exit
    e.Put(FarPC, {Br2});
    e.Put(0x3000, {Br2});
    e.Loop(0x4000, {0xd63f0020}); // blr x1
    e.Put(0x5000, {0xd65f03c0}); // ret
    e.Put(0x6000, {0xd51b4403, 0xd53b4404, Svc}); // msr fpcr,x3 / mrs x4,fpcr
    e.Loop(0x7000, {0xa9011023, 0xa9411825}); // stp x3,x4,[x1,#16] / ldp x5,x6,[x1,#16]
    e.Loop(0x8000, {0xf9000823}); // str x3,[x1,#16]
    e.Loop(0x11000, {0xfd000823, 0xbd001824}); // str d3,[x1,#16] / str s4,[x1,#24]
    e.Loop(0x12000, {0xad011023}); // stp q3,q4,[x1,#32]
    e.Loop(0x9000, {Clz, 0x4ea38401}); // add v1.4s,v0.4s,v3.4s
    e.Loop(0xa000, {Srshl, 0x4ea38401});
    e.Put(0xb000, {Clz, Svc});
    e.Put(0xc000, {Srshl, Svc});
    e.Put(0xd000, {0x6ea25420, Svc});
    e.Put(0xe000, {0x4e625420, Svc});
    e.Put(0xf000, {0x6e625420, Svc});
    e.Put(0x13000, {0x4ee25420, Svc});
    e.Put(0x14000, {0x6ee25420, Svc});
    e.Put(0x16000, {0x4e225420, Svc});
    e.Put(0x17000, {0x6e225420, Svc});
    e.Loop(0x18000, {0x6e225420, 0x4ea38401});
    e.Loop(0x15000, {0x4ee25420, 0x4ea38401});
    e.Loop(0x10000, {0x6e625420, 0x4ea38401});

    UserConfig config{};
    config.callbacks = &e;
    config.enable_cycle_counting = false;
    config.notify_compilation = true;
    config.test_variant = limit_neon ? 2097152 : 0;
    config.fastmem_pointer = e.memory.data();
    config.fastmem_address_space_bits = 64;
    config.silently_mirror_fastmem = false;
    config.write_track_map = e.dirty.data();
    config.write_track_l2_offset = 4;
    config.write_track_l1_offset = 5;
    Jit jit{config};
    e.jit = &jit;
    jit.SetRegister(1, 0x3000);
    jit.SetRegister(2, 0x2000);
    e.Run(0x1000, 100);
    Check(jit.GetRegister(7) == 100, "direct branch");
    e.Run(0x2000, 100);
    if (benchmark) {
        e.Measure("direct", 0x1000);
        e.Measure("indirect", 0x2000);
    }
    jit.SetRegister(1, FarPC);
    e.Run(0x2000, 20);
    if (benchmark) e.Measure("indirect-4GiB", 0x2000, 2000);
    e.Put(FarPC, {0x910004e7, Br2});
    jit.InvalidateCacheRange(FarPC, 4);
    jit.SetRegister(7, 0);
    e.Run(0x2000, 20);
    Check(jit.GetRegister(7) == 19, "stale indirect link");
    jit.SetRegister(1, 0x5000);
    e.Run(0x4000, 100);
    if (benchmark) e.Measure("call-return", 0x4000);
    for (int fpcr : {0x400000, 0x800000, 0}) {
        jit.SetRegister(3, fpcr);
        e.Run(0x6000, 0);
        Check(jit.GetRegister(4) == static_cast<unsigned>(fpcr), "FPCR change");
        const size_t initial = e.compilations;
        e.Run(0x4000, 5);
        Check((e.compilations != initial) == (fpcr != 0), "FPCR dispatch key");
    }
    jit.SetRegister(3, 0x123456789abcdef0ULL);
    jit.SetRegister(4, 0xfedcba9876543210ULL);
    for (unsigned start = 4080; start <= 4096; ++start) {
        e.dirty.fill(0);
        jit.SetRegister(1, start - 16);
        e.Run(0x7000, 1);
        Check(jit.GetRegister(5) == jit.GetRegister(3) && jit.GetRegister(6) == jit.GetRegister(4), "fastmem pair values");
        Check(e.dirty[0] == (start < 4096) && e.dirty[1] == (start + 15 >= 4096) &&
              !e.dirty[2] && !e.dirty[3] && e.dirty[4] && e.dirty[5], "fastmem page marks");
    }
    const Vector d3{0x8877665544332211ULL, 0xabcdef0123456789ULL};
    const Vector d4{0xccbbaa9933221100ULL, 0x123456789abcdef0ULL};
    jit.SetVector(3, d3);
    jit.SetVector(4, d4);
    for (unsigned start = 4064; start <= 4096; ++start) {
        e.dirty.fill(0);
        jit.SetRegister(1, start - 32);
        e.Run(0x12000, 1);
        Check(e.dirty[0] == (start < 4096) && e.dirty[1] == (start + 31 >= 4096) &&
              !e.dirty[2] && !e.dirty[3] && e.dirty[4] && e.dirty[5], "SIMD pair page marks");
        Check(!std::memcmp(e.memory.data() + start, d3.data(), 16) &&
              !std::memcmp(e.memory.data() + start + 16, d4.data(), 16), "SIMD pair contents");
    }
    jit.SetRegister(1, 4096 - 24);
    e.dirty.fill(0);
    e.Run(0x11000, 1);
    Check(!std::memcmp(e.memory.data() + 4088, d3.data(), 8) &&
          !std::memcmp(e.memory.data() + 4096, d4.data(), 4), "SIMD scalar contents");
    Check(e.dirty[0] && e.dirty[1] && e.dirty[4] && e.dirty[5], "SIMD scalar page marks");
    Check(e.writes.empty(), "unexpected memory callback");
    jit.SetRegister(1, 4096);
    if (benchmark) {
        e.Measure("fastmem-xmm", 0x11000);
        e.Measure("fastmem-stp-q", 0x12000);
        e.Measure("fastmem-store", 0x8000);
        e.Measure("fastmem-pair", 0x7000);
    }
    std::mt19937 rng{1207};
    using Words = std::array<std::uint32_t, 4>;
    jit.SetFpsr(0);
    for (unsigned i = 0; i < 1024; ++i) {
        Words input{0, 1U << (i % 32), (1U << (i % 32)) - 1, static_cast<std::uint32_t>(rng())};
        jit.SetVector(1, std::bit_cast<Vector>(input));
        e.Run(0xb000, 0);
        for (std::uint32_t& x : input) x = std::countl_zero(x);
        Check(jit.GetVector(0) == std::bit_cast<Vector>(input), "CLZ");
    }
    Check(jit.GetFpsr() == 0, "integer CLZ changed FPSR");
    CheckShifts<std::int8_t>(e, 0x16000);
    CheckShifts<std::uint8_t>(e, 0x17000);
    CheckShifts<std::int64_t>(e, 0x13000);
    CheckShifts<std::uint64_t>(e, 0x14000);
    CheckShifts<std::int32_t>(e, 0xc000);
    CheckShifts<std::uint32_t>(e, 0xd000);
    CheckShifts<std::int16_t>(e, 0xe000);
    CheckShifts<std::uint16_t>(e, 0xf000);
    if (benchmark) {
        jit.SetVector(2, {0x0605faff00010002, 0xfffc000780fffffd});
        jit.SetVector(3, {0x0123456789abcdef, 0x1213141516171819});
        e.Measure("neon-clz32", 0x9000);
        e.Measure("neon-srshl32", 0xa000);
        e.Measure("neon-urshl16", 0x10000);
        e.Measure("neon-urshl8", 0x18000);
        e.Measure("neon-srshl64", 0x15000);
    }
    // A checked address outside the arena must take the callback, including
    // both widths of a SIMD store. It must not index beyond the tracking map.
    for (bool fastmem : {true, false}) {
        Environment checked;
        checked.Put(0x1000, {0xfd000823, 0xbd001824, Svc});
        UserConfig options = config;
        options.callbacks = &checked;
        options.fastmem_pointer = fastmem ? checked.memory.data() : nullptr;
        options.fastmem_address_space_bits = 14;
        options.write_track_map = checked.dirty.data();
        Jit other{options};
        checked.jit = &other;
        other.SetRegister(1, checked.memory.size());
        other.SetVector(3, d3);
        other.SetVector(4, d4);
        checked.Run(0x1000, 0);
        Check(checked.writes.size() == 2 &&
              checked.writes[0].first == checked.memory.size() + 16 && checked.writes[0].second == d3[0] &&
              checked.writes[1].first == checked.memory.size() + 24 && checked.writes[1].second == 0x33221100,
              "checked SIMD fallback addresses and values");
        Check(checked.dirty == decltype(checked.dirty){}, "callback outside the tracking map");
        if (fastmem) {
            // The final store in the group takes the slow path. Its return
            // must still mark the preceding in-range store on the last page.
            checked.writes.clear();
            const size_t end = checked.memory.size();
            other.SetRegister(1, end - 24);
            checked.Run(0x1000, 0);
            Check(!std::memcmp(checked.memory.data() + end - 8, d3.data(), 8), "last direct store");
            Check(checked.writes.size() == 1 && checked.writes[0].first == end &&
                  checked.writes[0].second == 0x33221100, "final store callback");
            Check(checked.dirty == decltype(checked.dirty){0, 0, 0, 1, 1, 1}, "mixed group page marks");
        }
    }
    if (dump) {
        for (VAddr pc : {0x8000, 0x9000, 0xa000, 0x10000, 0x15000, 0x18000}) e.Run(pc, 2);
        for (const std::string& line : jit.Disassemble()) std::puts(line.c_str());
    }
}
} // namespace

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    const bool limit_neon = argc > 2 && std::string_view{argv[2]} == "--neon-max-avx2";
    if (argc > 3 || (argc > 2 && !limit_neon) ||
        (argc > 1 && mode != "--benchmark" && mode != "--dump")) {
        std::fputs("Usage: test_dynarmic_hot [--benchmark|--dump] [--neon-max-avx2]\n", stderr);
        return 2;
    }
    CheckFpcrAfterMsr();
    Test(mode == "--benchmark", mode == "--dump", limit_neon);
}
