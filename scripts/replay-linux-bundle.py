#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Replay an existing Linux on Wasm bundle with the public vm-test Node runner."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory

from bundle_manifest import read_bundle_manifest, valid_disk_size


STORE_OUTPUT = r"/nix/store/[0-9abcdfghijklmnpqrsvwxyz]{32}-"
RUNTIME_ASSETS = re.compile(STORE_OUTPUT + "linux-wasm-runtime-assets-wasm64")
# The runtime derivation links these two dependencies from separate outputs.
# Check the final target as well as the fixed path in the selected package.
NODE_OUTPUT = re.compile(STORE_OUTPUT + r"nodejs(?:-slim)?-[0-9]+(?:\.[0-9]+){2}/bin/node")
RUNNER_OUTPUT = re.compile(STORE_OUTPUT + r"vm-test-runner/run-test\.js")


def positive_decimal(value):
    digits = value.lstrip("0")
    if not digits or not re.fullmatch(r"[0-9]+", value):
        raise argparse.ArgumentTypeError("must be a positive decimal integer")
    return digits


def cpu_count(value):
    digits = positive_decimal(value)
    if len(digits) > 10 or int(digits) > 0xffff_ffff:
        raise argparse.ArgumentTypeError("must be in the range 1 through 4294967295")
    return digits


def timeout_seconds(value):
    digits = positive_decimal(value)
    if len(digits) > 5 or int(digits) > 86400:
        raise argparse.ArgumentTypeError("must be in the range 1 through 86400")
    return digits


def readable_asset(path):
    resolved = path.resolve(strict=True)
    if not resolved.is_file() or resolved.stat().st_size == 0 or not os.access(resolved, os.R_OK):
        raise ValueError(f"bundle or runner asset is unreadable or empty: {path}")
    return resolved


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Run inside the SDK closure namespace when the inputs use a private /nix/store. "
        "Prepared artifacts are retained. Writable ext4 uses a fresh temporary copy each run.",
    )
    parser.add_argument("--runtime-assets", required=True, type=Path, help="Public wasm64 runtime-assets store output.")
    parser.add_argument("--bundle-manifest", required=True, type=Path, help="Prepared bundle JSON from run-linux-fex.sh.")
    parser.add_argument("--cpus", type=cpu_count, default="1", help="Requested CPU count (default: 1).")
    parser.add_argument("--timeout-seconds", type=timeout_seconds, default="300", help="Runner watchdog (default: 300, max: 86400).")
    args = parser.parse_args()

    try:
        if shutil.which("timeout") is None:
            raise ValueError("timeout command is required")
        runtime = args.runtime_assets.resolve(strict=True)
        if not runtime.is_dir() or not RUNTIME_ASSETS.fullmatch(str(runtime)):
            raise ValueError("runtime assets must be the public wasm64 runtime-assets output")
        node = (runtime / "node").resolve(strict=True)
        if (
            not (node.is_relative_to(runtime) or NODE_OUTPUT.fullmatch(str(node)))
            or not node.is_file() or not os.access(node, os.X_OK)
        ):
            raise ValueError("runtime assets must provide executable node")
        runner = readable_asset(runtime / "runner/run-test.js")
        if not (runner.is_relative_to(runtime) or RUNNER_OUTPUT.fullmatch(str(runner))):
            raise ValueError("runtime assets runner must resolve inside the package or its vm-test-runner dependency")
        (initramfs, vmlinux, kernel_dist, bytes_module), disk, disk_mode = read_bundle_manifest(args.bundle_manifest)
        initramfs = readable_asset(initramfs)
        kernel_dist = kernel_dist.resolve(strict=True)
        kernel = readable_asset(kernel_dist / "index.js")
        if kernel.parent != kernel_dist:
            raise ValueError("kernel entry must resolve to a file directly in kernelDist")
        node_entry = kernel_dist / "node-code-arena.js"
        if node_entry.is_file():
            if node_entry.is_symlink():
                raise ValueError("private Node kernel entry must not be a symlink")
            kernel = readable_asset(node_entry)
        package = kernel_dist.parent
        bytes_candidate = package / "node_modules/@wasys-dev/bytes/dist/index.js"
        if not bytes_candidate.exists():
            bytes_candidate = package / "node_modules/@lowland/bytes/dist/index.js"
        if (
            readable_asset(vmlinux) != (package / "vmlinux.wasm").resolve(strict=True)
            or readable_asset(bytes_module) != bytes_candidate.resolve(strict=True)
        ):
            raise ValueError("manifest Wasm and bytes module must match the selected kernel package")
        if disk is not None:
            disk = readable_asset(disk)
            if not valid_disk_size(disk.stat().st_size):
                raise ValueError("the disk must be a regular, nonempty sector-aligned image up to 64 MiB")

        with ExitStack() as cleanup:
            command = ["timeout", "--kill-after=5", f"{args.timeout_seconds}s", node, runner, "--cpus", args.cpus]
            if disk_mode == "snapshot":
                command.append("--snapshot-first-disk")
            command.extend([kernel, initramfs])
            if disk_mode == "data-ext4":
                env_tmpdir = (os.environ.get("TMPDIR") or "").strip()
                if env_tmpdir:
                    Path(env_tmpdir).mkdir(parents=True, exist_ok=True)
                work = Path(
                    cleanup.enter_context(
                        TemporaryDirectory(prefix="fex-wasm-bundle-", dir=env_tmpdir or None)
                    )
                )
                writable = work / "data-ext4.img"
                shutil.copyfile(disk, writable)
                disk = writable
            if disk is not None:
                command.append(disk)
            result = subprocess.run(command, check=False)
    except (OSError, RuntimeError, ValueError) as error:
        parser.error(str(error))
    return result.returncode if result.returncode >= 0 else 128 - result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
