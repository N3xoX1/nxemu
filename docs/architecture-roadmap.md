# NXEmu architecture roadmap

Status: active roadmap, updated 2026-12-14 (post-AOT PR `feat/aot-tier`; G1 GPU lifetime/coherency). Companion of
`docs/gpu-ir-coherence-contract.md`, which defines the GPU IR and the memory
contract that most tracks below depend on.

## 1. Target

NXEmu must be faster and more accurate than static recompilations (recomps)
of the same games, on the same machine.

A recomp has three advantages:

1. **Native CPU code**, compiled ahead of time by an optimizing compiler.
2. **A graphics layer at the API level (NVN)**, so no pushbuffers, macros or
   register state to decode.
3. **All shaders known up front**, so no shader stutter.

It also has weaknesses an emulator can beat:

- one port per game, and each port has its own bugs;
- graphics runtimes that copy and read back data because they lack a full
  memory model (measured below);
- no shared, tested, optimized rendering core.

So the plan is to take the recomps' three advantages inside the emulator,
generically, and keep the emulator's strengths: one optimized core, one
memory contract and one test corpus for every game.

What "faster" means, measured on a game where a recomp exists:

- higher average FPS and better 1 % and 0.1 % lows;
- no shader or JIT stutter after the first install;
- RAM and VRAM at or under the recomp's;
- the same image as the hardware path (GPU capture corpus).

## 2. What the measures say

| Fact | Source |
|---|---|
| TOTK runs at about 207 FPS, or 227 FPS with PGO | bench 2026-12-03 |
| At ~150 FPS on desktop, only the GPU thread limited. +150 ns per draw cost 8–15 %; +1.5 µs per SVC was neutral (at ~220 FPS +1 µs per SVC costs 1.9 %, see T11) | sensitivity tests 2026-11-10/11 |
| The GPU thread spends about 1.4 µs per draw, with a flat profile. Micro-optimizations per draw are exhausted | G2 work |
| Moving work between threads per draw (G1, G2) was neutral: the handoff ate the gain | G1, G2 |
| NVN HLE through the Switch2RECOMP runtime, with a null backend: 210–242 FPS against 178 | track B, 2026-11-12 |
| The same, with real Vulkan rendering: 119 FPS against 178 | track B steps 1–2 |
| In that runtime, the submitting core spent 46 % in replay, and texture readbacks and mirror copies ran on a thread of their own | track B profile |
| JIT: tiering on the core thread costs 8 %; full JIT cache clears made 1–2 s drops | JIT work |
| Pipeline compile stalls are under 0.5 % of time on NVIDIA with a warm driver cache. A cold import is 96 % driver time | GPL phase 0, static harvest |
| Host GPU time for a TOTK frame was about 3.9 ms (about 250 FPS) in the track B profile | track B |
| **Update at ~220 FPS:** the GPU thread waits 20 % of the time, in one ~1 ms block per frame, with no guest syncpoint signal or present inside. The decode thread waits 45 % for guest commands | draw probe 2026-12-10 |
| GPU thread per draw: ~640 ns in the draw (binding setup ~440 ns, Vulkan command record 8 ns since the worker thread records), ~280 ns of other method work | draw probe 2026-12-10 |
| Dirty flags already fire only on value changes: skipping by IR block id would avoid 0.1–1.4 % of recomputes | IR probe 2026-12-10 |
| Guest core threads (3 busy cores): ~46 % guest code (main module 40 %, SDK 6 %), ~35 % waiting (each other, mostly WaitForAddress/SignalToAddress), ~12 % emulated kernel, scheduler, fibers and timing. The guest code profile is flat: the hottest block is 0.5 % | core probe and JIT sampling 2026-12-10 |

Three conclusions follow; the third updates the second:

1. **NVN HLE removes the decode cost.** A recomp-style runtime then loses that
   gain again in its own replay, readbacks and copies. NVN HLE must
   therefore feed NXEmu's own core, caches and memory contract, not a second
   engine.
2. **One GPU thread was the wall for every path at ~150 FPS:** hardware,
   NVN, and any recomp-style runtime. Recording on several threads only
   helps if the work that dominates the GPU thread (binding resolution,
   ~440 ns of ~640 ns per draw) moves too; recording itself is 8 ns.
3. **Update 2026-12-11: at ~220 FPS TOTK is limited by guest code speed**
   (T7.0). The GPU thread idles ~1 ms per frame. Frame time follows the
   guest threads' run time almost one to one: making guest code ~50 %
   slower per frame cost 32 % FPS (elasticity ~0.94). No single thread is
   the bottleneck: six job threads at priority 44, two per core on cores
   0-2, each run 28–49 % and wait 50–68 % on each other, and almost never
   wait for a core (1–3 % ready). The frame is a chain of job handoffs
   (26–58 wakeups per thread per frame), so any guest code speedup on any
   of them shortens it. **Asymmetry:** this ~0.94 elasticity holds downward
   and only up to ~15 % FPS on the test machine (frame 4.5 ms at 220 FPS
   against 3.9 ms of host GPU time); beyond that, **host GPU time (3.9 ms,
   ~256 FPS)** and then the GPU thread (80 % busy, ~3.6 ms) become the hard
   ceiling. Beating a native recomp therefore requires three simultaneous
   levers: function-level AOT CPU code + library HLE (T7/T12), parallel GPU
   recording + bindless descriptors (T2/T6a) once CPU speeds up, and cutting
   host GPU time via shader codegen and render-graph pass/barrier merging
   (T15). Raw guest code execution alone cannot beat a native recomp; NXEmu
   can beat it on the whole game by removing work a recomp still does
   (library code, sync, decompression, upscaling and kernel overhead) and by
   using each host's strengths (T11 to T16).

## 3. Tracks

Each track lists its gain, the evidence for it and its main risk. Tracks
marked **core** are on the critical path to beating recomps.

### T0. Safety net (done)

