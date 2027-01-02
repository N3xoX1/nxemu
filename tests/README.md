# Tests

Tests are opt-in: they are only built when the build is configured with
`-DNXEMU_BUILD_TESTS=ON`.

```sh
cmake -S . -B build -DNXEMU_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build -L unit --output-on-failure
```

## Fast unit tests

The macOS fast test job uses a standalone CMake project. It only builds test
executables and does not require the emulator or its submodules.

```sh
cmake -S tests/fast -B build/fast-tests -DCMAKE_BUILD_TYPE=Release
cmake --build build/fast-tests --target nxemu_fast_tests
ctest --test-dir build/fast-tests -L '^fast$' --output-on-failure
```

Add a self-contained suite in a directory under `tests/fast/` and register its
targets with `nxemu_fast_test(target)`. The normal local test build includes
these tests by default.

## unit

Small programs that check one piece of production code and exit non-zero on failure.
The macOS build job runs the remaining unit tests against the same build tree
used for the emulator.
For a new suite, put a `CMakeLists.txt` in its own directory directly under
`tests/unit/`, define its executable, and register it with
`nxemu_unit_test(target)`. Use `nxemu_unit_test(target LINUX)` to also include
it in the Linux CI subset. For suites that register CTest cases directly,
add their executable targets as dependencies of `nxemu_unit_tests`.

