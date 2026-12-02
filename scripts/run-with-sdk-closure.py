#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Import a published Linux64-ABI SDK closure and run a command in its local store."""

import argparse
import hashlib
import json
import os
import re
import shutil
from pathlib import Path


PROFILE = "linux64-abi-dynamic-wasm64"
STORE_PREFIX = r"/nix/store/[0-9abcdfghijklmnpqrsvwxyz]{32}-"
IMPORT = r"""
nix_store=$1
reginfo=$2
archive=$3
shift 3
roots=("$FEX_WASM64_SDK_ROOT" "$FEX_WASM64_RUNTIME_ASSETS")
if [[ -n $FEX_NATIVE_TOOLING_ROOT ]]; then
  roots+=("$FEX_NATIVE_TOOLING_ROOT")
fi

# Registered bootstrap paths remain mounted read-only. This also lets Nix
# skip identical entries if the SDK closure includes bootstrap dependencies.
"$nix_store" --load-db <"$reginfo"
zstd --quiet --decompress --stdout -- "$archive" | "$nix_store" --import >/dev/null
"$nix_store" --check-validity "${roots[@]}"
exec "$@"
"""


def require_store_path(value, package_pattern, field):
    if not isinstance(value, str) or not re.fullmatch(
        STORE_PREFIX + package_pattern, value
    ):
        raise ValueError(f"{field} is not the required fixed Nix store path")
    return value


def read_export(path, revision):
    if path.is_symlink() or not path.is_file():
        raise ValueError("SDK export manifest must be a regular file")
    manifest = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(manifest, dict):
        raise ValueError("the SDK export manifest must be a JSON object")
    schema = manifest.get("schemaVersion")
    if type(schema) is not int or schema not in (1, 2):
        raise ValueError("unsupported SDK export manifest schema")
    if manifest.get("repositoryCommit") != revision:
        raise ValueError("SDK export revision does not match the requested commit")
    if (
        manifest.get("profile") != PROFILE
        or manifest.get("sdkAttribute") != f"{PROFILE}.sdk"
    ):
        raise ValueError(f"expected SDK export profile {PROFILE}")

    sdk = require_store_path(
        manifest.get("sdkPath"), "linux-wasm-dynamic-sdk-wasm64", "sdkPath"
    )
    runtime = require_store_path(
        manifest.get("runtimeAssetsPath"),
        "linux-wasm-runtime-assets-wasm64",
        "runtimeAssetsPath",
    )
    tooling = ""
    stem = f"sdk-{PROFILE}-{revision}"
    if schema == 2:
        metadata = manifest.get("tooling")
        if not isinstance(metadata, dict):
            raise ValueError("SDK export schema 2 requires tooling metadata")
        tooling = require_store_path(
            metadata.get("storePath"),
            r"llvm-toolchain-development-[0-9][A-Za-z0-9+._?=-]*",
            "tooling.storePath",
        )
        source_revision = metadata.get("sourceRevision")
        if not isinstance(source_revision, str) or not re.fullmatch(
            "[0-9a-f]{40}", source_revision
        ):
            raise ValueError("tooling.sourceRevision is not a full Git commit")
        stem += "-tooling"
    count = manifest.get("closureStorePathCount")
    if type(count) is not int or count < (3 if tooling else 2):
        raise ValueError("invalid SDK closure store path count")
    if (
        path.name != f"{stem}.json"
        or manifest.get("closureArchive") != f"{stem}.nar.zst"
    ):
        raise ValueError("SDK export filenames do not match the profile and revision")

    archive = path.with_name(f"{stem}.nar.zst")
    digest = manifest.get("closureSha256")
    if not isinstance(digest, str) or not re.fullmatch("[0-9a-f]{64}", digest):
        raise ValueError("SDK closure archive has no valid SHA256")
    if archive.is_symlink() or not archive.is_file() or archive.stat().st_size == 0:
        raise ValueError("SDK closure archive must be a nonempty regular sibling file")
    hash_ = hashlib.sha256()
    with archive.open("rb") as content:
        for chunk in iter(lambda: content.read(1024 * 1024), b""):
            hash_.update(chunk)
    if digest != hash_.hexdigest():
        raise ValueError("SDK closure archive SHA256 mismatch")
    return archive, sdk, runtime, tooling