- GPU capture, replay and compare corpus: `feature/gpu-capture`.
- Coherency observer: step 1 of the contract.
- Gate for every track: corpus within tolerance, TOTK and Odyssey bench
  neutral or better, and checks on the bug-history games.

### T1. GPU IR and common rendering core (core)

- Content: sections 4 to 7 of the contract.
- Gains:
  - backends no longer depend on Maxwell; one core for Vulkan and Metal;
  - the state T2 workers need, decided before recording;
  - not draw cost by itself: skipping work by block id avoids only 0.1 to
    1.4 % of recomputes, and the IR hooks cost ~1 % today. That cost must be
    paid back by removing the register path of the moved state once the IR
    is the default.
- Neutrality rule: blocks carry IR concepts, not Maxwell encodings. Known
  leaks to fix before NVN (T3), Metal or T2 consume them:
  - raw `MsaaMode` sample modes and Tegra GOB `SurfaceLayout` / unused
    `volume` / `base_layer` in `TargetsBlock`;
  - Maxwell `scale`/`translate`/bypass (`transform_enabled`) and `clip_*`
    conventions in `ViewportsBlock` (frontend should lower to normalized
    viewports/scissors);
  - shader identity as program region plus GPU address (should be a
    frontend handle or hash);
  - GPU virtual addresses instead of the physical ranges contract 5.1 asks
    for (needed before ids become cache keys);
  - vertex attribute state still split between the pipeline key and the
    vertex buffers block;
  - backend consumers still gated on `maxwell3d->dirty` flags instead of
    IR block/slot change masks;
  - `DrawBlocks` pointing into mutable `MaxwellFrontend` slots instead of
    an immutable per-batch/frame arena (required for T2 workers).
- Risk: the cost of building the IR on the decode thread.
- First deliverable: direct draws on the IR, with an A/B setting.

### T2. Parallel command recording (core, unlocks GPU-thread wall)

The IR's immutable state blocks and declared memory accesses allow commands
to be recorded on several threads at once.

- **Ordering thread.** One thread walks the IR in order. It takes every
  decision that depends on order:
  - resource resolution;
  - coherency decisions and barriers;
  - query and conditional ordering.

  Its output is a list of **recording batches**, one per render pass or
  per group of compute dispatches. Each batch is self-contained.
- **Recording workers.** N workers turn batches into host command buffers:
  - on Vulkan, secondary command buffers, or primaries submitted in order;
  - on Metal, parallel render encoders.

  Each worker has its own descriptor pools and staging memory.
- **Submission** stays in IR order.
- The handoff happens once per batch (hundreds per frame), not once per
  draw (about 7,600 per frame in TOTK). That avoids the cost that sank G1
  and G2.
- Gain: removes the single GPU thread wall. On desktop TOTK at ~220 FPS the
  GPU thread currently idles ~1 ms per frame (CPU-bound, T7.0), so T2 yields
  ~0 % until CPU speeds up, and is then capped at ~15 % by host GPU time
  (3.9 ms) until T15 lowers it. Its largest upside is on Android/slower
  CPUs, GPU-thread-bound games, Switch 2 (higher draw counts), and once
  T7.2 removes the CPU bottleneck.
- Risk: frames with few huge passes (one worker does all the work). Mitigate
  by splitting a pass into several secondaries.
- Ceiling: host GPU time (about 3.9 ms a TOTK frame on the test machine,
  addressed by T15) and guest CPU (T7). The gain is expected, not measured:
  the T2 prototype must show it before anything else depends on it.
- **Before the prototype:** an Amdahl measure of what share of GPU thread
  time workers can take. Binding resolution (~440 ns per draw) is most of
  it; if it stays on the ordering thread the parallel part is close to the
  8 ns already on the worker. The design must resolve descriptors and
  bindings on the workers per batch, so **T6a (host descriptor model)** is a
  direct prerequisite of T2 (moved into phase E, not phase H).
- Prerequisite: all draw state of direct draws in immutable arena-backed IR
  blocks (workers cannot read mutable Maxwell registers or in-place frontend
  slots), coherency decisions outside the draw (contract step 5), T10
  Resource Lifetime Manager, and T6a descriptor model.

### T3. NVN HLE on the IR (core)

This replaces the plan of porting a recomp runtime (track B). The NVN
frontend produces IR like the hardware frontends do:

- NVN state objects become state blocks, built when the object is created,
  not per draw.
- NVN command buffers become IR streams. The translation runs where the
  guest records them, or on a translation thread, as track B step 1 did.