| Test | Checks |
|---|---|
| `test_conditional_engine` / `test_conditional_runtime` | Register/override/address transitions, deferred draw order, predicate lifetime and polarity, with fake GPU dependencies (ASan, UBSan); Python 3 extracts unchanged production methods |
| `test_pipeline_layouts` | Pipelines share a Vulkan layout only when their bindings, push descriptors, stage kind and bindless set are the same; each layout is made once and a failed one is not kept |
| `test_upload_reorder` | An upload only runs before the commands already recorded when none of them uses its bytes, also when a copy runs out of memory and submits before it is recorded |
| `test_crash_dump` | Crashes child processes, then checks the file each one leaves: the exception of the minidump on Windows, for a bad access, a stack overflow, `abort()`, a C++ exception that is not caught and registers with no readable memory behind them; the signal, address and call stack of the report on Linux and macOS, for a bad access (also on another thread or passed on by a later handler), an abort and a stack overflow. The process still ends by its signal, only old files are removed and a crash is reported once |
| `test_physical_devices` | Order of the GPUs shared by the interface, its settings and the renderer, whatever order the driver lists them in, against the former sort; lists that change or fail while they are read; the GPU chosen for the interface and its fallbacks |
| `test_block_linear_swizzle` | Copies between linear and block linear images, whole and by rectangle, give the same bytes as a plain copy, texel by texel |
| `test_texture_fast_blocks` | The SSE4.1 ASTC decoder and BC1/BC3 encoder give the same bytes as the plain versions, on random and special blocks of every footprint |
| `test_startup_guard` | After a start that failed, the next one goes without implicit Vulkan layers; they stay off if that works, and only for the same version |
| `test_crash_log` | Windows: crashes a child process inside a system function, then checks that its log has the last message, the address and the call stack |
| `test_input_movie` | Recorded inputs on real files, with a model of the controllers: round trip of random samples, files cut at every byte or with mistakes, a random session against its replay frame by frame, presses shorter than a frame, screens without frames, wrong game, marks of save states |
| `test_save_transactions` | Save data commits on real files: the view of the guest against a model, a stop before each change to a host file (thrown, and with a child process that ends), damaged and blocked journals; the compressed form of the files, its damage noticed; saves of older versions compressed at the start of a game; the zip copies, their number, the ones found for a game whose save data is gone, a changed file with the same CRC, and restoring them with a stop before each change or while another process holds the save data. `bench` times a commit |
| `test_dynarmic_simd_instructions` | SQRSHL, UQRSHL, scalar SQRSHRN, SQRSHRUN and UQRSHRN, SQDMULL, SQDMLAL and SQDMLSL through the JIT against the Arm ARM, results and QC; FRINT on halves with each register as the result; CNTVCT_EL0; float to fixed point around the ends of the range |
| `test_session_lifecycle` | Host thread state across kernel sessions, cancellation of Host1x fence waits (ASan, UBSan) |
| `test_hle_close_request` | The production HLE request and reply methods over a model of the kernel session: an HIPC or TIPC Close is not replied to and ends the client's request with the kernel's session closed result; normal, deferred and client-closed requests keep their replies; Python 3 extracts the methods unchanged |
| `test_application_cores` | The production `CreateThread`, `GetThreadCoreMask` and `SetThreadCoreMask`, extracted unchanged by Python 3, over a model of the process and thread that maps cores with `hardware_properties.h`: a program whose metadata grants cores 0 to 5 creates threads on cores 4 and 5 and reads back the cores and masks it set, each of which runs on an emulated core, cores 4 and 5 on different ones; a four-core program is still refused cores 4 and 5 |
| `test_integrated_memory_usage` | The production `Device::GetDeviceMemoryUsage` over a model of the driver's memory budget; Python 3 extracts it unchanged: on an integrated GPU, the part of the cache limit the budget no longer covers counts as used, so the caches collect as system memory runs out; so does the RAM the system lacks when the driver ignores it, and on a discrete GPU the limit falls and rises with what other programs take of the card; with memory to spare, the usage of the heaps in use is reported unchanged. Also the reserve of RAM and the reading of `/proc/meminfo` |
| `test_guest_service_inputs` | What a game can hand to services: an avatar that is not an image, a time buffer without room, cache storages with an index; Python 3 extracts the avatar functions unchanged |
| `test_integrated_vma_blocks` | VMA over a fake integrated GPU (one heap, every memory type device local) and a fake discrete GPU, with the production allocator settings and `MemoryAllocator` image and buffer creation; Python 3 extracts them unchanged: on an integrated GPU, after scenes of textures and staging buffers are freed the process holds at most twice its live memory, and images stay out of staging blocks; a discrete GPU uses blocks of 32 MiB, gives them back when a scene ends, and still places a render target in free block space before dedicated memory |
| `test_spirv_constant_buffers` | SPIR-V declarations of constant buffers |
| `test_shader_translation_limits` | Demote reordering (`needs_demote_reorder`): random programs with branches, loops and KIL compute the same registers and demotes with and without it; the overflow flag of 32-bit additions against 64-bit arithmetic; the invocation id a tessellation control shader indexes its outputs with; `PIXLD.COVMASK`; TMML outside fragment shaders; constant buffer indices a stage doesn't have (`LDC`, segmented `LDC`, branch tables, texture handles) |
| `test_spirv_write_tracking` | Compute shaders with storage write tracking for every slot count, next to other laid out arrays of the same type and length (rescaling words, explicit-layout shared memory, a MoltenVK constant buffer as long as the pointer windows): each merge directly precedes its branch and no id or member is decorated twice; with `NXEMU_SPIRV_VAL` set to a spirv-val path, also validated by it |
| `test_spirv_layout_interning` | Compute shaders whose shared memory has the type of a laid out word array (rescaling words, write tracking words and bitmap, runtime image write mask, constant buffer word view), with and without explicit workgroup layout, and local memory next to them: no Workgroup (without explicit layout), Private, Function or UniformConstant variable reaches a type with a layout decoration, and no Input or Output variable a member Offset; with `NXEMU_SPIRV_VAL` set to a spirv-val path, also validated by it, and with `NXEMU_SPIRV_DUMP` set to a directory, written there |
| `test_spirv_entry_point_interface` | Shaders with each kind of global variable the SPIR-V backend declares (shared memory with and without an explicit layout, local memory, the loop safety counter, buffers, write tracking, textures and images, push constants, runtime descriptors, stage inputs and outputs), emitted at SPIR-V 1.3, 1.4 and 1.6: OpEntryPoint lists only Input and Output variables before 1.4 and every global variable from 1.4, each once; with `NXEMU_SPIRV_VAL` set to a spirv-val path, also validated by it |
| `test_maxwell_programs` | Maxwell programs written by hand, translated by the production recompiler: the order of their stores with branches below the entry point and with PRET, an indirect branch in a function below the program, header inputs of each stage, tessellation control outputs, transform feedback of the position, 1D gradients, F2F to half in every rounding mode against a reference, scaled FMUL, and BAR.SYNC for the whole workgroup only; with `NXEMU_SPIRV_VAL` set to a spirv-val path, each module is also validated by it |
| `test_texture_table_rescale` | The production texture cache over a backend without a GPU, with checked view and image slots. Copying from a rescaled alias deletes the views of the image being prepared: the graphics and compute texture tables, a texture looked up by index, storage images and a depth target must end with live views on the current storage, also when a later entry deletes an earlier view. A render target that is merged into the next one is not scaled through its old image, and render targets that never agree on a scale do not stop a draw from finishing. A clean descriptor whose image is prepared again gets a live view too. A guest barrier ends the render pass at the first draw that reads what the pass wrote, and a texture counts as written by the submission being recorded after an upload, a copy, a change of scale or a draw. An image made for few view formats gets new storage once when a target, texture, storage image or blit needs another format: descriptors already written stay valid, bound targets stay bound, and a merged image starts with the formats of its parts |
| `test_kept_passes` | The guest barriers of the Vulkan renderer over a fake scheduler, copied unchanged: they keep the render pass open after attachment writes, end it after storage or image writes, and the end of a kept pass waits for the stages the barrier named |
| `test_metal_upload_compute` | macOS, on the GPU with the Metal validation layer: the arguments of an indirect draw with emulated geometry are the same ahead of the render pass as in order |
| `test_texture_buffer_writes` | Work moved ahead of the submission being recorded never reads a texture buffer that this submission writes or assembles |
| `test_shader_constant_folding` | Integer bitfields and AND/OR/XOR with Zero/Sign flags, algebraic identities, SSA aliases, runtime operands and unsupported flags (ASan, UBSan) |
| `test_gpu_copy_bounds` | Tiled copies against a byte by byte model of block linear memory, directly and through the DMA engine: any slice of a volume, lines that go on in the next slices, rows wider than the surface, negative pitches; software blits that are mirrored, empty or past the last line; syncpoint ids past the table; too many texture buffers; framebuffer flips and rotations |
| `test_shader_bitfield_extract` | BFE (signed, unsigned, `.BREV`, `.CC`; register, immediate and constant buffer forms) against PTX `bfe` for every position and length 0-255, including fields past bit 31; SPIR-V extracts it emits stay within 32 bits |
| `test_engine_commands` | The production Maxwell3D without a GPU: the draws, clears, queries and memory writes that the methods and macros of a game become, inline index buffers included |
| `test_engine_inputs` | GPU commands with values a game can send, given to the production engines: truncated Host1x command lists, VP9 frame headers whose carry crosses bytes, software blits, quad index tables, and the triangles and draws made of quads |
| `test_shader_bitfield_insert` | BFI (register, immediate and both constant buffer forms, `.CC`) against PTX `bfi` for every position and length 0-255, including fields past bit 31; SPIR-V inserts it emits stay within 32 bits |
| `test_rasterizer_write_threads` | CPU write reports from `memory.cpp`, extracted unchanged, over a video module that waits: a write on core 3, from an HLE service thread or an NCE fault on core 3 does not block the GPU thread's report of a harvested page, and each guest core and other host thread keeps its own last written page |
| `test_range_containers` | `RangeSet` and `RangeMap` against a plain model, with random additions, removals and lookups (ASan, UBSan) |
| `test_loader_metadata` | Application control metadata (NACP) parsing |
| `test_patch_sets` | Patch sets (`.nxpatch`): in-place and cave sites, relocation of every PC-relative form a cave word may take, whole-set rejection when a word cannot run from a cave, a cave `svc` kept only within the native code patcher's SVC range, set order and switches |
| `test_guest_text_bounds` | Binder parcels, hexadecimal text, IPSwitch and IPS patches that end before what they announce (ASan, UBSan) |
| `test_nce_svc_range` | The native code patcher's SVC range, its generated code checked rather than run: the Switch 2 range traps `svc #0x80` to `#0xBF` and leaves `#0xC0` as data; the Switch 1 range traps exactly `svc #0` to `#0x7F` of all 65536 immediates, as before; without a guest OS range every `svc` is trapped; patch set caves follow the same range, and also trap the `svc` of the function hooks |
| `test_nce_pointer_auth` | arm64 Android: two threads with different IA keys, as each emulated core's host thread has on Android, turn their keys off as native execution does; a pointer signed with PACIA on one is authenticated with AUTIA on the other, PACIA, PACIB, PACDA and PACDB leave the pointer unchanged, and a thread created by such a thread keeps its keys off. Skipped without address authentication or `PR_PAC_SET_ENABLED_KEYS` |
| `test_nce_read_faults` | Linux and Android: a guest thread that reads a page the GPU still has to write gets the result before the page opens; other faults are left to the write path |
| `test_clock_request` | Android: the request for maximum GPU clocks ends while a game submits nothing and when it closes, and comes back with the next submission |
| `test_program_metadata` | The SVC range the loader gives native code execution: up to 0x7F for an NPDM whose ACID is signed with RSA-2048 (Switch 1) and for homebrew without an NPDM, up to 0xBF for RSA-3072 (Switch 2). The remote memory size it gives the kernel: the value of an RSA-3072 NPDM, none for the others |
| `test_get_info_types` | `svcGetInfo` types 29 to 33 on the production kernel: a process whose metadata has a remote memory size gets the empty remote region, that size, no usage and the allocation alignment, through the pseudo handle and a real one, with errors for a bad sub id and a bad handle; the calls a program makes with the alignment (mapping physical memory, protecting relocated data) succeed. A process without one is refused every type, and the types around them answer as before |
| `test_nvn_function_scanner` | The search for the functions of NVN in synthetic modules: every kind of relocation and reference to the list, other pointers and lists next to it, other numbers of functions and addresses; nothing for a module that only uses NVN, for lists off by an entry, out of order, unread or found twice; truncated and damaged modules never read out of bounds (ASan) and are left as they are |
| `test_dynarmic_codegen` | Guest programs through the code the JIT emits, on x64 and ARM: calls nested deeper than the return stack come back to their callers, LDP and STP of S and D registers clear and store the right bytes, AND/ANDS with masks around 32 bits and their flags, linked blocks run the new code after an invalidation, and exclusive writes from four cores lose no update, with the shared monitor and with per-core ones |
| `test_find_nvn_setting` | The setting for that search over the settings store: on by default, changed only with the debug settings enabled, and kept in the saved settings without them |
| `test_function_hook_patcher` | The code the loader writes to hook a function of the game or one call of it, decoded: `b` and `adrp` keep their targets when moved; functions whose first instruction cannot move, or that a mod changed, are left as they are; both loading passes write the same; nothing is written outside the module |
| `test_run_function_hooks` | The same code run by the JIT, for a hooked function and for hooked `bl` and `b` calls: the hook gets x0 to x7 and what it was registered with; if it handles the call the function does not run and the caller gets the result, otherwise the function runs with its arguments unchanged; the list of hooks refuses a second hook of a function and more than there are SVCs for |
| `test_zstd_call_scanner` | The calls of Zstd's decompression found by symbol and by the shape of its code in synthetic modules: wrappers, thunks and tail calls; look-alikes, dictionaries kept in the context and the caller that needs the game's own errors are left out, and so is what a mod changed |
| `test_cpu_read_textures` | Which textures are copied back for the CPU, from the NVN calls a game would make: those made where the CPU has access, once, and those whose own memory it flushed or invalidated after making them, also after memory is used again; one copy for a mip chain drawn over several fences, one for each call however often the texture is drawn, one more when drawing stops, and copies due together spread over frames, none held up for ever |
| `test_shader_funnel_shift` / `test_shader_shift_right` | SHF (register and immediate forms, `.W`, `.U64`, `.S64`) and SHR (register, immediate and constant buffer forms, signed, unsigned, `.W`, `.BREV`) against PTX `shf` and `shr`, with register amounts up to 255 and with high bits set; no undefined SPIR-V shift result reaches the destination. Not covered, as the translator is still wrong there: SHF `.U64`/`.S64` without `.W` for register amounts of 64 or more and for immediates |
| `test_shader_half_fmz` | HMUL2 and HFMA2 with `.FMZ` on every operand form, swizzle and merge: half-precision operands translate, zero factors give +0 or the addend, and without `.FMZ` each lane matches PTX `mul.rn.f16x2`/`fma.rn.f16x2`. Not covered: every operand `.F32`, which the translator still gets wrong, and flushing of subnormals |
| `test_nx_platform` | Which application of a `.nx` archive the production loader starts and reports in its catalog, by platform: platform 2 only with the loader setting `NxPlatform2Applications` on (off by default); platform 1 archives, and archives that also hold a platform 1 application, are unchanged either way. A game folder scanned again after the setting changes shows the platform 2 program only while it is on, although the saved game list cache is kept. The archives come from a minimal writer in the test |
| `test_loose_romfs_paths` | Decrypted ExeFS identification, case-insensitive folder layouts and skipping loose RomFS payloads during game-list scans |
| `test_staging_pool` / `test_staging_flush_work` | The production Vulkan staging buffer pool over a scheduler, device and allocator without a GPU: one scene load with no frame keeps the staging memory of an integrated GPU bounded, also when other flushes split it into many submissions, by submitting at the start of a draw and waiting for the GPU only when it is behind; readbacks it cannot free do not make it submit at every draw; a discrete GPU keeps its behaviour; no buffer is freed or handed out again while a recorded command or one still to be recorded uses it, and deferred buffers stay until they are freed. `RasterizerVulkan::FlushWork` and `FlushCommands`, copied unchanged by Python 3: the draw after a budget submission is still submitted with its command list, and the draw locks are released before the pool may wait |
| `test_dynarmic_vector_fp` | Vector FADD, FSUB, FMUL, FDIV, FMAX, FMIN, FMAXNM, FMINNM, FCMEQ, FCMGE and FCMGT through the code the JIT emits, on ARM and on x64 with the extensions of the host and with SSE2 only: which NaN comes out, signed zeros, denormals with FPCR.FZ, FPCR.DN and the invalid operation flag |
| `test_dynarmic_armv8_instructions` | The JIT runs LSE atomics (every operation, size and acquire/release form), CAS, CASP, LDAPR and pointer authentication outside the hint space, through the memory callbacks and through fastmem, also on a page the host faults on and past the fastmem arena; registers, memory and NZCV match the Arm ARM. Four cores incrementing one word with LDADDAL, a CASAL loop and an LDAXR/STLXR loop lose no update. The Cortex-A57 core makes the encodings undefined, and the Cortex-A78C core and the default run them all. Runs on the x64 and arm64 backends; the fuzzer check runs on x64 only |
| `test_dynarmic_missing_instructions` | Guest instructions the ARM64 recompiler lacked, run by it: scalar saturating and half-precision operations, A32 SHA1 and system registers a program may not access |
| `test_shader_profile_*` | NXShader codec, validation, native cache/journal recovery, recorder, content selection, cross-version reuse and progressive warmup |

