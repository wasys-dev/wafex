#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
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
  GetModuleHandleA
  GetProcAddress
  GetStdHandle
  LoadLibraryA
  WriteFile
"""

USER32_DEF = """LIBRARY USER32.dll
EXPORTS
  BeginPaint
  CreateWindowExA
  DefWindowProcA
  DispatchMessageA
  EndPaint
  PeekMessageA
  RegisterClassExA
  ShowWindow
  TranslateMessage
  UpdateWindow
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


def compile_pe(
    clang: str,
    lld_link: str,
    src_path: pathlib.Path,
    out_path: pathlib.Path,
    obj_path: pathlib.Path,
    libs: list[pathlib.Path],
    subsystem: str = "console",
    extra_cflags: list[str] | None = None,
) -> None:
    compile_cmd = [
        clang,
        "--target=x86_64-pc-windows-msvc",
        "-O2",
        "-ffreestanding",
        "-funwind-tables",
        "-fno-stack-protector",
        "-mno-stack-arg-probe",
        *(extra_cflags or []),
        "-c",
        str(src_path),
        "-o",
        str(obj_path),
    ]
    subprocess.run(compile_cmd, check=True)

    link_cmd = [
        lld_link,
        "/Brepro",
        f"/subsystem:{subsystem}",
        "/entry:mainCRTStartup",
        "/nodefaultlib",
        "/stack:0x200000,0x20000",
        f"/out:{out_path}",
        str(obj_path),
        *[str(lib) for lib in libs],
    ]
    subprocess.run(link_cmd, check=True)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Build standalone Win64 startup-split differential probe PE32+ executables (pe_noop.exe and pe_win.exe)"
    )
    parser.add_argument("--output-dir", default="", help="Output directory for pe_noop.exe and pe_win.exe")
    parser.add_argument("--noop-output", default="", help="Optional explicit output path for pe_noop.exe")
    parser.add_argument("--win-output", default="", help="Optional explicit output path for pe_win.exe")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument(
        "--win-subsystem",
        choices=("console", "windows"),
        default="console",
        help="PE subsystem for pe_win.exe (default: console)",
    )
    parser.add_argument(
        "--user32-mode",
        choices=("static", "loadlibrary"),
        default="static",
        help="How pe_win.exe imports user32.dll (default: static)",
    )
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()
    for flag, val in (
        ("--output-dir", args.output_dir),
        ("--noop-output", args.noop_output),
        ("--win-output", args.win_output),
        ("--manifest-out", args.manifest_out),
    ):
        if val and not str(val).strip():
            parser.error(f"{flag} must be non-empty when provided")

    if not args.output_dir and not (args.noop_output and args.win_output):
        parser.error("Specify --output-dir or both --noop-output and --win-output")

    out_dir = pathlib.Path(args.output_dir).resolve() if args.output_dir else None
    if out_dir is not None and out_dir.exists() and not out_dir.is_dir():
        parser.error(f"--output-dir must be a directory: {out_dir}")
    noop_out = pathlib.Path(args.noop_output).resolve() if args.noop_output else (out_dir / "pe_noop.exe")
    win_out = pathlib.Path(args.win_output).resolve() if args.win_output else (out_dir / "pe_win.exe")
    if noop_out == win_out:
        parser.error(f"--noop-output and --win-output must differ: {noop_out}")

    for label, p in (("--noop-output", noop_out), ("--win-output", win_out)):
        if p.exists() and p.is_dir():
            parser.error(f"{label} must not be a directory: {p}")

    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if manifest_path in (noop_out, win_out):
            parser.error(f"--manifest-out must differ from outputs: {manifest_path}")

    repo_root = pathlib.Path(__file__).resolve().parent.parent
    noop_src = repo_root / "test" / "fixtures" / "startup-split-noop-win64.c"
    win_src = repo_root / "test" / "fixtures" / "startup-split-win-win64.c"
    for src in (noop_src, win_src):
        if not src.is_file():
            raise FileNotFoundError(f"Missing startup-split probe source fixture: {src}")

    if not args.dry_run:
        noop_out.parent.mkdir(parents=True, exist_ok=True)
        win_out.parent.mkdir(parents=True, exist_ok=True)
        clang = find_tool("clang", ("clang",), ("/usr/bin/clang",), env_var="CLANG")
        lld_link = find_tool("lld-link", ("lld-link",), ("/usr/bin/lld-link",), env_var="LLD_LINK")
        dlltool = find_tool("llvm-dlltool", ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22"), env_var="LLVM_DLLTOOL")

        with tempfile.TemporaryDirectory(prefix="startup-split-probe-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            k32_def = tmp_dir / "kernel32.def"
            u32_def = tmp_dir / "user32.def"
            k32_lib = tmp_dir / "kernel32.lib"
            u32_lib = tmp_dir / "user32.lib"

            k32_def.write_text(KERNEL32_DEF, encoding="utf-8")
            subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(k32_def), "-l", str(k32_lib)], check=True)

            compile_pe(clang, lld_link, noop_src, noop_out, tmp_dir / "pe_noop.obj", [k32_lib], subsystem="console")
            if args.user32_mode == "loadlibrary":
                compile_pe(
                    clang,
                    lld_link,
                    win_src,
                    win_out,
                    tmp_dir / "pe_win.obj",
                    [k32_lib],
                    subsystem=args.win_subsystem,
                    extra_cflags=["-DSTARTUP_SPLIT_LOADLIBRARY_USER32=1"],
                )
            else:
                u32_def.write_text(USER32_DEF, encoding="utf-8")
                subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(u32_def), "-l", str(u32_lib)], check=True)
                compile_pe(clang, lld_link, win_src, win_out, tmp_dir / "pe_win.obj", [k32_lib, u32_lib], subsystem=args.win_subsystem)

    noop_bytes = None if args.dry_run else noop_out.read_bytes()
    win_bytes = None if args.dry_run else win_out.read_bytes()
    win_subsystem_name = "WINDOWS_GUI" if args.win_subsystem == "windows" else "WINDOWS_CUI"
    win_markers = (
        ["SPLIT_WIN_ENTRY", "SPLIT_WIN_USER32_LOADED_OK", "SPLIT_WIN_CREATEWIN_OK", "SPLIT_WIN_FIRST_MSG_OK"]
        if args.user32_mode == "loadlibrary"
        else ["SPLIT_WIN_ENTRY", "SPLIT_WIN_CREATEWIN_OK", "SPLIT_WIN_FIRST_MSG_OK"]
    )
    manifest = {
        "format": "PE32+",
        "machine": "AMD64",
        "subsystem": win_subsystem_name,
        "winSubsystem": args.win_subsystem,
        "user32Mode": args.user32_mode,
        "entryPoint": "mainCRTStartup",
        "dryRun": bool(args.dry_run),
        "executables": {
            "pe_noop": {
                "path": str(noop_out),
                "source": str(noop_src),
                "subsystem": "WINDOWS_CUI",
                "markers": ["SPLIT_NOOP_ENTRY"],
                "sizeBytes": None if noop_bytes is None else len(noop_bytes),
                "sha256": None if noop_bytes is None else hashlib.sha256(noop_bytes).hexdigest(),
            },
            "pe_win": {
                "path": str(win_out),
                "source": str(win_src),
                "subsystem": win_subsystem_name,
                "user32Mode": args.user32_mode,
                "markers": win_markers,
                "failureMarkers": ["SPLIT_WIN_FAIL"],
                "sizeBytes": None if win_bytes is None else len(win_bytes),
                "sha256": None if win_bytes is None else hashlib.sha256(win_bytes).hexdigest(),
            },
        },
    }

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(manifest))


if __name__ == "__main__":
    main()
