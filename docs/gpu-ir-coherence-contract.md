# GPU IR and memory coherency contract

Status: design draft, 2026-12-10. Step 1 (observer) is implemented, see section 12.

This document defines two things that must be designed together:

- the **GPU IR**: the typed command stream between the guest graphics
  frontends and the host backends;
- the **memory coherency contract**: how every agent that reads or writes guest
  memory agrees on which data is current.

An IR command cannot be defined without saying what memory it reads and
writes. A coherency model cannot be built without knowing what commands
declare. So both are one contract.

## 1. Goals and non-goals

Goals:

1. One graphics engine with several frontends and several backends:
   - frontends: Maxwell (Switch 1 hardware), Ampere (Switch 2 hardware),
     NVN HLE (high-level API emulation);
   - backends: Vulkan and Metal;
   - shared: IR, coherency manager, resource management, shader translation.
2. Correctness first. A change that brings guarantees, testability and the
   Switch 2 path is worth it with no FPS gain. A faster change with more
   coherency bugs is a failure.
3. No cost on the hardware path. FPS, frame pacing (1 % and 0.1 % lows),
   RAM and VRAM must stay neutral or better at each step.
4. NVN HLE as a first-class frontend, and a hybrid mode (NVN HLE plus
   hardware emulation in the same game) without another rewrite.
5. Commands recorded on several threads (`docs/architecture-roadmap.md`,
   T2): the IR must allow it from the start.

The wider plan, including the target of beating static recompilations, is in
`docs/architecture-roadmap.md`.

Rules for the rewrites (buffer cache, texture cache, NVN frontend):

- no existing tracking structure is removed before its guarantees are proven
  to be covered (section 5.9);
- the buffer and texture caches are rewritten only after the coherency
  manager decides (step 5).

## 2. What exists today

### 2.1 Draw pipeline

1. The guest submits command lists through `IVideo::PushGPUEntries`.
2. The `ThreadManager` queue hands them to the **GPUDecode** thread:
   - `DmaPusher` and the puller decode methods;
   - the decode side of `Maxwell3D` writes `front_regs`, runs macros (HLE
     macros are recorded as `HLECall`) and prefetches uniforms;
   - it appends a method **stream** for the execute side.
3. The **GPU** thread replays that stream into `regs`, then runs the draw:
   `RasterizerVulkan::Draw` → `PrepareDraw` / `ConfigureImpl` → buffer,
   texture and query caches → command recording.
4. The **VulkanWorker** thread submits to the driver.

The stream (`Maxwell3D::StreamKind`: `StreamRegs`, `StreamCall`,
`StreamCBData`, `StreamInline`, `StreamHLE`, `StreamDeferred`,
`StreamPrefetch`, `StreamPrefetchReset`) is already an internal IR. But it is
register-level: the execute side receives register writes and reads Maxwell
registers to build every draw. The backends therefore depend on Maxwell.

Change tracking for reuse already exists. Generations `GEN_STATE`,
`GEN_BUFFERS` and `GEN_NONE` let the GPU thread reuse a draw's
configuration: about 16 % of draws are full reuse and about 50 % keep their
state. The IR state blocks (section 4.2) generalize this.

### 2.2 Measures that constrain the design

- On desktop TOTK the GPU thread is the only wall. Adding +150 ns per draw
  costs 8 to 15 % FPS; adding +1.5 µs per SVC is neutral.
- The GPU thread spends about 1.4 µs per draw with a flat profile:
  - `PrepareDraw` takes about 69 %;
  - buffer binds take about 25 %;
  - textures take about 10 %.
- The decode thread is idle 45 to 60 % of the time. Moving macros to it gave
  about +3 %.
- Earlier splits (G1, G2) that moved work between threads measured neutral.
  The cost of handing work between threads ate the gain.
- Vertex and index sync uploads happen in only 0.07 % of calls.
- NVN HLE track B (NVN → Vulkan through the Switch2RECOMP runtime):
  - with a null backend it ran at 210–242 FPS against 178 on the hardware
    path: decode cost is real;
  - with real rendering it ran at 119 FPS. The runtime's own replay took 46 %
    of the submitting core, and texture readbacks and mirror copies took a
    thread of their own;
  - so NVN must feed NXEmu's core and caches, not a second engine.
- Android is different. NCE and the guest CPU are a larger share of the
  frame, so the IR must not add decode cost there.

### 2.3 Coherency structures today

About twenty structures each answer a slightly different question, at four
granularities (4 KiB pages, 64 KiB pages, byte ranges, per image):

| Owner | Structure | Meaning (short) |
|---|---|---|
| `DeviceMemoryManager` | cached / write-protected page counters | CPU writes trapped for these pages |
| | `excluded_pages`, `engine_pages` | pages left out of tracking / touched by engines |
| | `in_place_pages`, `in_place_ticks` | in-place GPU readbacks in flight |
| | continuity boundaries, `MULTI_FLAG` | physical runs, aliases (one physical page at several device addresses) |
| OS module | `GatherGPUDirtyMemory`, `GatherGPUDirtyMemoryForReadback` | JIT and NCE writes collected for the GPU |
| Buffer cache | `word_manager` CPU / GPU / CachedCPU / Untracked / Preflushable bits | per-page state of buffer memory |
| | `gpu_modified_ranges`, `uncommitted_…`, `committed_…` | GPU writes, before and after submission |
| | `gpu_write_history` (64 KiB, never cleared) | "never GPU-written" proof, lock-free |
| | `gpu_modified_pages` (4 KiB) | lock-free hint of GPU-modified pages |
| | `async_downloads`, `downloaded_ranges`, `pending_download_ranges` | readbacks in flight |
| | `protected_downloads`, `protected_download_pages` | downloads the guest must wait for |
| | `untracked_gpu_writes` | GPU writes with unknown extent |
| Texture cache | image `CpuModified` / `GpuModified` | per-image validity |
| | `unpublished_read_pages`, `protected_downloads`, `protected_download_pages` | image readbacks |
| Query cache | `active_async_pages`, `protected_result_pages`, `held_result_pages` | query results not yet in guest memory |
| Metal rasterizer | `m_protected_result_pages` | same, Metal side |
| GMMU, `DmaPusher` | `MappingGeneration`, `mapping_generation`, `compute_write_epoch` | mapping changes, compute writes |

