#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build or dry-run verify the standalone Vulkan triangle swapchain guest ELF."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

VERT_GLSL = """#version 450
layout(location = 0) out vec3 vColor;
void main() {
  const vec2 p[3] = vec2[3](vec2(0.0, -0.6875), vec2(0.6875, 0.6875), vec2(-0.6875, 0.6875));
  const vec3 c[3] = vec3[3](vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0), vec3(0.0, 0.0, 1.0));
  gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0);
  vColor = c[gl_VertexIndex];
}
"""

FRAG_GLSL = """#version 450
layout(location = 0) in vec3 vColor;
layout(location = 0) out vec4 outColor;
void main() {
  outColor = vec4(vColor, 1.0);
}
"""


def compile_glsl_to_words(glslang: str, src: str, stage_ext: str, workdir: Path) -> list[int]:
    src_path = workdir / f"tri.{stage_ext}"
    spv_path = workdir / f"tri.{stage_ext}.spv"
    src_path.write_text(src, encoding="utf-8")
    subprocess.run([glslang, "-V", str(src_path), "-o", str(spv_path)], check=True)
    data = spv_path.read_bytes()
    if len(data) < 20 or len(data) % 4 != 0:
        raise RuntimeError(f"invalid SPIR-V size {len(data)} for {stage_ext}")
    words = list(struct.unpack(f"<{len(data) // 4}I", data))
    if words[0] != 0x07230203:
        raise RuntimeError(f"invalid SPIR-V magic 0x{words[0]:08x} for {stage_ext}")
    return words


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--output",
        default="/tmp/vulkan-triangle-swapchain-guest",
        help="Output x86-64 ELF path",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Compile GLSL 450 shaders with glslangValidator and verify C fixture without writing ELF",
    )
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    c_src = repo_root / "test" / "fixtures" / "vulkan-triangle-swapchain-guest.c"
    if not c_src.is_file():
        raise FileNotFoundError(f"missing fixture: {c_src}")

    glslang = "/usr/bin/glslangValidator"
    if not os.access(glslang, os.X_OK):
        found = shutil.which("glslangValidator")
        if not found:
            raise FileNotFoundError("glslangValidator not found")
        glslang = found

    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise FileNotFoundError("neither gcc nor clang found")

    with tempfile.TemporaryDirectory() as tmp:
        workdir = Path(tmp)
        vert_words = compile_glsl_to_words(glslang, VERT_GLSL, "vert", workdir)
        frag_words = compile_glsl_to_words(glslang, FRAG_GLSL, "frag", workdir)

        c_text = c_src.read_text(encoding="utf-8")
        for marker in (
            "VK_TRIANGLE_INSTANCE_OK",
            "VK_TRIANGLE_SWAPCHAIN_OK",
            "VK_TRIANGLE_PIPELINE_OK",
            "VK_TRIANGLE_PRESENT_OK",
            "libvulkan.so.1",
        ):
            if marker not in c_text:
                raise RuntimeError(f"missing marker {marker} in {c_src}")

        out_path = workdir / "vulkan-triangle-swapchain-guest" if args.dry_run else Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [cc, "-O2", "-Wall", "-Wextra", "-ldl", str(c_src), "-o", str(out_path)],
            check=True,
        )

    print(
        json.dumps(
            {
                "ok": True,
                "dryRun": args.dry_run,
                "output": str(args.output),
                "cc": cc,
                "glslangValidator": glslang,
                "vertWords": len(vert_words),
                "fragWords": len(frag_words),
                "clearColor": "0x102040",
            }
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
