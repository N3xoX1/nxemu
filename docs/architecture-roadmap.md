# NXEmu architecture roadmap

Status: design draft, 2026-12-10. Companion of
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
   of them shortens it. GPU tracks keep their value for robustness,
   Switch 2 and GPU-heavy games, and the GPU thread (80 % busy) becomes the
   wall again as soon as the CPU side is faster. Raw guest code execution
   cannot beat a native recomp; NXEmu can beat it on the whole game by
   removing work a recomp still does (library code, sync and kernel
   overhead) and by using each host's strengths (T11 to T13).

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
  leaks to fix when NVN (T3) or Metal consume them: raw `MsaaMode` sample
  modes, shader identity as program region plus GPU address (should be a
  frontend handle or hash), GPU virtual addresses instead of the physical
  ranges contract 5.1 asks for (needed before ids become cache keys), and
  the vertex attribute state still split between the pipeline key and the
  vertex buffers block.
- Risk: the cost of building the IR on the decode thread.
- First deliverable: direct draws on the IR, with an A/B setting.

### T2. Parallel command recording (core, largest lever)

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
- Gain: past the single GPU thread wall that bounds every path today. This
  is the change that can move TOTK well past the current ceiling.
- Risk: frames with few huge passes (one worker does all the work). Mitigate
  by splitting a pass into several secondaries.
- Ceiling: once the GPU thread wall is gone, the next limits are host GPU
  time (about 3.9 ms a TOTK frame on the test machine) and the guest CPU
  (T7). The gain is expected, not measured: the T2 prototype must show it
  before anything else depends on it.
