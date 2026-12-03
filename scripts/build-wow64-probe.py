#!/usr/bin/env python3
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
  ExitProcess@4
  FlushFileBuffers@4
  GetCurrentProcess@0
  GetStdHandle@4
  TerminateProcess@8
  WriteFile@20
"""

PROBE_C = r"""#include <stddef.h>
#include <stdint.h>

typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef void* HANDLE;

__declspec(dllimport) void __stdcall ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL __stdcall FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE __stdcall GetCurrentProcess(void);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL __stdcall TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

void mainCRTStartup(void) {
  static const char msg[] = "WOW64_PROBE_OK\n";
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, msg, (DWORD)(sizeof(msg) - 1), &written, NULL);
  FlushFileBuffers(h);
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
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
    parser = argparse.ArgumentParser(description="Build standalone Win32 (i386) PE32 WoW64 probe executable")
    parser.add_argument("--output", required=True, help="Output .exe path")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()

    out_path = pathlib.Path(args.output).resolve()
    if not args.dry_run and out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if not args.dry_run and manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    if not args.dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        clang = find_tool("clang", ("clang",), ("/usr/bin/clang",), env_var="CLANG")
        lld_link = find_tool("lld-link", ("lld-link",), ("/usr/bin/lld-link",), env_var="LLD_LINK")
        dlltool = find_tool("llvm-dlltool", ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22"), env_var="LLVM_DLLTOOL")

        with tempfile.TemporaryDirectory(prefix="wow64-probe-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            src_path = tmp_dir / "wow64_probe.c"
            k32_def = tmp_dir / "kernel32.def"
            k32_lib = tmp_dir / "kernel32.lib"
            obj_path = tmp_dir / "wow64_probe.obj"

            src_path.write_text(PROBE_C, encoding="utf-8")
            k32_def.write_text(KERNEL32_DEF, encoding="utf-8")

            subprocess.run([dlltool, "-m", "i386", "-k", "-d", str(k32_def), "-l", str(k32_lib)], check=True)

            compile_cmd = [
                clang,
                "--target=i686-pc-windows-msvc",
                "-O2",
                "-ffreestanding",
                "-fno-stack-protector",
                "-mno-stack-arg-probe",
                "-c",
                str(src_path),
                "-o",
                str(obj_path),
            ]
            subprocess.run(compile_cmd, check=True)

            link_cmd = [
                lld_link,
                "/Brepro",
                "/machine:x86",
                "/subsystem:console",
                "/entry:mainCRTStartup",
                "/nodefaultlib",
                "/stack:0x100000,0x10000",
                f"/out:{out_path}",
                str(obj_path),
                str(k32_lib),
            ]
            subprocess.run(link_cmd, check=True)

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        out_bytes = None if args.dry_run else out_path.read_bytes()
        manifest = {
            "format": "PE32",
            "machine": "I386",
            "machineCode": "0x014c",
            "optionalMagic": "0x10b",
            "subsystem": "WINDOWS_CUI",
            "entryPoint": "mainCRTStartup",
            "marker": "WOW64_PROBE_OK",
            "dryRun": bool(args.dry_run),
            "output": str(out_path),
            "sizeBytes": 0 if out_bytes is None else len(out_bytes),
            "sha256": None if out_bytes is None else hashlib.sha256(out_bytes).hexdigest(),
        }
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
