#!/usr/bin/env python3
"""Check direct GPU IR dependencies and live engine reads without building a backend."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1] / "yuzu_video_core"
NEUTRAL = {"ir", "lifetime", "coherence", "bindings"}
FRONTEND = {"ir/maxwell_frontend.cpp", "ir/maxwell_frontend.h",
            "ir/maxwell_lowering.cpp", "ir/maxwell_lowering.h"}
# These consumers compare against the original registers or serialize a guest recipe.
OBSERVERS = {
    "shader_cache.cpp": ("Mode::Verify",),
    "buffer_cache/buffer_cache.h": ("Mode::Verify",),
    "texture_cache/texture_cache.h": ("Mode::Verify", "DepthBufferInfo("),
    "renderer_metal/mtl_draw.cpp": ("::VerifyDrawContext(",),
    "renderer_metal/mtl_pipeline_cache.cpp": ("GuestPipelineState::Capture(",),
    "renderer_vulkan/vk_draw_verify.cpp": ("const Maxwell& regs =",),
    "renderer_vulkan/vk_draw_state.cpp": ("VerifyViewports(", "VerifyScissors("),
    "renderer_vulkan/vk_pipeline_cache.cpp": ("guest_recipe_probe->Observe(",),
}
# Legacy type dependencies during migration. Do not let new consumers join this list.
TYPE_USERS = {
    "maxwell_3d.h": set("""
        buffer_cache_base.h maxwell_to_mtl.h mtl_buffer_cache.h mtl_draw.cpp
        mtl_draw_resources.cpp mtl_draw_state.h mtl_draw_verify.h mtl_geometry_emulation.cpp
        mtl_index_pass.h mtl_pipeline_cache.cpp mtl_rasterizer.cpp fixed_pipeline_state.h
        maxwell_to_vk.cpp maxwell_to_vk.h vk_buffer_cache.h vk_compute_pass.h vk_draw_state.cpp
        vk_draw_state.h vk_draw_verify.cpp vk_graphics_pipeline.h vk_pipeline_cache.cpp
        vk_pipeline_cache.h vk_rasterizer.cpp vk_state_tracker.cpp vk_state_tracker.h
        image_info.h util.cpp shader_cache.cpp
    """.split()),
    "kepler_compute.h": set("""
        buffer_cache_base.h mtl_pipeline_cache.cpp mtl_rasterizer.cpp vk_pipeline_cache.cpp
        vk_rasterizer.cpp texture_cache.h shader_cache.cpp shader_environment.cpp
    """.split()),
    "maxwell_dma.h": {"mtl_rasterizer.h", "vk_rasterizer.h", "image_info.h"},
    "fermi_2d.h": set(),
}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)')
READ = re.compile(r'\b(?:maxwell_?3d|kepler_compute)\s*(?:->|\.)\s*regs\b', re.I)


def check(name, source):
    group = name.partition("/")[0]
    neutral = group in NEUTRAL and name not in FRONTEND
    consumer = group in {"renderer_metal", "renderer_vulkan", "texture_cache",
                         "buffer_cache", "shader_environment.cpp", "shader_cache.cpp"}
    lines = source.splitlines()
    for number, line in enumerate(lines, 1):
        match = INCLUDE.match(line)
        if consumer and match:
            header = Path(match[1].replace("\\", "/")).name
            if header in TYPE_USERS and Path(name).name not in TYPE_USERS[header]:
                yield number, f"new engine dependency on {header}"
        if neutral and match:
            parts = Path(match[1].replace("\\", "/")).parts
            if ({"engines", "renderer_metal", "renderer_vulkan"} & set(parts)
                    or parts[-1].startswith(("maxwell_", "kepler_"))):
                yield number, "engine or backend include in a neutral module"
        if (neutral or consumer) and READ.search(line.partition("//")[0]):
            context = "\n".join(lines[max(0, number - 5):number])
            if not any(marker in context for marker in OBSERVERS.get(name, ())):
                yield number, "read the lowered GPU command instead of live registers"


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
