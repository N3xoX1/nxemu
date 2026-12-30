#pragma once
#include "base.h"
#include <stddef.h>
#include <stdint.h>

enum class CpuBackend : uint32_t
{
    Dynarmic = 0,
    Nce,
};

enum class CpuAccuracy : uint32_t
{
    Auto = 0,
    Accurate,
    Unsafe,
    Paranoid,
};

// Max enables every architecture feature the CPU module supports
enum class CpuModel : uint32_t
{
    Max = 0,
    CortexA57,
    CortexA78C,
};

enum class CpuSettingTranslationType : uint32_t
{
    CpuBackend = 0,
    CpuAccuracy,
    CpuModel,
};

nxinterface ICpuCore;

enum class CpuDebugWatchpointType : uint8_t
{
    None = 0,
    Read = 1 << 0,
    Write = 1 << 1,
    ReadOrWrite = Read | Write,
};

enum class ProcessorArchitecture
{
    AArch64,
    AArch32,
};

enum class GuestPageWatch : uint32_t
{
    Cached = 0,     // CPU writes must reach the GPU caches
    ReadCached,     // CPU reads must wait too: the GPU has data for the page not in guest memory yet
    WriteProtected, // CPU writes must be reported exactly: the page holds GPU-written buffer bytes
};

enum class CpuHaltReason : uint32_t
{
    None = 0,
    StepThread = 0x01,
    CacheInvalidation = 0x02,
    DataAbort = 0x04,
    BreakLoop = 0x08,
    SupervisorCall = 0x10,
    InstructionBreakpoint = 0x20,
    PrefetchAbort = 0x40,
};

struct CpuDebugWatchpoint
{
    uint64_t startAddress;
    uint64_t endAddress;
    CpuDebugWatchpointType type;
};

nxinterface ICoreTiming
{
    virtual void AddTicks(uint64_t ticks) = 0;
    virtual int64_t GetDowncount() const = 0;
    virtual uint64_t GetClockTicks() const = 0;
    virtual void BeginCpuRun(uint32_t core) = 0;
    virtual void EndCpuRun(uint32_t core) = 0;
    virtual bool CpuHleSynchronizationEnabled() const = 0;
    virtual void CpuCompilation(uint32_t core, bool compiling) = 0;
};

nxinterface ICoreSystem
{
    virtual bool DebuggerEnabled() const = 0;
    virtual ICoreTiming & Timing() = 0;
};

