#!/usr/bin/env python3
"""Keep the guest GPU out of the caches and backends: they only know the GPU IR, so that another
frontend (NVN, Ampere) can feed them."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1] / "yuzu_video_core"
NEUTRAL = {"ir", "lifetime", "coherence", "bindings"}
FRONTEND = {"ir/maxwell_frontend.cpp", "ir/maxwell_frontend.h",
            "ir/maxwell_lowering.cpp", "ir/maxwell_lowering.h",
            "ir/maxwell_checks.cpp", "ir/maxwell_checks.h"}
# The files that may name the registers of an engine, outside of the engines and of the decode side.
REGISTER_USERS = {
    # Verify mode compares the state with a copy of the registers
    "renderer_metal/mtl_draw.cpp", "renderer_metal/mtl_draw_verify.cpp",
    "renderer_metal/mtl_draw_verify.h", "renderer_vulkan/vk_draw_verify.cpp",
    # Recorded recipes and shader files hold registers
    "guest_pipeline_registers.cpp", "guest_pipeline_registers.h",
    "shader_profile_guest_state.cpp",
}
# The only files that may name the instruction set of the guest GPU
SHADER_FRONTEND = {"stage_translation.cpp", "stage_translation.h", "shader_memory_writes.h",
                   "shader_profile_static.cpp"}
# The only files of the caches that may decode a sampler descriptor: backends read SamplerInfo
DESCRIPTOR_USERS = {"texture_cache/sampler_info.cpp", "texture_cache/sampler_info.h",
                    "texture_cache/texture_cache.h", "texture_cache/texture_cache_base.h"}
ENGINE_HEADERS = {"maxwell_3d.h", "kepler_compute.h", "maxwell_dma.h", "fermi_2d.h",
                  "draw_manager.h", "maxwell_frontend.h", "maxwell_lowering.h", "maxwell_checks.h",
                  "guest_pipeline_registers.h"}
CONSUMERS = {"renderer_metal", "renderer_vulkan", "texture_cache", "buffer_cache", "query_cache"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)')
READ = re.compile(r'\b(?:maxwell_?3d|kepler_compute|engine)\s*(?:->|\.)\s*regs\b', re.I)
REGISTERS = re.compile(r'\bMaxwell3D(?:::|\s*[*&;])|\bKeplerCompute::')
INSTRUCTIONS = re.compile(r'\bShader::Maxwell::|frontend/maxwell/')
DESCRIPTOR = re.compile(r'\bTSCEntry\b')


def check(name, source):
    group = name.partition("/")[0]
    neutral = group in NEUTRAL and name not in FRONTEND
    # A file of the root is a consumer too, unless it feeds the engines
    consumer = group in CONSUMERS or re.match(
        r"(?:shader_|guest_pipeline_|stage_|dirty_flags|transform_feedback|pointer_windows"
        r"|cbuf_size|rasterizer_core)", name) is not None
    for number, line in enumerate(source.splitlines(), 1):
        code = line.partition("//")[0]
        match = INCLUDE.match(line)
        if neutral and match:
            parts = Path(match[1].replace("\\", "/")).parts
            if ({"engines", "renderer_metal", "renderer_vulkan"} & set(parts)
                    or parts[-1].startswith(("maxwell_", "kepler_"))):
                yield number, "engine or backend include in a neutral module"
        if consumer and name not in REGISTER_USERS:
            if match and Path(match[1].replace("\\", "/")).name in ENGINE_HEADERS:
                yield number, "engine include: use the types of ir/ir_types.h"
            if REGISTERS.search(code):
                yield number, "engine type: use the types of ir/ir_types.h"
        if (consumer or neutral) and name not in SHADER_FRONTEND and INSTRUCTIONS.search(code):
            yield number, "guest instruction set: go through stage_translation.h"
        if consumer and name not in DESCRIPTOR_USERS and DESCRIPTOR.search(code):
            yield number, "sampler descriptor: read SamplerInfo"
        if group not in {"engines", "capture"} and READ.search(code):
            yield number, "read the lowered GPU command: the GPU thread has no registers"


def main():
    errors = 0
    for path in sorted(ROOT.rglob("*")):
        if path.suffix not in {".h", ".cpp", ".inl", ".hpp"}:
            continue
        name = path.relative_to(ROOT).as_posix()
        for number, problem in check(name, path.read_text(encoding="utf-8-sig")):
            print(f"{name}:{number}: {problem}", file=sys.stderr)
            errors += 1
    return int(errors != 0)


if __name__ == "__main__":
    sys.exit(main())
