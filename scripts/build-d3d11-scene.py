#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build standalone Win64 D3D11 multi-object scene PE32+ executable.

Supports --bcn (DXGI_FORMAT_BC1_UNORM) or --bc3 (DXGI_FORMAT_BC3_UNORM, mutually
exclusive with --bcn), --dynamic-vb (D3D11_USAGE_DYNAMIC + Map(WRITE_DISCARD)),
--no-draw, --hold-ms, --size, --dry-run, and --manifest-out (emitting format,
machine, sha256, noDraw, holdMs, dynamicVb, useBcn, useBc3, textureFormat,
defines, clearRgb, windowSize, rttSize, and features).
"""
import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import tempfile

KERNEL32_DEF = """LIBRARY KERNEL32.dll
EXPORTS
  ExitProcess
  FlushFileBuffers
  GetCurrentProcess
  GetStdHandle
  WriteFile
  LoadLibraryA
  GetProcAddress
  GetModuleHandleA
  Sleep
  TerminateProcess
  GetTickCount
"""

USER32_DEF = """LIBRARY USER32.dll
EXPORTS
  RegisterClassExA
  CreateWindowExA
  DefWindowProcA
  ShowWindow
  UpdateWindow
  SetForegroundWindow
  SetFocus
  PeekMessageA
  TranslateMessage
  DispatchMessageA