nxinterface IMemory
{
    virtual bool IsValidVirtualAddressRange(uint64_t base, uint64_t size) const = 0;
    virtual uint8_t * GetPointerSilent(uint64_t vaddr) = 0;
    virtual bool InvalidateNCE(uint64_t vaddr, uint64_t size) = 0;
    virtual bool NceAccessAllowed(uint64_t vaddr, bool write) = 0;
    virtual bool NceTrackWrites(uint64_t vaddr) = 0;
    virtual bool NcePrepareCanonicalWrite(uint64_t vaddr) = 0;

    virtual uint8_t Read8(uint64_t addr) = 0;
    virtual uint16_t Read16(uint64_t addr) = 0;
    virtual uint32_t Read32(uint64_t addr) = 0;
    virtual uint64_t Read64(uint64_t addr) = 0;
    virtual bool ReadBlock(uint64_t src_addr, void * dest_buffer, uint64_t size) = 0;
    virtual bool WriteBlock(uint64_t dest_addr, const void * src_buffer, uint64_t size) = 0;
    // Without flushing or invalidating what the GPU caches
    virtual bool ReadBlockUnsafe(uint64_t src_addr, void * dest_buffer, uint64_t size) = 0;
    virtual bool WriteBlockUnsafe(uint64_t dest_addr, const void * src_buffer, uint64_t size) = 0;
    virtual uint8_t * GetSpan(uint64_t vaddr, uint64_t size) = 0;

    virtual void Write8(uint64_t addr, uint8_t value) = 0;
    virtual void Write16(uint64_t addr, uint16_t value) = 0;
    virtual void Write32(uint64_t addr, uint32_t value) = 0;
    virtual void Write64(uint64_t addr, uint64_t value) = 0;

    virtual bool WriteExclusive8(uint64_t addr, uint8_t value, uint8_t expected) = 0;
    virtual bool WriteExclusive16(uint64_t addr, uint16_t value, uint16_t expected) = 0;
    virtual bool WriteExclusive32(uint64_t addr, uint32_t value, uint32_t expected) = 0;
    virtual bool WriteExclusive64(uint64_t addr, uint64_t value, uint64_t expected) = 0;
    virtual bool WriteExclusive128(uint64_t addr, uint64_t valueHi, uint64_t valueLow, uint64_t expectedHi, uint64_t expectedLow) = 0;
    // Each watch counts per guest page, and holds while its count is above zero
    virtual void UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta) = 0;
    // Whether a CPU access to a read-cached region faults until the cache releases it.
    virtual bool ProtectsReadCachedRegions() = 0;
    // One bit per guest page that a CPU read (or write) faults on while the GPU holds newer data for
    // it. Null when no page was ever held. The map stays at its address for the life of the process.
    virtual const uint64_t * GpuHeldPages(bool write, uint64_t & page_count) const = 0;
    // A CPU access to a pending query result must fault and wait until the result is written.
    virtual bool ProtectsQueryResults() = 0;
    virtual bool NceTrackReads(uint64_t vaddr) = 0;
    virtual void RasterizerSetNativeReadAccess(uint64_t vaddr, uint64_t size, bool readable) = 0;
    // Keeps native CPU stores the GPU caches have not seen; plain parts go through copy(dst, src, size, user).
    // Returns false when the caller writes the whole range itself.
    virtual bool WriteGpuReadback(uint64_t vaddr, uint8_t * dst, const uint8_t * src, uint64_t size, void (*copy)(uint8_t *, const uint8_t *, uint64_t, void *), void * user) = 0;
    // Zero-copy fast path: runs fn(dst, size, user) in place under the NCE write lock
    // iff no page in [vaddr, vaddr + size) has pending unmerged native CPU writes.
    virtual bool TryRunInPlaceGpuReadback(uint64_t vaddr, uint8_t * dst, uint64_t size, void (*fn)(uint8_t *, uint64_t, void *), void * user) = 0;
};

nxinterface IExclusiveMonitor
{
    virtual uint8_t ExclusiveRead8(uint32_t coreIndex, uint64_t addr) = 0;
    virtual uint16_t ExclusiveRead16(uint32_t coreIndex, uint64_t addr) = 0;
    virtual uint32_t ExclusiveRead32(uint32_t coreIndex, uint64_t addr) = 0;
    virtual uint64_t ExclusiveRead64(uint32_t coreIndex, uint64_t addr) = 0;
    virtual void ExclusiveRead128(uint32_t coreIndex, uint64_t addr, uint64_t & outHigh, uint64_t & outLow) = 0;
    virtual void ClearExclusive(uint32_t coreIndex) = 0;

    virtual bool ExclusiveWrite8(uint32_t coreIndex, uint64_t addr, uint8_t value) = 0;
    virtual bool ExclusiveWrite16(uint32_t coreIndex, uint64_t addr, uint16_t value) = 0;
    virtual bool ExclusiveWrite32(uint32_t coreIndex, uint64_t addr, uint32_t value) = 0;
    virtual bool ExclusiveWrite64(uint32_t coreIndex, uint64_t addr, uint64_t value) = 0;
    virtual bool ExclusiveWrite128(uint32_t coreIndex, uint64_t addr, uint64_t valueHigh, uint64_t valueLow) = 0;

    virtual void Release() = 0;
};

nxinterface IKProcessPageTable
{
    virtual uint32_t GetAddressSpaceWidth() const = 0;
    virtual uint8_t * FastmemArena() const = 0;
    virtual uint8_t * WriteTrackMap(uint32_t & l2_offset, uint32_t & l1_offset) const = 0;
    virtual void ** PageTable() const = 0;
    virtual uint32_t GetNceWindows(uint64_t * starts, uint64_t * ends, uint32_t max) const = 0;
    virtual uint64_t GetNceAtomicTable() const = 0;
};

