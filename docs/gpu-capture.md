# GPU capture and replay

The recorder lives in the video module. The standalone `nxgpureplay` target currently builds on Windows.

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
header      magic "NXGCAP01", version, header size, program id, physical size,
            page bits, flags, build timestamp
chunks...   u32 compressed size, u32 raw size, zstd-compressed records
records...  u16 type, u16 reserved, u32 payload size, payload
end         u64 record count including the End record
```

### Start state (hot start, taken at a composite, GPU idle)

`NXEMU_GPU_CAPTURE_START` picks the start: `boot` (default), `hotkey`
(Ctrl+Shift+F12, or create the file `<capture>.start`) or `frame:N`.

Before the start, only the calls that build GPU state are journaled (address
spaces, mappings, processes, channels): they are small.
Submissions, composites and memory are not.

At the start, under the capture lock (no submission can enter), the recorder
runs on the GPU thread once all pushed work has executed
(`GPU::RunOnGpuThread`):

- `GPU::FlushAllToGuest`: every GPU-modified cache of mapped device memory is
  written back to guest memory, so results the guest never read back are part
  of the start state.
- `SyncpointState` includes guest, host and completed counters. Older v1 files omit
  the last array, so the reader uses their host counters for completion.
- `ChannelState` per initialized channel (`VideoCapture::StateAccess`):
  Maxwell3D registers (execute side), shadow state, bound constant buffers,
  macro positions and uploaded macro code, render enable; Fermi2D,
  KeplerCompute, MaxwellDMA and KeplerMemory registers; puller registers and
  subchannel bindings; DMA pusher state. The blob is versioned and its register
  blocks are size-tagged, so another build refuses it instead of misreading it.

Then the first memory diff against the zero shadow is the full snapshot of
every mapped physical page.

The replayer replays the journal, then loads the state through the video
module export `GpuCaptureLoadState` (on the GPU thread). Loading sets the
decode-side registers to the same values, rebuilds the decode-side uniform
table and marks every dirty flag, generation and shader profile group changed.

Not saved: inline uploads in progress, inline index arrays and query or
transform feedback counters of the host. Captures start at a composite, where
these are normally idle.

Before the snapshot, CPU syncpoint increments can still unblock the GPU as it
drains the queue. A separate lock serializes those increments with the snapshot.
Subsequent increments go into the journal.

### Records

| Record | Payload |
|---|---|
| `Call` | one `IVideo` call that changes GPU-visible state: `AllocAsEx`, `MapBufferEx`, `MapSparse`, `Unmap`, `Host1x*` map/unmap/allocate, `AllocateChannel`, channel `Init`/`SetMemoryManager`, `HostSyncpointIncrement`, `RequestComposite` (layers + fences), `UpdateFramebufferLayout` |
| `Submit` | `PushGPUEntries`: channel bind id, command list entries, prefetch list words |
| `MemDiff` | guest memory changes since the previous record: list of (physical address, byte run). Always written right before a `Submit` or `RequestComposite` |
| `Frame` | marker after a composite: frame index, host timestamp (for info only) |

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
- Use `--hidden` to hide the window. Synchronous replay is the default.
  `--async-gpu` requires the video module export `GpuCaptureWaitForSubmissions`.
  It allows consecutive submissions to queue together and waits before reusing
  their guest memory or changing mappings.
- For each `MemDiff`: call `HandleRasterizerWrite` first, as the fault
  handler of a guest store does (it waits for GPU work that reads the page in
  place or downloads to it), then write the bytes into the backing and call
  `InvalidateMemory` so caches drop stale data.
- Each `Frame` reads the presented image through `GetLinearAppletCaptureBuffer`.
  The output directory contains `hashes.txt` (FNV-1a 64), the log and optional
  `frame_NNNNN.tga` images. Comparison uses RGB for the pixel tolerance test.
- A full replay requires an `End` record with the correct count. An explicit
  `--frames N` may stop early. Missing output or malformed records fail the run.

```
nxgpureplay capture.nxgcap --out dir --hidden
nxgpureplay capture.nxgcap --out short --frames 60 --no-images
nxgpureplay --compare ref_dir dir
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

### What the replayer forces

- Synchronous GPU (`NXEMU_GPU_SYNC=1`), shaders built before the draw, no disk
  pipeline cache.
- Conditional rendering and readbacks wait for GPU results
  (`skip_conditional_render_wait`, `skip_readback_wait` and
  `background_gpu_readbacks` off). With them on, a TOTK frame changed from run
  to run (a whole frame darker).
- The guest memory backing is committed at once: Vulkan imports guest RAM in
  chunks, and an import over uncommitted pages failed and changed the buffer
  path from run to run.
- The video settings are forced after `Initialize`, which loads the settings
  the user saved, and before `EmulationStarting`, which creates the GPU. Set
  earlier (until 2026-12-11) they were replaced by the user's settings:
  asynchronous shader building stayed on, so draws whose pipeline was still
  building were skipped depending on timing. That was the "frame 43" exposure
  and missing background, and part of what looked like a fast readback race.
  Core settings such as `nxcore:GpuExactReadback` were not affected.

What is left is GPU noise: on TOTK about one frame in five has 1 to ~100
pixels that differ by 1 to 17 levels (rain, particles: order of atomics and
blending). MK8 and Odyssey replay exactly.

## Compare mode and corpus

    nxgpureplay --compare <replay dir A> <replay dir B> [--report dir]
                [--pixel-tolerance 8] [--max-pixels 64]

A frame passes when its hash is equal, or when at most `max-pixels` pixels
differ by more than `pixel-tolerance` on a channel. Failing frames get
`a_`, `b_` and `diff_` (difference x8) images in the report folder. Exit code
0 = pass, 3 = frames over the tolerance, 4 = not comparable.

`tools/gpu-compare.ps1 -A <reference nxemu-video.dll> -B <tested dll>` replays
every capture of a corpus folder (default `D:\nxcapture\corpus`) with both
modules (`nxgpureplay --video`) and compares them. Frames of passing captures
are deleted (3.6 MB each). Use a fresh output directory with at least 4 GB
free. The optional `.noise` list only applies to measured pixel differences.
Missing images and failed replays always fail the comparison.

Corpus on the reference machine (RTX, 2026-12-10): `mk8-boot` (300 frames
from boot), `mk8-title`, `odyssey-menu`, `totk-title` (hot starts at a fixed
frame) and `totk-field-night` (hot start in gameplay, Ctrl+Shift+F12). A full
run takes about 40 s. Checked: the same module on both sides passes; a module
that drops one draw in 97 fails on all five captures.

## Steps

1. Recorder: `IVideo` call journal + memory diffs, capture from boot only,
   env `NXEMU_GPU_CAPTURE=<path>`, start/stop frames.
2. Replayer: stub modules, replay from boot captures, TGA + hashes.
3. Determinism check (1) on TOTK title screen, Odyssey, MK8.
4. Start state snapshot (hot start), from a hotkey, a trigger file or a frame
   number. Done; validated on MK8 (title screen, `frame:400`, deterministic).
5. `--compare` mode, A/B script and a first corpus (MK8, Odyssey, TOTK). Done.
   Next: more games (DOOM, MK1, Absolum, Fenyx, Pikmin 4) and gameplay scenes.
6. v2 memory tracking (written pages only), offscreen rendering.