- **Before the prototype:** an Amdahl measure of what share of GPU thread
  time workers can take. Binding resolution (~440 ns per draw) is most of
  it; if it stays on the ordering thread the parallel part is close to the
  8 ns already on the worker. The design must resolve descriptors and
  bindings on the workers per batch (with T6's descriptor model).
- Host GPU time (~3.9 ms per frame against ~4.5 ms at 220 FPS) caps the
  TOTK upside of T2 at ~15 % on the test machine; its value is larger on
  GPU-thread-bound games and slower CPUs (Android).
- Prerequisite: all draw state of direct draws in IR blocks (workers cannot
  read mutable Maxwell registers), and coherency decisions that no longer
  happen inside the draw (the contract, step 5).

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
- Risk:
  - NVN coverage per game (533 entry points in TOTK);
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

### T6. Shaders and pipelines ahead of time

- Shader packs (NXShader, static harvest) give recomp-like zero stutter for
  Nintendo games.
- NVN programs are known when the game creates them, so with T3, compile at
  load, as a recomp does.
- Host descriptor model: descriptor buffers, or bindless where supported. It
  cuts descriptor writes, which took 12–18 % of track B's replay and about
  10 % of NXEmu draw cost.
- Risk: driver support (descriptor buffers on Android and Metal), so a
  fallback path is needed.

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
- **T7.1 Persistent code cache.** Translated A64 code is saved per
  game build with its relocations (block links, dispatch, callbacks, constant
  pool) and reloaded at boot. Each entry is keyed by the hash of the guest
  code pages it was built from and dropped when they differ. Removes JIT
  warm-up stutter and the cost of cache clears; gives a stable code format
  that later tiers can replace.
- **T7.2 Background optimizing tier.** Hot code from the cache is recompiled
  off the core threads or between sessions with a heavier optimizer
  (whole-function register allocation, flag elimination, memory operation
  fusion, better ALU and FP selection) and installed atomically through the
  T7.1 format. The block JIT stays the fallback for unseen and
  self-modifying code.
- **T7.3 Ahead-of-time translation.** Profiled hot code from earlier runs
  is translated and optimized before boot: a recomp built by the emulator.
- Switch 2 uses the same A64 ISA: every tier carries over. ARM64 hosts run
  guest code natively (NCE) and use T7.1 only for code NCE cannot run.
- Risk: invalidation correctness. Needs code page tracking, the build hash
  key, and the differential fuzzer (`jit_fuzz`) on cached and optimized
  code. T7.1 also needs: position-independent code or relocations for every
  host absolute address (fastmem base, callbacks, ASLR), a key that includes
  the emulator build and JIT options, a boot cost for hashing code pages
  that stays below the translation it saves, and integrity checks before
  executable code is loaded from disk.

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

### T9. Maintainability

- `RasterizerInterface` (72 virtual functions) shrinks to the contract's
  questions (contract 5.6) plus the IR interface.
- The 3,000-line template headers (buffer and texture caches) are split
  into compiled units. This gives:
  - faster builds;
  - no stale-template traps in incremental builds;
  - smaller binaries.
- Module boundaries follow the layers: frontends, IR, core, backends.

### T10. Resource Lifetime Manager (core, before T2)

- Content: one owner for the destruction of every host resource (buffers,
  images, views, samplers, descriptor sets, staging memory). A resource is
  freed or reused only after every command that references it has completed:
  invariant I4 of the contract. Ids and generations of IR blocks are the keys.
- Why a track of its own: today each cache frees on its own rules (ticks,
  frame counts, garbage collection passes). With one recording thread that
  holds; with T2's workers recording in parallel, a resource can be
  referenced by a batch still being recorded on another thread. A single
  manager that tracks the last command using each resource is the condition
  for T2, and later for T4 and T5.
- Gain: no use-after-free class of crashes (the shader UAF fixed in
  19cb98ef23 was one), memory freed as soon as it is safe instead of after
  fixed delays.
- Risk: the cost of tracking per command. Track per recording batch, not
  per draw.

## 4. Order

| Phase | Tracks | Exit criterion |
|---|---|---|
| A | T0: safety net, observer, invariants I1-I6 and GPU resource lifetimes checked in debug builds | no missed case in the corpus games; invariant checks catch the known bug history |
| B | T1 direct draws (first experimental build, behind `NXEMU_GPU_IR`) | blocks right on the corpus; GPU thread cost of the IR near zero (done for direct draws: 43 ns per draw) |
| C | Active coherency foundations (contract steps 3 to 5), deterministic fast readback (contract 16), and T10 Resource Lifetime Manager | coherency decided outside the draw; fast readback replays reproducible; every host resource freed through one manager |
| D | T1 completed for direct draws: the rest of the draw state in blocks (pipeline key state, dynamic state, uniform buffers, textures and samplers); `NXEMU_GPU_IR_USE` default and register path of the moved state removed, after an outside review | no register read in the direct draw path; IR on at FPS parity or better |
| E | T2: Amdahl measure including binding resolution, then the parallel recording prototype on direct draws with bindings resolved on workers | recording scales on TOTK and on a GPU-thread-bound game |
| E2 | T1 extended to the other command kinds (indirect, clears, compute, transfers) | gains on more games |
| F | T3 NVN frontend on the IR | TOTK image right through NVN on the IR; FPS above the hardware path |
| G | T4 and T5 | stability, less memory; old structures retired per contract 5.9 |
| H | T6, T7.2, T7.3 | no stutter after install; lower CPU cost |
| ongoing | T8, T9, Ampere frontend, Metal on the core | — |

- Coherency and resource lifetimes come before T2: parallel workers need
  decisions taken before recording and resources whose release does not
  depend on the order threads finish in.
- T7 is independent of the GPU work and can run in parallel.
- CPU tracks run beside the GPU phases, in this order:
  1. **T7.0 critical path:** done 2026-12-11. Guest code speed sets the
     TOTK frame (elasticity ~0.94).
  2. **T7.1 persistent code cache**, as the foundation of T7.2 (startup and
     stutter gains only, no steady-state FPS).
  3. **T7.2 optimizing tier** (main lever: ~9 % FPS per 10 % of guest run
     time), then **T12 library HLE** (≤ ~5 % on TOTK).
  4. **T14 scheduler for N cores** (Switch 2 readiness, no TOTK gain); T11
     is folded into it.
  T13 is the frame for all of them.
- Structural changes first: measures decide between designs and check the
  result, they do not drive a series of micro changes.
- Order revised 2026-12-10 after two outside reviews of the plan: direct
  draw state completes before T2, T2 starts with an Amdahl measure, and CPU
  work starts with the critical path.

## 5. Open questions

1. Which recomp games can serve as references for "faster than the
   recomp", and on which machines?
2. What batch granularity does T2 need on TOTK, and is it enough on games
   with few large passes?
3. How much of NVN do the top games use beyond TOTK's 533 entry points?
4. Which Android drivers support host memory import and descriptor
   buffers?
5. How far can a background optimizing tier go before ahead-of-time
   translation is needed?
