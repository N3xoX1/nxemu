# AArch64 function tier on x86-64

NXEmu starts with Dynarmic. Two background workers compile hot AArch64 functions
and save them for later launches. The CPU and operating system modules must be
built and deployed together because the loader calls `ICpu::RegisterCodeModule`.

## Execution and fallback

* `cpu_manager.cpp` checks the host instruction set and fastmem configuration,
  selects write tracking from the process page table, and registers application
  code. The entry trampoline and fault handler must be available before a core
  can use the tier.
* `arm_dynarmic_64.cpp` owns the switch between engines. Debugging, `Accurate`
  and `Paranoid` CPU accuracy modes, strict memory-abort checks, global exclusive
  monitor enforcement, unsupported FPCR modes, missing fastmem and non-wall-clock
  execution stay on Dynarmic. AArch32 and non-x86-64 hosts keep their existing
  execution paths.
* `aot_profiler.cpp` samples scheduler entries and misses from compiled code.
  `aot_compiler.cpp` builds function IR using the Dynarmic frontend, then applies
  SSA optimizations and emits x86-64 code. Direct calls use RIP-relative slots.
  Indirect calls and the dispatcher share a table keyed by the full guest PC.
  Misses return the PC to the core for promotion or fallback.
* `aot_runtime.cpp` serializes publication and invalidation. Revoking a target
  removes future entry points. Code, descriptors and fault records remain valid
  for in-flight calls until tier teardown. The signal handler locates a trap
  through an atomic head per 16 KiB of code and the owner's sorted site list.
* The entry trampoline uses the host ABI. Generated calls into C++ use the
  Win64 register convention on both Windows and Linux. Declare these functions
  and their pointer types with `NXEMU_AOT_CALLBACK`. Ordinary C++ callbacks,
  including the memory callback from the fault handler, use the host ABI.

## Cache compatibility

Cache files contain executable code and should only be loaded from a trusted
local directory. Checksums detect corruption. The module key includes the guest
base address because generated instructions can contain absolute guest PCs.
The loader checks the host ISA, compiler version, ABI, IR options and module key
before streaming entries. It also checks each compiled guest range against
current memory before publication. A truncated final record leaves earlier valid
functions usable.

Bump the codegen version in `CpuInterface::CreateCpuCore` when changing generated
code assumptions, state offsets or callback contracts. Version 33 uses `xchg`
for ordered scalar stores and preserves cumulative FPSR exception flags across
tier exits. A cache miss triggers ordinary profiling.

## Reproducing a result

| Environment variable | Default | Effect |
| --- | --- | --- |
| `NXEMU_AOT_TIER` | CPU setting, on | Set to `0` for the Dynarmic baseline. |
| `NXEMU_AOT_RECOMP` | off (`Unsafe` enables) | Set to `1` to enable sampled whole-function memcpy/memset substitutions. |
| `NXEMU_AOT_STRICT` | off | Set to `1` to force-disable whole-function memcpy/memset substitutions. |
| `NXEMU_AOT_CACHE_DIR` | `aot` under the cache directory | Use a separate directory per comparison. |
| `NXEMU_AOT_HOT_THRESHOLD` | 16 | Scheduler samples for ordinary promotion. |
| `NXEMU_AOT_CHAIN_THRESHOLD` | 2 | Samples for a target reached from compiled code. |
| `NXEMU_AOT_MAX_TRACKED` | 262144 | Capacity of the function profiler. |
| `NXEMU_AOT_LATE_THRESHOLD` | 128 | Admission threshold when tracking is full. Zero disables late admission. |
| `NXEMU_AOT_STATS` | unset | Path for cumulative per-core timing counters. |
| `NXEMU_AOT_EXITS` | unset | Path for per-PC exit diagnostics. Keep disabled for timing runs. |

Whole-function memory substitutions assume AAPCS64 scratch-register rules.
The interpreter rejects unvisited branches and out-of-range accesses in sampled
executions. These checks cannot prove equivalence for every possible input.
Overlapping copies use the original guest code. Use strict mode to investigate
a suspected substitution issue.

Build the standalone suites from the repository root with populated submodules.
They use production compiler sources and require no game files.

```sh
cmake -S tools/c20-spike -B build-c20 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-c20
ctest --test-dir build-c20 --output-on-failure --timeout 40
```

On Windows, `tools\c20-spike\build.cmd build-c20` also locates the x64 MSVC
toolchain. If Ninja prints raw MSVC include diagnostics after a header edit,
use `cmake --build build-c20 --clean-first` to avoid stale objects on localized
toolchains.

The optional differential harness accepts a local instruction dump.
Use the same inputs and seed for each change and report skipped cases separately.

```sh
build-c20/c20-spike "$DUMP" --fuzz 30000 --seed 9204 --len 8 --pool-hot
C20_RECOMP_OPTS=hle,safe build-c20/c20-spike "$DUMP" --reps 9 --recomp
```

Use a repeatable scene and the same frame limit, save, graphics settings and
sampling window. Compare an empty cache with the next launch using that cache.
For each core, subtract the first stats row from the last within the window.
Sum column 4 deltas and divide by summed column 3 deltas for time in AOT.
Columns 6 and 5 give the entry hit rate. Columns 7, 9 and 12 are shared totals
for successful compiles, restored entries and worker microseconds. Count them
once across cores. Use individual frame times for 1% lows.
