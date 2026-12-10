# GPU capture and replay

Status: design, v1 in progress (branch `feature/gpu-capture`).

## Goal

Record what a game sends to the emulated GPU for a few seconds, then replay it
without the game, the guest CPU or input. Uses:

- **Image regression tests.** Replay a capture, compare each presented frame
  with a reference. Any change to caches, coherence or the future GPU IR must
  give the same images.
- **Reproducible GPU benches.** GPU-thread time per draw without guest CPU noise.
- **Validation of the GPU IR.** The new path must match the old path on every
  capture.

Non-goals for v1: audio, NVDEC/host1x video (`PushCommandBuffer`), CPU
behavior, bit-exact capture of GPU/CPU races that the game itself does not
order with fences.

## Boundary

The video module is reached through `IVideo` (`nxemu-module-spec/video.h`)
and reads guest memory directly from the device memory backing
(`IDeviceMemory::BackingBasePointer`, used as `physical_base` by the SMMU).
Its other dependencies on the rest of the emulator are few:
`IOperatingSystem::{DeviceMemory, GetGPUTicks, GetProgramId, GameFrameEnd,
GatherGPUDirtyMemoryForReadback, RegisterHostThread, IsPoweredOn}`, the
system loader (paths) and the per-process `IMemory` (page watches, NCE).

So a capture is: **a start state + the ordered list of `IVideo` calls + the
guest memory changes the GPU can see**, all at the `IVideo` boundary. The
replayer is a standalone tool that loads `nxemu-video` with stub modules and
feeds the calls back.

## Capture file (`.nxgcap`)

One file, zstd-compressed chunks, little endian.

```
header      magic "NXGCAP01", format version, NXEmu build hash, program id,
            title version, renderer settings that change output
            (resolution scale, accuracy, ASTC mode, ...)
state       start state (see below)
records...  ordered records, each: u16 type, u32 payload size, payload
end         record count, xxh3 of the uncompressed stream
```

### Start state (taken at a submission boundary, GPU idle)

- Host1x syncpoint values.
- SMMU: registered processes, device address -> physical mappings,
  host1x allocator state.
- GMMU: every address space (`AllocAsEx` parameters) and its mapped ranges
  (gpu address, device address, size, kind, big page), sparse ranges.
- Per channel (`ChannelState`): bind id, program id, engine bound per
  subchannel, register files of Maxwell3D (+ shadow state), KeplerCompute,
  Fermi2D, MaxwellDMA, KeplerMemory, puller registers, uploaded macro code,
  in-flight inline upload state.
- Guest memory: content of every physical page mapped in the SMMU.

This needs one new `IVideo` entry pair, `CaptureSaveState` /
`CaptureLoadState`, implemented inside the video module, because engines and
GMMU tables are internal.

A capture can also start at boot (no state snapshot needed); it is larger and
slower to reach gameplay, but is the simplest way to validate the state
snapshot itself (capture from boot vs. capture from frame N must replay the
same frames after N).

### Records

| Record | Payload |
|---|---|
| `Call` | one `IVideo` call that changes GPU-visible state: `AllocAsEx`, `MapBufferEx`, `MapSparse`, `Unmap`, `Host1x*` map/unmap/allocate, `AllocateChannel`, channel `Init`/`SetMemoryManager`/`Release`, `HostSyncpointIncrement`, `RequestComposite` (layers + fences), `UpdateFramebufferLayout` |
| `Submit` | `PushGPUEntries`: channel bind id, command list entries, prefetch list words |
| `MemDiff` | guest memory changes since the previous record: list of (physical address, byte run). Always written right before a `Submit` or `RequestComposite` |
| `Frame` | marker after a composite: frame index, host timestamp (for info only) |
| `CpuInvalidate` | `InvalidateMemory` / rasterizer write notifications, kept for diagnosis; replay derives invalidations from `MemDiff` |

Calls that only query state (`HostSyncpointValue`, `IsSyncpointCompleted`,
`WaitHost`, shader progress, presentation state) are not recorded.

## Memory changes

The capture keeps a shadow copy of all SMMU-mapped pages. Before each
`Submit` and `RequestComposite` it compares guest memory with the shadow and
writes the changed **byte runs** (not whole pages), then updates the shadow.

Byte runs matter: a page may hold CPU bytes written after the last submit and
GPU bytes still in flight. Whole-page diffs would put old GPU bytes back over
newer ones during replay. With byte runs, a late GPU write simply shows up in
a later diff with the value the replay GPU has already produced.

Rule: **the replay forces guest memory to the recorded state at each
submission point.** That is the memory the game handed to the GPU. Races the
game does not order with fences are not reproduced exactly (out of scope).

Cost: v1 compares all mapped memory at each submit (SIMD compare, then run
extraction on mismatching 4 KiB pages). Expected several hundred ms per
submit on large games; capture runs slow, which is acceptable for a test tool
because the content does not depend on speed. v2: use the existing CPU write
tracking (NCE write track map, guest page watches) to compare only pages
written since the last submit.

## Replayer (`nxgpureplay`)

- Loads `nxemu-video` like the emulator does, with stub modules:
  `IDeviceMemory` backed by a buffer of the recorded size, a stub `IMemory`,
  `GetGPUTicks` from the record stream, no-op `GameFrameEnd`.
- Rendering in a hidden window, or offscreen if available. Synchronous GPU
  mode by default (deterministic), asynchronous mode as an option for
  benches.
- For each `MemDiff`: write the bytes into the backing and notify the video
  module of the written ranges (same path as CPU writes:
  `HandleRasterizerWrite` / `InvalidateMemory`) so caches drop stale data.
- After each `Frame`: read the presented image (`GetLinearAppletCaptureBuffer`
  in v1; the guest framebuffer layer at native size later), store PNG and/or
  xxh3 hash.
- Outputs: `frames/NNNN.png`, `hashes.txt`, timing summary (wall time,
  GPU-thread time per draw if the profile counters are enabled).

Modes:

```
nxgpureplay capture.nxgcap --out dir            # replay, write images + hashes
nxgpureplay capture.nxgcap --compare ref_dir    # exit 1 on any differing frame
nxgpureplay capture.nxgcap --bench --loops 5    # timing only, no image readback
```

## Determinism checks

1. Replay the same capture twice: identical hashes. If not, find the source
   (async readbacks, timestamps, query timing) before anything else.
2. Same capture on the same build as the emulator run: frame images close to
   what the emulator showed (compare visually, timing-dependent effects aside).
3. Start-state validation: capture from boot vs. from frame N, same frames.

Exact image equality is expected only across builds on the same GPU and
driver. Reference images are per machine; the test compares a build with a
reference build on the same machine.

## Steps

1. Recorder: `IVideo` call journal + memory diffs, capture from boot only,
   env `NXEMU_GPU_CAPTURE=<path>`, start/stop frames.
2. Replayer: stub modules, replay from boot captures, PNG + hashes.
3. Determinism check (1) on TOTK title screen, Odyssey, MK8.
4. Start state snapshot (`CaptureSaveState` / `CaptureLoadState`), capture
   from a hotkey in gameplay, validation (3).
5. `--compare` mode and a small capture corpus (TOTK, Odyssey, DOOM, MK1,
   Absolum, Fenyx) with per-machine references; script for A/B of two builds.
6. v2 memory tracking (written pages only), offscreen rendering.