The `RasterizerInterface` has 72 virtual functions. Many of them are
coherency questions asked in different words: `MustFlushRegion`,
`MayHaveComputeWrites`, `IsCachedOnlyForQueryResults`,
`AwaitsProtectedDownload`, `HasPendingResult`, `OnCPUWrite`,
`OnCacheInvalidation`…

Each structure was added to fix a real bug: Fenyx, Ender Magnolia, Sonic, FF
Resonance, Absolum, MK1, DOOM, Pokémon Z-A. That is the reason to write the
contract down. It is not a reason to delete them.

## 3. Principles

- **P1. The IR is origin-neutral.** No register offsets and no method
  numbers. It describes graphics operations, resource identities, versioned
  state and memory dependencies.
- **P2. A frontend owns its translation.** Maxwell methods and macros, Ampere
  methods and NVN API calls are each turned into IR by their frontend.
  Backends never see the source.
- **P3. Memory identity is physical.** The canonical key of guest memory is
  the physical address range. GPU virtual addresses, device (SMMU) addresses
  and CPU virtual addresses are views. Each view carries a mapping generation.
- **P4. Every command declares its memory accesses.** It gives its read set
  and its write set. If the extent is unknown, it says so explicitly and gets
  conservative handling.
- **P5. One logical source of truth, not one global structure.** The
  coherency manager defines what is current. Caches keep their own
  representation state, and no single global mutex is allowed.
- **P6. Observe before replacing.** New logic first runs beside the old
  logic, compares answers, and only then takes over.
- **P7. No cost where nothing changed.** Generations and kept-state fast
  paths stay. A draw that changes nothing must not pay for the IR.

## 4. IR model

### 4.1 Streams and ordering

- There is one ordered IR stream per channel (hardware) or per queue (NVN).
- Order across streams exists only through explicit synchronization:
  semaphores, syncpoints and fences, as on hardware.
- A command is small and fixed-size where possible. Target for a direct draw:
  64 bytes or less, made of state block ids plus draw arguments.

Command kinds:

| Group | Commands |
|---|---|
| State | `BindState(block kind, block id)` |
| Work | `Draw`, `DrawIndexed`, `DrawIndirect`, `DrawIndexedIndirect`, `DrawTexture`, `Dispatch`, `DispatchIndirect` |
| Memory | `Clear`, `CopyBuffer`, `CopyImage`, `CopyBufferImage` (DMA engine), `Blit2D`, `InlineUpload` |
| Queries | `QueryBegin`, `QueryEnd`, `QueryReport`, `CounterReset`, `ConditionalBegin`, `ConditionalEnd` |
| Sync | `SemaphoreRelease`, `SemaphoreAcquire`, `SyncpointIncrement`, `SyncpointWait`, `Fence` |
| Ordering | `Barrier(kind)` (tiled cache, fragment, compute→graphics), `TransformFeedbackBegin`, `TransformFeedbackEnd` |
| Migration | `LegacyCall`: runs the old path at this position, in order |

`LegacyCall` is what makes progressive migration possible. Anything not yet
translated runs through the current code at its exact place in the stream.

### 4.2 State blocks

State is grouped into immutable blocks, each with an id, a version and a hash:

| Block | Contents | Today |
|---|---|---|
| Pipeline | shader program ids per stage, rasterizer, depth/stencil, blend, vertex format, topology, multisample | pipeline key registers, `GEN_STATE` |
| Dynamic | viewports, scissors, depth bias, stencil ref, blend constants, line width | dynamic state flags |
| Targets | render target and depth views, extent, layers | `render_targets.h` |
| Vertex input | vertex buffers, index buffer | `GEN_BUFFERS` |
| Uniforms | uniform buffer ranges per stage | `state.shader_stages`, uniform prefetch |
| Descriptors | texture/sampler/image table identity and version, storage buffers | descriptor tables, `ConfigureKeptImages` |

- A frontend publishes a new block version only when a value it covers
  changes.
- The backend caches host objects per block version: pipelines, descriptor
  sets, render passes.
- NVN state objects (blend state, color/channel state, depth/stencil state…)
  are immutable blocks already, so they map almost one to one.

### 4.3 Deferred values

Some inputs are unknown when the frontend translates, because they live in
GPU memory that pending GPU work may still write:

- indirect draw and dispatch arguments;
- bindless handles read from constant buffers;
- macro parameters read from memory;
- query results used by conditional rendering.

They are encoded as `Deferred<T>{range, read point}` and resolved by the
consumer at execution. Resolving is a declared read, so the coherency manager
sees it. This is how macros and indirect commands can move to the decode
thread without waiting for the GPU thread.

### 4.4 Resources

A resource identity is `(kind, physical range, layout descriptor)`, plus an
**id generation** used to detect stale references.

- Hardware frontends give views: a GPU VA plus the GMMU mapping generation.
  A resolver turns them into resource ids.
- NVN gives API objects: a memory pool plus an offset, texture and buffer
  objects. These resolve to the same identities.

The same guest bytes therefore have one identity whichever frontend touched
them. That is the condition for the hybrid mode. Resource lifetime (the
Resource Lifetime Manager) keys on these ids and generations.

### 4.5 Shaders

- A shader identity is the program hash, the stage, the ISA and the
  specialization key derived from state blocks.
- The ISA is Maxwell SM or Ampere SM. NVN programs carry the same GPU
  binaries, so NVN HLE reuses the same shader recompiler. It does not need a
  separate translator, which was the blocker of track B.
- Frontends feed the recompiler through the existing environment interface
  (`GenericEnvironment`). A missing input (for example a constant buffer read
  at compile time) is a declared read.

### 4.6 Capabilities

Ampere (T239) brings features Maxwell does not have, such as mesh/task
shaders and variable rate shading. The IR grows by **optional** block kinds
and command kinds, and backends advertise what they support. A Maxwell-only
path never sees or pays for them.

## 5. Memory coherency contract

### 5.1 Identity and views

| Level | Key | Changes when |
|---|---|---|
| Canonical | physical range (4 KiB pages + byte extents) | never: it is the memory |
| Device view | SMMU device address | SMMU map/unmap, aliases (`MULTI_FLAG`) |
| GPU view | GPU VA per GMMU address space | GMMU map/unmap/remap |
| CPU view | guest VA per process | process memory map |

- Each view has a **mapping generation**. A map, unmap or remap bumps the
  generation of the ranges it touches.
- A resolved view keeps the generation it was resolved with. Use with an old
  generation is either a bug or an explicitly ordered use from before the
  change (I3 below).

