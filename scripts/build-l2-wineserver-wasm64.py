#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Out-of-tree wasm64 L2 wineserver SDK probe and cross-build driver."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


REPO_ROOT = Path(__file__).resolve().parent.parent
REQUIRED_IPC_HEADERS = (
    "sys/epoll.h",
    "sys/eventfd.h",
    "sys/signalfd.h",
    "sys/socket.h",
)
PROBE_SOURCE = (
    "#include <sys/epoll.h>\n"
    "#include <sys/eventfd.h>\n"
    "#include <sys/signalfd.h>\n"
    "#include <sys/socket.h>\n"
    "#ifndef SCM_RIGHTS\n"
    "#error missing SCM_RIGHTS\n"
    "#endif\n"
)


def is_safe_out_of_tree_dir(path: Path) -> bool:
    resolved = path.resolve()
    swarm_tmp = (REPO_ROOT / ".swarm-tmp").resolve()
    if resolved == swarm_tmp or swarm_tmp in resolved.parents:
        return True
    if resolved != REPO_ROOT and REPO_ROOT not in resolved.parents:
        return True
    return False


def find_sdk_compiler(sdk_root: Path) -> Path | None:
    for rel in (
        "bin/wasm-linux-dlopen-cc",
        "usr/bin/wasm-linux-dlopen-cc",
        "wasm-linux-dlopen-cc",
    ):
        candidate = sdk_root / rel
        if candidate.is_file():
            return candidate
    return None


def find_sysroot_include_dirs(sdk_root: Path):
    candidates = [
        sdk_root / "include",
        sdk_root / "sysroot" / "usr" / "include",
        sdk_root / "usr" / "include",
        sdk_root / "wasm64-linux-musl" / "include",
    ]
    return [d for d in candidates if d.is_dir()]


def probe_sdk(sdk_root: Path):
    resolved_sdk = sdk_root.resolve(strict=True)
    compiler = find_sdk_compiler(resolved_sdk)
    include_dirs = find_sysroot_include_dirs(resolved_sdk)

    headers = {}
    scm_rights_found = False
    for hdr in REQUIRED_IPC_HEADERS:
        found_path = None
        for inc_dir in include_dirs:
            candidate = inc_dir / hdr
            if candidate.is_file():
                found_path = candidate
                if hdr == "sys/socket.h":
                    text = candidate.read_text(encoding="utf-8", errors="replace")
                    if "SCM_RIGHTS" in text:
                        scm_rights_found = True
                break
        headers[hdr] = str(found_path) if found_path else None

    all_headers_found = all(headers[h] is not None for h in REQUIRED_IPC_HEADERS)
    if (
        compiler is not None
        and (not all_headers_found or not scm_rights_found)
        and os.access(compiler, os.X_OK)
        and compiler.stat().st_size > 0
    ):
        proc = subprocess.run(
            [str(compiler), "-E", "-x", "c", "-"],
            input=PROBE_SOURCE,
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode == 0:
            scm_rights_found = True
            seen_inc = {str(d) for d in include_dirs}
            marker_re = re.compile(r'^#\s+\d+\s+"([^"]+)"')
            for line in proc.stdout.splitlines():
                match = marker_re.match(line)
                if not match:
                    continue
                inc_path = match.group(1)
                for hdr in REQUIRED_IPC_HEADERS:
                    if headers[hdr] is None and (inc_path.endswith("/" + hdr) or inc_path == hdr):
                        headers[hdr] = inc_path
                        if inc_path.endswith("/" + hdr):
                            inc_root = inc_path[: -(len(hdr) + 1)]
                            if inc_root and inc_root not in seen_inc:
                                seen_inc.add(inc_root)
                                include_dirs.append(Path(inc_root))
            all_headers_found = all(headers[h] is not None for h in REQUIRED_IPC_HEADERS)

    ready = compiler is not None and all_headers_found and scm_rights_found
    return {
        "schemaVersion": 1,
        "sdkRoot": str(resolved_sdk),
        "compiler": str(compiler) if compiler else None,
        "compilerFound": compiler is not None,
        "includeDirs": [str(d) for d in include_dirs],
        "headers": headers,
        "allHeadersFound": all_headers_found,
        "scmRightsFound": scm_rights_found,
        "ready": ready,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-root", type=Path, required=True, help="Path to wasm64 SDK root.")
    parser.add_argument("--dry-run", action="store_true", help="Probe SDK compiler and IPC headers without building.")
    parser.add_argument("--output-json", type=Path, help="Optional JSON report output path.")
    parser.add_argument("--wine-source", type=Path, help="External Wine source directory (outside repo or under .swarm-tmp/).")
    parser.add_argument("--build-dir", type=Path, help="Out-of-tree build directory (under .swarm-tmp/ or outside repo).")
    args = parser.parse_args()

    probe = probe_sdk(args.sdk_root)
    report = {
        **probe,
        "dryRun": args.dry_run,
        "wineSource": str(args.wine_source.resolve()) if args.wine_source else None,
        "buildDir": str(args.build_dir.resolve()) if args.build_dir else None,
        "timestamp": datetime.now(timezone.utc).isoformat(),
    }

    if not args.dry_run:
        if not probe["ready"]:
            raise SystemExit("wasm64 SDK probe failed: compiler or required POSIX IPC headers missing")
        if args.wine_source is None or args.build_dir is None:
            parser.error("--wine-source and --build-dir are required when not using --dry-run")
        if not is_safe_out_of_tree_dir(args.wine_source) or not is_safe_out_of_tree_dir(args.build_dir):
            parser.error("--wine-source and --build-dir must be under .swarm-tmp/ or outside the repository")

        wine_src = args.wine_source.resolve(strict=True)
        build_dir = args.build_dir.resolve()
        build_dir.mkdir(parents=True, exist_ok=True)
        configure_script = wine_src / "configure"
        if not configure_script.is_file():
            raise SystemExit(f"Missing configure script in {wine_src}")

        env_vars = {
            "CC": probe["compiler"],
        }
        subprocess.run(
            [
                str(configure_script),
                "--enable-win64",
                "--without-x",
                "--without-freetype",
                f"CC={probe['compiler']}",
            ],
            cwd=build_dir,
            check=True,
        )
        subprocess.run(["make", "-C", "server", f"-j{os.cpu_count() or 1}"], cwd=build_dir, check=True)
        wineserver_bin = build_dir / "server" / "wineserver"
        report["wineserverBinary"] = str(wineserver_bin) if wineserver_bin.is_file() else None

    if args.output_json is not None:
        out_path = args.output_json.resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(report))
    if args.dry_run and not probe["ready"]:
        sys.exit(1)


if __name__ == "__main__":
    main()
