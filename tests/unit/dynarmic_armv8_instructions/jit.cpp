// SPDX-License-Identifier: GPL-2.0-or-later
// LSE atomics, LDAPR and pointer authentication run through the JIT, through the memory callbacks
// and through fastmem, and checked against the Arm ARM.

#include "cpu_halt_reason.h"
#include "cpu_model.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

extern "C" void nxemu_jit_fuzz_focus(const char* names);
extern "C" int nxemu_jit_fuzz(std::uint64_t seed, int iterations, std::uint32_t variant_a,
                              std::uint32_t variant_b, int fastmem, const char* report_path);

namespace {
using namespace Dynarmic;
using namespace Dynarmic::A64;

void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

constexpr std::uint32_t ZR = 31;
constexpr std::uint32_t SP = 31;
constexpr std::uint32_t SVC_0 = 0xD4000001;
constexpr std::uint32_t NZCV_PATTERN = 0xA0000000;

// Encodings from the Arm ARM A64 encoding index (C4.1)
enum class AtomicOpcode : std::uint32_t {
    LDADD = 0b0000,
    LDCLR = 0b0001,
    LDEOR = 0b0010,
    LDSET = 0b0011,
    LDSMAX = 0b0100,
    LDSMIN = 0b0101,
    LDUMAX = 0b0110,
    LDUMIN = 0b0111,
    SWP = 0b1000,
};
constexpr std::array<AtomicOpcode, 9> all_atomic_opcodes{
    AtomicOpcode::LDADD,  AtomicOpcode::LDCLR,  AtomicOpcode::LDEOR,
    AtomicOpcode::LDSET,  AtomicOpcode::LDSMAX, AtomicOpcode::LDSMIN,
    AtomicOpcode::LDUMAX, AtomicOpcode::LDUMIN, AtomicOpcode::SWP,
};

std::uint32_t AtomicMemory(std::uint32_t size, bool A, bool R, std::uint32_t Rs, AtomicOpcode op,
                           std::uint32_t Rn, std::uint32_t Rt) {
    return size << 30 | 0x38200000 | std::uint32_t{A} << 23 | std::uint32_t{R} << 22 | Rs << 16
           | static_cast<std::uint32_t>(op) << 12 | Rn << 5 | Rt;
}

std::uint32_t CompareAndSwap(std::uint32_t size, bool L, std::uint32_t Rs, bool o0,
                             std::uint32_t Rn, std::uint32_t Rt) {
    return size << 30 | 0x08A07C00 | std::uint32_t{L} << 22 | Rs << 16 | std::uint32_t{o0} << 15
           | Rn << 5 | Rt;
}

std::uint32_t CompareAndSwapPair(bool sz, bool L, std::uint32_t Rs, bool o0, std::uint32_t Rn,
                                 std::uint32_t Rt) {
    return std::uint32_t{sz} << 30 | 0x08207C00 | std::uint32_t{L} << 22 | Rs << 16
           | std::uint32_t{o0} << 15 | Rn << 5 | Rt;
}

std::uint32_t LoadAcquireRCpc(std::uint32_t size, std::uint32_t Rn, std::uint32_t Rt) {
    return size << 30 | 0x38BFC000 | Rn << 5 | Rt;
}

enum class PacOpcode : std::uint32_t {
    PACIA = 0b000,
    PACIB = 0b001,
    PACDA = 0b010,
    PACDB = 0b011,
    AUTIA = 0b100,
    AUTIB = 0b101,
    AUTDA = 0b110,
    AUTDB = 0b111,
};
constexpr std::array<PacOpcode, 8> all_pac_opcodes{
    PacOpcode::PACIA, PacOpcode::PACIB, PacOpcode::PACDA, PacOpcode::PACDB,
    PacOpcode::AUTIA, PacOpcode::AUTIB, PacOpcode::AUTDA, PacOpcode::AUTDB,
};

std::uint32_t PointerAuthentication(PacOpcode op, bool Z, std::uint32_t Rn, std::uint32_t Rd) {
    return 0xDAC10000 | std::uint32_t{Z} << 13 | static_cast<std::uint32_t>(op) << 10 | Rn << 5
           | Rd;
}

std::uint32_t StripPointerAuthenticationCode(bool D, std::uint32_t Rd) {
    return 0xDAC143E0 | std::uint32_t{D} << 10 | Rd;
}

constexpr std::uint32_t XPACLRI = 0xD50320FF;

std::uint32_t PacGa(std::uint32_t Rm, std::uint32_t Rn, std::uint32_t Rd) {
    return 0x9AC03000 | Rm << 16 | Rn << 5 | Rd;
}

std::uint32_t BranchAuthenticated(bool Z, bool M, std::uint32_t Rn, std::uint32_t Rm) {
    return 0xD61F0800 | std::uint32_t{Z} << 24 | std::uint32_t{M} << 10 | Rn << 5 | Rm;
}

std::uint32_t BranchLinkAuthenticated(bool Z, bool M, std::uint32_t Rn, std::uint32_t Rm) {
    return 0xD63F0800 | std::uint32_t{Z} << 24 | std::uint32_t{M} << 10 | Rn << 5 | Rm;
}

std::uint32_t ReturnAuthenticated(bool M) {
    return 0xD65F0BFF | std::uint32_t{M} << 10;
}

std::uint32_t LoadRegisterAuthenticated(bool M, std::int32_t offset, bool W, std::uint32_t Rn,
                                        std::uint32_t Rt) {
    const std::uint32_t simm10 = static_cast<std::uint32_t>(offset / 8) & 0x3FF;
    const std::uint32_t S = simm10 >> 9;
    const std::uint32_t imm9 = simm10 & 0x1FF;
    return 0xF8200400 | std::uint32_t{M} << 23 | S << 22 | imm9 << 12 | std::uint32_t{W} << 11
           | Rn << 5 | Rt;
}

std::uint32_t MoveDoublewordImmediate(std::uint32_t imm16, std::uint32_t Rd) {
    return 0xD2800000 | imm16 << 5 | Rd;
}

std::uint32_t LoadWord(std::uint32_t Rn, std::uint32_t Rt) {
    return 0xB9400000 | Rn << 5 | Rt;
}

std::uint32_t AddWordImmediate(std::uint32_t imm12, std::uint32_t Rn, std::uint32_t Rd) {
    return 0x11000000 | imm12 << 10 | Rn << 5 | Rd;
}

std::uint32_t SubsDoublewordImmediate(std::uint32_t imm12, std::uint32_t Rn, std::uint32_t Rd) {
    return 0xF1000000 | imm12 << 10 | Rn << 5 | Rd;
}

std::uint32_t CompareWords(std::uint32_t Rn, std::uint32_t Rm) {
    return 0x6B00001F | Rm << 16 | Rn << 5;
}

std::uint32_t MoveWord(std::uint32_t Rm, std::uint32_t Rd) {
    return 0x2A0003E0 | Rm << 16 | Rd;
}

std::uint32_t AndWord(std::uint32_t Rm, std::uint32_t Rn, std::uint32_t Rd) {
    return 0x0A000000 | Rm << 16 | Rn << 5 | Rd;
}

std::uint32_t BitClearWord(std::uint32_t Rm, std::uint32_t Rn, std::uint32_t Rd) {
    return 0x0A200000 | Rm << 16 | Rn << 5 | Rd;
}

std::uint32_t AddWord(std::uint32_t Rm, std::uint32_t Rn, std::uint32_t Rd) {
    return 0x0B000000 | Rm << 16 | Rn << 5 | Rd;
}

std::uint32_t BranchIfNotEqual(std::int32_t instructions) {
    return 0x54000001 | (static_cast<std::uint32_t>(instructions) & 0x7FFFF) << 5;
}

std::uint32_t CompareBranchNonZeroWord(std::int32_t instructions, std::uint32_t Rt) {
    return 0x35000000 | (static_cast<std::uint32_t>(instructions) & 0x7FFFF) << 5 | Rt;
}

std::uint32_t LoadAcquireDoubleword(std::uint32_t Rn, std::uint32_t Rt) {
    return 0xC8DFFC00 | Rn << 5 | Rt;
}

std::uint32_t LoadAcquireExclusiveWord(std::uint32_t Rn, std::uint32_t Rt) {
    return 0x885FFC00 | Rn << 5 | Rt;
}

std::uint32_t StoreReleaseExclusiveWord(std::uint32_t Rs, std::uint32_t Rn, std::uint32_t Rt) {
    return 0x8800FC00 | Rs << 16 | Rn << 5 | Rt;
}

// Guest memory: a fastmem arena, one of its pages kept inaccessible to the host (the callbacks
// serve it from a separate buffer), and a page past the arena that only the callbacks reach.
constexpr std::size_t arena_bits = 20;
constexpr std::size_t arena_size = std::size_t{1} << arena_bits;
constexpr std::size_t page_size = 0x1000;
constexpr std::uint64_t protected_page = 0x80000;
constexpr std::uint64_t outside_page = arena_size;

class GuestMemory {
public:
    GuestMemory() {
#ifdef _WIN32
        arena = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, arena_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        DWORD old_protection = 0;
        Require(VirtualProtect(arena + protected_page, page_size, PAGE_NOACCESS, &old_protection)
                    != 0,
                "protect the test page");
#else
        arena = static_cast<std::uint8_t*>(
            mmap(nullptr, arena_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        Require(mprotect(arena + protected_page, page_size, PROT_NONE) == 0,
                "protect the test page");
#endif
        Require(arena != nullptr, "allocate the fastmem arena");
    }
    ~GuestMemory() {
#ifdef _WIN32
        VirtualFree(arena, 0, MEM_RELEASE);
#else
        munmap(arena, arena_size);
#endif
    }
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    std::uint8_t* FastmemArena() const { return arena; }

    std::uint8_t* HostPointer(std::uint64_t vaddr) {
        if (vaddr >= protected_page && vaddr < protected_page + page_size) {
            return protected_page_contents.data() + (vaddr - protected_page);
        }
        if (vaddr >= outside_page && vaddr < outside_page + page_size) {
            return outside_page_contents.data() + (vaddr - outside_page);
        }
        Require(vaddr < arena_size, "guest access outside the test memory");
        return arena + vaddr;
    }

    template<typename T>
    T Read(std::uint64_t vaddr) {
        T value{};
        std::memcpy(&value, HostPointer(vaddr), sizeof(T));
        return value;
    }

    template<typename T>
    void Write(std::uint64_t vaddr, T value) {
        std::memcpy(HostPointer(vaddr), &value, sizeof(T));
    }

private:
    std::uint8_t* arena = nullptr;
    alignas(16) std::array<std::uint8_t, page_size> protected_page_contents{};
    alignas(16) std::array<std::uint8_t, page_size> outside_page_contents{};
};

struct Environment final : UserCallbacks {
    explicit Environment(GuestMemory& memory_) : memory(memory_) {}

    GuestMemory& memory;
    Jit* jit = nullptr;
    std::vector<std::uint32_t> code;
    std::optional<Exception> exception;
    bool interpreted = false;
    bool protected_page_aborts = false;
    // A write that reaches memory only at the next read, like data a device wrote
    std::optional<std::pair<VAddr, std::uint64_t>> pending_write;

    void ApplyPendingWrite() {
        if (pending_write) {
            memory.Write(pending_write->first, pending_write->second);
            pending_write.reset();
        }
    }

    // An access the callbacks refuse, as they would for an unmapped page
    bool RaisesDataAbort(VAddr vaddr) {
        if (!protected_page_aborts || vaddr < protected_page
            || vaddr >= protected_page + page_size) {
            return false;
        }
        jit->HaltExecution(CpuHaltReason::DataAbort);
        return true;
    }

    // Only single-threaded tests make misaligned plain accesses
    template<typename T>
    T AtomicRead(VAddr vaddr) {
        if (RaisesDataAbort(vaddr)) {
            return T{};
        }
        ApplyPendingWrite();
        if (vaddr % sizeof(T) != 0) {
            return memory.Read<T>(vaddr);
        }
        return std::atomic_ref<T>(*reinterpret_cast<T*>(memory.HostPointer(vaddr))).load();
    }
    template<typename T>
    void AtomicWrite(VAddr vaddr, T value) {
        if (RaisesDataAbort(vaddr)) {
            return;
        }
        if (vaddr % sizeof(T) != 0) {
            memory.Write(vaddr, value);
            return;
        }
        std::atomic_ref<T>(*reinterpret_cast<T*>(memory.HostPointer(vaddr))).store(value);
    }
    template<typename T>
    bool AtomicCompareExchange(VAddr vaddr, T value, T expected) {
        if (RaisesDataAbort(vaddr)) {
            return false;
        }
        Require(vaddr % sizeof(T) == 0, "a host compare-and-swap needs an aligned address");
        return std::atomic_ref<T>(*reinterpret_cast<T*>(memory.HostPointer(vaddr)))
            .compare_exchange_strong(expected, value);
    }

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
        const std::size_t index = static_cast<std::size_t>(vaddr / 4);
        return index < code.size() ? code[index] : SVC_0;
    }
    std::uint8_t MemoryRead8(VAddr vaddr) override { return AtomicRead<std::uint8_t>(vaddr); }
    std::uint16_t MemoryRead16(VAddr vaddr) override { return AtomicRead<std::uint16_t>(vaddr); }
    std::uint32_t MemoryRead32(VAddr vaddr) override { return AtomicRead<std::uint32_t>(vaddr); }
    std::uint64_t MemoryRead64(VAddr vaddr) override { return AtomicRead<std::uint64_t>(vaddr); }
    Vector MemoryRead128(VAddr vaddr) override {
        ApplyPendingWrite();
        return memory.Read<Vector>(vaddr);
    }
    void MemoryWrite8(VAddr vaddr, std::uint8_t value) override { AtomicWrite(vaddr, value); }
    void MemoryWrite16(VAddr vaddr, std::uint16_t value) override { AtomicWrite(vaddr, value); }
    void MemoryWrite32(VAddr vaddr, std::uint32_t value) override { AtomicWrite(vaddr, value); }
    void MemoryWrite64(VAddr vaddr, std::uint64_t value) override { AtomicWrite(vaddr, value); }
    void MemoryWrite128(VAddr vaddr, Vector value) override { memory.Write(vaddr, value); }
    bool MemoryWriteExclusive8(VAddr vaddr, std::uint8_t value, std::uint8_t expected) override {
        return AtomicCompareExchange(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(VAddr vaddr, std::uint16_t value, std::uint16_t expected) override {
        return AtomicCompareExchange(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(VAddr vaddr, std::uint32_t value, std::uint32_t expected) override {
        return AtomicCompareExchange(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(VAddr vaddr, std::uint64_t value, std::uint64_t expected) override {
        return AtomicCompareExchange(vaddr, value, expected);
    }
    // Only single-threaded tests use 128-bit accesses
    bool MemoryWriteExclusive128(VAddr vaddr, Vector value, Vector expected) override {
        Require(vaddr % 16 == 0, "a host 16-byte compare-and-swap needs a 16-byte aligned address");
        if (memory.Read<Vector>(vaddr) != expected) {
            return false;
        }
        memory.Write(vaddr, value);
        return true;
    }

    void InterpreterFallback(VAddr, std::size_t) override {
        interpreted = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void ExceptionRaised(VAddr, Exception raised) override {
        exception = raised;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

enum class MemoryPath {
    Callbacks,
    Fastmem,
};

struct CpuOptions {
    MemoryPath path = MemoryPath::Callbacks;
    ArchFeature arch_features = all_arch_features;
    std::uint8_t virtual_address_bits = 48;
    bool ignore_global_monitor = false;
};

// Every program gets its own address, so one JIT runs them all without invalidation
class Cpu {
public:
    Cpu(GuestMemory& memory, ExclusiveMonitor& monitor, std::size_t processor_id,
        const CpuOptions& options)
            : env(memory) {
        UserConfig config{};
        config.callbacks = &env;
        config.processor_id = processor_id;
        config.global_monitor = &monitor;
        config.arch_features = options.arch_features;
        config.virtual_address_bits = options.virtual_address_bits;
        config.code_cache_size = 64 * 1024 * 1024;
        if (options.path == MemoryPath::Fastmem) {
            config.fastmem_pointer = memory.FastmemArena();
            config.fastmem_address_space_bits = arena_bits;
            config.silently_mirror_fastmem = false;
            config.fastmem_exclusive_access = true;
        }
        if (options.ignore_global_monitor) {
            config.unsafe_optimizations = true;
            config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        jit = std::make_unique<Jit>(config);
        env.jit = jit.get();
    }

    Environment env;
    std::unique_ptr<Jit> jit;
    CpuHaltReason last_halt{};

    std::uint64_t Load(const std::vector<std::uint32_t>& program) {
        const std::uint64_t pc = env.code.size() * 4;
        env.code.insert(env.code.end(), program.begin(), program.end());
        env.code.push_back(SVC_0);
        return pc;
    }

    void RunFrom(std::uint64_t pc) {
        env.exception.reset();
        env.interpreted = false;
        jit->SetPstate(NZCV_PATTERN);
        jit->SetPC(pc);
        last_halt = jit->Run();
        Require(!env.interpreted, "an instruction went to the interpreter fallback");
    }

    void Execute(std::uint32_t instruction) {
        RunFrom(Load({instruction}));
        Require(!env.exception, "the instruction raised an exception");
        Require((jit->GetPstate() & 0xF0000000) == NZCV_PATTERN, "the instruction changed NZCV");
    }

    bool IsUndefined(std::uint32_t instruction) {
        RunFrom(Load({instruction}));
        return env.exception == Exception::UnallocatedEncoding;
    }

    std::uint64_t X(std::size_t index) const { return jit->GetRegister(index); }
    void X(std::size_t index, std::uint64_t value) { jit->SetRegister(index, value); }
};

std::uint64_t SizeMask(std::uint32_t size) {
    return size == 3 ? ~std::uint64_t{0} : (std::uint64_t{1} << (8 << size)) - 1;
}

std::int64_t SignExtendFromSize(std::uint64_t value, std::uint32_t size) {
    const std::uint32_t shift = 64 - (8 << size);
    return static_cast<std::int64_t>(value << shift) >> shift;
}

// The MemAtomic operations of the Arm ARM (C6.2, LDADD to SWP), on values of the access size
std::uint64_t ExpectedAtomicResult(AtomicOpcode op, std::uint32_t size, std::uint64_t old_value,
                                   std::uint64_t operand) {
    const std::uint64_t mask = SizeMask(size);
    old_value &= mask;
    operand &= mask;
    const std::int64_t old_signed = SignExtendFromSize(old_value, size);
    const std::int64_t operand_signed = SignExtendFromSize(operand, size);
    switch (op) {
    case AtomicOpcode::LDADD:
        return (old_value + operand) & mask;
    case AtomicOpcode::LDCLR:
        return old_value & ~operand & mask;
    case AtomicOpcode::LDEOR:
        return old_value ^ operand;
    case AtomicOpcode::LDSET:
        return old_value | operand;
    case AtomicOpcode::LDSMAX:
        return old_signed >= operand_signed ? old_value : operand;
    case AtomicOpcode::LDSMIN:
        return old_signed <= operand_signed ? old_value : operand;
    case AtomicOpcode::LDUMAX:
        return old_value >= operand ? old_value : operand;
    case AtomicOpcode::LDUMIN:
        return old_value <= operand ? old_value : operand;
    case AtomicOpcode::SWP:
        return operand;
    }
    return 0;
}

constexpr std::uint64_t data_address = 0x4000;
constexpr std::uint64_t memory_pattern = 0x8899AABBCCDDEEF0;
constexpr std::uint64_t neighbour_pattern = 0x0123456789ABCDEF;
constexpr std::uint64_t register_garbage = 0x5A5A5A5A5A5A5A5A;

void FillTestData(GuestMemory& memory, std::uint64_t address) {
    memory.Write<std::uint64_t>(address, memory_pattern);
    memory.Write<std::uint64_t>(address + 8, neighbour_pattern);
}

// The element at address replaced by element, the rest of the 16 bytes untouched
void RequireMemory(GuestMemory& memory, std::uint64_t address, std::uint32_t size,
                   std::uint64_t element, const char* message) {
    const std::uint64_t mask = SizeMask(size);
    Require(memory.Read<std::uint64_t>(address) == ((memory_pattern & ~mask) | (element & mask)),
            message);
    Require(memory.Read<std::uint64_t>(address + 8) == neighbour_pattern, message);
}

void TestAtomicMemoryOperations(Cpu& cpu, GuestMemory& memory, std::uint64_t address) {
    // Operands whose sign differs from the memory pattern's at every size, and ones that match it
    const std::array<std::uint64_t, 2> operands{0x0123456789ABCD17, 0xFEDCBA9876543281};
    for (std::uint32_t size = 0; size < 4; size++) {
        for (const AtomicOpcode op : all_atomic_opcodes) {
            for (std::uint32_t ar = 0; ar < 4; ar++) {
                for (const std::uint64_t operand : operands) {
                    const bool A = (ar & 1) != 0;
                    const bool R = (ar & 2) != 0;
                    FillTestData(memory, address);
                    cpu.X(1, address);
                    cpu.X(2, operand);
                    cpu.X(3, register_garbage);
                    cpu.Execute(AtomicMemory(size, A, R, 2, op, 1, 3));
                    Require(cpu.X(3) == (memory_pattern & SizeMask(size)),
                            "atomic: Rt holds the old value, zero-extended");
                    Require(cpu.X(2) == operand, "atomic: Rs is unchanged");
                    RequireMemory(memory, address, size,
                                  ExpectedAtomicResult(op, size, memory_pattern, operand),
                                  "atomic: memory holds the result");
                }
            }
        }
    }

    // STADD (Rt = XZR) with SP as the base register
    FillTestData(memory, address);
    cpu.jit->SetSP(address);
    cpu.X(2, 5);
    cpu.Execute(AtomicMemory(3, false, false, 2, AtomicOpcode::LDADD, SP, ZR));
    RequireMemory(memory, address, 3, memory_pattern + 5, "STADD [SP] adds to memory");
    Require(cpu.jit->GetSP() == address, "STADD [SP] leaves SP alone");

    // Rs = Rt: the old value replaces the operand register after the operation
    FillTestData(memory, address);
    cpu.X(1, address);
    cpu.X(2, 1);
    cpu.Execute(AtomicMemory(2, true, true, 2, AtomicOpcode::LDADD, 1, 2));
    Require(cpu.X(2) == (memory_pattern & 0xFFFFFFFF), "LDADDAL W2, W2 returns the old value");
    RequireMemory(memory, address, 2, memory_pattern + 1, "LDADDAL W2, W2 adds the operand");
}

void TestCompareAndSwap(Cpu& cpu, GuestMemory& memory, std::uint64_t address) {
    const std::uint64_t desired = 0x1122334455667788;
    for (std::uint32_t size = 0; size < 4; size++) {
        for (std::uint32_t variant = 0; variant < 4; variant++) {
            const bool L = (variant & 1) != 0;
            const bool o0 = (variant & 2) != 0;
            const std::uint64_t mask = SizeMask(size);

            FillTestData(memory, address);
            cpu.X(1, address);
            cpu.X(2, memory_pattern & mask);
            cpu.X(3, desired);
            cpu.Execute(CompareAndSwap(size, L, 2, o0, 1, 3));
            Require(cpu.X(2) == (memory_pattern & mask), "CAS success: Rs holds the old value");
            RequireMemory(memory, address, size, desired, "CAS success: memory holds Rt");

            FillTestData(memory, address);
            cpu.X(2, (memory_pattern ^ 1) | ~mask);
            cpu.Execute(CompareAndSwap(size, L, 2, o0, 1, 3));
            Require(cpu.X(2) == (memory_pattern & mask),
                    "CAS failure: Rs holds the value read, zero-extended");
            RequireMemory(memory, address, size, memory_pattern, "CAS failure: memory unchanged");
        }
    }
}

void TestCompareAndSwapPair(Cpu& cpu, GuestMemory& memory, std::uint64_t address) {
    for (std::uint32_t variant = 0; variant < 4; variant++) {
        const bool L = (variant & 1) != 0;
        const bool o0 = (variant & 2) != 0;

        // 32-bit pairs: Rs (and Rt) at the lower address
        FillTestData(memory, address);
        cpu.X(1, address);
        cpu.X(4, 0xFFFFFFFF00000000 | (memory_pattern & 0xFFFFFFFF));
        cpu.X(5, memory_pattern >> 32);
        cpu.X(6, 0x0000000011112222);
        cpu.X(7, 0x0000000033334444);
        cpu.Execute(CompareAndSwapPair(false, L, 4, o0, 1, 6));
        Require(cpu.X(4) == (memory_pattern & 0xFFFFFFFF) && cpu.X(5) == memory_pattern >> 32,
                "CASP W success: Rs pair holds the old value");
        Require(memory.Read<std::uint64_t>(address) == 0x3333444411112222,
                "CASP W success: memory holds the Rt pair");

        FillTestData(memory, address);
        cpu.X(4, memory_pattern & 0xFFFFFFFF);
        cpu.X(5, (memory_pattern >> 32) ^ 1);
        cpu.Execute(CompareAndSwapPair(false, L, 4, o0, 1, 6));
        Require(cpu.X(4) == (memory_pattern & 0xFFFFFFFF) && cpu.X(5) == memory_pattern >> 32,
                "CASP W failure: Rs pair holds the value read");
        Require(memory.Read<std::uint64_t>(address) == memory_pattern,
                "CASP W failure: memory unchanged");

        // 64-bit pairs
        FillTestData(memory, address);
        cpu.X(4, memory_pattern);
        cpu.X(5, neighbour_pattern);
        cpu.X(6, 0x1111111111111111);
        cpu.X(7, 0x2222222222222222);
        cpu.Execute(CompareAndSwapPair(true, L, 4, o0, 1, 6));
        Require(cpu.X(4) == memory_pattern && cpu.X(5) == neighbour_pattern,
                "CASP X success: Rs pair holds the old value");
        Require(memory.Read<std::uint64_t>(address) == 0x1111111111111111
                    && memory.Read<std::uint64_t>(address + 8) == 0x2222222222222222,
                "CASP X success: memory holds the Rt pair");

        FillTestData(memory, address);
        cpu.X(4, memory_pattern);
        cpu.X(5, ~neighbour_pattern);
        cpu.Execute(CompareAndSwapPair(true, L, 4, o0, 1, 6));
        Require(cpu.X(4) == memory_pattern && cpu.X(5) == neighbour_pattern,
                "CASP X failure: Rs pair holds the value read");
        Require(memory.Read<std::uint64_t>(address) == memory_pattern
                    && memory.Read<std::uint64_t>(address + 8) == neighbour_pattern,
                "CASP X failure: memory unchanged");
    }

    Require(cpu.IsUndefined(CompareAndSwapPair(true, false, 5, false, 1, 6)),
            "CASP with an odd Rs is undefined");
    Require(cpu.IsUndefined(CompareAndSwapPair(true, false, 4, false, 1, 7)),
            "CASP with an odd Rt is undefined");
}

void TestLoadAcquireRCpc(Cpu& cpu, GuestMemory& memory, std::uint64_t address) {
    for (std::uint32_t size = 0; size < 4; size++) {
        FillTestData(memory, address);
        cpu.X(1, address);
        cpu.X(3, register_garbage);
        cpu.Execute(LoadAcquireRCpc(size, 1, 3));
        Require(cpu.X(3) == (memory_pattern & SizeMask(size)),
                "LDAPR loads the value, zero-extended");
    }
    cpu.jit->SetSP(address);
    cpu.Execute(LoadAcquireRCpc(3, SP, 3));
    Require(cpu.X(3) == memory_pattern, "LDAPR [SP] loads through SP");
}

void TestPointerAuthentication(Cpu& cpu, GuestMemory& memory) {
    const std::uint64_t pointer = 0x0012345678ABCDEF;
    for (const PacOpcode op : all_pac_opcodes) {
        cpu.X(0, pointer);
        cpu.X(1, 0x1234);
        cpu.Execute(PointerAuthentication(op, false, 1, 0));
        Require(cpu.X(0) == pointer,
                "PAC and AUT with the keys disabled leave the pointer unchanged");
        cpu.Execute(PointerAuthentication(op, true, ZR, 0));
        Require(cpu.X(0) == pointer, "the zero modifier forms leave the pointer unchanged");
        Require(cpu.IsUndefined(PointerAuthentication(op, true, 1, 0)),
                "the zero modifier forms need Rn = 31");
    }

    // Strip with TBI clear: bit 55 fills bits 63 to the bottom PAC bit, 64 - T0SZ = 48
    for (std::uint32_t data = 0; data < 2; data++) {
        cpu.X(0, 0x7F123456789ABCDE);
        cpu.Execute(StripPointerAuthenticationCode(data != 0, 0));
        Require(cpu.X(0) == 0x00003456789ABCDE, "XPAC of a lower range pointer");
        cpu.X(0, 0x0F803456789ABCDE);
        cpu.Execute(StripPointerAuthenticationCode(data != 0, 0));
        Require(cpu.X(0) == 0xFFFF3456789ABCDE, "XPAC of an upper range pointer");
    }
    cpu.X(30, 0x7F123456789ABCDE);
    cpu.Execute(XPACLRI);
    Require(cpu.X(30) == 0x00003456789ABCDE, "XPACLRI strips the PAC from X30");

    cpu.X(1, 0x0123456789ABCDEF);
    cpu.X(2, 0x1111);
    cpu.Execute(PacGa(2, 1, 0));
    const std::uint64_t pac = cpu.X(0);
    Require((pac & 0xFFFFFFFF) == 0, "PACGA leaves the low 32 bits zero");
    cpu.Execute(PacGa(2, 1, 3));
    Require(cpu.X(3) == pac, "PACGA is deterministic");
    cpu.X(2, 0x2222);
    cpu.Execute(PacGa(2, 1, 3));
    Require(cpu.X(3) != pac, "PACGA depends on the modifier");
    cpu.jit->SetSP(0x1111);
    cpu.Execute(PacGa(SP, 1, 3));
    Require(cpu.X(3) == pac, "PACGA with Rm = 31 uses SP");

    const std::uint64_t target = cpu.Load({});
    for (std::uint32_t M = 0; M < 2; M++) {
        cpu.X(1, target);
        cpu.X(2, 0x5555);
        cpu.RunFrom(cpu.Load({BranchAuthenticated(true, M != 0, 1, 2)}));
        Require(!cpu.env.exception && cpu.jit->GetPC() == target + 4, "BRAA and BRAB branch to Xn");
        cpu.RunFrom(cpu.Load({BranchAuthenticated(false, M != 0, 1, ZR)}));
        Require(!cpu.env.exception && cpu.jit->GetPC() == target + 4,
                "BRAAZ and BRABZ branch to Xn");
        Require(cpu.IsUndefined(BranchAuthenticated(false, M != 0, 1, 2)), "BRAAZ needs Rm = 31");

        const std::uint64_t call = cpu.Load({BranchLinkAuthenticated(true, M != 0, 1, SP)});
        cpu.RunFrom(call);
        Require(!cpu.env.exception && cpu.jit->GetPC() == target + 4,
                "BLRAA and BLRAB branch to Xn");
        Require(cpu.X(30) == call + 4, "BLRAA and BLRAB link");
        Require(cpu.IsUndefined(BranchLinkAuthenticated(false, M != 0, 1, 2)),
                "BLRAAZ needs Rm = 31");

        // The target is read before the link register is written
        cpu.X(30, target);
        const std::uint64_t call_x30 = cpu.Load({BranchLinkAuthenticated(false, M != 0, 30, ZR)});
        cpu.RunFrom(call_x30);
        Require(cpu.jit->GetPC() == target + 4 && cpu.X(30) == call_x30 + 4,
                "BLRAAZ X30 branches to the old X30");

        cpu.X(30, target);
        cpu.RunFrom(cpu.Load({ReturnAuthenticated(M != 0)}));
        Require(!cpu.env.exception && cpu.jit->GetPC() == target + 4,
                "RETAA and RETAB return to X30");
    }

    const std::uint64_t base = data_address + 0x100;
    memory.Write<std::uint64_t>(base - 8, 0xAAAA);
    memory.Write<std::uint64_t>(base + 16, 0xBBBB);
    for (std::uint32_t M = 0; M < 2; M++) {
        cpu.X(1, base);
        cpu.Execute(LoadRegisterAuthenticated(M != 0, -8, false, 1, 3));
        Require(cpu.X(3) == 0xAAAA && cpu.X(1) == base, "LDRAA with a negative offset");
        cpu.Execute(LoadRegisterAuthenticated(M != 0, 16, true, 1, 3));
        Require(cpu.X(3) == 0xBBBB && cpu.X(1) == base + 16,
                "LDRAA pre-indexed writes back the address");
        cpu.jit->SetSP(base);
        cpu.Execute(LoadRegisterAuthenticated(M != 0, 16, true, SP, 3));
        Require(cpu.X(3) == 0xBBBB && cpu.jit->GetSP() == base + 16,
                "LDRAA pre-indexed through SP");
    }
}

void TestXpacWithSmallerAddressSpace(GuestMemory& memory, ExclusiveMonitor& monitor) {
    CpuOptions options;
    options.virtual_address_bits = 39;
    Cpu cpu(memory, monitor, 0, options);
    cpu.X(0, 0x0012345678ABCDEF);
    cpu.Execute(StripPointerAuthenticationCode(false, 0));
    Require(cpu.X(0) == 0x0000005678ABCDEF, "XPACI with T0SZ = 25 keeps 39 address bits");
}

void TestInstructions(GuestMemory& memory, ExclusiveMonitor& monitor, MemoryPath path) {
    CpuOptions options;
    options.path = path;
    Cpu cpu(memory, monitor, 0, options);
    TestAtomicMemoryOperations(cpu, memory, data_address);
    TestCompareAndSwap(cpu, memory, data_address);
    TestCompareAndSwapPair(cpu, memory, data_address);
    TestLoadAcquireRCpc(cpu, memory, data_address);
    TestPointerAuthentication(cpu, memory);
}

// With fastmem, an atomic on a page the host faults on or past the arena goes to the callbacks
void TestFastmemFallbacks(GuestMemory& memory, ExclusiveMonitor& monitor) {
    CpuOptions options;
    options.path = MemoryPath::Fastmem;
    const std::array<std::uint64_t, 2> addresses{protected_page + 0x40, outside_page + 0x40};
    for (const std::uint64_t address : addresses) {
        Cpu cpu(memory, monitor, 0, options);
        TestAtomicMemoryOperations(cpu, memory, address);
        TestCompareAndSwap(cpu, memory, address);
        TestCompareAndSwapPair(cpu, memory, address);

        // A fault recompiles the block without fastmem for the instruction: run it again
        const std::uint64_t pc
            = cpu.Load({AtomicMemory(3, true, true, 2, AtomicOpcode::LDUMAX, 1, 3)});
        for (std::uint32_t run = 0; run < 2; run++) {
            memory.Write<std::uint64_t>(address, 10 + run);
            cpu.X(1, address);
            cpu.X(2, 20);
            cpu.RunFrom(pc);
            Require(!cpu.env.exception && cpu.X(3) == 10 + run,
                    "LDUMAXAL returns the old value on every run");
            Require(memory.Read<std::uint64_t>(address) == 20,
                    "LDUMAXAL stores the maximum on every run");
        }
    }
}

// A data abort the callbacks raise for an atomic that fastmem faulted on stops the block there
void TestFastmemAtomicDataAbort(GuestMemory& memory, ExclusiveMonitor& monitor) {
    CpuOptions options;
    options.path = MemoryPath::Fastmem;
    Cpu cpu(memory, monitor, 0, options);
    const std::array<std::uint32_t, 2> atomics{
        AtomicMemory(3, true, true, 2, AtomicOpcode::LDADD, 1, 3),
        CompareAndSwap(3, true, 2, true, 1, 3),
    };
    cpu.env.protected_page_aborts = true;
    for (const std::uint32_t atomic : atomics) {
        const std::uint64_t pc = cpu.Load({atomic, MoveDoublewordImmediate(7, 4)});
        cpu.X(1, protected_page + 0x40);
        cpu.X(2, 5);
        cpu.X(3, register_garbage);
        cpu.X(4, register_garbage);
        cpu.RunFrom(pc);
        Require(HasHaltReason(cpu.last_halt, CpuHaltReason::DataAbort) && cpu.jit->GetPC() == pc,
                "a data abort in a fastmem atomic's fallback stops at the atomic");
        Require(cpu.X(2) == 5 && cpu.X(3) == register_garbage && cpu.X(4) == register_garbage,
                "a data abort in a fastmem atomic's fallback writes no register");
    }
    cpu.env.protected_page_aborts = false;
}

// The callbacks may bring memory up to date only on a read, so a compare-and-swap reads first
void TestCompareAndSwapReadsFirst(GuestMemory& memory, ExclusiveMonitor& monitor,
                                  MemoryPath path) {
    CpuOptions options;
    options.path = path;
    Cpu cpu(memory, monitor, 0, options);
    const std::uint64_t address = protected_page + 0x40;
    const std::uint64_t fresh_value = 7;

    FillTestData(memory, address);
    cpu.env.pending_write = std::make_pair(address, fresh_value);
    cpu.X(1, address);
    cpu.X(2, memory_pattern);
    cpu.X(3, 9);
    cpu.Execute(CompareAndSwap(3, true, 2, true, 1, 3));
    Require(cpu.X(2) == fresh_value && memory.Read<std::uint64_t>(address) == fresh_value,
            "CAS compares against memory a read brings up to date");

    FillTestData(memory, address);
    cpu.env.pending_write = std::make_pair(address, fresh_value);
    cpu.X(4, memory_pattern);
    cpu.X(5, neighbour_pattern);
    cpu.X(6, 1);
    cpu.X(7, 2);
    cpu.Execute(CompareAndSwapPair(true, true, 4, true, 1, 6));
    Require(cpu.X(4) == fresh_value && cpu.X(5) == neighbour_pattern
                && memory.Read<std::uint64_t>(address) == fresh_value
                && memory.Read<std::uint64_t>(address + 8) == neighbour_pattern,
            "CASP compares against memory a read brings up to date");
}

// A load-acquire whose value is overwritten still reads memory
void TestDeadLoadAcquireReads(GuestMemory& memory, ExclusiveMonitor& monitor, MemoryPath path) {
    CpuOptions options;
    options.path = path;
    Cpu cpu(memory, monitor, 0, options);
    const std::array<std::uint32_t, 2> loads{LoadAcquireDoubleword(1, 3),
                                             LoadAcquireRCpc(3, 1, 3)};
    cpu.env.protected_page_aborts = true;
    for (const std::uint32_t load : loads) {
        cpu.X(1, protected_page + 0x40);
        cpu.RunFrom(cpu.Load({load, MoveDoublewordImmediate(7, 3)}));
        Require(HasHaltReason(cpu.last_halt, CpuHaltReason::DataAbort),
                "a load-acquire whose value is overwritten still reads memory");
    }
    cpu.env.protected_page_aborts = false;
}

// An Alignment fault is a data abort at the instruction, with no effect on registers or memory
void RequireAlignmentFault(Cpu& cpu, GuestMemory& memory, std::uint64_t address,
                           std::uint32_t instruction, const char* message) {
    const std::uint64_t block = address & ~std::uint64_t{15};
    FillTestData(memory, block);
    FillTestData(memory, block + 16);
    cpu.X(1, address);
    cpu.X(2, memory.Read<std::uint64_t>(address));
    cpu.X(3, register_garbage);
    cpu.X(4, memory.Read<std::uint64_t>(address));
    cpu.X(5, memory.Read<std::uint64_t>(address + 8));
    cpu.X(6, register_garbage);
    cpu.X(7, ~register_garbage);
    std::array<std::uint64_t, 8> registers{};
    for (std::size_t i = 0; i < registers.size(); i++) {
        registers[i] = cpu.X(i);
    }

    const std::uint64_t pc = cpu.Load({instruction});
    cpu.RunFrom(pc);
    Require(HasHaltReason(cpu.last_halt, CpuHaltReason::DataAbort), message);
    Require(!cpu.env.exception && cpu.jit->GetPC() == pc, message);
    for (std::size_t i = 0; i < registers.size(); i++) {
        Require(cpu.X(i) == registers[i], message);
    }
    Require(memory.Read<std::uint64_t>(block) == memory_pattern
                && memory.Read<std::uint64_t>(block + 8) == neighbour_pattern
                && memory.Read<std::uint64_t>(block + 16) == memory_pattern
                && memory.Read<std::uint64_t>(block + 24) == neighbour_pattern,
            message);
}

// The 32 bytes FillTestData writes at block and block + 16, with value written at address
template<typename T>
void RequireBlockWrite(GuestMemory& memory, std::uint64_t block, std::uint64_t address, T value,
                       const char* message) {
    std::array<std::uint8_t, 32> expected{};
    for (std::size_t half = 0; half < 32; half += 16) {
        std::memcpy(expected.data() + half, &memory_pattern, 8);
        std::memcpy(expected.data() + half + 8, &neighbour_pattern, 8);
    }
    std::memcpy(expected.data() + (address - block), &value, sizeof(T));
    for (std::size_t i = 0; i < expected.size(); i++) {
        Require(memory.Read<std::uint8_t>(block + i) == expected[i], message);
    }
}

// FEAT_LSE2 atomics inside one 16-byte block, at a 16-byte aligned address
void TestUnalignedAtomicsInBlock(Cpu& cpu, GuestMemory& memory, std::uint64_t address) {
    FillTestData(memory, address);
    FillTestData(memory, address + 16);
    const std::uint16_t old_half = memory.Read<std::uint16_t>(address + 7);
    cpu.X(1, address + 7);
    cpu.X(2, 5);
    cpu.Execute(AtomicMemory(1, true, true, 2, AtomicOpcode::LDADD, 1, 3));
    Require(cpu.X(3) == old_half, "LSE2: LDADDALH across an 8-byte boundary returns the old value");
    RequireBlockWrite(memory, address, address + 7, static_cast<std::uint16_t>(old_half + 5),
                      "LSE2: LDADDALH across an 8-byte boundary adds in place");

    FillTestData(memory, address);
    const std::uint32_t old_word = memory.Read<std::uint32_t>(address + 6);
    const std::uint32_t desired = 0x11223344;
    cpu.X(1, address + 6);
    cpu.X(2, old_word);
    cpu.X(3, desired);
    cpu.Execute(CompareAndSwap(2, true, 2, true, 1, 3));
    Require(cpu.X(2) == old_word, "LSE2: unaligned CASAL W success returns the old value");
    RequireBlockWrite(memory, address, address + 6, desired,
                      "LSE2: unaligned CASAL W success writes Rt in place");

    FillTestData(memory, address);
    cpu.X(2, old_word ^ 1);
    cpu.Execute(CompareAndSwap(2, true, 2, true, 1, 3));
    Require(cpu.X(2) == old_word, "LSE2: unaligned CASAL W failure returns the value read");
    RequireBlockWrite(memory, address, address + 6, old_word,
                      "LSE2: unaligned CASAL W failure leaves memory unchanged");
}

// A faulting atomic leaves the block, so earlier writes stay, also those to its own Rt.
// side_exit_before adds a conditional branch not taken, a side exit, before the fault.
void TestAlignmentFaultKeepsEarlierWrites(GuestMemory& memory, ExclusiveMonitor& monitor,
                                          MemoryPath path, bool side_exit_before) {
    CpuOptions options;
    options.path = path;
    Cpu cpu(memory, monitor, 0, options);
    FillTestData(memory, data_address);
    FillTestData(memory, data_address + 16);
    std::vector<std::uint32_t> program{
        MoveDoublewordImmediate(42, 3),
        SubsDoublewordImmediate(1, 5, 5),
    };
    if (side_exit_before) {
        program.push_back(CompareBranchNonZeroWord(3, 9));
    }
    const std::uint64_t fault_offset = program.size() * 4;
    program.push_back(AtomicMemory(3, true, true, 2, AtomicOpcode::LDADD, 1, 3));
    program.push_back(CompareWords(4, 4));
    const std::uint64_t pc = cpu.Load(program);
    cpu.X(1, data_address + 12);
    cpu.X(3, register_garbage);
    cpu.X(5, 0);
    cpu.X(9, 0);
    cpu.RunFrom(pc);
    Require(HasHaltReason(cpu.last_halt, CpuHaltReason::DataAbort)
                && cpu.jit->GetPC() == pc + fault_offset,
            "the misaligned access faults");
    Require(cpu.X(3) == 42, "a fault keeps the earlier write of X3");
    Require(cpu.X(5) == ~std::uint64_t{0}, "a fault keeps earlier register writes");
    Require((cpu.jit->GetPstate() & 0xF0000000) == 0x80000000, "a fault keeps the earlier NZCV");
}

void TestMisalignedAtomics(GuestMemory& memory, ExclusiveMonitor& monitor, MemoryPath path,
                           std::uint64_t address) {
    Require(address % 16 == 0, "the misaligned atomics start from a 16-byte block");
    const std::uint32_t ldadd_x = AtomicMemory(3, true, true, 2, AtomicOpcode::LDADD, 1, 3);
    const std::uint32_t ldadd_h = AtomicMemory(1, true, true, 2, AtomicOpcode::LDADD, 1, 3);
    const std::uint32_t cas_w = CompareAndSwap(2, true, 2, true, 1, 3);
    const std::uint32_t casp_x = CompareAndSwapPair(true, true, 4, true, 1, 6);

    CpuOptions lse2;
    lse2.path = path;
    Cpu cpu(memory, monitor, 0, lse2);
    FillTestData(memory, address);
    const std::uint64_t old_value = memory.Read<std::uint64_t>(address + 4);
    cpu.X(1, address + 4);
    cpu.X(2, 5);
    cpu.Execute(ldadd_x);
    Require(cpu.X(3) == old_value && memory.Read<std::uint64_t>(address + 4) == old_value + 5,
            "LSE2: LDADDAL X may be misaligned inside a 16-byte block");
    RequireAlignmentFault(cpu, memory, address + 12, ldadd_x,
                          "LSE2: LDADDAL X across a 16-byte boundary faults");
    RequireAlignmentFault(cpu, memory, address + 14, cas_w,
                          "LSE2: CASAL W across a 16-byte boundary faults");
    RequireAlignmentFault(cpu, memory, address + 8, casp_x, "LSE2: CASPAL X needs 16 bytes");
    TestUnalignedAtomicsInBlock(cpu, memory, address);

    CpuOptions lse;
    lse.path = path;
    lse.arch_features = ArchFeature::LSE | ArchFeature::LRCPC | ArchFeature::PAuth;
    Cpu without_lse2(memory, monitor, 0, lse);
    RequireAlignmentFault(without_lse2, memory, address + 4, ldadd_x,
                          "LDADDAL X needs 8-byte alignment");
    RequireAlignmentFault(without_lse2, memory, address + 1, ldadd_h,
                          "LDADDALH needs 2-byte alignment");
    RequireAlignmentFault(without_lse2, memory, address + 8, casp_x, "CASPAL X needs 16 bytes");
}

// The fuzzer draws half its instructions from the whole decoder table, and the arm64 backend
// leaves some vector and floating-point opcodes unimplemented.
#if defined(__x86_64__) || defined(_M_X64)
constexpr const char* atomic_instruction_names
    = "CASP,CASB,CASH,CAS,LDADDB,LDCLRB,LDEORB,LDSETB,LDSMAXB,LDSMINB,LDUMAXB,LDUMINB,SWPB,"
      "LDADDH,LDCLRH,LDEORH,LDSETH,LDSMAXH,LDSMINH,LDUMAXH,LDUMINH,SWPH,"
      "LDADD,LDCLR,LDEOR,LDSET,LDSMAX,LDSMIN,LDUMAX,LDUMIN,SWP";
constexpr std::chrono::seconds fuzz_time_limit{120};

void RunAtomicFuzz(std::promise<int> failures, int fastmem, std::string report_path) {
    failures.set_value(nxemu_jit_fuzz(0x5EED, 200, 0, 0, fastmem, report_path.c_str()));
}

// The fuzzer's atomics must finish, through both its callbacks and its fastmem
void TestFuzzerRunsAtomics() {
    const std::string report_path
        = (std::filesystem::temp_directory_path() / "test_dynarmic_armv8_fuzz.txt").string();
    nxemu_jit_fuzz_focus(atomic_instruction_names);
    for (int fastmem = 0; fastmem < 2; fastmem++) {
        std::promise<int> result;
        std::future<int> failures = result.get_future();
        std::thread worker(RunAtomicFuzz, std::move(result), fastmem, report_path);
        if (failures.wait_for(fuzz_time_limit) != std::future_status::ready) {
            std::fprintf(stderr, "FAIL: the fuzzer did not finish its atomics (fastmem %d)\n",
                         fastmem);
            std::_Exit(1);
        }
        worker.join();
        if (failures.get() != 0) {
            std::fprintf(stderr, "FAIL: the fuzzer found differences, see %s\n",
                         report_path.c_str());
            std::exit(1);
        }
    }
    nxemu_jit_fuzz_focus(nullptr);
    std::filesystem::remove(report_path);
}
#endif

void TestCpuModels(GuestMemory& memory, ExclusiveMonitor& monitor) {
    const std::uint32_t ldadd = AtomicMemory(3, false, false, 2, AtomicOpcode::LDADD, 1, 3);
    const std::uint32_t ldapr = LoadAcquireRCpc(3, 1, 3);
    const std::uint32_t pacia = PointerAuthentication(PacOpcode::PACIA, false, 1, 0);

    CpuOptions a57;
    a57.arch_features = ArchFeaturesOf(CpuModel::CortexA57);
    Cpu cortex_a57(memory, monitor, 0, a57);
    cortex_a57.X(1, data_address);
    Require(cortex_a57.IsUndefined(ldadd), "Cortex-A57: LDADD is undefined");
    Require(cortex_a57.IsUndefined(ldapr), "Cortex-A57: LDAPR is undefined");
    Require(cortex_a57.IsUndefined(pacia), "Cortex-A57: PACIA is undefined");
    cortex_a57.X(30, 0x7F123456789ABCDE);
    cortex_a57.Execute(XPACLRI);
    Require(cortex_a57.X(30) == 0x7F123456789ABCDE, "Cortex-A57: XPACLRI is a NOP");

    CpuOptions a78c;
    a78c.arch_features = ArchFeaturesOf(CpuModel::CortexA78C);
    Cpu cortex_a78c(memory, monitor, 0, a78c);
    cortex_a78c.X(1, data_address);
    cortex_a78c.Execute(ldadd);
    cortex_a78c.Execute(ldapr);
    cortex_a78c.Execute(pacia);

    CpuOptions max;
    max.arch_features = ArchFeaturesOf(CpuModel::Max);
    Require(max.arch_features == UserConfig{}.arch_features,
            "the default configuration is the Max core");
    Cpu maximum(memory, monitor, 0, max);
    maximum.X(1, data_address);
    maximum.Execute(ldadd);
    maximum.Execute(ldapr);
    maximum.Execute(pacia);
}

constexpr std::size_t worker_count = 4;
constexpr std::uint64_t iterations = 20000;
constexpr std::uint64_t counter_address = 0x6000;
constexpr std::uint64_t flags_address = 0x6004;

// Adds one with LDADDAL, a CASAL loop and an LDAXR/STLXR loop, then sets and clears the worker's
// flag bit with LDSETAL/LDCLRAL, counting in W16 each time another worker's write undid its own.
std::vector<std::uint32_t> IncrementProgram() {
    return {
        AtomicMemory(2, true, true, 6, AtomicOpcode::LDADD, 1, 7),
        LoadWord(1, 8),
        AddWordImmediate(1, 8, 9),
        MoveWord(8, 10),
        CompareAndSwap(2, true, 8, true, 1, 9),
        CompareWords(8, 10),
        BranchIfNotEqual(-4),
        LoadAcquireExclusiveWord(1, 11),
        AddWordImmediate(1, 11, 11),
        StoreReleaseExclusiveWord(12, 1, 11),
        CompareBranchNonZeroWord(-3, 12),
        AtomicMemory(2, true, true, 13, AtomicOpcode::LDSET, 2, 14),
        AtomicMemory(2, true, true, 13, AtomicOpcode::LDCLR, 2, 15),
        AndWord(13, 14, 14),
        AddWord(14, 16, 16),
        BitClearWord(15, 13, 15),
        AddWord(15, 16, 16),
        SubsDoublewordImmediate(1, 5, 5),
        BranchIfNotEqual(-18),
    };
}

void RunIncrements(Cpu& cpu, std::uint64_t pc, std::size_t worker) {
    cpu.X(1, counter_address);
    cpu.X(2, flags_address);
    cpu.X(13, std::uint64_t{1} << worker);
    cpu.X(16, 0);
    cpu.X(5, iterations);
    cpu.X(6, 1);
    cpu.RunFrom(pc);
}

void TestNoLostUpdates(GuestMemory& memory, MemoryPath path, bool ignore_global_monitor) {
    memory.Write<std::uint32_t>(counter_address, 0);
    memory.Write<std::uint32_t>(flags_address, 0);
    ExclusiveMonitor monitor(worker_count);
    CpuOptions options;
    options.path = path;
    options.ignore_global_monitor = ignore_global_monitor;

    std::vector<std::unique_ptr<Cpu>> cpus;
    std::vector<std::uint64_t> entry_points;
    for (std::size_t i = 0; i < worker_count; i++) {
        cpus.push_back(std::make_unique<Cpu>(memory, monitor, i, options));
        entry_points.push_back(cpus.back()->Load(IncrementProgram()));
    }
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < worker_count; i++) {
        threads.emplace_back(RunIncrements, std::ref(*cpus[i]), entry_points[i], i);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    for (const std::unique_ptr<Cpu>& cpu : cpus) {
        Require(!cpu->env.exception && cpu->X(5) == 0, "every worker finished its iterations");
        Require(cpu->X(16) == 0, "concurrent LDSET and LDCLR never undo another worker's write");
    }
    Require(memory.Read<std::uint32_t>(flags_address) == 0, "every worker cleared its flag bit");
    Require(memory.Read<std::uint32_t>(counter_address) == worker_count * iterations * 3,
            "concurrent atomics, compare-and-swap and exclusive pairs lose no update");
}
}  // namespace

int main() {
    GuestMemory memory;
    ExclusiveMonitor monitor(1);

    TestInstructions(memory, monitor, MemoryPath::Callbacks);
    TestInstructions(memory, monitor, MemoryPath::Fastmem);
    TestFastmemFallbacks(memory, monitor);
    TestFastmemAtomicDataAbort(memory, monitor);
    TestDeadLoadAcquireReads(memory, monitor, MemoryPath::Callbacks);
    TestDeadLoadAcquireReads(memory, monitor, MemoryPath::Fastmem);
    TestCompareAndSwapReadsFirst(memory, monitor, MemoryPath::Callbacks);
    TestCompareAndSwapReadsFirst(memory, monitor, MemoryPath::Fastmem);
    TestXpacWithSmallerAddressSpace(memory, monitor);
    TestMisalignedAtomics(memory, monitor, MemoryPath::Callbacks, data_address);
    TestMisalignedAtomics(memory, monitor, MemoryPath::Fastmem, data_address);
    TestMisalignedAtomics(memory, monitor, MemoryPath::Fastmem, protected_page + 0x40);
    for (std::uint32_t side_exit = 0; side_exit < 2; side_exit++) {
        TestAlignmentFaultKeepsEarlierWrites(memory, monitor, MemoryPath::Callbacks,
                                             side_exit != 0);
        TestAlignmentFaultKeepsEarlierWrites(memory, monitor, MemoryPath::Fastmem, side_exit != 0);
    }
#if defined(__x86_64__) || defined(_M_X64)
    TestFuzzerRunsAtomics();
#endif
    TestCpuModels(memory, monitor);
    TestNoLostUpdates(memory, MemoryPath::Callbacks, false);
    TestNoLostUpdates(memory, MemoryPath::Fastmem, false);
    TestNoLostUpdates(memory, MemoryPath::Fastmem, true);

    std::puts("dynarmic Armv8 instruction tests passed");
    return 0;
}