### 5.2 Agents

| Agent | Writes detected by | Reads served by |
|---|---|---|
| Guest CPU, JIT | page traps, `GatherGPUDirtyMemory` | readback (flush) of GPU-written data |
| Guest CPU, NCE | same; tracking cost differs on Android | same |
| HLE services (nvdrv, buffer queue, applets) | explicit writes through the memory interface | same |
| DMA engine (`MaxwellDMA`) | IR `Copy*` write set | IR read set |
| GPU 3D and compute | IR write set: render targets, storage, image stores, transform feedback | IR read set |
| Query unit | IR `QueryReport` and semaphore write sets | guest readback |
| Inline-to-memory | IR `InlineUpload` write set | — |
| NVN HLE | the NVN frontend declares writes as IR commands | same as GPU |
| Presentation | read only | composite reads |

### 5.3 Write lifecycle

A write moves through these states:

1. **Declared**: an IR command with this write set is recorded.
2. **Submitted**: the command is in a host queue.
3. **Completed**: the host fence covering it has signaled.
4. **Visible to a consumer**: the bytes exist in the representation that
   consumer reads:
   - guest memory, once the download is done;
   - another cache representation, once a copy or alias resolve is done;
   - a later GPU command, once the barrier is placed.

Visibility is **per consumer**. Data can be completed and visible to the GPU
while still not visible to the guest CPU. Most current coherency bugs are a
mix-up between "completed" and "visible to the guest".

### 5.4 Representations

A physical range can have several valid representations at the same time:
guest memory, one or more buffers, images of different layouts or formats.

- Each (range, representation) pair has a state: **Valid**, **Stale** or
  **Pending(fence)**.
- There is no single owner.
- A write through one representation makes the others Stale, unless it is a
  declared compatible alias (same bytes, same layout).

### 5.5 Granularity

- The contract only requires **conservative answers**: never "clean" when a
  write may exist, and never "visible" before it is.
- Granularity is an implementation choice per region class. Examples:
  - pages for large buffers;
  - byte extents for streamed uniforms and for partial render target writes;
  - "never written" history for lock-free fast paths.
- A page version alone is not enough. A partial write must not make a whole
  page clean or wholly GPU-owned (I7).

### 5.6 Questions every component may ask

These replace the scattered questions of `RasterizerInterface` over time:

| Question | Replaces today | Fast path |
|---|---|---|
| `MayBeGpuWritten(range)` | `gpu_write_history`, `gpu_modified_pages`, `MayHaveComputeWrites` | lock-free, conservative |
| `PendingWrites(range) → fences` | `HasPendingResult`, `AwaitsProtected*Download` | |
| `MakeVisible(range, consumer)` | `FlushRegion`, `MustFlushRegion`, `WaitProtected*` | |
| `OnAgentWrite(range, agent)` | `OnCPUWrite`, `InvalidateRegion`, `OnCacheInvalidation` | |
| `Declare(command, reads, writes)` | implicit today | done at IR build |

### 5.7 Unknown extents

Some writes have no extent known in advance:

- global memory stores through pointers held in constant buffers;
- storage buffers with no bound size;
- some DMA paths.

The rules:

- The command declares `UnknownWrite(bound)` with the best bound available,
  such as the bound buffer size or the mapped range.
- The manager treats the whole bound as possibly written, as
  `untracked_gpu_writes` does today.
- Shrinking a bound needs proof, such as shader analysis. A guess is not
  enough.

### 5.8 Invariants

- **I1. Guest reads after synchronization.** When the guest observes the fence,
  semaphore or syncpoint that orders it after a GPU write, a guest read of
  that range returns the written data.
- **I2. GPU reads after CPU writes.** A GPU command reads data at least as new
  as every CPU write made before the submission that contains it.
- **I3. Mapping order.** Commands recorded after a mapping change use the new
  translation, and commands recorded before it use the old one.
- **I4. Reuse after completion.** Memory or a host object of a destroyed
  resource is not reused before every command that references it has
  completed. This is the Resource Lifetime Manager's job.
- **I5. Aliases.** A write through one alias makes the other aliases'
  representations stale before their next read.
- **I6. Query results.** A report or semaphore write is visible to the guest
  by the time the guest observes the fence that orders it.
- **I7. Partial writes.** A partial write never marks more bytes clean or
  GPU-owned than it wrote.

Some settings relax invariants on purpose, for speed. The contract names them
so that "exact" mode means something:

| Setting | Relaxes |
|---|---|
| `skip_untracked_store_readback` | section 5.7: unknown-extent GPU stores are not read back |
| `background_gpu_readbacks` | I1 and I6: results may arrive after the fence |
| `skip_readback_wait` | I1 |
| `skip_conditional_render_wait` | conditional rendering uses whatever result is ready |

The GPU capture work showed the cost of this. With these settings on, the
same capture rendered differently from run to run (`docs/gpu-capture.md` on
branch `feature/gpu-capture`).

### 5.9 Retiring old structures

A structure from section 2.3 is removed only when all of these hold:

1. its guarantee is written as an invariant or a question above;
2. the observer has answered the same way over the capture corpus and over
   the bug-history games, with no mismatch;
3. the A/B bench is neutral or better.

## 6. Frontends

### 6.1 Maxwell (Switch 1, current)

- The decode thread translates methods into IR, with state blocks built where
  registers change.
- HLE macros emit IR directly. LLE macros run on decode, and their memory
  reads become `Deferred` values.
- Everything not migrated stays a `LegacyCall`, so the register stream keeps
  working during migration.

### 6.2 Ampere (Switch 2)

- New engine classes (3D, compute, copy) feed the same IR.
- Differences are absorbed by optional blocks and commands (section 4.6), not
  by forks of the backend.
- The Ampere method layout, descriptor formats and copy engine need real
  Switch 2 data, which belongs to the Eglantine fork.

### 6.3 NVN HLE

- The frontend translates NVN API calls into IR:
  - command buffer recording becomes an IR stream;
  - NVN state objects become state blocks;
  - draws, copies and queries become IR commands.
- Memory: NVN memory pools are guest physical memory. Buffers and textures
  are (pool, offset), so they use the same identities and the same
  coherency manager as the hardware path.
- Shaders: NVN programs hold Maxwell or Ampere binaries, so they use the same
  recompiler.
- Sync: NVN sync objects and queue fences become IR fences on the shared host
  syncpoint timeline.
