#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and run the standalone x86-64 glibc memory probes."""
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import subprocess
import sys
from pathlib import Path


HERE = Path(__file__).resolve().parent
TUNABLES = (
    "glibc.cpu.hwcaps=-AVX2,-AVX512F,-AVX512VL,-AVX512BW,"
    "-AVX_Fast_Unaligned_Load,-Fast_Unaligned_Copy"
)
COMMON = ["-std=gnu11", "-O2", "-fno-builtin", "-fPIE", "-Wall", "-Wextra", "-Werror"]
IFUNC_RE = re.compile(
    r"^IFUNC (memcpy|memchr) ptr=([0-9a-f]+) target=([0-9a-f]+) "
    r"libc_base=([0-9a-f]+) libc_off=([0-9a-f]+) bytes=([0-9a-f]{48})$"
)


def require_x86_64_linux() -> None:
    if sys.platform != "linux" or platform.machine().lower() not in {"x86_64", "amd64"}:
        raise RuntimeError("this bundle requires Linux x86-64")


def compile_elf(output: Path, sources: list[Path], *, needs_dl: bool) -> None:
    command = ["gcc", *COMMON, "-pie", "-Wl,--build-id=none"]
    command.extend(str(source) for source in sources)
    if needs_dl:
        command.append("-ldl")
    command.extend(["-o", str(output)])
    subprocess.run(command, cwd=HERE, check=True)
    verify_pie_elf(output)


def verify_pie_elf(path: Path) -> None:
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4:6] != b"\x02\x01":
        raise RuntimeError(f"{path.name}: expected little-endian ELF64")
    e_type = int.from_bytes(data[16:18], "little")
    e_machine = int.from_bytes(data[18:20], "little")
    phoff = int.from_bytes(data[32:40], "little")
    phentsize = int.from_bytes(data[54:56], "little")
    phnum = int.from_bytes(data[56:58], "little")
    if e_type != 3 or e_machine != 62:
        raise RuntimeError(f"{path.name}: expected x86-64 PIE (ET_DYN)")
    if phentsize < 4 or phoff + phentsize * phnum > len(data):
        raise RuntimeError(f"{path.name}: malformed program-header table")
    if not any(
        int.from_bytes(data[phoff + i * phentsize : phoff + i * phentsize + 4], "little") == 3
        for i in range(phnum)
    ):
        raise RuntimeError(f"{path.name}: missing PT_INTERP; expected a dynamic executable")


