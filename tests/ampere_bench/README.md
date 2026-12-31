# Ampere bench

Checks the Switch 2 shader translator against a real GPU. The Switch 2's GPU is an Ampere part, and so are the
GeForce RTX 30 cards, so a PC can tell what an instruction really does.

For each operation in `ops.py`:

1. NVIDIA's `ptxas` compiles it from PTX (documented by NVIDIA) to sm_86 machine code.
2. The card runs that machine code through CUDA on 1,024 rows of inputs, special values included. Its outputs are kept.
3. The same machine code goes through `LowerToMaxwell`, the shader recompiler and Vulkan, on the same card.
4. Every output bit is compared.

Nothing here comes from a game or from another emulator.

## Running it

Needs Windows, an RTX 30 card (sm_86), the CUDA toolkit, Python 3 and a Release build of `nxemu.sln`.

```
tests\ampere_bench\build.cmd
python tests\ampere_bench\bench.py
```

A full run takes about two minutes. `--only <regex>` picks operations, `-v` also lists the exact ones, and `--reuse`
keeps the recordings and only runs the translator again. `--high-registers` gives the translator the same programs with
their registers renamed to the last ones (`nvdisasm` says which fields are registers), which tests the code that makes
room for shaders using nearly all 255. Rebuild the solution and run `build.cmd` after changing the
translator. Results go to `build\ampere_bench`: `results.json`, and a folder per operation with its PTX, its
disassembly (`op.sass`), the inputs, both outputs and the SPIR-V.

## Reading the result

| Status | Meaning |
|---|---|
| exact | every bit matches |
| nan bits | only the bits inside NaNs differ |
| wrong | some outputs differ; the first few are shown |
| lower | `LowerToMaxwell` refuses the instruction |
| translate | the Maxwell frontend or the SPIR-V backend refuses it |
| not recorded | `ptxas` refused the PTX |

Some differences come from the host and not from the translator:

- NVIDIA's Vulkan driver cannot keep 32-bit denormals (`shaderDenormPreserveFloat32` is false), so operations without
  `.ftz` differ on denormal inputs or results.
- SPIR-V sets the rounding mode for a whole shader, and the backend rounds to nearest, so `.rz`, `.rm` and `.rp` differ
  in the last bit.

## Limits

CUDA only produces compute code. Texture, attribute, interpolation and mesh instructions need another source. A matching
operation shows that the encodings `ptxas` chose are right, not every modifier of the instruction.

`runner.exe --lower <file>` only converts programs, each preceded by its size as a 32-bit number, and prints which ones
`LowerToMaxwell` refuses.

`runner.exe --pixel <file>` translates the fragment programs of such a file to SPIR-V, with placeholder textures and
every color output on, and prints their size and number of multiplications. It does not run them.