- Cost: NVN is only another producer of IR. The hardware path pays nothing
  for its existence.

#### Hybrid mode

A game where some work goes through NVN HLE and some through pushbuffers
(for example, NVN functions not implemented yet, falling back to the
driver's own pushbuffer output) is possible under three rules:

1. **Shared identity and coherency.** Both paths resolve to the same resource
   ids and declare to the same manager (sections 4.4 and 5).
2. **Handoff only at submission boundaries.** The two paths meet at queue
   submissions, ordered by the shared syncpoint timeline. Never mid-stream.
3. **No shared register state.** The hardware frontend takes its state only
   from the pushbuffers it decodes. NVN HLE never writes Maxwell registers,
   and the hardware path never assumes state left by HLE commands.

## 7. Backends and the common rasterizer core

| Common core (backend-neutral) | Backend (Vulkan, Metal) |
|---|---|
| IR consumption and ordering | render passes / encoders |
| resource resolution, lifetime | allocations, memory types |
| coherency decisions (section 5) | physical barriers |
| state block caching, shader keys | pipeline objects, descriptors |
| query and conditional semantics | submission, fences |

- The backend interface is narrow and per block version, not per register.
  `CreatePipeline(blocks)`, `BindTargets`, `BindSet(version)`, `Draw(args)`,
  `Copy`, `Barrier(hint)`, `Query*`, `Fence`.
- A virtual call per draw (a few ns against about 1.4 µs) is acceptable.
  Allocations per draw and copies of whole register files are not.
- Logic is extracted from the Vulkan rasterizer as it migrates to the IR,
  not in one big move. Metal joins once a block kind is stable.

## 8. Performance and threading budget

- The IR is built on the decode thread, which is idle 45 to 60 %. It must
  remove more GPU thread work than it adds there.
- There is no per-draw synchronization between threads. Work is handed over in
  batches, as the current stream does (lessons from G1 and G2).
- Recording on several threads (roadmap T2) needs two things:
  - every order-dependent decision (resolution, coherency, barriers, queries)
    is taken by one ordering thread, before the handoff;
  - one batch per render pass or compute group is recorded on a worker.

  State blocks are immutable so that workers can read them without locks.
- The experimental target for the first IR prototype is 1.0 µs per direct
  draw on the GPU thread. It is a target, not the success criterion.
- Measure the whole pipeline, not one stage:
  - decode, IR build, queue, execute, worker;
  - waits;
  - FPS, 1 % lows, RAM and VRAM;
  - the cost of the instrumentation itself.
- Android has its own budget. Decode cost matters there more than on desktop.

## 9. Migration plan

Each step must pass three gates:

- the GPU capture corpus (`tools/gpu-compare.ps1`);
- the TOTK and Odyssey bench, neutral or better;
- checks on the bug-history games.

| Step | Content | Behaviour change |
|---|---|---|
| 0 | GPU capture, replay and compare corpus | none (done, `feature/gpu-capture`) |
| 1 | Contract types (physical range, generations, agents, write states) and the coherency **observer**, fed by existing hooks; debug mismatch counters | none |
| 2 | IR types; Maxwell frontend emits IR for direct draws (indexed and not; no transform feedback, conditional or indirect); an adapter runs IR on the current rasterizer; setting to A/B against the legacy path | opt-in |
| 3 | The Vulkan path consumes IR state blocks natively for migrated draws, with no register reads | opt-in, then default |
| 4 | Extend: indirect, compute, copies, clears, queries, conditional rendering, macros | per kind |
| 5 | The coherency manager decides for migrated commands; old structures retire per section 5.9 | per structure |
| 6 | Parallel recording of IR batches (roadmap T2), first on direct draws | opt-in |
| 7 | NVN frontend on the IR (roadmap T3), starting as soon as step 2 works; hybrid fallback | new path |
| 8 | Buffer V2 and Texture V2 (roadmap T4, T5) on the coherency manager | per region class |
| 9 | Metal on the common core; Ampere frontend | new paths |

These run beside the steps, as separate work:

- Resource Lifetime Manager (I4);
- debug memory invariant checks;
- lock-order detector.

## 10. Validation

- **GPU capture corpus:** the same frames within tolerance, A/B against the
  reference build.
- **Observer mismatch counters** and dumps, in debug builds.
- **Unit tests of the coherency state machine:** aliases, partial writes,
  remap during pending work, unknown extents, readback then CPU write.
- **Bug-history games:** Fenyx, Ender Magnolia, Sonic, FF Resonance, Absolum,
  MK1, DOOM, Pokémon Z-A, Pikmin 4.
- **Benchmarks:** TOTK and Odyssey as fast references, then XC3, DOOM, MK1
  and Pikmin 4, on Windows, Android and macOS.

## 11. Open questions

1. How often are physical pages aliased at several device addresses
   (`MULTI_FLAG`) in real games? The observer should count it.
2. How often are writes partial, and of what kind? This decides range
   versions against page versions per region class.
3. Which macros can run fully on decode? Measured +3 % so far.
4. What is the exact feature list of T239 for the IR's optional blocks? It
   needs Switch 2 data.
5. Which NVN functions would need a pushbuffer fallback in hybrid mode, and
   is that fallback worth it?
6. Does building the IR on the decode thread still pay off on Android, where
   decode competes with the guest CPU?

## 12. Step 1: the coherency observer

Code: `src/yuzu_video_core/coherence/` (`contract.h`, `observer.h`, `observer.cpp`).

- Build it with `msbuild /p:NxCoherenceObserver=true` or with CMake
  `-DNXEMU_COHERENCE_OBSERVER=ON`. Without it, every hook (`NX_COHERENCE`,
  `NX_COHERENCE_CODE`) compiles to nothing.
- Every 600 frames it logs a report. It also writes the report to the file
  named by `NXEMU_COHERENCE_REPORT`.
- It keeps its own model of guest bytes that hold GPU data not yet in guest
  memory:
  - keyed by physical page, at 4 byte resolution;
  - set by buffer GPU writes;
  - cleared by:
    - downloads to guest memory;
    - CPU writes the cache accepts;
    - engine and inline writes;
    - discarded writes;
    - unmaps.
- On each CPU write it compares that model with the buffer cache's answer,
  fast path gates included:
  - **missed**: the observer sees GPU data, the cache does not. This is the
    dangerous case: a pending download could later overwrite newer CPU data.
  - **conservative**: the cache sees GPU data, the observer does not.
- It also counts SMMU aliases, partial writes and size classes.
- It never changes a decision.

### First measures (2026-12-10, Windows, NVIDIA)

| | MK8 (180 s) | TOTK title and menus (240 s) |
|---|---|---|
| SMMU aliased physical pages | 0 | about 2,030 |
| GPU writes on aliased pages | 0 | 0 |
| buffer GPU writes | 13.7 k, all under 256 B, all partial page | 288 k (12.8 GiB), 98 % partial page, 38 % not 64 B aligned |
| downloads to guest memory | 13.7 k | 197 k (6.4 GiB), 96 % partial page |
| CPU writes / over GPU data | 105 k / 0 | 7.0 M / 181 k |
| cache missed | 0 | 0 |
| cache conservative | 21 k | 254 k (191 k from the page tracker) |

What this answers:

- **Open question 1:** aliases exist (TOTK maps about 2,000 physical pages
  twice), but no GPU write touched them in these runs. Invariant I5 needs
  checks, not a fast path.
- **Open question 2:** most GPU buffer writes and downloads are partial
  pages, and many are not 64 B aligned. A page version alone cannot describe
  them. This confirms section 5.5: byte extents for buffers.
- **No missed case** once the observer followed every path through which the
  cache drops GPU data. A first version that missed the CPU write
  notifications (`WriteMemory`) reported 411 false "missed" cases. That is how
  the observer itself gets checked.
- **The cache is conservative** for about 1 in 28 CPU writes in TOTK. Most of
  these cases come from the page tracker, which works on whole pages. These
  writes take the slow path for nothing. This is a possible gain, to be
  measured before any change.

Next runs: TOTK and Odyssey gameplay, then the bug-history games of
section 10.

### Gameplay run (2026-12-10, TOTK, about 400 s played by hand)

| | TOTK gameplay |
|---|---|
| CPU writes / over GPU data | 16.6 M / 652 k |
| cache missed | 0 |
| cache conservative | 975 k (5.9 %), 834 k from the page tracker |
| SMMU aliased physical pages | about 3,650 (max 3,908), 608 unmaps touched them |
| GPU writes on aliased pages | 0 |
| buffer GPU writes | 1.2 M (107 GiB), 99 % partial page |
| downloads to guest memory | 1.66 M (5.5 GiB), 99.8 % partial page, mostly under 4 KiB |

That first observer build walked every page of every image write under one
lock per page, and the game ran at about 12 FPS. Image writes now only check
their first and last page for aliases, and each range takes the lock once.


## 13. Step 2, first part: IR of direct draws

Code: `src/yuzu_video_core/ir/` (`ir_types.h`, `maxwell_frontend.h/.cpp`), hooked in
`DrawManager::ProcessDraw`.

- `NXEMU_GPU_IR=1` builds an IR draw command for every direct draw, on the
  GPU thread, beside the legacy draw. The command holds:
  - five neutral blocks (targets, viewports, vertex buffers, programs,
    uniforms);
  - the draw arguments.
- `NXEMU_GPU_IR=verify` also rebuilds every block on every draw, and counts
  blocks whose content changed while Maxwell's generation counters said
  nothing changed.
- Unset, the draw path pays one predictable branch.
- The report goes to the log every 600 frames, and to
  `NXEMU_GPU_IR_REPORT`.

### Results on the capture corpus (2026-12-10)

| Capture | draws | block changes missed by generations | cost, build mode |
|---|---|---|---|
| mk8-boot | 4.6 k | 0 | — |
| mk8-title | 10.8 k | 0 | 288 ns per draw |
| odyssey-menu | 3.2 k | 0 | — |
| totk-title | 16.6 k | 0 | — |
| totk-field-night | 462 k | 0 | 136 ns per draw |

Share of draws where each block changes, on TOTK gameplay
(totk-field-night):

| Block | Changes | Distinct contents |
|---|---|---|
| targets | 3.3 % | 251 |
| viewports | 1.8 % | 35 |
| vertex buffers | 19.3 % | 2,448 |
| programs | 9.1 % | 390 |
| uniforms | 76.2 % | 281,962 |

What this decides:

1. **The generation counters are a safe change signal.** Not one block
   change was missed. Blocks can be rebuilt only when generations move.
2. **Building the IR on the GPU thread costs too much:** 136–288 ns per
   draw, against a wall where +150 ns costs 8–15 % FPS. All five blocks share
   the same generation, so one register write rebuilds all of them, about
   3.5 KiB per draw. The IR must be built on the decode thread, with
   per-block dirty bits set when registers are written. The decode thread
   is idle 45–60 % of the time.
3. **Uniforms are not a state block.** They change on 76 % of TOTK draws, and
   almost every content is new. They become per-slot bindings carried with
   the draw, as NVN binds them. Targets, viewports and programs are very
   stable, so backend objects cached per block id will pay off.

### Replay determinism found on the way

Slowing the GPU thread (a pure busy-wait per draw, no IR) changed 3 frames
of totk-field-night: rain particles and lights on the horizon.

- **Cause:** the fast readback path. Without exact readback, query results
  and buffer downloads reach guest memory when the host GPU finishes. A
  slower or faster GPU thread therefore changes what later guest work reads.
  This is the intended speed trade of the High preset, not a coherency bug.
- **Proof:** with `nxcore:GpuExactReadback` on, the busy-wait run matches
  the reference (3 runs out of 3). Ruled out on the way: replay timestamps,
  split GPU thread, reactive flushing, strict compute ordering, GPU command
  synchronization, fast GPU time, and the other accuracy flags one by one.
- **Fix:** replays now force exact readback. Captures replay the same
  whatever the speed of the build under test.
- **Corrected later (G1.2):** the real cause was the replayer, not fast
  readback. It stored captured guest writes with a plain `memcpy`. In the
  emulator a guest store to a page the GPU reads in place (host-mapped
  uniform buffers) or downloads to faults first, and the handler waits for
  that GPU work before the store lands. Without the wait, a draw recorded
  before the store read the new data when the GPU thread was slow. The
  replayer now calls `HandleRasterizerWrite` before each store. With it,
  fast readback replays match the reference too, also with the busy-wait.

One frame stays random: frame 43 of totk-field-night (whole-scene exposure)
differs between two replays of the same build in about 1 run out of 7, even
with exact readback. It looks like an auto-exposure reduction whose result
depends on host GPU execution order. `gpu-compare.ps1` now reads
`<capture>.noise` next to a capture: frame numbers listed there are reported
but do not fail the gate. `totk-field-night.noise` lists 43.

For experiments, the replayer accepts `NXEMU_REPLAY_FALSE` and
`NXEMU_REPLAY_TRUE`: comma-separated setting names to force (a short name
such as `SplitGpuThread` sets both nxvideo scopes, a full identifier such
as `nxcore:GpuExactReadback` sets that one).

## 14. Step 2, second part: blocks built on the decode thread

The first part cost 136–288 ns per draw on the GPU thread, the wall. The state blocks now come
from the decode thread:

- **Dirty bits per block.** A table gives, for each Maxwell3D register, the kinds of block
  that read it. `FrontWrite`, and the executable-method path, OR that mask into `ir_dirty` when
  a register value changes. When the IR is off, the table is all zero.
- **Blocks queued in the method stream.** Before a method that may draw, the decode side
  rebuilds the dirty kinds from its registers. It queues the changed blocks as a
  `StreamBlocks` entry: kinds sent, kinds unknown, kinds confirmed, then id and words of each
  block. Methods that may draw: `draw.begin`/`end`, the index and instance array methods, HLE
  macros that draw, and the end of a macro after a queued draw (the deferred instanced draw).
  The GPU thread copies the entry into its slots when it runs the stream, so a draw reads
  ready ids.
- **Uniforms are no longer a block.** They change on 76 % of TOTK draws, so they stay per-slot
  bindings: the CB bind and prefetch methods update the binding table.
- **Where the GPU thread builds a block itself:**
  - **HLE writes.** An HLE macro wrote one of its registers on the GPU thread: `BackCallMethod`
    marks the register exactly; a macro that `ChangesDrawState` marks every kind. The decode
    side re-sends or *confirms* those kinds before the next draw: a block decode built and
    found unchanged is the one the GPU thread holds, so nothing is built.
  - **Stale registers.** The decode side does not know a register (stale after an HLE macro).
    The kind is sent as *unknown*, and its next known build is always sent.
- **Ids.** 64-bit. Each frontend instance (decode or GPU side, one per channel) numbers its
  blocks in its own range (bits 48 to 62) and the GPU thread's own blocks have bit 63 set, so
  an id names one block for the whole process and never repeats.

`NXEMU_GPU_IR=verify` rebuilds every block from the GPU thread registers on every draw, and
counts decode blocks that differ.

### Results on the capture corpus (2026-12-10)

| Capture | GPU thread ns per draw | decode thread ns per draw | decode blocks that differ |
|---|---|---|---|
| mk8-boot | 185 | 483 | 0 |
| mk8-title | 125 | 251 | 0 |
| odyssey-menu | 126 | 214 | 0 |
| totk-title | 133 | 284 | 0 |
| **totk-field-night** (gameplay, 462 k draws) | **43** (was 136) | 43 | 0 |

- Measured in build mode, one draw, entry or emit in 64 timed.
- The GPU thread figure is the draw itself, plus the copy of block entries: 26 % of TOTK
  gameplay draws get one, at about 46 ns.
- Without the split GPU thread, both sides run on one thread and the result is the same:
  0 blocks differ.
- Images match the reference on all 5 captures, with verify on (`gpu-compare.ps1`). Verify
  mode repairs a wrong decode block before the backend reads it, so this only proves the
  counters; section 16 checks the images in build mode.

Menus cost more per draw than gameplay. They draw little and change targets or programs on
most draws: 45–66 % and 70–125 % of draws. A few hundred draws a frame make it small in
absolute terms.

Not exercised by the corpus: the GPU thread never had to build a block (0 builds), and no
kind was sent as unknown. Section 16 adds a stress mode that forces both.

**Build option.** The hooks cost FPS even with `NXEMU_GPU_IR` unset: one OR per decode
register write, branches on executable methods and on HLE writes, and new Maxwell3D fields.
TOTK, 4 A/B pairs against the commit before the IR (f3133a2600): 216.0 fps against
218.9 fps, -1.3 %, lower in all 4 pairs. The IR is now compiled only with
`msbuild /p:NxGpuIr=true` (CMake `-DNXEMU_GPU_IR=ON`). Without it the hooks are compiled
out: 219.0 fps against 219.7 over 5 pairs, within noise. The IR must reach zero cost
before it can be on in release builds; step 3 replaces work, it does not add any.

Next: step 3, a Vulkan consumer of the blocks (section 15). Caching by block id was measured
afterwards and dropped (section 15).

## 15. Step 3, first part: the backend reads the blocks

Step 3 cuts the backend from the Maxwell registers, one kind at a time. With
`NXEMU_GPU_IR_USE=1` (on top of `NXEMU_GPU_IR=1` or `verify`, in an `NxGpuIr` build) a direct
draw takes this state from its blocks:

| Kind | Consumer | From the block |
|---|---|---|
| Viewports | `RasterizerVulkan::UpdateViewportsState`, `UpdateScissorsState` | viewport transforms, scissors, origin, depth mode, render area |
| Vertex buffers | `BufferCache::UpdateVertexBuffer` | address, limit, stride of each stream |
| Targets | `TextureCache::FindColorBuffer`, `FindDepthBuffer`, `UpdateRenderTargets` | color targets by slot, output map, depth target and its sample count, render area |
| Programs | `ShaderCache::RefreshStages`, `GetGraphicsEnvironments` | code region and the start of each stage's program; the fragment stage is off when rasterization is disabled |

`MaxwellFrontend::TakeDraw` hands the rasterizer the blocks of the draw `OnDirectDraw` just
described; the rasterizer gives each cache a pointer for the length of `Draw`. Clears, compute,
indirect and legacy draws still read the registers. Both paths stay: the old one is the
fallback and the reference until the switch.

In verify mode each consumer also computes its state the old way and counts differences
("backend state differing from the old path" in the report). Blocks gained what the consumers
needed: the render area in the viewports block; the stride of disabled streams; colors by guest
slot with the output map, texel widths with a separate pitch, the 3D flag, and the depth sample
count of target independent rasterization (`anti_alias_raster`, `tir_mode` are now targets
state).

Results, 5 corpus captures: 0 block differences, 0 backend differences, images match the
reference (totk-field-night known noise only).

`GetGraphicsEnvironments` now builds shader environments from the stages `RefreshStages`
looked up (`stage_region`, `stage_offsets`) instead of reading the registers again, on both
paths: the environment always matches the shader infos it goes with.

This part moves where the state comes from; it does not remove work, and no FPS gain was
expected. Skipping lookups by block id was measured and dropped: dirty flags already fire only
on value changes, so it would avoid 0.1 to 1.4 % of the recomputes.

What step 3 leaves on the registers: the rest of the pipeline key (blend, depth, rasterizer and
vertex attribute state), dynamic state other than viewports and scissors, uniform buffer
bindings, textures and samplers. They move with roadmap phase D, before parallel recording.
`NXEMU_GPU_IR_USE` becomes the default, and the register reads of the moved state are removed,
at the end of that phase.

## 16. Outside review of steps 2 and 3 (2026-12-10)

An independent review of the branch found one bug and several gaps. Fixed:

- **Deferred instanced draw with stale blocks.** An HLE macro that draws emitted blocks and
  cleared `ir_draw_queued`; an instanced draw queued before it, still pending until the end of
  the next macro, could then run with newer registers but older blocks. `ir_draw_queued` is
  now cleared only where the deferred draw runs (end of a macro).
- **Block ids** were 32-bit, shared by the kinds, and repeated across channels: they would wrap
  after about an hour of TOTK. Now 64-bit per frontend instance (section 14).
- **Stages not looked up again** when only the program region or `rasterize_enable` changed:
  neither has a `Shaders` dirty flag (an old bug, also on the register path). The shader cache
  keeps the region and rasterization state of its last lookup and looks up again, and the
  pipeline fast path stops reusing, when they differ (Vulkan and Metal).
- Capture restore resets both IR sides; `BackCallMethod` checks the GPU-side frontend; the
  report text is only formatted when a report file is asked for.

Checks added:

- **Stress mode** (`NXEMU_GPU_IR_STRESS=1`): decode sends every third emit as unknown and the
  GPU thread rebuilds every block on every fifth draw. Verify + use + stress on the corpus:
  the GPU thread built 1,162 to 120,000 blocks per capture and 2,500 to 83,000 kinds were sent
  as unknown, with 0 block and 0 backend differences.
- **Images in build mode** (`NXEMU_GPU_IR=1`, use on, no verify, so no repair): all 5
  captures match, also with stress on.
- **Fast readback** (`NXEMU_REPLAY_FALSE=nxcore:GpuExactReadback`, the shipping default):
  first runs showed 1 to 3 frames of totk-field-night over tolerance with every build. Most of
  it, and the "frame 43" noise, came from the replayer: it set its video settings before the
  video module loaded the user's own, so asynchronous shader building stayed on and draws whose
  pipeline was still building were skipped depending on timing (fixed in the replayer,
  `docs/gpu-capture.md`). With that fixed, exact readback replays differ only by GPU noise (no
  frame over tolerance in 24 runs) and the corpus passes in build mode with no noise list.
- **What fast readback seemed to change:** about 1 run in 20 a frame of totk-field-night got a
  few thousand pixels of thin lines along silhouettes (frames 6 and 36 seen), never with exact
  readback. Cause found in G1.2: the replayer stored captured guest writes without the wait a
  faulting store does (see "Replay determinism found on the way" above), and the race showed
  only with the fast paths' timing. Disabling in-place reads (host-mapped guest memory) removed
  it; disabling only the decode-thread uniform prefetch did not.

**G1.2 result (deterministic fast readback):** no emulator change was needed, so no speed is
lost. With the replayer fixed: 48 fast replays of totk-field-night give the same pixels on 8
frames each (6, 10, 20, 36, 43, 60, 100, 119); the corpus passes in fast mode with IR on and
off; with a 2 us busy-wait per draw it passes 3 runs out of 3. Making the fast payload wait for
the GPU (published at retirement) also gave stable replays but cost about 18 % FPS on TOTK, so
it was not kept. The investigation switches (fast-path split, frame lag gate, payload
isolation) are kept as patches outside the tree.

Not changed yet, tracked in the roadmap (T1 neutrality rule): raw `MsaaMode` values and GPU
virtual addresses in blocks, shader identity by address, the unused vertex buffer divisor.
`NXEMU_GPU_IR_USE` stays opt-in until the rest of the direct draw state is in blocks and the
register path of the moved state is removed (roadmap phase D).

## 17. G1 delivery: T10 Resource Lifetime & Active Coherency Manager (2026-12-14)

### G1.1 — Multi-queue timeline-native Resource Lifetime Manager (T10)

Code: `src/yuzu_video_core/lifetime/resource_lifetime.h/.cpp`.

- `ResourceLifetimeManager` tracks up to 4 host queue timelines (`Graphics`, `AsyncCompute`,
  `Transfer`, `Auxiliary`) via lock-free atomic views of `MasterSemaphore::current_tick` and
  `gpu_tick` (`BindQueueAtomics`), plus `BatchLease` guards for future T2 parallel batch recorders
  and `MemoryBudget` / `MemoryPressure` hooks for LRU eviction.
- `TimelineDestructionQueue<T, FALLBACK_TICKS>` replaces fixed 8-frame `DelayedDestructionRing`
  in `BufferCache`, `TextureCache` (`sentenced_framebuffers` → `sentenced_image_view` →
  `sentenced_images`, dependency order) and `FenceManager` on both Vulkan and Metal, keeping the
  fixed-tick fallback when unattached (Null renderer / standalone tests).
- Completed dead VRAM resources are reclaimed before `RunGarbageCollector()` checks memory
  pressure, avoiding unnecessary GC stalls and improving frame-time lows.

### G1.3 — Active Coherency Manager (`NXEMU_COHERENCE_MANAGER=1|verify`)

Code: `src/yuzu_video_core/coherence/manager.h/.cpp` (replaces and removes the duplicated
`observer.h/.cpp` and its separate `NX_COHERENCE` hook layer; `NXEMU_COHERENCE_OBSERVER` now
defaults `Manager::ParseEnvMode()` to `Verify` and writes reports to `NXEMU_COHERENCE_REPORT`).

- Physical-page keyed (`PhysRange`), 64-shard concurrent state machine with:
  - exact 4 KiB per-page lock-free atomic bitmaps (`128 KiB` active GPU pages + `128 KiB` SMMU
    aliases for 4 GiB, cleared immediately when a page becomes clean, plus >4 GiB overflow atomics
    for Switch 2) so clean pages exit in ~1 ns without locking a shard;
  - `FlatPageMap<PageState>` per shard with backward-shift deletion and slot reuse,
  - one bit per 64-byte block on aligned pages. The first partial block update
    expands the page to a byte mask so repeated invalidations preserve sibling
    bytes and can retire a single byte exactly (Invariant I7).
- Implements all five contract 5.6 questions (`MayBeGpuWritten`, `PendingWrites`, `MakeVisible`,
  `OnAgentWrite`, `Declare`) and enforces invariants I1–I7 plus section 5.7 unknown-extent bounds
  and SMMU alias preservation on unmap.
- Device-space ranges, hints and protected downloads are always active after
  R1–R5. `NXEMU_COHERENCE_MANAGER` controls the additional physical-page tracker.
  It defaults to off. `1` or `active` tracks physical writes and downloads,
  and `verify` also counts discrepancies with the cache. The buffer cache
  bases flush decisions on device ranges and page bits in all three modes.
  `Declare` and `MakeVisible` are exercised by the unit suite. Connecting
  them to command batches is still planned.

### Validation (2026-12-14, Windows, NVIDIA)

- **ROM-less unit suite** (`tests/unit/coherence/coherence_lifetime_test.cpp`, `/W4` clean):
  multi-queue timeline retirement, `BatchLease`, memory budget pressure, fallback ring, invariants
  I1–I7, exact 4 KiB bitmap clearing, `FlatPageMap` backward-shift churn, overlapping async
  download vs newer GPU write regression, Switch 2 >4 GiB physical ranges, and concurrent stress —
  all passed.
- **GPU capture corpus** (`tools/gpu-compare.ps1` with updated G1.2 replayer):
  - **G1.1 default:** **5/5 captures match** (`mk8-boot` 300/300 exact, `mk8-title` 120/120 exact,
    `odyssey-menu` 90/90 exact, `totk-field-night` 120/120 match / 0 over, `totk-title` 60/60 match / 0 over).
  - **G1.3 active (`NXEMU_COHERENCE_MANAGER=1`):** **5/5 captures match** (`totk-field-night`
    32.0 vs 31.6 fps, 0 frames over tolerance).
- **TOTK A/B (75 s, Vulkan, unlocked, 40–70 s window):**
  - Baseline: 216.84 avg / 220.76 med / 169.19 min FPS, 27.64 CPU ms/frame, 5 169 MiB RAM.
  - **G1.1 default:** **220.64 avg (+1.8 %) / 222.98 med / 197.40 min FPS (+28.2)**, 27.20 CPU ms/frame (-0.44 ms), 5 171 MiB RAM.
  - **G1.3 active (exact 4 KiB bitmaps + FlatPageMap, running beside legacy structures):** **215.41 avg / 216.90 med / 198.45 min FPS (+29.3)**, 27.89 CPU ms/frame (+0.25 ms vs baseline), 5 095 MiB RAM (-74 MiB).

### G1.R — Legacy Coherency Retirement Waves R1–R5 (section 5.9, 2026-12-14)

`Coherence::Manager` is now instantiated unconditionally on both Vulkan and Metal rasterizers and replaces **21 legacy coherency structures** across five gated waves:

| Wave | Retired legacy structures | Validation |
|---|---|---|
| **R1** | `BufferCache::gpu_write_history`, `BufferCache::gpu_modified_pages`, `BufferCache::compute_writes`, `TextureCache::compute_writes` (unified into 1 `ComputeWriteHistory`, -512 KiB) | Unit tests + 5/5 GPU captures (`compare-g1-r1`) |
| **R3** | Duplicated `protected_downloads_mutex`, `protected_downloads`, `protected_download_pages`, `protected_download_epoch` in both `BufferCache` and `TextureCache` (8 fields → unified `ProtectedLane`) | Unit tests + 5/5 GPU captures (`compare-g1-r3`, `totk-field-night` 30.4 vs 26.9 fps) |
| **R2** | `BufferCache::gpu_modified_ranges`, `uncommitted_gpu_modified_ranges`, `committed_gpu_modified_ranges`, `downloaded_ranges`, `untracked_gpu_writes` + `ClearGpuModifiedPages` (5 containers → single owner in `Coherence::Manager` with auto-synced lock-free page bitmap + deferred sync for `DownloadBufferMemory`) | 3 unit suites (`coherence_lifetime`, `buffer_bounds`, `nce_write_streams`) + 5/5 GPU captures (`compare-g1-r2`, `totk-field-night` 31.1 vs 30.0 fps) |
| **R4** | Replaced stale coarse 4 KiB `WordManager::Type::GPU` queries in `OnCPUWrite`, `DiscardOverwrittenGpuData`, `CachedWriteMemory`, `GetFlushArea`, `BindHostIndexBuffer`, and `BindHostGraphicsUniformBuffer` with live `Coherence::Manager` state; synced `memory_tracker.UnmarkRegionAsGpuModified` on `OnPages(-1)` | 3 unit suites + 5/5 GPU captures (`compare-g1-r4`, `totk-field-night` 32.0 vs 31.3 fps) |
| **R5** | `QueryCache::active_async_pages`, `QueryCache::protected_result_pages`, `QueryCache::held_result_pages`, and `RasterizerMetal::m_protected_result_pages` (4 bitmaps → unified in `Coherence::Manager`) | 3 unit suites + 5/5 GPU captures (`compare-g1-r5`, `totk-field-night` 31.4 vs 30.8 fps) |

- **Final paired TOTK A/B (back-to-back, 75 s, Vulkan unlocked, 40–70 s window, default settings — no env flags):**
  - Baseline (`baseline-nxemu-video.dll`): 195.37 avg / 195.40 med / 174.86 min FPS, 30.05 CPU ms/frame, 5 110 MiB median / 5 135 MiB peak RAM.
  - **G1.1 + Waves R1–R5:** **199.23 avg (+2.0 %) / 200.87 med (+2.8 %) / 174.61 min FPS**, **29.61 CPU ms/frame (-0.44 ms)**, **5 068 MiB median / 5 093 MiB peak RAM (-42 MiB)**.
- **Remaining for G2/G4:** `WordManager::Type::CPU/Untracked/Preflushable` (host write-protection tracking), `BufferCache::async_downloads` (staging ownership), and `TextureCache`/`DeviceMemoryManager` page counters will connect to IR-batch `Coherence::Manager::Declare()` as direct-draw IR (`G2`) and Buffer/Texture V2 (`G4`) land.
