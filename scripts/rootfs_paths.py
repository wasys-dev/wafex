#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Resolve and write paths using guest-rooted symlink semantics."""

import argparse
from collections import deque
import errno
import os
import shutil
import stat
import sys
import tempfile


def _root_path(root):
    root = os.path.realpath(root)
    if not os.path.isdir(root):
        raise NotADirectoryError(errno.ENOTDIR, "guest root is not a directory", root)
    return root


def resolve_guest_path(
    root, guest_path, kind="any", create_dirs=False, final_mode=0o755
):
    """Return an in-root physical host path without following host-rooted links."""
    root = _root_path(root)
    if not isinstance(guest_path, str) or "\0" in guest_path:
        raise ValueError("guest path must be a NUL-free string")
    if not guest_path.startswith("/"):
        raise ValueError("guest path must be absolute")
    if kind not in ("any", "file", "dir"):
        raise ValueError("unsupported path kind")

    components = []
    pending = deque(guest_path.split("/")[1:])
    require_directory = kind == "dir" or guest_path.endswith("/")
    symlinks = 0
    created = set()

    while pending:
        component = pending.popleft()
        if component in ("", "."):
            continue
        if component == "..":
            if components:
                components.pop()
            continue

        candidate = os.path.join(root, *components, component)
        try:
            info = os.lstat(candidate)
        except FileNotFoundError:
            if not create_dirs:
                raise
            try:
                os.mkdir(candidate, 0o755)
            except FileExistsError:
                # Reinspect the newly created entry; it may be a symlink.
                pending.appendleft(component)
                continue
            os.chmod(candidate, 0o755)
            components.append(component)
            created.add(candidate)
            continue

        if stat.S_ISLNK(info.st_mode):
            symlinks += 1
            if symlinks > 40:
                raise OSError(
                    errno.ELOOP, "too many guest symlink traversals", guest_path
                )
            target = os.readlink(candidate)
            if "\0" in target:
                raise ValueError("guest symlink target must not contain NUL bytes")
            if target.endswith("/") and not pending:
                require_directory = True
            if target.startswith("/"):
                components.clear()
                target_components = target.split("/")[1:]
            else:
                target_components = target.split("/")
            pending.extendleft(reversed(target_components))
            continue

        if pending and not stat.S_ISDIR(info.st_mode):
            raise NotADirectoryError(
                errno.ENOTDIR, "guest path component is not a directory", candidate
            )
        components.append(component)

    resolved = os.path.join(root, *components)
    info = os.lstat(resolved)
    if require_directory and not stat.S_ISDIR(info.st_mode):
        raise NotADirectoryError(
            errno.ENOTDIR, "guest path is not a directory", guest_path
        )
    if kind == "file" and not stat.S_ISREG(info.st_mode):
        raise OSError(errno.EINVAL, "guest path is not a regular file", guest_path)
    if create_dirs and resolved in created:
        os.chmod(resolved, final_mode)
    return resolved


def ensure_guest_directory(root, guest_path, mode):
    return resolve_guest_path(
        root, guest_path, kind="dir", create_dirs=True, final_mode=mode
    )


def install_guest_file(root, guest_path, source, mode):
    """Atomically install a file under the guest root, replacing a final symlink."""
    if not isinstance(guest_path, str) or "\0" in guest_path:
        raise ValueError("guest file destination must be a NUL-free string")
    if not guest_path.startswith("/") or guest_path.endswith("/"):
        raise ValueError("guest file destination must be an absolute file path")
    leaf = os.path.basename(guest_path)
    if leaf in ("", ".", ".."):
        raise ValueError("guest file destination has an invalid final component")

    parent_guest = os.path.dirname(guest_path) or "/"
    parent = resolve_guest_path(root, parent_guest, kind="dir")
    destination = os.path.join(parent, leaf)
    temp_fd, temp_path = tempfile.mkstemp(prefix=".fex-rootfs-install-", dir=parent)
    try:
        with os.fdopen(temp_fd, "wb") as output, open(source, "rb") as input_file:
            shutil.copyfileobj(input_file, output)
        os.chmod(temp_path, mode)
        # os.replace replaces a symlink entry itself; it never writes through it.
        os.replace(temp_path, destination)
    except BaseException:
        try:
            os.unlink(temp_path)
        except FileNotFoundError:
            pass
        raise
    return destination


def main(argv=None):
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)

    resolve = subparsers.add_parser("resolve")
    resolve.add_argument("--root", required=True)
    resolve.add_argument("--guest-path", required=True)
    resolve.add_argument("--kind", choices=("any", "file", "dir"), default="any")

    ensure = subparsers.add_parser("ensure-dir")
    ensure.add_argument("--root", required=True)
    ensure.add_argument("--guest-path", required=True)
    ensure.add_argument("--mode", required=True)

    install = subparsers.add_parser("install")
    install.add_argument("--root", required=True)
    install.add_argument("--guest-path", required=True)
    install.add_argument("--source", required=True)
    install.add_argument("--mode", required=True)

    args = parser.parse_args(argv)
    try:
        if args.command == "resolve":
            result = resolve_guest_path(args.root, args.guest_path, kind=args.kind)
        elif args.command == "ensure-dir":
            result = ensure_guest_directory(
                args.root, args.guest_path, int(args.mode, 8)
            )
        else:
            result = install_guest_file(
                args.root, args.guest_path, args.source, int(args.mode, 8)
            )
        print(result)
        return 0
    except (OSError, ValueError) as error:
        print(f"rootfs-paths: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