## platform

Programs that execute native code on an Apple silicon Mac, with the real memory protection
and signals of macOS. The macOS build job runs them. Register a test with
`nxemu_platform_test(name executable arguments...)` in `tests/platform/CMakeLists.txt`.

```sh
cmake --build build --target nxemu_platform_tests
ctest --test-dir build -L platform --output-on-failure
```

| Test | Checks |
|---|---|
| `nce_runtime` / `nce_runtime_interrupts` | The production native code runtime and patcher: SVCs, guest TLS and registers of 8 guest threads that move between 4 cores, also while interrupted; stack accesses through an unaligned sp |
| `nce_runtime_modules` | Modules loaded and unloaded at run time, with their exact text restored; instruction cache invalidation over unmapped code; native LL/SC on pages the host protects and on the stack |
| `nce_page_tracking` | Guest accesses to pages the GPU holds: a read brings its data back once and opens the host page; when a neighbour keeps the host page closed, each kind of load and store gets a thunk, does not fault again, and still notices when the GPU takes the page back. A thunk stopped at any of its instructions, whose page moves and is written before it resumes, does its access once and on the current memory |

## Shader profiles

The 17 shader-profile tests use synthetic data and need no game files, GPU, Python
or running emulator. They run in the same CTest suite as the other unit tests:

```sh
cmake --build build --target test_shader_profile
ctest --test-dir build -L shader_profile --output-on-failure
```

The tests cover malformed and truncated profiles, checked resource references,
cache deduplication and recovery, replay order, bounded cross-version candidates,
changed dependency rejection, and the startup count/time policy. They validate
reusable shader inputs; they cannot establish coverage of unvisited game scenes.