def run_child(binary: Path, output_dir: Path) -> tuple[str, str, int]:
    env = os.environ.copy()
    env["GLIBC_TUNABLES"] = TUNABLES
    process = subprocess.Popen(
        [str(binary)],
        cwd=output_dir,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if process.pid == 1:
        process.kill()
        raise RuntimeError("refusing to launch a workload as PID 1")
    stdout, stderr = process.communicate()
    return stdout, stderr, process.returncode


def require_final_pass(stdout: str, marker: str, label: str, stderr: str, rc: int) -> str:
    lines = stdout.splitlines()
    if rc != 0:
        raise RuntimeError(f"{label}: exit status {rc}")
    if stderr:
        raise RuntimeError(f"{label}: unexpected stderr: {stderr[:300]}")
    if not lines or (lines[-1] != marker and not lines[-1].startswith(marker + " ")):
        raise RuntimeError(f"{label}: stdout did not end with {marker!r}")
    if any(line.startswith(("FAIL", "COPY_VERIFY_FAIL", "MEMCHR_VERIFY_FAIL", "IFUNC_RESOLVE_FAIL")) for line in lines):
        raise RuntimeError(f"{label}: failure marker in stdout")
    return lines[-1]


def ifunc_signature(stdout: str, symbol: str) -> tuple[str, str]:
    matches = [IFUNC_RE.fullmatch(line) for line in stdout.splitlines() if line.startswith(f"IFUNC {symbol} ")]
    matches = [match for match in matches if match is not None]
    if len(matches) != 1:
        raise RuntimeError(f"{symbol}: expected one complete IFUNC line")
    match = matches[0]
    assert match is not None
    ptr = int(match.group(2), 16)
    target = int(match.group(3), 16)
    base = int(match.group(4), 16)
    offset = int(match.group(5), 16)
    code = match.group(6)
    if ptr != target or ptr < base or ptr - base != offset:
        raise RuntimeError(f"{symbol}: reported pointer is not the dladdr-resolved body")
    return f"{offset:x}", code


def save_run(output_dir: Path, name: str, stdout: str, stderr: str) -> None:
    (output_dir / f"{name}.stdout").write_text(stdout)
    stderr_path = output_dir / f"{name}.stderr"
    if stderr:
        stderr_path.write_text(stderr)
    else:
        stderr_path.unlink(missing_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True, type=Path, help="directory for binaries, logs, and checksums")
    args = parser.parse_args()
    require_x86_64_linux()
    output_dir = args.output_dir.expanduser().resolve()
    output_dir.mkdir(parents=True, exist_ok=True)

    bins = {
        "memcpy_shapes": output_dir / "memcpy_shapes.elf",
        "memchr_shapes": output_dir / "memchr_shapes.elf",
        "guard_grouped": output_dir / "guard_grouped.elf",
    }
    compile_elf(bins["memcpy_shapes"], [HERE / "memcpy_shapes.c"], needs_dl=True)
    compile_elf(bins["memchr_shapes"], [HERE / "memchr_shapes.c"], needs_dl=True)
    compile_elf(bins["guard_grouped"], [HERE / "guard.c", HERE / "grouped.S"], needs_dl=False)

    expected_pass = {
        "memcpy_shapes": "MEMCPY_SHAPES_PASS",
        "memchr_shapes": "MEMCHR_SHAPES_PASS",
        "guard_grouped": "PASS all: no neighboring corruption",
    }
    result_paths: list[Path] = list(bins.values())
    summaries: list[str] = ["PASS build: three ELF64 x86-64 PIE executables"]

    for label in ("memcpy_shapes", "memchr_shapes"):
        signatures = []
        for run_no in (1, 2):
            log_name = f"{label}.run{run_no}"
            stdout, stderr, rc = run_child(bins[label], output_dir)
            save_run(output_dir, log_name, stdout, stderr)
            result_paths.append(output_dir / f"{log_name}.stdout")
            marker = expected_pass[label]
            final = require_final_pass(stdout, marker, log_name, stderr, rc)
            signatures.append(ifunc_signature(stdout, "memcpy" if label == "memcpy_shapes" else "memchr"))
            summaries.append(f"PASS {log_name}: {final}")
        if signatures[0] != signatures[1]:
            raise RuntimeError(f"{label}: IFUNC selection changed between runs")
        symbol = "memcpy" if label == "memcpy_shapes" else "memchr"
        summaries.append(
            f"PASS IFUNC_STABLE symbol={symbol} libc_off={signatures[0][0]} bytes={signatures[0][1]}"
        )

    guard_name = "guard_grouped.run1"
    stdout, stderr, rc = run_child(bins["guard_grouped"], output_dir)
    save_run(output_dir, guard_name, stdout, stderr)
    result_paths.append(output_dir / f"{guard_name}.stdout")
    final = require_final_pass(stdout, expected_pass["guard_grouped"], guard_name, stderr, rc)
    if sum(line.startswith("PASS ") for line in stdout.splitlines()) != 4:
        raise RuntimeError("guard_grouped: expected three case PASS lines and one final PASS")
    summaries.append(f"PASS {guard_name}: {final}")

    summary_path = output_dir / "RESULTS.txt"
    summary_path.write_text("\n".join(summaries) + "\n")
    result_paths.append(summary_path)
    checksum_path = output_dir / "SHA256SUMS"
    lines = []
    for path in sorted(result_paths, key=lambda item: item.name):
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        lines.append(f"{digest}  {path.name}")
    checksum_path.write_text("\n".join(lines) + "\n")

    for line in summaries:
        print(line)
    print(f"PASS SHA256SUMS files={len(result_paths)}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        raise SystemExit(1)
