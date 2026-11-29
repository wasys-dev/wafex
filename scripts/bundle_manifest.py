# SPDX-License-Identifier: MIT

"""Read the private prepared Linux Wasm bundle format."""

import json
from pathlib import Path
import re


NIX_STORE = Path("/nix/store")
MAX_DISK_BYTES = 2 * 1024 * 1024 * 1024


def valid_disk_size(length):
    return 0 < length <= MAX_DISK_BYTES and length % 512 == 0


def read_bundle_manifest(path, nix_store=None):
    manifest = path.resolve(strict=True)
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
        path = Path(value)
        if nix_store is not None and path.is_relative_to(NIX_STORE):
            relative = path.relative_to(NIX_STORE)
            if not relative.parts or ".." in relative.parts:
                raise ValueError(f"bundle manifest {field} must name an asset under /nix/store")
            mapped = (nix_store / relative).resolve(strict=True)
            if not mapped.is_relative_to(nix_store):
                raise ValueError(f"bundle manifest {field} escapes the private Nix store")
            return mapped
        return manifest.parent / path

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
    return paths, local_path("disk.path", disk.get("path")), disk["mode"]