struct NativeCodeEntry;
typedef bool (*EmitNceThunkFn)(void * ctx, uint64_t thunk_va, uint32_t * out_words, size_t max_words, size_t * out_word_count, NativeCodeEntry * out_restarts, size_t max_restarts, size_t * out_restart_count);

nxinterface IKernelProcess
{
    virtual IKProcessPageTable & GetPageTable() = 0;
    virtual IMemory & GetMemory() = 0;
    virtual bool Is64Bit() const = 0;
    virtual bool IsApplication() const = 0;
    virtual uint64_t FindPostHandler(uint64_t pc) const = 0;
    virtual void RegisterPostHandler(uint64_t module_text, uint64_t patch_text) = 0;
    virtual void LogBacktrace(ICpuCore & cpuCore) = 0;
    // Restart an interrupted native sequence whose temporary state belongs to its host thread.
    virtual uint64_t GetNceRestartPc(uint64_t pc) const = 0;
    virtual void RegisterNceRestartPc(uint64_t interrupted_pc, uint64_t restart_pc) = 0;
    virtual uint64_t FindNceAtomicHandler(uint64_t pc) const = 0;
    virtual void RegisterNceAtomicHandler(uint64_t pc, uint64_t handler) = 0;
    virtual void EnableNceAtomicHandlers() = 0;
    virtual void RegisterNceReadHandler(uint64_t pc, uint64_t handler) = 0;
    virtual uint64_t InstallNceReadHandler(uint64_t pc) = 0;
    virtual void RegisterNceThunkArena(uint64_t base, uint64_t size) = 0;
    virtual uint64_t InstallNceDynamicThunk(uint64_t pc, size_t max_bytes, EmitNceThunkFn emit_fn, void * ctx) = 0;
};

struct NativeExecutionParameters
{
    uint64_t tpidr_el0{};
    uint64_t tpidrro_el0{};
    void * native_context{};
    uint32_t lock{1};
    uint32_t is_running{};
    uint32_t magic{0x4D45584E}; // 'NXEM'
};

nxinterface IKernelThread
{
    virtual IKernelProcess * GetOwnerProcess() const = 0;
    virtual NativeExecutionParameters & GetNativeExecutionParameters() = 0;
};

