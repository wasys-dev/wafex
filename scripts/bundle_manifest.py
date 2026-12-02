# SPDX-License-Identifier: MIT

"""Read the private prepared Linux Wasm bundle format."""

import json
from pathlib import Path
import re


NIX_STORE = Path("/nix/store")
MAX_DISK_BYTES = 4 * 1024 * 1024 * 1024


def valid_disk_size(length):
    return type(length) is int and 0 < length <= MAX_DISK_BYTES and length % 512 == 0


def read_bundle_manifest(path, nix_store=None):
    manifest = Path(path).resolve(strict=True)
    if not manifest.is_file():
        raise ValueError("bundle manifest must be a regular file")
    payload = json.loads(manifest.read_text(encoding="utf-8"))
    if (
        not isinstance(payload, dict)
        or type(payload.get("schemaVersion")) is not int
        or payload["schemaVersion"] != 1
    ):
        raise ValueError("bundle manifest requires schemaVersion 1")

    def local_path(field, value):
        if (
            not isinstance(value, str)
            or not value
            or "\0" in value
            or value.startswith("//")
            or re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", value)
        ):
            raise ValueError(f"bundle manifest {field} must name a local path")
        asset = Path(value)
        if ".." in asset.parts:
            raise ValueError(f"bundle manifest {field} must not contain '..'")
        if asset.is_relative_to(NIX_STORE):
            relative = asset.relative_to(NIX_STORE)
            if not relative.parts:
                raise ValueError(f"bundle manifest {field} must name an asset under /nix/store")
            if nix_store is not None:
                nix_root = Path(nix_store).resolve(strict=True)
                mapped = (nix_root / relative).resolve(strict=True)
                if not mapped.is_relative_to(nix_root):
                    raise ValueError(f"bundle manifest {field} escapes the private Nix store")
                return mapped
            return asset
        if asset.is_absolute():
            return asset
        return manifest.parent / asset

    paths = tuple(
        local_path(field, payload.get(field))
        for field in ("initramfs", "vmlinux", "kernelDist", "bytesModule")
    )
    if "disk" not in payload:
        raise ValueError("bundle manifest must specify disk or null")
    disk = payload["disk"]
    if disk is None:
        return paths, None, None
    if not isinstance(disk, dict) or disk.get("mode") not in ("snapshot", "data-ext4", "opfs"):
        raise ValueError("bundle manifest disk mode must be snapshot, data-ext4, or opfs")
    if "bytes" in disk and disk["bytes"] is not None and not valid_disk_size(disk["bytes"]):
        raise ValueError("bundle manifest disk.bytes must be a valid 512-byte-aligned size")
    return paths, local_path("disk.path", disk.get("path")), disk["mode"]