def bootstrap_mounts(distribution):
    store = distribution / "store"
    reginfo = distribution / ".reginfo"
    executables = [
        path
        for path in store.glob("*-nix-*/bin/nix-store")
        if path.is_file() and os.access(path, os.X_OK)
    ]
    if len(executables) != 1 or reginfo.is_symlink() or not reginfo.is_file() or reginfo.stat().st_size == 0:
        raise ValueError(
            "Nix distribution must contain one nix-store binary and nonempty .reginfo"
        )

    mounts = []
    for entry in sorted(store.iterdir()):
        dest = f"/nix/store/{entry.name}"
        if (
            not re.fullmatch(STORE_PREFIX + r"[A-Za-z0-9+._?=-]+", dest)
            or entry.is_symlink()
        ):
            raise ValueError(
                f"unexpected top-level Nix distribution store entry {entry.name}"
            )
        mounts += ["--ro-bind", str(entry), dest]
    executable = "/nix/" + executables[0].relative_to(distribution).as_posix()
    return executable, reginfo, mounts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--nix-dist",
        type=Path,
        required=True,
        help="extracted official Nix distribution",
    )
    parser.add_argument(
        "--nix-root",
        type=Path,
        required=True,
        help="existing private store/state directory under /tmp",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        required=True,
        help="published SDK closure manifest JSON",
    )
    parser.add_argument(
        "--revision",
        required=True,
        help="expected full repository commit of the export",
    )
    parser.add_argument(
        "command", nargs=argparse.REMAINDER, metavar="-- COMMAND [ARGS...]"
    )
    args = parser.parse_args()
    if len(args.command) < 2 or args.command[0] != "--" or not args.command[1]:
        parser.error("pass an explicit command after --")
    if not re.fullmatch("[0-9a-f]{40}", args.revision):
        parser.error("--revision must be a full 40-character Git commit")

    try:
        for tool in ("bwrap", "zstd"):
            if shutil.which(tool) is None:
                raise ValueError(f"{tool} is required")
        if args.nix_root.is_symlink():
            raise ValueError("--nix-root must not be a symlink")
        nix_root = args.nix_root.resolve(strict=True)
        if (
            Path("/tmp").resolve() not in nix_root.parents
            or not nix_root.is_dir()
            or not os.access(nix_root, os.W_OK | os.X_OK)
        ):
            raise ValueError("--nix-root must be a writable private directory under /tmp")
        distribution = args.nix_dist.resolve(strict=True)
        if not distribution.is_dir():
            raise ValueError("--nix-dist must be a directory")
        if nix_root == distribution:
            raise ValueError("--nix-root must be separate from --nix-dist")
        if args.manifest.is_symlink():
            raise ValueError("--manifest must not be a symlink")
        manifest = args.manifest.resolve(strict=True)
        archive, sdk, runtime, tooling = read_export(manifest, args.revision)
        nix_store, reginfo, bootstrap = bootstrap_mounts(distribution)

        # Keep caller tools and sources readable, preserving usrmerge links.
        # Ordinary build and Nix state writes use /tmp and the private /nix.
        mounts = ["--unshare-user", "--die-with-parent", "--tmpfs", "/"]
        for entry in sorted(Path("/").iterdir()):
            if entry.name in {"dev", "nix", "proc", "tmp"}:
                continue
            if entry.is_symlink():
                mounts += ["--symlink", os.readlink(entry), str(entry)]
            elif os.access(entry, os.R_OK):
                mounts += ["--ro-bind", str(entry), str(entry)]
        mounts += [
            "--proc",
            "/proc",
            "--dev-bind",
            "/dev",
            "/dev",
            "--bind",
            "/tmp",
            "/tmp",
            "--bind",
            str(nix_root),
            "/nix",
        ]
        for directory in (
            "store",
            "var",
            "var/nix",
            "var/log",
            "etc",
            "etc/nix",
            "cache",
            "cache/ccache",
        ):
            local = nix_root / directory
            if local.is_symlink() or (local.exists() and not local.is_dir()):
                raise ValueError(f"invalid private Nix directory {directory}")
        environment = {
            "NIX_REMOTE": "local",
            "NIX_STORE_DIR": "/nix/store",
            "NIX_STATE_DIR": "/nix/var/nix",
            "NIX_LOG_DIR": "/nix/var/log/nix",
            "NIX_CONF_DIR": "/nix/etc/nix",
            "NIX_USER_CONF_FILES": "/nix/etc/nix/disabled-user-config",
            "NIX_CONFIG": "build-users-group =\nsubstituters =\nmax-jobs = 0\n",
            "CCACHE_DIR": "/nix/cache/ccache",
            "FEX_WASM64_SDK_ROOT": sdk,
            "FEX_WASM64_RUNTIME_ASSETS": runtime,
            "FEX_NATIVE_TOOLING_ROOT": tooling,
        }
        env_args = [
            argument
            for name, value in environment.items()
            for argument in ("--setenv", name, value)
        ]
        os.execvp(
            "bwrap",
            [
                "bwrap",
                *mounts,
                *bootstrap,
                *env_args,
                "--chdir",
                os.getcwd(),
                "--",
                "/bin/bash",
                "-euo",
                "pipefail",
                "-c",
                IMPORT,
                parser.prog,
                nix_store,
                str(reginfo),
                str(archive),
                *args.command[1:],
            ],
        )
    except (OSError, ValueError) as error:
        parser.exit(2, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