"""


def find_tool(label: str, names: tuple[str, ...], fallbacks: tuple[str, ...] = (), env_var: str = "") -> str:
    if env_var:
        override = os.environ.get(env_var, "").strip()
        if override:
            if pathlib.Path(override).is_file() and os.access(override, os.X_OK):
                return override
            raise RuntimeError(f"{label} not found or not executable: {override}")
    for name in names:
        p = shutil.which(name)
        if p:
            return p
    for fb in fallbacks:
        if pathlib.Path(fb).is_file() and os.access(fb, os.X_OK):
            return fb
    raise RuntimeError(f"{label} not found (tried {', '.join(names)})")


def main() -> None:
    parser = argparse.ArgumentParser(description="Build standalone Win64 D3D11 multi-object+lighting+blend+RTT 3D scene PE32+")
    parser.add_argument("--output", required=True, help="Output .exe path")
    parser.add_argument("--no-draw", action="store_true", help="Skip DrawIndexed calls")
    parser.add_argument("--hold-ms", type=int, default=0, help="Sleep N ms before exiting")
    parser.add_argument("--size", type=int, default=256, help="Square window/swapchain/depth size in pixels (64..4096)")
    parser.add_argument("--dynamic-vb", action="store_true", help="Use D3D11_USAGE_DYNAMIC + Map(D3D11_MAP_WRITE_DISCARD) per frame")
    parser.add_argument("--bcn", action="store_true", help="Sample 64x64 DXGI_FORMAT_BC1_UNORM compressed texture on background cube")
    parser.add_argument("--bc3", action="store_true", help="Sample 64x64 DXGI_FORMAT_BC3_UNORM compressed texture on background cube")
    parser.add_argument("--interactive", action="store_true", help="Wait for external keyboard/mouse input and visibly update clear color + cube pose")
    parser.add_argument("--interactive-wait-ms", type=int, default=45000, help="Timeout in ms waiting for external input in --interactive mode (default: 45000)")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()
    if args.bcn and args.bc3:
        parser.error("--bcn and --bc3 are mutually exclusive")
    if args.hold_ms < 0 or args.hold_ms > 0xFFFFFFFF:
        parser.error("--hold-ms must be between 0 and 4294967295")
    if args.size < 64 or args.size > 4096:
        parser.error("--size must be in [64, 4096]")
    if args.interactive_wait_ms < 0 or args.interactive_wait_ms > 0xFFFFFFFF:
        parser.error("--interactive-wait-ms must be between 0 and 4294967295")

    repo_root = pathlib.Path(__file__).resolve().parent.parent
    src_path = repo_root / "test" / "fixtures" / "d3d11-scene-win64.c"
    if not src_path.is_file():
        raise FileNotFoundError(f"Missing D3D11 scene source fixture: {src_path}")
    if not str(args.output).strip():
        parser.error("--output must be non-empty")
    out_path = pathlib.Path(args.output).resolve()
    if out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    defines = {
        "D3D11_NO_DRAW": 1 if args.no_draw else 0,
        "D3D11_HOLD_MS": int(args.hold_ms),
        "D3D11_WINDOW_SIZE": int(args.size),
        "D3D11_DYNAMIC_VB": 1 if args.dynamic_vb else 0,
        "D3D11_USE_BCN": 1 if args.bcn else 0,
        "D3D11_USE_BC3": 1 if args.bc3 else 0,
    }
    if args.interactive:
        defines["D3D11_INTERACTIVE"] = 1
        defines["D3D11_INTERACTIVE_WAIT_MS"] = int(args.interactive_wait_ms)

    if not args.dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        clang = find_tool("clang", ("clang",), ("/usr/bin/clang",), env_var="CLANG")
        lld_link = find_tool("lld-link", ("lld-link",), ("/usr/bin/lld-link",), env_var="LLD_LINK")
        dlltool = find_tool("llvm-dlltool", ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22"), env_var="LLVM_DLLTOOL")

        with tempfile.TemporaryDirectory(prefix="d3d11-scene-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            k32_def = tmp_dir / "kernel32.def"
            u32_def = tmp_dir / "user32.def"
            k32_lib = tmp_dir / "kernel32.lib"
            u32_lib = tmp_dir / "user32.lib"
            obj_path = tmp_dir / "d3d11-scene.obj"

            k32_def.write_text(KERNEL32_DEF, encoding="utf-8")
            u32_def.write_text(USER32_DEF, encoding="utf-8")

            subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(k32_def), "-l", str(k32_lib)], check=True)
            subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(u32_def), "-l", str(u32_lib)], check=True)

            compile_cmd = [
                clang,
                "--target=x86_64-pc-windows-msvc",
                "-O2",
                "-ffreestanding",
                "-funwind-tables",
                "-fno-stack-protector",
                "-mno-stack-arg-probe",
                f"-DD3D11_NO_DRAW={defines['D3D11_NO_DRAW']}",
                f"-DD3D11_HOLD_MS={defines['D3D11_HOLD_MS']}",
                f"-DD3D11_WINDOW_SIZE={defines['D3D11_WINDOW_SIZE']}",
                f"-DD3D11_DYNAMIC_VB={defines['D3D11_DYNAMIC_VB']}",
                f"-DD3D11_USE_BCN={defines['D3D11_USE_BCN']}",
                f"-DD3D11_USE_BC3={defines['D3D11_USE_BC3']}",
                f"-DD3D11_INTERACTIVE={1 if args.interactive else 0}",
                f"-DD3D11_INTERACTIVE_WAIT_MS={int(args.interactive_wait_ms)}",
                "-c",
                str(src_path),
                "-o",
                str(obj_path),
            ]
            subprocess.run(compile_cmd, check=True)

            link_cmd = [
                lld_link,
                "/Brepro",
                "/subsystem:console",
                "/entry:mainCRTStartup",
                "/nodefaultlib",
                "/stack:0x400000,0x40000",
                f"/out:{out_path}",
                str(obj_path),
                str(k32_lib),
                str(u32_lib),
            ]
            subprocess.run(link_cmd, check=True)

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        out_bytes = None if args.dry_run else out_path.read_bytes()
        manifest = {
            "format": "PE32+",
            "machine": "AMD64",
            "subsystem": "WINDOWS_CUI",
            "entryPoint": "mainCRTStartup",
            "dryRun": bool(args.dry_run),
            "output": str(out_path),
            "sizeBytes": 0 if out_bytes is None else len(out_bytes),
            "sha256": None if out_bytes is None else hashlib.sha256(out_bytes).hexdigest(),
            "noDraw": bool(args.no_draw),
            "holdMs": int(args.hold_ms),
            "dynamicVb": bool(args.dynamic_vb),
            "useBcn": bool(args.bcn),
            "useBc3": bool(args.bc3),
            "interactive": bool(args.interactive),
            "interactiveWaitMs": int(args.interactive_wait_ms) if args.interactive else None,
            "textureFormat": (
                "DXGI_FORMAT_BC3_UNORM" if args.bc3
                else ("DXGI_FORMAT_BC1_UNORM" if args.bcn else "DXGI_FORMAT_R8G8B8A8_UNORM")
            ),
            "defines": defines,
            "clearRgb": [16, 32, 64],
            "windowSize": [int(args.size), int(args.size)],
            "rttSize": [64, 64],
            "features": (
                ["rtt", "directional-light", "alpha-blend", "depth-buffer", "multi-draw", "interactive"]
                if args.interactive
                else ["rtt", "directional-light", "alpha-blend", "depth-buffer", "multi-draw"]
            ),
        }
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