struct CpuThreadContext
{
    uint64_t r[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t pstate;
    uint32_t padding;
    uint64_t v[32][2];
    uint32_t fpcr;
    uint32_t fpsr;
    uint64_t tpidr;
};
static_assert(sizeof(CpuThreadContext) == 0x320);

nxinterface IPatchCollection
{
    virtual void PatchText(int32_t patch_index, const uint8_t * program_image, uint32_t image_size, uint32_t code_offset, uint32_t code_size, uint32_t cave_offset, uint32_t cave_size) = 0;
    virtual void Relocate(int32_t patch_index, uint64_t load_base, uint8_t * program_image, uint32_t * image_size, uint32_t code_offset, uint32_t code_size, uint64_t * segment_addr, uint32_t * segment_size) = 0;
    virtual uint32_t GetTotalPatchSize() const = 0;
    virtual uint32_t GetPreTextSize(int32_t patch_index) const = 0;
    virtual int32_t GetLastIndex() const = 0;
    virtual void SaveIndex(uint32_t module_index) = 0;
    virtual int32_t GetIndex(uint32_t module_index) const = 0;
    virtual void Release() = 0;
};

// Optional diagnostic result for the most recent RunThread on its owning core.
// Read only while the caller owns that core's execution context.
struct CpuRunDiagnostics
{
    uint64_t compile_ns{};
    uint64_t translate_ns{};
    uint64_t optimize_ns{};
    uint64_t emit_ns{};
    uint64_t compiled_blocks{};
    uint64_t interrupt_ns{};
    uint32_t halt_before_lookup{};
    uint32_t halt_before_entry{};
    uint64_t guest_ticks{};
    uint32_t guest_ticks_counted{};
    uint32_t guest_entered{};
};

nxinterface ICpuCore
{
    virtual void Initialize() = 0;
    virtual ProcessorArchitecture GetArchitecture() const = 0;
    virtual uint32_t GetSvcNumber() const = 0;
    virtual void GetContext(CpuThreadContext & ctx) const = 0;
    virtual void SetContext(const CpuThreadContext & ctx) = 0;
    virtual void GetSvcArguments(uint64_t (&args)[8]) const = 0;
    virtual void SetSvcArguments(const uint64_t (&args)[8]) = 0;
    virtual void SetTpidrroEl0(uint64_t value) = 0;
    virtual CpuHaltReason RunThread(IKernelThread * thread) = 0;
    virtual CpuHaltReason StepThread(IKernelThread * thread) = 0;
    virtual void LockThread(IKernelThread * thread) = 0;
    virtual void UnlockThread(IKernelThread * thread) = 0;
    virtual void ClearInstructionCache() = 0;
    virtual void InvalidateCacheRange(uint64_t addr, uint64_t size) = 0;
    virtual const CpuDebugWatchpoint * HaltedWatchpoint() const = 0;
    virtual void RewindBreakpointInstruction() = 0;
    virtual void SetWatchpointArray(const CpuDebugWatchpoint * watchpoints, uint32_t count) = 0;
    virtual void SignalInterrupt(IKernelThread * thread) = 0;
    
    virtual void Release() = 0;
    virtual bool GetRunDiagnostics(CpuRunDiagnostics & out) const = 0;
    virtual CpuBackend GetBackend() const = 0;
    // Cores that return the same value share one instruction cache: invalidate it once
    virtual const void * InstructionCacheIdentity() const = 0;
};

struct NativeCodeWordPatch {
    uint32_t offset;
    uint32_t original;
    uint32_t replacement;
};
struct NativeCodeEntry { uint64_t pc; uint64_t target; };

// Owned by the CPU module. Construction and relocation have no guest-visible side effects.
nxinterface IRuntimeCodePatch {
    virtual uint64_t GetCodeSize() const = 0;
    virtual bool Relocate(uint64_t text_base, uint64_t patch_base) = 0;
    virtual const uint8_t* GetCode() const = 0;
    virtual const NativeCodeWordPatch* GetTextChanges(uint32_t* count) const = 0;
    virtual const NativeCodeEntry* GetPostHandlers(uint32_t* count) const = 0;
    virtual const NativeCodeEntry* GetRestartPcs(uint32_t* count) const = 0;
    virtual const NativeCodeEntry* GetAtomicHandlers(uint32_t* count) const = 0;
    virtual void Release() = 0;
};

nxinterface ICpu
{
    virtual bool Initialize(void) = 0;
    virtual IRuntimeCodePatch* CreateRuntimeCodePatch(const uint8_t* text, uint32_t size, uint64_t atomic_table) = 0;

    virtual IExclusiveMonitor * CreateExclusiveMonitor(IMemory & memory) = 0;
    virtual IPatchCollection * CreatePatchCollection(bool is_application) = 0;
    virtual ICpuCore * CreateCpuCore(ICoreSystem & system, bool is64Bit, bool usesWallClock, IKernelProcess & process, uint32_t coreIndex) = 0;
    virtual void RegisterCodeModule(uint64_t code_base, uint64_t code_size, const uint8_t * code_bytes, uint32_t code_bytes_size) = 0;
    virtual void UnregisterCodeModule(uint64_t code_base, uint64_t code_size) = 0;
    // The running game and its display version: AOT recipes are exported per version
    virtual void SetApplication(uint64_t title_id, const char * display_version) = 0;
    // Writes the AOT recipes of one game version to pack_path. Returns the number of functions, 0 if none.
    virtual uint64_t ExportAotRecipes(uint64_t title_id, const char * display_version, const char * pack_path) = 0;
    // Merges an AOT recipe pack of title_id into the cache. Returns the functions added,
    // -1 if the pack is not valid, -2 if it belongs to another game (nothing imported).
    virtual int64_t ImportAotRecipes(const char * pack_path, uint64_t title_id) = 0;
};

EXPORT ICpu * CALL CreateCpu(ISystemModules & modules);
EXPORT void CALL DestroyCpu(ICpu * Cpu);