- Memory pools resolve to the same physical identities. Textures and
  buffers live in NXEmu's caches, so there are no mirror readbacks and no
  extra swizzle copies (track B's completion thread).
- Shaders: NVN programs carry Maxwell binaries, so they go through NXEmu's
  recompiler, not an external translator.
- Expected gain:
  - all of pushbuffer decode, macros and register state go away;
  - the guest NVN driver code stops running (about 1 ms per frame in TOTK);
  - with T2, the replay cost that limited track B is spread over the
    workers.
- Hybrid mode (contract 6.3): unimplemented functions fall back to the
  hardware path at submission boundaries. A game can start with partial NVN
  coverage.
- Scope rule (maintainability across Switch 1 & 2): TOTK alone uses 533 NVN1
  entry points, and Switch 2 introduces NVN2 with a new ABI. Do not build
  two 600-function HLE layers. Target only the **hot path** (immutable state
  objects + `NVNcommandBuffer` recording of draws, binds, copies and
  barriers → IR) inside one ABI-parameterized layer for NVN1/NVN2, letting
  cold setup and exotic calls fall back via hybrid mode.
- Compatibility pillars:
  - **Versioned NVN ABI table** (SDK version / NVN1 / NVN2 → entry points
    and struct offsets) instead of per-game hacks;
  - **Differential validation (`NVN HLE` vs hardware path)** comparing both
    emitted IR blocks and rendered frames on the same capture/scene;
  - **Automatic hybrid fallback detector** at submission boundaries whenever
    a game mutates command buffers in memory or invokes an uncovered call.
- Risk:
  - NVN coverage per game (533 entry points in TOTK) and NVN2 ABI divergence;
  - games that bypass NVN, which the hybrid mode covers.

Plan:

1. Census and HLE hooks (track B PR1, already done) rebased on the IR
   branch.
2. NVN frontend for TOTK draws on IR direct draws, as soon as T1 has
   them. Image checked against the hardware path with the capture corpus.
3. Coverage and hybrid fallback.
4. Measure against the hardware path and track B.

### T4. Buffer V2: zero-copy guest memory

- Guest memory is imported as host memory. 32 MiB chunks are already
  imported for some paths. Buffers become views of it:
  - no uploads and no duplicate copies;
  - coherency comes down to visibility and barriers.
- Tracking moves to byte ranges. The observer showed that 98 % of TOTK's
  GPU buffer writes are partial pages.
- Gains:
  - upload cost, RAM, and much of section 2.3 of the contract;
  - fewer CPU writes take the slow path (about 1 in 28 in TOTK today).
- Risk:
  - drivers without host memory import (some Android), which need a
    staged fallback;
  - GPU access to host memory is slower for data read many times, so keep
    device-local copies for those buffers.
- Prerequisite: the coherency manager (contract step 5).

### T5. Texture V2

- Images keyed by physical range and layout. Representations are explicit
  (contract 5.4), and declared views replace heuristic overlap resolution.
- Gains:
  - reliability: most of the coherency bug history is in image aliasing;
  - VRAM;
  - simpler code.
- Risk: the size of the change, done one format class at a time behind the
  corpus.

### T6. Host descriptor model (T6a) & AOT shaders/pipelines (T6b)

Split into two independent parts because T2 depends on T6a:

- **T6a. Host descriptor model (prerequisite of T2, phase E):** descriptor
  buffers / bindless on Vulkan and argument buffers on Metal. Cuts
  descriptor writes (12–18 % of track B's replay, ~10 % of NXEmu draw cost)
  and allows T2 workers to resolve bindings without global descriptor-pool
  locks. Fallback path kept for Android drivers without descriptor buffers.
- **T6b. Shaders and pipelines ahead of time (independent):**
  - Shader packs (NXShader, static harvest) give recomp-like zero stutter
    for Nintendo games.
  - NVN programs are known when the game creates them, so with T3, compile
    at load, as a recomp does.

### T7. CPU: emulator-built recompilation

The recomps' CPU advantage is ahead-of-time optimized code. NXEmu can build
it itself, generically. What is already known (JIT work 2026-11): JIT time is
guest memory 33 %, integer ALU 36 %, FP 16 %, block entry and exit 7.5 %;
local code generation cuts are done; on-core tiering cost 8 %; a region JIT
with the same code generator was neutral. What remains are design limits:
everything is retranslated every boot and after a cache clear, and there is
no tier that can spend real optimization time.

- **T7.0 Critical path (done 2026-12-11).** TOTK at ~225 FPS, same build
  with a JIT that adds a chain of dependent cycles at each block entry
  (`NXEMU_JIT_SLOW=q`, about q/4 cycles per guest instruction, TEMP patch
  `temp-t70-thread-probe-jit-slow.patch` in the bench kit):

  | Added cost | FPS (2 runs) | Change |
  |---|---|---|
  | none | 223.6 / 225.9 | — |
  | ~1 cycle per guest instruction | 193.9 / 192.8 | −14 % |
  | ~2 cycles per guest instruction | 157.7 / 159.3 | −29.5 % |

  A per guest thread probe (running, runnable without a core, waiting;
  scheduler hooks, 30 s window) gives 10.8 ms of guest thread run time per
  frame at 222 FPS, 16.2 ms at 151 FPS with the slowest setting: +50 % run
  time for +47 % frame time. The six job threads (priority 44, pinned two
  per core on cores 0-2) carry 96 % of it; core 3 is not used by the game.
  Consequences:
  - guest code speed is the critical path: each 10 % of guest run time
    removed is ~9 % FPS. T7.2 is the main CPU lever.
  - T12 is bounded by the SDK share of guest time (~6 %, so ~5 % FPS).
  - T14 brings nothing to TOTK: its threads wait for a core 1–3 % of the
    time. It stays for Switch 2 and the global lock design.
  - Handoff latency (~26–58 wakeups per thread per frame) is where T11
    work would act; its ceiling was measured at ~2 %.
- **T7.1 Persistent code cache.** Translated A64 code is saved per game
  build with its relocations (block links, dispatch, callbacks, constant
  pool) and **fastmem fault-table metadata** (host RIP → fallback stub for
  SEH/VEH GPU page-watch traps, required so cached loads/stores never crash
  on protected pages). Keyed by `(NSO build_id, module_offset)` (safe across
  ASLR and dynamic NROs), emulator build, `JitState` ABI hash, JIT options
  and host CPU ISA flags (AVX2/BMI2/AVX-512), validated by hashing `.text`
  once per NSO load (XXH3). Removes JIT warm-up stutter and cache-clear
  drops, and gives a stable native module format that later tiers install
  into atomically.
- **T7.2 Background function-level AOT tier (Cranelift — fast SSA backend).** Because a region
  JIT with Dynarmic's codegen was neutral and 33 % of CPU time is guest
  memory plus call/dispatch overhead, T7.2 does **not** extend Dynarmic's
  block IR: Dynarmic stays Tier 0 (instant boot, cold code, SMC), while
  background workers compile hot functions (~10 % of functions ≈ 85–90 % of
  CPU time, ~1–2 s on 8–16 cores) using a fast function-level compiler
  (Cranelift) with:
  - native `CALL`/`RET` exploiting the host CPU Return Stack Buffer (RSB)
    for direct calls, and inline caches for `BLR`/jump tables;
  - guest stack-frame promotion (SROA): `SP`-relative locals become host
    SSA registers (cuts the 33 % guest memory cost and avoids page-watch
    traps on locals);
  - inlined T12 HLE intrinsics (`memcpy`, `memset`, math, sync wrappers)
    with zero call overhead.
  Installed atomically through the T7.1 format so gameplay starts at 0 s
  wait and reaches recomp-class speed within seconds, then loads in tens of
  ms on subsequent boots.
  The figures above (function share, compile time) are estimates to
  measure in C2.0, not results. Correctness guards each optimization needs:
  - native `RET` checks the guest return address against the pushed one
    and falls back to dispatch when they differ (guest code rewrites `LR`
    or the stack: `longjmp`, fibers in `nn::os`, unwinding);
  - stack promotion only for locals whose address never escapes (passed
    to a callee, stored to memory, shared with another thread); others stay
    in guest memory;
  - inlined HLE intrinsics keep the guest-visible memory effects and
    faults of the code they replace.
  **C2.0 spike before C2.2:** Cranelift is a code generator only: it
  takes its own IR (CLIF) and emits host code, it does not read guest A64
  code. NXEmu has to write the lifter that turns guest A64 functions into
  CLIF, either directly or by translating the Dynarmic IR that Dynarmic's
  A64 frontend already produces (blocks stitched into one function). Only
  the x86-64 output is needed: ARM64 hosts (Android, Apple Silicon) run
  guest code through NCE. The spike lifts a few hot TOTK functions and
  measures compile time and speed against Dynarmic, plus the toolchain
  cost (Rust/cargo inside MSBuild and CMake, for Windows and Linux x86-64).
  The other candidate is an own SSA backend fed by the same Dynarmic IR. The
  measure picks one; the T7.1 format stays neutral (code blob + relocations
  + fault table + code generator id) so either fits.
  Ceiling on TOTK desktop: ~15 % FPS until T15 lowers host GPU time;
  larger on slower CPUs (Android, Steam Deck) and CPU-bound games.
- **T7.3 Heavy optimizing / pre-compile tier (optional LLVM `-O2`).**
  Recompiles only the hottest 1–5 % of profiled functions in the background
  or between sessions (or full NSO on user-triggered pre-compile, like
  shader warmup) to close the final 5–10 % gap against a C++ recomp.
- Switch 2 uses A64 (Cortex-A78C, ARMv8.2-A+): every tier carries over once
  LSE atomics, FP16 and DotProd are supported (T16). ARM64 hosts run guest
  code natively (NCE) and use T7.1/T12 patching for hot SDK calls and code
  NCE cannot run.
- Risk: invalidation correctness (NRO unload, rare RWX/JIT guest pages),
  fastmem fault-table accuracy, and integrity checks (checksum of each
  entry; an HMAC adds nothing without a secret the local user cannot read)
  before loading executable code from disk. Tested with the differential fuzzer
  (`jit_fuzz`) on cached and AOT code.

### T14. Emulated kernel scheduler for N cores

- Today: one global scheduler spinlock, `UpdateHighestPriorityThreads` over
  every core, a reschedule fan-out that costs ~0.8 µs per wakeup, and
  `NUM_CPU_CORES = 4` fixed at compile time.
- Target: per-core run queues and locks, cross-core wakeups that touch only
  the target core, and a core count given by the platform (4 for Switch 1,
  more for Switch 2). Same HOS-visible behaviour (priorities, affinity,
  migration), checked by kernel tests.
- Gain on TOTK is bounded by the SVC sensitivity (~2 %); the reason is
  Switch 2, where more cores make the global lock grow, and removing a
  design limit inherited from yuzu.

### T11. Guest sync and kernel fast paths

Measured on TOTK at ~220 FPS (2026-12-10):

- ~220 000 SVCs per second: SignalToAddress ~47 000 at ~1.36 µs (scheduler
  spinlock ~0.2, UpdateHighestPriorityThreads ~0.2, EnableScheduling ~0.8),
  WaitForAddress ~47 000 (a quarter switch threads), the rest ~0.8 µs. JIT
  exit and entry around an SVC cost 15–40 ns.
- 97 % of signals wake a waiter: the game hands work between threads ~56 000
  times per second. 65 % of handoffs reach guest code within 1 µs, 84 %
  within 2 µs; the long tail is a woken thread waiting for its core.
- Idle cores: 95 % are woken during the 50 µs spin; 5 % go through the OS
  wait, ~7.5 µs to wake.
- **Sensitivity: +1 µs on every SVC costs 1.9 % FPS** (220.8 -> 216.7, 3 of 3
  pairs). Making SVCs nearly free would gain about 2 %.

So T11 is a small lever (~2 %). Worth doing later as one cheap change
(lighter rescheduling when the woken thread goes to another core), not a
priority. The main CPU lever is the speed of guest code itself (T7).

### T12. HLE of guest library code

- Designed for both SDK generations (Switch 1 and Switch 2) from the start.

- The SDK is ~6 % of guest time on TOTK (NVN driver, libc, nn::os). Hot SDK
  functions (memory copies, math, sync wrappers) are replaced by host
  implementations by symbol; NVN goes through T3. A recomp usually still
  runs this code; replacing it is where an emulator can be faster than a
  recomp.

### T13. Platform strategy

- **ARM64 hosts (Android, Apple Silicon):** guest code runs natively (NCE,
  `nxemu-cpu/nce`), so guest code speed is close to native and the
  remaining costs are T11 and T12. Metal on the common rendering core
  (T1) on Apple.
- **x86-64 desktop:** JIT plus the optimizing and ahead-of-time tiers of T7,
  using wide vectors where the guest code allows. More cores feed T2
  parallel recording and background compilation.
- Every track keeps one architecture across hosts; only the code execution
  tier and the graphics backend differ.

### T8. Threads and locks

- One owner per structure. Pipeline stages (decode, order, record, submit)
  linked by lock-free queues.
- Lock-order detector and invariant checks in debug builds.
- Gains:
  - fewer waits (the decode thread blocked 13 % on `buffer_cache.mutex`);
  - fewer deadlock classes.

### T9. Maintainability & build-enforced architecture

- `RasterizerInterface` (72 virtual functions) shrinks to the contract's
  questions (contract 5.6) plus the IR interface.
- The 3,000-line template headers (buffer and texture caches) are split
  into compiled units (faster builds, no stale-template traps, smaller
  binaries).
- **Build-enforced module boundaries:** split `yuzu_video_core` into
  separate targets (`gpu-ir`, `gpu-coherence`, `gpu-frontend-maxwell`,
  `gpu-frontend-ampere`, `gpu-frontend-nvn`, `gpu-backend-vulkan`,
  `gpu-backend-metal`) where CMake/MSBuild **forbids** backends and
  `gpu-coherence` from including `maxwell_3d.h`.
- **Release build pipeline:** automate PGO + LTO (already measured +10 % on
  TOTK: 207 → 227 FPS).

### T10. Resource Lifetime & Memory Budget Manager (core, before T2)

- Content: one owner for the destruction of every host resource (buffers,
  images, views, samplers, descriptor sets, staging memory). A resource is
  freed or reused only after every command that references it has completed:
  invariant I4 of the contract. Ids and generations of IR blocks are the keys.
- **Global RAM/VRAM Memory Budget Manager (built on T10):** replaces ad-hoc
  per-cache GC with LRU eviction of cold textures/buffers (transparently
  re-uploaded from guest RAM on reuse), strict RAM caps on resident
  JIT/AOT code (reloaded on demand from T7.1), and removal of shadow copies
  once T4 zero-copy lands. Essential for Android (8–12 GB shared), Apple
  Silicon unified memory, and Switch 2 (12 GB guest RAM).
- Why a track of its own: today each cache frees on its own rules (ticks,
  frame counts, garbage collection passes). With one recording thread that
  holds; with T2's workers recording in parallel, a resource can be
  referenced by a batch still being recorded on another thread. A single
  manager that tracks the last command using each resource is the condition
  for T2, and later for T4 and T5.
- Gain: no use-after-free class of crashes (the shader UAF fixed in
  19cb98ef23 was one), memory freed as soon as it is safe instead of after
  fixed delays, predictable memory ceiling.
- Risk: the cost of tracking per command. Track per recording batch, not
  per draw. Must be **multi-queue timeline-native** (graphics + async
  compute) from day 1 for Switch 2.

### T15. Host GPU time & shader codegen (core, breaks the 3.9 ms ceiling)

Even with zero CPU and GPU-thread overhead, host GPU time (~3.9 ms on TOTK)
caps performance at ~256 FPS. Recomps beat emulators here through cleaner
shaders and fewer redundant render-pass loads/stores and barriers.

- **T15a. Shader recompiler optimization passes (independent):** refactor
  towards a shared high-level SSA IR fed by Maxwell SASS and Ampere SASS
  (Switch 2: mesh/task shaders, VRS, native FP16/DP4A), with real
  optimization passes (constant folding from known uniforms, dead flag and
  carry elimination, redundant FP16/FP32 conversion cleanup, CFG
  simplification, subgroup/wave ops).
- **T15b. Render Graph pass & barrier merging (on IR batches):** compile each
  IR recording batch before host encoding to merge compatible render passes,
  deduce `LOAD_OP_DONT_CARE` / `STORE_OP_DONT_CARE` on transient targets
  (large gain on both desktop and mobile TBDR GPUs), and emit minimal
  barriers.
- **T15c. Device-local VRAM promotion (with T4):** keep zero-copy host
  memory for streamed/uniform buffers, but automatically promote hot static
  buffers read every frame to device-local VRAM to avoid PCIe bottlenecks.

### T16. Switch 2 platform & HLE readiness (T239 / Cortex-A78C / 12 GB)

Tracks specific to Switch 2 that do not belong solely to Ampere 3D:

- **ARMv8.2-A+ ISA extensions:** LSE atomics (`LDADD`/`CAS`/`SWP`),
  `FEAT_FP16`, `DotProd`, `RCpc` across Dynarmic, NCE and T7.2/T7.3.
- **12+ GB memory scaling:** replace 4 GB-sized flat page tables
  (`compressed_device_addr`, write trackers, observer maps) with sparse or
  hierarchical structures that preserve L3 cache footprint.
- **Multi-queue async compute:** graphics + async compute queues ordered by
  timeline semaphores in the IR, Coherence Manager and T10.
- **Switch 2 accelerator HLE & pacing (recomp advantage):**
  - **FDE (File Decompression Engine):** native multi-threaded decompression
    for faster streaming/loading than hardware;
  - **DLSS / Tensor HLE:** intercept NVN2 DLSS calls and route to native
    host DLSS / FSR / XeSS;
  - **`audren` SIMD & presentation pacing:** protect 1 % and 0.1 % lows at
    240+ FPS.

### T17. Reliability, CI, fuzzing & diagnostics (independent)

- **Headless ROM-less unit tests:** coherency state-machine tests (aliases,
  in-flight remaps, partial writes, readback + CPU write) and synthetic GPU
  IR frontend/backend tests.
- **Sanitizers & validation in nightly CI:** run `nxgpureplay` corpus under
  ASan / UBSan / TSan + Vulkan Validation Layers (essential before T2/T10).
- **Differential fuzzers:** `jit_fuzz` (Cranelift/LLVM AOT vs Dynarmic) and
  `shader_fuzz` (new SSA optimization passes vs reference).
- **Diagnostics & crash resilience:** GPU breadcrumbs
  (`VK_NV_device_diagnostic_checkpoints` / `VK_AMD_buffer_marker`) tagged
  with IR batch/command id, GPU watchdog, and lightweight live frame
  breakdown HUD (guest CPU / decode / GPU thread / host GPU ms / waits).

### T18. Async IO, VFS & decompression (independent)

- Lock-free asynchronous NCA/RomFS read & crypto pipeline, multi-threaded
  LZ4/Zstd decompression cache (shared foundation for Switch 2 FDE HLE),
  and parallel boot loading of T7.1 code cache and shader packs for
  recomp-class boot and load times.

## 4. Independent workstreams and PR-sized milestones

Unrelated tracks are split into **six independent workstreams** so each
can land as small, reviewable PRs in parallel without blocking the others.
Large milestones are broken into sequential PR steps inside their stream.

### Execution order & dependencies (post-AOT, GPU-limited)

With the CPU AOT tier (`C1–C2`) implemented and verified across games (97–100 %
AOT hit rate, 0 crashes on the 20-game batch), heavy titles like TOTK are now
primarily **GPU-limited** (host GPU shader/pass time ~3.9 ms + GPU-thread prep).

#### Strict dependencies (must follow order)
- **GPU core chain:** `G1.1` (Lifetime T10) → `G1.3` (Coherency Manager) → `G2.1–G2.4` (Direct-draw GPU IR default) → unlocks **`H2`** (Render Graph), **`S1`** (NVN HLE on IR), **`G3`** (Parallel recording), **`G4`** (Buffer/Texture V2), **`S2.4`** (Ampere frontend).
- **AOT follow-up chain:** `C2.PR` (rebase & merge AOT PR on `master`) → `C2.4` (backend split & single source of truth) → `S2.1` (ARMv8.2+ ISA in AOT).

#### Anytime / independent PRs (0 dependency — schedule whenever convenient)
- **`H1` (Shaders SSA + AOT shader packs):** **#1 immediate FPS lever** now that CPU AOT is done; completely independent of `G1/G2`.
- **`K1` (`nxemu-os` IPC / `nvdrv` / teardown):** independent; improves 1 % lows, boot/stop reliability and Switch 2 readiness.
- **`Q1` / `Q2` / `Q3` (CI/fuzzing, `yuzu_video_core` split, async NCA/RomFS IO):** independent PRs anytime; `Q3` cuts loading times immediately.
- **`C2.3b` (extra SDK HLE: `memmove`, `memcmp`, math, zlib/lz4/zstd) & `C3.2–C3.3` (N-core scheduler, `audren` SIMD):** independent of GPU work.
- **`S2.1–S2.3` (ARMv8.2 ISA, >4 GB sparse memory/fastmem, FDE/DLSS HLE):** independent of `G2`.

#### Recommended PR waves
1. **Wave 1 — Land CPU gains & break the GPU wall (immediate FPS):**
   `C2.PR` (AOT PR rebased on `master`) · `H1.1` (`shader_fuzz`) → `H1.2` (shader SSA opts) → `H1.3` (AOT shader packs).
2. **Wave 2 — Reliability, 1 % lows & maintainability (parallel):**
   `G1.1` (T10 Resource Lifetime) → `G1.3` (Active Coherency Manager) · `C2.4` (modularize & deduplicate AOT backend + compiler invariants) · `K1.1–K1.2` (`nvdrv` lock-free + session teardown) · `Q3.1` (async IO).
3. **Wave 3 — GPU IR default & Render Graph:**
   `G2.1–G2.4` (Direct-draw IR default) → `H2.1–H2.2` (Render Graph pass merging & minimal barriers) · `Q3.2` (parallel boot warm-up, peanuts-native style).
4. **Wave 4 — High-level shortcuts, parallel GPU & Switch 2:**
   `S1.1–S1.3` (surgical NVN HLE on top 10–15 hot calls + unnecessary CPU fence elimination, ScarletNX style) · `G3.1–G3.3` (T6a descriptors + T2 parallel recording) · `G4.1–G4.3` (Buffer/Texture V2) · `S2.1–S2.4` (Switch 2).

---

### Workstream 1 — GPU IR, Coherency & Parallel Recording (sequential core)

| Milestone | Status | PR steps | Exit criterion |
|---|---|---|---|
| **G0** (gate) | **Done** (`ff03b4109c`) | **G0.1** Review-2 fixes (`DrawDeferred` IR emit, Metal `ShaderCache` channel switch, `LoadChannel` reset, remove `StagesMatchRegisters`, `SameRenderTargetInfo` pitch, `nxgpureplay` isolation) | IR-off FPS back to parity (0 % regression); replayer independent of user config |
| **G1** (Phase C) | **Done** (`G1.1`–`G1.3`) | **G1.1** *(done)* Multi-queue timeline-native T10 `ResourceLifetimeManager` + `TimelineDestructionQueue` (Vulkan & Metal) + `BatchLease` + LRU memory budget hooks · **G1.2** *(done)* Deterministic fast readback in replayer · **G1.3** *(done)* Active `Coherence::Manager` (64-shard `FlatPageMap` + exact 4 KiB lock-free active/alias bitmaps + adaptive byte masks + unknown-extent bounds, replacing duplicated `Observer`) behind `NXEMU_COHERENCE_MANAGER=1\|verify` + ROM-less unit test `test_coherence_lifetime` | 5/5 GPU captures match (default & active); TOTK default 220.6 vs 216.8 FPS (+1.8 %, min 197 vs 169), active 215.4 FPS (min 198.5, -74 MiB RAM); every buffer/image/view/framebuffer/fence freed via T10 |
| **G1.R** (Retire legacy coherency, 5.9) | **Done (R1–R5)** | Retired 21 legacy coherency structures across `BufferCache`, `TextureCache`, `QueryCache`, and Vulkan/Metal rasterizers into always-on `Coherence::Manager`: **R1** *(done, `8e2573b8ee`)* Replaced 4 lock-free write-hint bitmaps (`gpu_write_history`, `gpu_modified_pages`, dual `compute_writes`, -512 KiB) · **R2** *(done, `cc92983c37`)* Moved 5 `BufferCache` GPU range sets (`gpu_modified_ranges`, `uncommitted`/`committed`, `downloaded_ranges`, `untracked_gpu_writes`) into `Coherence::Manager` with auto-synced lock-free page bitmap · **R3** *(done, `e5032a1852`)* Unified 8 duplicated `BufferCache`/`TextureCache` protected-download fields into `ProtectedLane` · **R4** *(done, `aaf9b90b8e`)* Replaced stale coarse 4 KiB `WordManager::Type::GPU` queries on `OnCPUWrite`, `DiscardOverwrittenGpuData`, `CachedWriteMemory`, `GetFlushArea`, `BindHostIndexBuffer`, and `BindHostGraphicsUniformBuffer` with live `Coherence::Manager` state and synced `UnmarkRegionAsGpuModified` on async retirement · **R5** *(done, `029ae743b9`)* Unified 4 `QueryCache` & `RasterizerMetal` query-result page bitmaps (`active_async_pages`, `protected_result_pages`, `held_result_pages`, `m_protected_result_pages`) into `Coherence::Manager`. Remaining `TextureCache`/`DeviceMemoryManager` page counts move to IR `Declare()` in G2/G4. | all 5 waves passed 3 unit suites (`coherence_lifetime`, `buffer_bounds`, `nce_write_streams`) + 5/5 GPU captures; paired TOTK A/B: 199.23 vs 195.37 avg FPS (+2.0 %, med +2.8 %), -0.44 CPU ms/f, -42 MiB RAM |
| **G2** (Phase D) | Open (needs G1) | **G2.1** Neutralize existing 4 blocks (`MsaaMode`, `SurfaceLayout`, normalized `ViewportsBlock`, arena-backed immutable `DrawBlocks`) · **G2.2** Move remaining direct-draw state (pipeline key, dynamic state, textures/samplers) · **G2.3** Replace `maxwell3d->dirty` gating with IR block/slot change masks · **G2.4** Flip `NXEMU_GPU_IR_USE` to default and delete old register path | no register read in direct draw path; IR on at FPS parity or better |
| **G3** (Phase E) | Open (needs G2) | **G3.1** T6a Host Descriptor Model (Vulkan descriptor buffers / bindless, Metal argument buffers, fallback) · **G3.2** T2 Amdahl measure with worker binding resolution · **G3.3** T2 Parallel Command Recording prototype on direct draws | binding resolution runs on workers; recording scales on TOTK and GPU-thread-bound games |
| **G4** (Phase E2 + G) | Open (needs G2) | **G4.1** Extend IR to indirect, compute, clears, copies · **G4.2** T4 Buffer V2 (zero-copy + T15c hot device-local promotion) · **G4.3** T5 Texture V2 (one format class at a time) + retire old structures per contract 5.9 | stability, lower RAM/VRAM; old coherency structures retired |

### Workstream 2 — CPU AOT Recompilation & Kernel (100 % independent of GPU)

| Milestone | Status | PR steps | Exit criterion |
|---|---|---|---|
| **C0** | **Done** | T7.0 critical path (2026-12-11): guest code speed sets TOTK frame (elasticity ~0.94, ceiling ~15 % FPS on TOTK desktop before T15) | — |
| **C1 + C2** | **Done (PR open `feat/aot-tier`)** | **C1** `.nxaot` disk cache format, XXH3/checksums, relocations, VEH/SIGSEGV fastmem fault tables · **C2.0–C2.3** Own SSA x64 backend (won C2.0 spike), hot-function profiler, background worker, HLE `memcpy`/`memset`, FPCR FZ, inline leaves, group leaves, call liveness, shared cold exits, zero-frame leaves, local BR, preemption, invalidation, heap code-buffer deduplication (-108 to -326 MiB RAM), enabled by default, differential fuzzer (`--fuzz` + `--pool-slices`) · **C2.PR** Rebased cleanly onto `upstream/master` and pushed to `origin/feat/aot-tier` | 0 s boot wait; 99.8 % AOT hit rate (97.3 % residency); +6 % TOTK FPS warm, +71 MiB peak RAM; CI green Windows + Linux x64 |
| **C2.4** (AOT hygiene & SDK HLE) | **C2.4a–b Done** (in `feat/aot-tier`) | **C2.4a** *(done)* Single-source `tools/c20-spike` adapter against `src/nxemu-cpu/aot/` · **C2.4b** *(done)* Split backend into 5 modular files + compile-time invariants (`NXEMU_AOT_CHECK_INVARIANTS`) + verified HLE `memset` · **C2.4c** *(open)* Extra SDK HLE intrinsics (`memmove`, `memcmp`, vector math, zlib/lz4/zstd — T12 / peanuts-native) | single backend copy; invariants catch codegen bugs at compile time; `--pool-slices` in CI |
| **C2.5** (AOT codegen vs static recomp, post-PR) | Open (independent) | Close the remaining ~1.5–2× pure-CPU gap against static recompilation inside our own fast backend (no LLVM): **C2.5a** Global SSA linear-scan register allocator across full function CFG (cuts intra-function `[r15+off]` traffic, ~15–25 % smaller code) · **C2.5b** Dual AOT→AOT fast entry (keep exact entry for dispatcher/BLR; add direct-call fast entry keeping `X0..X3` in host GPRs and omitting dead `NZCV` preservation) · **C2.5c** Strict hot/cold arena splitting (move NaN fixups, `MarkWriteTrackPage` thunks, error/preempt exits to a cold tail section to relieve L1i). *Note:* removing inline `write_track_map` store checks on hot paths is a GPU/OS problem and depends on NVN HLE (`S1`) or command-level coherency (`G1.3`/`G2`). | `scene_update` / `nvn_cmd` approach 2.5–3.5× Dynarmic; ~15–25 % smaller AOT arena; 0 fuzz failures |
| **C3** (T7.3 + T14/T11) | Partial (fast SVC `CNTPCT_EL0` + idle policy done) | **C3.1** Optional LLVM `-O2` tier (top 1–5 % hot functions, only if CPU-bound games still justify it) · **C3.2** T14 N-core lock-free scheduler (dynamic core count + T11 inline SVC fast paths) · **C3.3** `audren` SIMD & presentation pacing | Switch 2 N-core scalability; improved 1 % / 0.1 % lows |

### Workstream 3 — Host GPU Time & Shader Codegen (priority #1 post-AOT)

Breaks the ~3.9 ms host GPU ceiling on TOTK (~256 FPS) and prepares Ampere:

| Milestone | Status | PR steps | Dependencies | Exit criterion |
|---|---|---|---|---|
| **H1** (T15a + T6b) | **Open — High Priority** | **H1.1** `shader_fuzz` differential harness · **H1.2** SSA optimization passes (constant folding, dead flags/carry, FP16/FP32 cleanup, CFG, subgroup ops) · **H1.3** T6b AOT shader packs & load-time parallel warm-up | **None** (anytime) | lower host GPU ms on TOTK; zero shader stutter after install |
| **H2** (T15b) | Open | **H2.1** IR batch Render Graph builder · **H2.2** Pass merging, `LOAD_OP_DONT_CARE` / `STORE_OP_DONT_CARE` deduction, minimal barriers | Needs **G2** | fewer render-pass splits & barriers; lower host GPU time on desktop & TBDR mobile |

### Workstream 4 — Frontends & Switch 2 Readiness (plug-in)

| Milestone | Status | PR steps | Dependencies | Exit criterion |
|---|---|---|---|---|
| **S1** (T3 NVN HLE) | Open | **S1.1** Rebase census/hooks + versioned NVN ABI table · **S1.2** Differential harness (`NVN HLE` vs hardware IR & image) · **S1.3** Surgical hot-path NVN HLE on top 10–15 calls (`BindVertexBuffer`, `BindUniformBuffer`, `BindTexture`, `DrawElements`, `CopyBuffer`, `SyncWait` — ScarletNX style) → GPU IR + skip unnecessary CPU fence/syncpoint waits when IR proves no CPU consumer + automatic hybrid fallback | Needs **G2** | TOTK image matches hardware path; FPS above hardware path without per-game hacks |
| **S2** (T16 Switch 2) | Open | **S2.1** ARMv8.2-A+ ISA (LSE, FP16, DotProd, RCpc) in Dynarmic/NCE/AOT · **S2.2** 12+ GB sparse page/coherency tables + >4 GB fastmem / `write_track_map` / `flat_disp` scaling · **S2.3** FDE multi-thread HLE + DLSS → host DLSS/FSR/XeSS HLE · **S2.4** Ampere 3D/compute/copy frontend & Ampere SM shader ISA | **S2.1–S2.3 independent**; S2.4 plugs into G2/H1 | ready for T239 / Switch 2 workloads |

### Workstream 5 — Reliability, Maintainability & IO (independent PRs anytime)

| Milestone | Status | PR steps | Exit criterion |
|---|---|---|---|
| **Q1** (T17) | Partial (CPU fuzz + game batch done) | **Q1.1** ROM-less coherency & IR unit tests · **Q1.2** Nightly `nxgpureplay` ASan/UBSan/TSan + Vulkan Validation · **Q1.3** GPU breadcrumbs, watchdog & live frame-breakdown HUD | races/UAF caught automatically; instant bottleneck attribution |
| **Q2** (T8 + T9) | Open | **Q2.1** Lock-order detector & lock-free stage queues · **Q2.2** Split 3k-line cache headers into `.cpp` · **Q2.3** Split `yuzu_video_core` into separate build targets forbidding `maxwell_3d.h` in backends + PGO/LTO CI · **Q2.4** Metal on common IR core | faster builds, zero Maxwell leaks into backends, one core for Vulkan & Metal |
| **Q3** (T18) | Open | **Q3.1** Lock-free async NCA/RomFS IO + multi-thread LZ4/Zstd cache · **Q3.2** Parallel boot loading & asset/shader warm-up (peanuts-native style) | recomp-class boot & loading times |

### Workstream 6 — HOS Kernel, IPC & `nvdrv` (`nxemu-os`, independent PRs anytime)

| Milestone | Status | PR steps | Exit criterion |
|---|---|---|---|
| **K1** (IPC / `nvdrv` / Teardown) | Open | **K1.1** Remove global mutex contention in `nvdrv` ioctl/channel paths & fence polling · **K1.2** Typed zero-copy IPC buffers, transaction lifetime & clean cancellation · **K1.3** Whole-session teardown & repeated start/stop stress test (0 leaked threads, handles or VRAM) | lower 1 % low spikes; 50× consecutive launch/stop passes cleanly |

- Structural changes first: measures decide between designs and check the
  result, they do not drive a series of micro changes.
- Order revised 2026-12-13 after C2 AOT delivery: split into 6 independent
  PR-oriented workstreams, explicit strict-dependency vs anytime PR matrix,
  `H1` promoted to Wave 1 (GPU-limited post-AOT), `C2.4` AOT modularization/dedup
  and `K1` (`nxemu-os` IPC/`nvdrv`/teardown) added, and surgical ScarletNX /
  peanuts-native ideas integrated without per-game hacks.

## 5. Open questions

1. Which recomp games can serve as references for "faster than the
   recomp", and on which machines?
2. What batch granularity does T2 need on TOTK, and is it enough on games
   with few large passes?
3. How much of NVN do the top games use beyond TOTK's 533 entry points?
4. Which Android drivers support host memory import and descriptor
   buffers?
5. How far does Cranelift (T7.2) get against a native recomp before LLVM
   `-O2` (T7.3) is worth the compile-time budget?
6. How much of TOTK's 3.9 ms host GPU time comes from shader codegen (T15a)
   versus redundant render-pass loads/stores and barriers (T15b)?
