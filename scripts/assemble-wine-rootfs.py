#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Assemble an L3 Debian/Ubuntu Wine guest ext4 rootfs with FEX-Wasm thunks."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request


REPO_ROOT = Path(__file__).resolve().parent.parent
DXVK_VERSION = "2.4.1"
DXVK_URL = f"https://github.com/doitsujin/dxvk/releases/download/v{DXVK_VERSION}/dxvk-{DXVK_VERSION}.tar.gz"
DXVK_DLLS = ("d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
GUEST_THUNK_PREFIXES = (
    "libvulkan",
    "libwayland-client",
    "libwayland-egl",
    "libX11",
    "libasound",
    "libdecor-0",
    "libGL",
    "libEGL",
)
GUEST_THUNK_SONAME_MAP = {
    "libvulkan": "libvulkan.so.1",
    "libwayland-client": "libwayland-client.so.0",
    "libwayland-egl": "libwayland-egl.so.1",
    "libasound": "libasound.so.2",
    "libdecor-0": "libdecor-0.so.0",
    "libEGL": "libEGL.so.1",
    "libX11": "libX11.so.6",
    "libGL": "libGL.so.1",
}
GUEST_THUNK_DEV_SYMLINKS = (
    ("libX11.so", "libX11.so.6"),
    ("libGL.so", "libGL.so.1"),
    ("libEGL.so", "libEGL.so.1"),
    ("libvulkan.so", "libvulkan.so.1"),
    ("libwayland-client.so", "libwayland-client.so.0"),
)
WINE_LAUNCHER_SYMLINKS = (
    ("usr/bin/wine64", "../lib/wine/wine64"),
    ("usr/bin/wine", "../lib/wine/wine64"),
    ("usr/bin/wineserver", "../lib/wine/wineserver64"),
    ("usr/lib/wine/wineserver", "wineserver64"),
    ("usr/bin/wineboot", "../lib/wine/wineapploader"),
)
DEFAULT_APT_PACKAGES = ("wine64", "libwine", "wine", "dash", "coreutils", "libxkbcommon0")


def is_safe_work_dir(work_dir: Path) -> bool:
    resolved = work_dir.resolve()
    swarm_tmp = (REPO_ROOT / ".swarm-tmp").resolve()
    if resolved == swarm_tmp or swarm_tmp in resolved.parents:
        return True
    if resolved != REPO_ROOT and REPO_ROOT not in resolved.parents:
        return True
    return False


def discover_thunks(thunk_dir: Path | None):
    host_thunks = []
    guest_thunks = []
    if thunk_dir is None:
        return host_thunks, guest_thunks

    resolved = thunk_dir.resolve(strict=True)
    for entry in sorted(resolved.rglob("*.so*")):
        if not entry.is_file():
            continue
        name = entry.name
        if "Host" in str(entry.parent) or name.endswith("-host.so"):
            host_thunks.append(entry)
        elif any(name.startswith(prefix) for prefix in GUEST_THUNK_PREFIXES):
            guest_thunks.append(entry)
    return host_thunks, guest_thunks


def guest_thunk_target_name(filename: str) -> str:
    for prefix, soname in GUEST_THUNK_SONAME_MAP.items():
        if filename.startswith(prefix):
            return soname
    return filename


def stage_thunks(rootfs: Path, host_thunks, guest_thunks, preserve_real_x11: bool = False):
    host_dir = rootfs / "usr/local/lib/fex-emu/HostThunks"
    guest_dir = rootfs / "usr/lib/x86_64-linux-gnu"
    host_dir.mkdir(parents=True, exist_ok=True)
    guest_dir.mkdir(parents=True, exist_ok=True)

    staged_host = []
    for src in host_thunks:
        dst = host_dir / src.name
        dst.unlink(missing_ok=True)
        shutil.copy2(src, dst)
        staged_host.append(str(dst.relative_to(rootfs)))

    has_real_x11 = preserve_real_x11 or any(guest_dir.glob("libX11.so.6.*"))
    staged_guest = []
    for src in guest_thunks:
        target_name = guest_thunk_target_name(src.name)
        if target_name == "libX11.so.6" and has_real_x11:
            continue
        dst = guest_dir / target_name
        dst.unlink(missing_ok=True)
        shutil.copy2(src, dst)
        staged_guest.append(str(dst.relative_to(rootfs)))

    for dev_link, soname in GUEST_THUNK_DEV_SYMLINKS:
        soname_path = guest_dir / soname
        link_path = guest_dir / dev_link
        if (soname_path.exists() or soname_path.is_symlink()) and not link_path.exists() and not link_path.is_symlink():
            link_path.symlink_to(soname)

    return staged_host, staged_guest


def _build_graphics_driver_reg_sh(driver: str) -> str:
    ready_guard = ' && [ ! -f "$WINEPREFIX/.fex-x11-ready" ]' if driver == "x11" else ""
    ready_tail = (
        '  : > "$WINEPREFIX/.fex-x11-ready" 2>/dev/null || true\n'
        if driver == "x11"
        else '  rm -f "$WINEPREFIX/.fex-x11-ready" 2>/dev/null || true\n'
    )
    return (
        f'if [ -n "${{WINEPREFIX:-}}" ]{ready_guard} && [ -f "$WINEPREFIX/user.reg" ]; then\n'
        f'  if command -v grep >/dev/null 2>&1 && grep -qx \'"Graphics"="{driver}"\' "$WINEPREFIX/user.reg" 2>/dev/null; then\n'
        "    :\n"
        "  elif command -v awk >/dev/null 2>&1; then\n"
        '    tmp_reg="$WINEPREFIX/user.reg.tmp.$$"\n'
        f"    awk -v drv='{driver}' '\n"
        "      BEGIN { found_drv = 0; in_drv = 0; replaced = 0 }\n"
        '      index($0, "[Software\\\\\\\\Wine\\\\\\\\Drivers]") == 1 {\n'
        "        found_drv = 1; in_drv = 1; print; next\n"
        "      }\n"
        "      /^\\[/ {\n"
        "        if (in_drv && !replaced) {\n"
        '          printf "\\"Graphics\\"=\\"%s\\"\\n", drv\n'
        "          replaced = 1\n"
        "        }\n"
        "        in_drv = 0; print; next\n"
        "      }\n"
        '      /^"Graphics"=/ {\n'
        "        if (in_drv) {\n"
        '          printf "\\"Graphics\\"=\\"%s\\"\\n", drv\n'
        "          replaced = 1\n"
        "          next\n"
        "        }\n"
        "      }\n"
        "      { print }\n"
        "      END {\n"
        "        if (in_drv && !replaced) {\n"
        '          printf "\\"Graphics\\"=\\"%s\\"\\n", drv\n'
        "        }\n"
        "        if (!found_drv) {\n"
        '          printf "\\n[Software\\\\\\\\Wine\\\\\\\\Drivers]\\n\\"Graphics\\"=\\"%s\\"\\n", drv\n'
        "        }\n"
        "      }\n"
        '\' "$WINEPREFIX/user.reg" > "$tmp_reg"\n'
        '    mv -f "$tmp_reg" "$WINEPREFIX/user.reg"\n'
        "  elif command -v sed >/dev/null 2>&1; then\n"
        '    tmp_reg="$WINEPREFIX/user.reg.tmp.$$"\n'
        f'    sed \'s/^"Graphics"=.*/"Graphics"="{driver}"/\' "$WINEPREFIX/user.reg" > "$tmp_reg"\n'
        '    mv -f "$tmp_reg" "$WINEPREFIX/user.reg"\n'
        "  else\n"
        f'    printf \'\\n[Software\\\\\\\\Wine\\\\\\\\Drivers]\\n"Graphics"="%s"\\n\' \'{driver}\' >> "$WINEPREFIX/user.reg"\n'
        "  fi\n"
        + ready_tail
        + "fi\n"
    )


def stage_rootfs(rootfs: Path, host_thunks, guest_thunks):
    for rel in (
        "bin",
        "dev",
        "etc",
        "proc",
        "sys",
        "tmp",
        "tmp/dxvk-cache",
        "tmp/fontconfig-cache",
        "usr/bin",
        "usr/lib/wine",
        "usr/lib/x86_64-linux-gnu",
        "usr/local/bin",
        "usr/local/lib/fex-emu/HostThunks",
        "usr/local/share",
        "usr/local/share/dxvk",
        "usr/share/wine/nls",
        "var/cache/fontconfig",
    ):
        (rootfs / rel).mkdir(parents=True, exist_ok=True)
    for cache_dir in ("tmp/dxvk-cache", "tmp/fontconfig-cache"):
        (rootfs / cache_dir).chmod(0o1777)

    staged_host, staged_guest = stage_thunks(rootfs, host_thunks, guest_thunks)

    (rootfs / "etc/ld.so.conf").write_text(
        "/usr/local/lib\n"
        "/usr/lib/x86_64-linux-gnu\n"
        "/lib/x86_64-linux-gnu\n"
        "/usr/lib/wine\n"
        "/usr/lib/x86_64-linux-gnu/wine\n"
        "/usr/lib/x86_64-linux-gnu/wine/x86_64-unix\n",
        encoding="utf-8",
    )

    wine_fast_run = rootfs / "usr/local/bin/wine-fast-run"
    wine_fast_run.write_text(
        "#!/bin/sh\n"
        'export PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}"\n'
        'export WINEARCH="${WINEARCH:-win64}"\n'
        'export WINEDEBUG="${WINEDEBUG:--all}"\n'
        'export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-none}"\n'
        'export DXVK_LOG_PATH="${DXVK_LOG_PATH:-none}"\n'
        'export DXVK_STATE_CACHE_PATH="${DXVK_STATE_CACHE_PATH:-/tmp/dxvk-cache}"\n'
        "if [ -f /etc/dxvk.conf ]; then\n"
        '  export DXVK_CONFIG_FILE="${DXVK_CONFIG_FILE:-/etc/dxvk.conf}"\n'
        "fi\n"
        'if [ -z "${DISPLAY:-}" ]; then\n'
        '  export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}"\n'
        '  export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"\n'
        "fi\n"
        "if [ -f /usr/share/dxvk/x64/d3d11.dll ]; then\n"
        '  export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d9,d3d10core,d3d11,dxgi=n;mscoree,mshtml,winebus.sys,wineusb.sys,mountmgr.sys,winedevice.exe,services.exe,plugplay.exe,rpcss.exe,svchost.exe,winemenubuilder.exe,winedbg.exe=}"\n'
        "else\n"
        '  export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml,winebus.sys,wineusb.sys,mountmgr.sys,winedevice.exe,services.exe,plugplay.exe,rpcss.exe,svchost.exe,winemenubuilder.exe,winedbg.exe=}"\n'
        "fi\n"
        'if [ "${WINE_DISABLE_BOOT:-0}" = "1" ]; then\n'
        '  WINEDLLOVERRIDES="${WINEDLLOVERRIDES};wineboot.exe="\n'
        "fi\n"
        'export LD_LIBRARY_PATH="/usr/local/lib:/usr/lib/x86_64-linux-gnu:/lib/x86_64-linux-gnu:/usr/lib/wine:/usr/lib/x86_64-linux-gnu/wine/x86_64-unix${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
        "if [ -x /usr/lib/wine/wine64 ]; then\n"
        '  export WINELOADER="${WINELOADER:-/usr/lib/wine/wine64}"\n'
        "else\n"
        '  export WINELOADER="${WINELOADER:-/usr/bin/wine64}"\n'
        "fi\n"
        'if [ "${FEX_USE_WASM64_WINESERVER:-0}" = "1" ]; then\n'
        "  if [ -x /usr/local/bin/wineserver-wasm64-fg ]; then\n"
        '    export WINESERVER="${WINESERVER:-/usr/local/bin/wineserver-wasm64-fg}"\n'
        "  else\n"
        '    export WINESERVER="${WINESERVER:-/usr/local/bin/wineserver-wasm64}"\n'
        "  fi\n"
        "else\n"
        '  export WINESERVER="${WINESERVER:-/usr/lib/wine/wineserver64}"\n'
        "fi\n"
        'export WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"\n'
        "if [ -f /etc/fonts/fonts.conf ]; then\n"
        '  export FONTCONFIG_FILE="${FONTCONFIG_FILE:-/etc/fonts/fonts.conf}"\n'
        "fi\n"
        'if [ -n "${WINEPREFIX:-}" ] && command -v cp >/dev/null 2>&1; then\n'
        '  if [ -f /usr/x86_64-w64-mingw32/lib/zlib1.dll ] && [ -d "$WINEPREFIX/drive_c/windows/system32" ] && [ ! -f "$WINEPREFIX/drive_c/windows/system32/zlib1.dll" ]; then\n'
        '    cp -f /usr/x86_64-w64-mingw32/lib/zlib1.dll "$WINEPREFIX/drive_c/windows/system32/zlib1.dll"\n'
        "  fi\n"
        '  if [ -f /usr/i686-w64-mingw32/lib/zlib1.dll ] && [ -d "$WINEPREFIX/drive_c/windows/syswow64" ] && [ ! -f "$WINEPREFIX/drive_c/windows/syswow64/zlib1.dll" ]; then\n'
        '    cp -f /usr/i686-w64-mingw32/lib/zlib1.dll "$WINEPREFIX/drive_c/windows/syswow64/zlib1.dll"\n'
        "  fi\n"
        "fi\n"
        'exec "${WINELOADER}" "$@"\n',
        encoding="utf-8",
    )
    wine_fast_run.chmod(0o755)

    wineserver_wasm64_fg = rootfs / "usr/local/bin/wineserver-wasm64-fg"
    wineserver_wasm64_fg.write_text(
        "#!/bin/sh\n"
        'exec /usr/local/bin/wineserver-wasm64 -f "$@"\n',
        encoding="utf-8",
    )
    wineserver_wasm64_fg.chmod(0o755)

    wine_desktop_warm = rootfs / "usr/local/bin/wine-desktop-warm"
    wine_desktop_warm.write_text(
        "#!/bin/sh\n"
        "set -eu\n"
        'export PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}"\n'
        'export WINEPREFIX="${WINEPREFIX:-/tmp/wineprefix}"\n'
        'export WINEARCH="${WINEARCH:-win64}"\n'
        'if [ -z "${DISPLAY:-}" ]; then\n'
        '  runner="/usr/local/bin/wine-wayland-run"\n'
        '  display_sock="${XDG_RUNTIME_DIR:-/tmp}/${WAYLAND_DISPLAY:-wayland-0}"\n'
        "else\n"
        '  runner="/usr/local/bin/wine-x11-run"\n'
        '  display_sock="/tmp/.X11-unix/X0"\n'
        "fi\n"
        'has_wineserver_socket() {\n'
        "  for _sock in /tmp/.wine-*/server-*/socket /run/user/*/wine/server-*/socket; do\n"
        '    if [ -S "$_sock" ] || [ -e "$_sock" ]; then\n'
        "      return 0\n"
        "    fi\n"
        "  done\n"
        "  return 1\n"
        "}\n"
        "if ! has_wineserver_socket; then\n"
        "  ws_started=0\n"
        '  if [ "${FEX_USE_WASM64_WINESERVER:-0}" = "1" ] && [ -x /usr/local/bin/wineserver-wasm64 ]; then\n'
        "    /usr/local/bin/wineserver-wasm64 -f -p >/dev/null 2>&1 &\n"
        "    ws_started=1\n"
        '  elif [ "${FEX_USE_WASM64_WINESERVER:-0}" = "0" ] && [ -x /usr/lib/wine/wineserver64 ]; then\n'
        "    /usr/lib/wine/wineserver64 -p >/dev/null 2>&1 &\n"
        "    ws_started=1\n"
        "  fi\n"
        '  if [ "$ws_started" -eq 1 ]; then\n'
        "    ws_i=0\n"
        '    while [ "$ws_i" -lt 10 ]; do\n'
        "      if has_wineserver_socket; then\n"
        "        break\n"
        "      fi\n"
        "      if command -v sleep >/dev/null 2>&1; then\n"
        "        sleep 1\n"
        "      fi\n"
        "      ws_i=$((ws_i + 1))\n"
        "    done\n"
        "  fi\n"
        "fi\n"
        'if [ "$#" -gt 0 ]; then\n'
        '  exec "$runner" explorer.exe /desktop=Default,640x480 "$@"\n'
        "fi\n"
        'if [ "${WINE_WARM_EXPLORER_ROOT:-0}" = "1" ]; then\n'
        '  "$runner" explorer.exe /desktop >/dev/null 2>&1 &\n'
        "else\n"
        '  "$runner" explorer.exe /desktop=Default,640x480 >/dev/null 2>&1 &\n'
        "fi\n"
        "desktop_pid=$!\n"
        'warm_secs="${WINE_DESKTOP_WARM_SECONDS:-0}"\n'
        "i=0\n"
        'while [ "$i" -lt 50 ]; do\n'
        '  if ! kill -0 "$desktop_pid" 2>/dev/null; then\n'
        "    break\n"
        "  fi\n"
        '  if has_wineserver_socket && { [ -S "$display_sock" ] || [ -e "$display_sock" ]; }; then\n'
        "    break\n"
        "  fi\n"
        "  if command -v sleep >/dev/null 2>&1; then\n"
        "    sleep 1\n"
        "  fi\n"
        "  i=$((i + 1))\n"
        "done\n"
        'if [ "$warm_secs" -gt 0 ] && command -v sleep >/dev/null 2>&1; then\n'
        '  sleep "$warm_secs"\n'
        "fi\n"
        "exit 0\n",
        encoding="utf-8",
    )
    wine_desktop_warm.chmod(0o755)

    wine_wayland_run = rootfs / "usr/local/bin/wine-wayland-run"
    wine_wayland_run.write_text(
        "#!/bin/sh\n"
        "set -eu\n"
        'export PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}"\n'
        "unset DISPLAY\n"
        'export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}"\n'
        'export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"\n'
        + _build_graphics_driver_reg_sh("wayland")
        + 'exec /usr/local/bin/wine-fast-run "$@"\n',
        encoding="utf-8",
    )
    wine_wayland_run.chmod(0o755)

    wine_x11_run = rootfs / "usr/local/bin/wine-x11-run"
    wine_x11_run.write_text(
        "#!/bin/sh\n"
        "set -eu\n"
        'export PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}"\n'
        "unset WAYLAND_DISPLAY\n"
        'export DISPLAY="${DISPLAY:-:0}"\n'
        + _build_graphics_driver_reg_sh("x11")
        + 'exec /usr/local/bin/wine-fast-run "$@"\n',
        encoding="utf-8",
    )
    wine_x11_run.chmod(0o755)

    sh_link = rootfs / "bin/sh"
    if sh_link.is_symlink() or sh_link.exists():
        sh_link.unlink()
    sh_link.symlink_to("/usr/bin/dash")
    return staged_host, staged_guest


def parse_apt_depends_output(out: str):
    resolved = []
    seen = set()
    for line in out.splitlines():
        line = line.strip()
        if not line or line.startswith("|") or line.startswith("<"):
            continue
        if ":" in line:
            _, _, rhs = line.partition(":")
            pkg = rhs.strip()
        else:
            pkg = line
        if pkg.endswith(":any"):
            pkg = pkg[:-4]
        if not pkg or pkg.startswith("<") or pkg == "i386" or pkg.endswith(":i386") or ":" in pkg:
            continue
        if not re.fullmatch(r"[a-z0-9][a-z0-9+.-]*", pkg):
            continue
        if pkg not in seen:
            seen.add(pkg)
            resolved.append(pkg)
    return resolved


def resolve_apt_packages(packages):
    cmd = [
        "apt-cache",
        "depends",
        "--recurse",
        "--no-recommends",
        "--no-suggests",
        "--no-conflicts",
        "--no-breaks",
        "--no-replaces",
        "--no-enhances",
        *packages,
    ]
    out = subprocess.check_output(cmd, text=True)
    return [pkg for pkg in parse_apt_depends_output(out) if pkg != "libvulkan1"]


def stage_dxvk(
    rootfs: Path,
    tarball: Path,
    preseeded_targets,
    graphics_drivers: str = "wayland,x11",
    virtual_desktop: bool = True,
):
    dxvk_extract = rootfs / "usr/local/share/dxvk"
    dxvk_extract.mkdir(parents=True, exist_ok=True)
    dxvk_extract_resolved = dxvk_extract.resolve()
    subprocess.run(["tar", "-xf", str(tarball), "-C", str(dxvk_extract)], check=True)

    dxvk_x64_dst = rootfs / "usr/share/dxvk/x64"
    dxvk_x64_dst.mkdir(parents=True, exist_ok=True)

    staged_dlls = []
    missing_dlls = []
    for dll_name in DXVK_DLLS:
        def _valid_extracted_dll(p: Path) -> bool:
            return (
                not p.is_symlink()
                and p.is_file()
                and p.resolve().is_relative_to(dxvk_extract_resolved)
            )

        matches = sorted(p for p in dxvk_extract.rglob(dll_name) if _valid_extracted_dll(p) and p.parent.name == "x64")
        if not matches:
            matches = sorted(p for p in dxvk_extract.rglob(dll_name) if _valid_extracted_dll(p))
        if not matches:
            missing_dlls.append(dll_name)
            continue
        src_dll = matches[0]
        shutil.copy2(src_dll, dxvk_x64_dst / dll_name)
        staged_dlls.append(f"usr/share/dxvk/x64/{dll_name}")
        for prefix_rel in preseeded_targets:
            sys32 = rootfs / prefix_rel / "drive_c/windows/system32"
            sys32.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_dll, sys32 / dll_name)
    if missing_dlls:
        raise RuntimeError(f"DXVK tarball {tarball} missing required DLL(s): {', '.join(missing_dlls)}")
    if staged_dlls:
        override_prefixes = preseeded_targets if preseeded_targets else ("root/.wine", "tmp/wineprefix")
        for prefix_rel in override_prefixes:
            ensure_dxvk_user_reg_overrides(
                rootfs / prefix_rel,
                graphics_drivers=graphics_drivers,
                virtual_desktop=virtual_desktop,
            )
    return staged_dlls


def _ensure_reg_section_entries(lines: list[str], section_header: str, entries: tuple[tuple[str, str], ...]):
    section_idx = None
    header_lower = section_header.lower()
    for idx, line in enumerate(lines):
        stripped_lower = line.strip().lower()
        if stripped_lower == header_lower or stripped_lower.startswith(header_lower + " "):
            section_idx = idx
            break

    if section_idx is None:
        if lines and lines[-1] != "":
            lines.append("")
        lines.append(f"{section_header} 1700000000")
        for key, value in entries:
            lines.append(f'"{key}"="{value}"')
        return

    end_idx = len(lines)
    for idx in range(section_idx + 1, len(lines)):
        if lines[idx].strip().startswith("["):
            end_idx = idx
            break
    existing = {}
    for idx in range(section_idx + 1, end_idx):
        stripped = lines[idx].strip()
        for key, _ in entries:
            if stripped.startswith(f'"{key}"='):
                existing[key] = idx
    insert_offset = end_idx
    for key, value in entries:
        entry = f'"{key}"="{value}"'
        if key in existing:
            lines[existing[key]] = entry
        else:
            lines.insert(insert_offset, entry)
            insert_offset += 1


def _apply_wine_user_reg_defaults(
    lines: list[str],
    graphics_drivers: str = "wayland,x11",
    virtual_desktop: bool = True,
):
    _ensure_reg_section_entries(
        lines,
        "[Software\\\\Wine\\\\Drivers]",
        (("Graphics", graphics_drivers),),
    )
    if "x11" in graphics_drivers.split(","):
        if virtual_desktop:
            _ensure_reg_section_entries(
                lines,
                "[Software\\\\Wine\\\\Explorer]",
                (("Desktop", "Default"),),
            )
            _ensure_reg_section_entries(
                lines,
                "[Software\\\\Wine\\\\Explorer\\\\Desktops]",
                (("Default", "640x480"),),
            )
        _ensure_reg_section_entries(
            lines,
            "[Software\\\\Wine\\\\X11 Driver]",
            (
                ("Managed", "N"),
                ("Decorated", "Y"),
                ("GrabFullscreen", "N"),
                ("UseXRandR", "N"),
                ("UseXVidMode", "N"),
                ("UseTakeFocus", "N"),
            ),
        )


def ensure_wine_user_reg_defaults(
    prefix_dir: Path,
    graphics_drivers: str = "wayland,x11",
    virtual_desktop: bool = True,
):
    prefix_dir.mkdir(parents=True, exist_ok=True)
    user_reg = prefix_dir / "user.reg"
    if user_reg.is_file():
        lines = user_reg.read_text(encoding="utf-8", errors="replace").splitlines()
    else:
        lines = ["WINE REGISTRY Version 2", "", "#arch=win64", ""]

    _apply_wine_user_reg_defaults(
        lines,
        graphics_drivers=graphics_drivers,
        virtual_desktop=virtual_desktop,
    )
    user_reg.write_text("\n".join(lines) + "\n", encoding="utf-8")


def ensure_dxvk_user_reg_overrides(
    prefix_dir: Path,
    graphics_drivers: str = "wayland,x11",
    virtual_desktop: bool = True,
):
    prefix_dir.mkdir(parents=True, exist_ok=True)
    user_reg = prefix_dir / "user.reg"
    if user_reg.is_file():
        lines = user_reg.read_text(encoding="utf-8", errors="replace").splitlines()
    else:
        lines = ["WINE REGISTRY Version 2", "", "#arch=win64", ""]

    _ensure_reg_section_entries(
        lines,
        "[Software\\\\Wine\\\\DllOverrides]",
        (("d3d9", "native,builtin"), ("d3d10core", "native,builtin"), ("d3d11", "native,builtin"), ("dxgi", "native,builtin")),
    )
    _apply_wine_user_reg_defaults(
        lines,
        graphics_drivers=graphics_drivers,
        virtual_desktop=virtual_desktop,
    )
    user_reg.write_text("\n".join(lines) + "\n", encoding="utf-8")


def ensure_wine_zlib_dll(rootfs: Path):
    copied = []
    targets = [
        (
            "usr/x86_64-w64-mingw32/lib/zlib1.dll",
            "usr/lib/x86_64-linux-gnu/wine/x86_64-windows",
            "tmp/wineprefix/drive_c/windows/system32",
        ),
        (
            "usr/i686-w64-mingw32/lib/zlib1.dll",
            "usr/lib/i386-linux-gnu/wine/i386-windows",
            "tmp/wineprefix/drive_c/windows/syswow64",
        ),
    ]
    wineprefix = rootfs / "tmp/wineprefix"
    has_wineprefix = wineprefix.is_dir()
    for src_rel, wine_dir_rel, prefix_dir_rel in targets:
        src = rootfs / src_rel
        if not src.is_file():
            continue
        wine_dir = rootfs / wine_dir_rel
        wine_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, wine_dir / "zlib1.dll")
        copied.append(f"{wine_dir_rel}/zlib1.dll")

        prefix_dir = rootfs / prefix_dir_rel
        if has_wineprefix:
            prefix_dir.mkdir(parents=True, exist_ok=True)
        if prefix_dir.is_dir():
            shutil.copy2(src, prefix_dir / "zlib1.dll")
            copied.append(f"{prefix_dir_rel}/zlib1.dll")
    return copied


def remove_path_if_exists(path: Path):
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.is_dir():
        shutil.rmtree(path)


HEAVY_AUTOSTART_SERVICES = {
    "mountmgr",
    "winebus",
    "wineusb",
    "winehid",
    "plugplay",
    "nsiproxy",
    "ndis",
    "eventlog",
    "lanmanserver",
    "lanmanworkstation",
    "spooler",
    "sharedgpuresources",
    "winebth",
    "winedevice1",
    "winedevice2",
    "rpcss",
    "schedsvc",
    "winmgmt",
    "termsrv",
    "wuauserv",
    "bits",
    "cryptsvc",
    "fontcache",
    "msiserver",
    "stisvc",
}

_SERVICE_SECTION_RE = re.compile(
    r"^\[System\\\\(?:CurrentControlSet|ControlSet001)\\\\Services\\\\([^\\\]]+)\]",
    re.IGNORECASE,
)
_START_AUTO_RE = re.compile(r'^("Start"\s*=\s*dword:)0000000[0123](\s*)$', re.IGNORECASE)
_AUTORUN_SECTION_RE = re.compile(
    r"^\[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Run(?:Services)?(?:Once)?\]",
    re.IGNORECASE,
)
_WINEMENUBUILDER_VAL_RE = re.compile(
    r'^"winemenubuilder(?:\.exe)?"\s*=',
    re.IGNORECASE,
)


def _strip_autorun_winemenubuilder(reg_path: Path) -> int:
    if not reg_path.is_file():
        return 0
    lines = reg_path.read_text(encoding="utf-8", errors="replace").splitlines()
    out_lines = []
    in_autorun_section = False
    removed = 0
    for line in lines:
        if line.startswith("["):
            in_autorun_section = bool(_AUTORUN_SECTION_RE.match(line))
            out_lines.append(line)
            continue
        if in_autorun_section and (
            _WINEMENUBUILDER_VAL_RE.match(line) or "winemenubuilder.exe" in line.lower()
        ):
            removed += 1
            continue
        out_lines.append(line)
    if removed > 0:
        reg_path.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    return removed


def disable_heavy_autostart_services(prefix_dir: Path) -> int:
    rewritten = 0
    sys_reg = prefix_dir / "system.reg"
    if sys_reg.is_file():
        lines = sys_reg.read_text(encoding="utf-8", errors="replace").splitlines()
        out_lines = []
        in_target_service = False
        in_autorun_section = False
        sys_rewritten = 0
        for line in lines:
            if line.startswith("["):
                match = _SERVICE_SECTION_RE.match(line)
                in_target_service = bool(match and match.group(1).lower() in HEAVY_AUTOSTART_SERVICES)
                in_autorun_section = bool(_AUTORUN_SECTION_RE.match(line))
                out_lines.append(line)
                continue
            if in_target_service:
                start_match = _START_AUTO_RE.match(line)
                if start_match:
                    out_lines.append(f"{start_match.group(1)}00000004{start_match.group(2)}")
                    sys_rewritten += 1
                    continue
            if in_autorun_section and (
                _WINEMENUBUILDER_VAL_RE.match(line) or "winemenubuilder.exe" in line.lower()
            ):
                sys_rewritten += 1
                continue
            out_lines.append(line)
        if sys_rewritten > 0:
            sys_reg.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
        rewritten += sys_rewritten
    rewritten += _strip_autorun_winemenubuilder(prefix_dir / "user.reg")
    return rewritten


WINE_FONT_REGISTRY_SECTIONS = (
    "[Software\\\\Wine\\\\Fonts\\\\External Fonts]",
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Fonts]",
    "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\Fonts]",
)


def prune_wine_registry_fonts_text(reg_text: str) -> tuple[str, int]:
    """Prune non-DejaVu Z:\\usr\\share\\{fonts,texmf} entries from Wine font registry sections."""
    lines = reg_text.splitlines()
    out_lines: list[str] = []
    in_font_sec = False
    removed = 0
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("["):
            in_font_sec = any(stripped.startswith(sec) for sec in WINE_FONT_REGISTRY_SECTIONS)
            out_lines.append(line)
            continue
        if in_font_sec and stripped and not stripped.startswith("#"):
            low = stripped.lower()
            is_external_unix_font = (
                "z:\\\\usr\\\\share\\\\fonts\\\\" in low
                or "z:\\\\usr\\\\share\\\\texmf\\\\" in low
                or "z:\\usr\\share\\fonts\\" in low
                or "z:\\usr\\share\\texmf\\" in low
            )
            if is_external_unix_font:
                keep = (
                    "\\\\truetype\\\\dejavu\\\\" in low
                    or "\\truetype\\dejavu\\" in low
                    or low.endswith('.fon"')
                )
                if not keep:
                    removed += 1
                    continue
        out_lines.append(line)
    if removed == 0:
        return reg_text, 0
    trailing_nl = "\n" if reg_text.endswith("\n") else ""
    return "\n".join(out_lines) + trailing_nl, removed


def prune_wine_registry_fonts(prefix_dir: Path) -> int:
    removed_total = 0
    for reg_name in ("user.reg", "system.reg"):
        reg_path = prefix_dir / reg_name
        if not reg_path.is_file():
            continue
        orig = reg_path.read_text(encoding="utf-8", errors="replace")
        pruned, removed = prune_wine_registry_fonts_text(orig)
        if removed > 0:
            reg_path.write_text(pruned, encoding="utf-8")
            removed_total += removed
    return removed_total


def stage_preseed_prefix(rootfs: Path, preseed_prefix: Path):
    src = preseed_prefix.resolve(strict=True)
    if not src.is_dir():
        raise ValueError(f"--preseed-prefix is not a directory: {src}")

    wineprefix_dst = rootfs / "tmp/wineprefix"
    root_wine_link = rootfs / "root/.wine"
    remove_path_if_exists(wineprefix_dst)
    remove_path_if_exists(root_wine_link)

    wineprefix_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(src, wineprefix_dst, symlinks=True)
    disabled_count = disable_heavy_autostart_services(wineprefix_dst)
    prune_wine_registry_fonts(wineprefix_dst)
    has_kernel32 = (wineprefix_dst / "drive_c/windows/system32/kernel32.dll").is_file()
    _, has_sysreg_header = inspect_preseed_system_reg(wineprefix_dst)
    update_ts = wineprefix_dst / ".update-timestamp"
    if has_kernel32 and has_sysreg_header:
        update_ts.write_text("disable\n", encoding="utf-8")
    elif update_ts.is_file() or update_ts.is_symlink():
        update_ts.unlink()

    root_wine_link.parent.mkdir(parents=True, exist_ok=True)
    root_wine_link.symlink_to("/tmp/wineprefix")
    return ["tmp/wineprefix"], disabled_count


def ensure_dynamic_linker_symlink(rootfs: Path):
    ld_name = "ld-linux-x86-64.so.2"
    lib64_dir = rootfs / "lib64"
    lib64_dir.mkdir(parents=True, exist_ok=True)
    dst_link = lib64_dir / ld_name
    if dst_link.exists() or dst_link.is_symlink():
        return None
    for rel_dir in ("usr/lib/x86_64-linux-gnu", "lib/x86_64-linux-gnu", "usr/lib64"):
        candidate = rootfs / rel_dir / ld_name
        if candidate.exists() or candidate.is_symlink():
            target = f"/{rel_dir}/{ld_name}"
            dst_link.symlink_to(target)
            return f"lib64/{ld_name} -> {target}"
    return None


def ensure_wine_launcher_symlinks(rootfs: Path):
    created = []
    for link_rel, target in WINE_LAUNCHER_SYMLINKS:
        link_path = rootfs / link_rel
        target_path = (link_path.parent / target)
        if not target_path.exists() and not target_path.is_symlink():
            continue
        if not link_path.exists() and not link_path.is_symlink():
            link_path.parent.mkdir(parents=True, exist_ok=True)
            link_path.symlink_to(target)
            created.append(f"{link_rel} -> {target}")
    return created


def ensure_wine_paths(rootfs: Path):
    created = []
    wine_lib = rootfs / "usr/lib/wine"
    if wine_lib.is_symlink():
        wine_lib.unlink()
    if not wine_lib.exists():
        wine_lib.mkdir(parents=True, exist_ok=True)
        created.append("usr/lib/wine")

    nls_dir = rootfs / "usr/share/wine/nls"
    if nls_dir.is_symlink() and not nls_dir.exists():
        nls_dir.unlink()
    if not nls_dir.exists():
        nls_dir.mkdir(parents=True, exist_ok=True)
        created.append("usr/share/wine/nls")

    local_share_wine = rootfs / "usr/local/share/wine"
    local_share_wine.parent.mkdir(parents=True, exist_ok=True)
    if local_share_wine.is_symlink() and not local_share_wine.exists():
        local_share_wine.unlink()
    if not local_share_wine.exists() and not local_share_wine.is_symlink():
        local_share_wine.symlink_to("../../share/wine")
        created.append("usr/local/share/wine -> ../../share/wine")

    multiarch_wine = rootfs / "usr/lib/x86_64-linux-gnu/wine"
    if multiarch_wine.is_dir() and wine_lib.is_dir():
        for sub in ("x86_64-unix", "x86_64-windows"):
            src = multiarch_wine / sub
            dst = wine_lib / sub
            if src.is_dir() and not dst.exists() and not dst.is_symlink():
                dst.symlink_to(f"/usr/lib/x86_64-linux-gnu/wine/{sub}")
                created.append(f"usr/lib/wine/{sub} -> /usr/lib/x86_64-linux-gnu/wine/{sub}")
    for xkb_rel in ("usr/share/X11/xkb/compiled", "var/lib/xkb"):
        xkb_dir = rootfs / xkb_rel
        xkb_dir.mkdir(parents=True, exist_ok=True)
        xkb_dir.chmod(0o1777)

    return created


def inspect_wine_unix_drivers(rootfs: Path):
    unix_dir = rootfs / "usr/lib/x86_64-linux-gnu/wine/x86_64-unix"
    drivers = []
    for name in ("winex11.so", "winewayland.so"):
        candidate = unix_dir / name
        if candidate.is_file() or candidate.is_symlink():
            drivers.append(name)
    return drivers


def ensure_multiarch_soname_symlinks(rootfs: Path):
    created = []
    soname_re = re.compile(r"^(lib.+\.so\.[0-9]+)\..+$")
    for rel in ("usr/lib/x86_64-linux-gnu", "lib/x86_64-linux-gnu"):
        lib_dir = rootfs / rel
        if not lib_dir.is_dir():
            continue
        for entry in sorted(lib_dir.iterdir()):
            if not entry.is_file() and not entry.is_symlink():
                continue
            match = soname_re.match(entry.name)
            if not match:
                continue
            soname = match.group(1)
            link_path = lib_dir / soname
            if not link_path.exists() and not link_path.is_symlink():
                link_path.symlink_to(entry.name)
                created.append(f"{rel}/{soname} -> {entry.name}")
    egl_soname = rootfs / "usr/lib/x86_64-linux-gnu/libEGL.so.1"
    egl_link = rootfs / "usr/lib/x86_64-linux-gnu/libEGL.so"
    if (egl_soname.exists() or egl_soname.is_symlink()) and not egl_link.exists() and not egl_link.is_symlink():
        egl_link.symlink_to("libEGL.so.1")
        created.append("usr/lib/x86_64-linux-gnu/libEGL.so -> libEGL.so.1")
    return created


def _sha256_file(path: Path) -> bytes:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.digest()


def prune_non_runtime_docs(rootfs: Path):
    for rel in ("usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/lintian"):
        target = rootfs / rel
        if target.is_symlink() or target.is_file():
            target.unlink()
        elif target.is_dir():
            shutil.rmtree(target)


def dedupe_system32_dlls(rootfs: Path) -> int:
    wine_win64 = rootfs / "usr/lib/x86_64-linux-gnu/wine/x86_64-windows"
    sys32 = rootfs / "tmp/wineprefix/drive_c/windows/system32"
    if not wine_win64.is_dir() or not sys32.is_dir():
        return 0
    deduped = 0
    for entry in sorted(sys32.iterdir()):
        if entry.is_symlink() or not entry.is_file():
            continue
        src = wine_win64 / entry.name
        if src.is_symlink() or not src.is_file():
            continue
        entry_st = entry.stat()
        src_st = src.stat()
        if entry_st.st_size != src_st.st_size or entry_st.st_ino == src_st.st_ino:
            continue
        if _sha256_file(entry) != _sha256_file(src):
            continue
        entry.unlink()
        os.link(src, entry)
        deduped += 1
    return deduped


def inspect_preseed_system_reg(preseed_prefix: Path | None) -> tuple[int, bool]:
    if preseed_prefix is None:
        return 0, False
    sys_reg = preseed_prefix.resolve() / "system.reg"
    if not sys_reg.is_file():
        return 0, False
    data = sys_reg.read_bytes()
    return len(data), data.startswith(b"WINE REGISTRY Version 2")


WOW64_MAX_FULL_BYTES = 450 * 1024 * 1024
WOW64_CORE_PE_FILES = {
    "ntdll.dll",
    "kernel32.dll",
    "kernelbase.dll",
    "ucrtbase.dll",
    "msvcrt.dll",
    "user32.dll",
    "gdi32.dll",
    "advapi32.dll",
    "rpcrt4.dll",
    "sechost.dll",
    "win32u.dll",
    "ws2_32.dll",
    "ole32.dll",
    "combase.dll",
    "shell32.dll",
    "shlwapi.dll",
    "imm32.dll",
    "version.dll",
    "conhost.exe",
    "start.exe",
    "cmd.exe",
    "explorer.exe",
    "wineboot.exe",
    "secur32.dll",
    "bcrypt.dll",
    "crypt32.dll",
    "shcore.dll",
    "uxtheme.dll",
    "oleaut32.dll",
    "userenv.dll",
    "winmm.dll",
    "comctl32.dll",
    "rundll32.exe",
    "services.exe",
    "winedevice.exe",
    "plugplay.exe",
    "svchost.exe",
    "rpcss.exe",
    "winex11.drv",
    "winewayland.drv",
    "winealsa.drv",
    "winepulse.drv",
    "msacm32.drv",
    "winevulkan.dll",
    "d3d9.dll",
    "d3d10core.dll",
    "d3d11.dll",
    "dxgi.dll",
    "opengl32.dll",
    "setupapi.dll",
    "cfgmgr32.dll",
    "powrprof.dll",
    "iphlpapi.dll",
    "dnsapi.dll",
    "netapi32.dll",
    "msvcp_win.dll",
    "vcruntime140.dll",
}


def is_core_wow64_pe(filename: str) -> bool:
    lower = filename.lower()
    if lower in WOW64_CORE_PE_FILES:
        return True
    if lower.startswith("api-ms-win-"):
        return True
    if lower.startswith("wow64") and lower.endswith(".dll"):
        return True
    if lower.startswith("winecrt0"):
        return True
    return False


def stage_wow64_pe(
    rootfs: Path,
    local_debs: Path | None,
    download_apt: bool,
    debs_dir: Path | None = None,
) -> list[str]:
    staged = []
    env_tmpdir = (os.environ.get("TMPDIR") or "").strip()
    if env_tmpdir:
        Path(env_tmpdir).mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="fex-wow64-", dir=env_tmpdir or None) as tmp_str:
        tmp_dir = Path(tmp_str)
        extract_dir = tmp_dir / "extract"
        extract_dir.mkdir(parents=True, exist_ok=True)

        deb_files = []
        if download_apt:
            dl_dir = debs_dir if debs_dir is not None else (tmp_dir / "debs")
            dl_dir.mkdir(parents=True, exist_ok=True)
            subprocess.run(["apt-get", "download", "libwine:i386"], cwd=dl_dir, check=True)
            deb_files = sorted(p for p in dl_dir.glob("*.deb") if "i386" in p.name)
        elif local_debs is not None:
            resolved = local_debs.resolve(strict=True)
            deb_files = sorted(p for p in resolved.glob("*.deb") if "i386" in p.name)

        if not deb_files:
            return staged

        for deb in deb_files:
            subprocess.run(["dpkg-deb", "-x", str(deb), str(extract_dir)], check=True)

        src_dirs = sorted(extract_dir.glob("usr/lib/*/wine/i386-windows"))
        if not src_dirs:
            return staged

        candidates = []
        total_bytes = 0
        for src_dir in src_dirs:
            if not src_dir.is_dir():
                continue
            for item in sorted(src_dir.iterdir()):
                if item.is_file() and not item.is_symlink():
                    candidates.append(item)
                    total_bytes += item.stat().st_size

        filter_core = total_bytes > WOW64_MAX_FULL_BYTES
        dst_dir = rootfs / "usr/lib/i386-linux-gnu/wine/i386-windows"
        dst_dir.mkdir(parents=True, exist_ok=True)
        seen_names: set[str] = set()
        for item in candidates:
            if filter_core and not is_core_wow64_pe(item.name):
                continue
            dst_file = dst_dir / item.name
            dst_file.unlink(missing_ok=True)
            shutil.copy2(item, dst_file)
            if item.name not in seen_names:
                seen_names.add(item.name)
                staged.append(f"usr/lib/i386-linux-gnu/wine/i386-windows/{item.name}")

        x64_wine_dir = rootfs / "usr/lib/x86_64-linux-gnu/wine"
        x64_wine_dir.mkdir(parents=True, exist_ok=True)
        x64_wow64_link = x64_wine_dir / "i386-windows"
        remove_path_if_exists(x64_wow64_link)
        x64_wow64_link.symlink_to("../../i386-linux-gnu/wine/i386-windows")
    return staged


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True, help="Working directory under .swarm-tmp/ or outside repo.")
    parser.add_argument("--thunk-dir", type=Path, help="Directory containing built guest/host thunk .so files.")
    parser.add_argument("--output-ext4", type=Path, help="Output ext4 image path.")
    parser.add_argument("--size-mib", type=int, default=512, help="ext4 image size in MiB (default: 512).")
    parser.add_argument("--download-apt", action="store_true", help="Download wine64/libwine/wine via apt-get download.")
    parser.add_argument("--include-xwayland", action="store_true", help="Include xwayland and x11-xkb-utils in apt download list.")
    parser.add_argument("--include-wow64", action="store_true", help="Download libwine:i386 and stage i386-windows PE DLLs/EXEs without i386 ELF libs.")
    parser.add_argument("--local-debs", type=Path, help="Directory of pre-downloaded .deb packages.")
    parser.add_argument("--dxvk-tarball", type=Path, help="Optional DXVK tarball to stage into rootfs.")
    parser.add_argument("--download-dxvk", action="store_true", help=f"Download DXVK {DXVK_VERSION} tarball into cache and stage.")
    parser.add_argument("--preseed-prefix", type=Path, help="Optional pre-initialized Wine prefix directory.")
    parser.add_argument(
        "--graphics-drivers",
        default=None,
        choices=("wayland", "x11", "x11,wayland", "wayland,x11"),
        help='Wine Graphics driver order in user.reg (default: "x11" with --include-xwayland, else "wayland,x11").',
    )
    parser.add_argument("--wineserver-wasm64", type=Path, help="Optional prebuilt L2 wasm64 wineserver binary.")
    parser.add_argument("--dxvk-probe", type=Path, help="Optional Win64 PE64 DXVK probe executable.")
    parser.add_argument("--dxvk-present", type=Path, help="Optional Win64 PE64 d3d11-present executable.")
    parser.add_argument("--d3d9-triangle", type=Path, help="Optional Win64 PE64 d3d9-triangle executable.")
    parser.add_argument(
        "--d3d9-triangle-nodraw",
        type=Path,
        help="Optional Win64 PE64 --no-draw d3d9-triangle executable.",
    )
    parser.add_argument("--d3d11-triangle", type=Path, help="Optional Win64 PE64 d3d11-triangle executable.")
    parser.add_argument(
        "--d3d11-triangle-nodraw",
        type=Path,
        help="Optional Win64 PE64 --no-draw d3d11-triangle executable.",
    )
    parser.add_argument("--dxvk-config", type=Path, help="Optional dxvk.conf file to stage at /etc/dxvk.conf.")
    parser.add_argument(
        "--dxvk-runner-profile",
        choices=("d3d9-triangle", "d3d11-triangle", "d3d11-probe"),
        help="Optional /etc/dxvk-runner-profile value to stage.",
    )
    parser.add_argument("--no-desktop", action="store_true", help="Omit Explorer Virtual Desktop keys from user.reg.")
    parser.add_argument("--manifest-out", type=Path, help="Manifest JSON output path.")
    parser.add_argument("--prune-work-after-ext4", action="store_true", help="Remove debs/ and rootfs/ after mke2fs succeeds.")
    parser.add_argument("--slim-rootfs", action="store_true", help="Prune non-runtime docs and hardlink-deduplicate identical system32 DLLs.")
    parser.add_argument("--dry-run", action="store_true", help="Plan staging and write manifest without running apt/mke2fs.")
    args = parser.parse_args()

    if args.size_mib <= 0:
        parser.error("--size-mib must be positive")
    if not is_safe_work_dir(args.work_dir):
        parser.error("--work-dir must be under .swarm-tmp/ or outside the repository")

    work_dir = args.work_dir.resolve()
    rootfs = work_dir / "rootfs"
    debs_dir = work_dir / "debs"
    manifest_out = args.manifest_out.resolve() if args.manifest_out else (work_dir / "wine-rootfs-manifest.json")

    ws_src_resolved: Path | None = None
    if args.wineserver_wasm64 is not None:
        ws_src_resolved = args.wineserver_wasm64.resolve(strict=True)
        if not ws_src_resolved.is_file():
            raise ValueError(f"--wineserver-wasm64 must be a regular file: {ws_src_resolved}")
        if ws_src_resolved.stat().st_size == 0:
            raise ValueError(f"--wineserver-wasm64 must not be empty: {ws_src_resolved}")

    out_ext4: Path | None = None
    if args.output_ext4 is not None:
        out_ext4 = args.output_ext4.resolve()
        if out_ext4.exists() and out_ext4.is_dir():
            raise ValueError(f"--output-ext4 must not be a directory: {out_ext4}")
        if out_ext4 == work_dir or out_ext4 == rootfs or rootfs in out_ext4.parents or out_ext4 == manifest_out:
            raise ValueError(f"--output-ext4 collides with --work-dir or --manifest-out: {out_ext4}")

    host_thunks, guest_thunks = discover_thunks(args.thunk_dir)

    apt_packages = list(DEFAULT_APT_PACKAGES)
    if args.include_xwayland:
        apt_packages.extend([
            "xwayland",
            "x11-xkb-utils",
            "libxcomposite1",
            "libxcursor1",
            "libxfixes3",
            "libxi6",
            "libxinerama1",
        ])
    graphics_drivers = (
        args.graphics_drivers
        if args.graphics_drivers is not None
        else ("x11" if args.include_xwayland else "wayland,x11")
    )

    extracted_debs = []
    deduped_system32_dlls = 0
    if not args.dry_run:
        work_dir.mkdir(parents=True, exist_ok=True)
        debs_dir.mkdir(parents=True, exist_ok=True)
        stage_rootfs(rootfs, [], [])
        if args.include_xwayland or "x11" in graphics_drivers.split(","):
            tmp_dir = rootfs / "tmp"
            tmp_dir.mkdir(parents=True, exist_ok=True)
            tmp_dir.chmod(0o1777)
            x11_unix_dir = tmp_dir / ".X11-unix"
            x11_unix_dir.mkdir(parents=True, exist_ok=True)
            x11_unix_dir.chmod(0o1777)

        if args.download_apt:
            pkgs = resolve_apt_packages(apt_packages)
            subprocess.run(["apt-get", "download", *pkgs], cwd=debs_dir, check=True)
            for deb in sorted(debs_dir.glob("*.deb")):
                if args.include_wow64 and "i386" in deb.name:
                    continue
                subprocess.run(["dpkg-deb", "-x", str(deb), str(rootfs)], check=True)
                extracted_debs.append(deb.name)

        if args.local_debs is not None:
            for deb in sorted(args.local_debs.resolve(strict=True).glob("*.deb")):
                if args.include_wow64 and "i386" in deb.name:
                    continue
                subprocess.run(["dpkg-deb", "-x", str(deb), str(rootfs)], check=True)
                extracted_debs.append(deb.name)

        staged_wow64_files = []
        wine_unix_drivers = []
        if args.include_wow64:
            staged_wow64_files = stage_wow64_pe(rootfs, args.local_debs, args.download_apt, debs_dir=debs_dir)

        if args.slim_rootfs:
            prune_non_runtime_docs(rootfs)

        created_symlinks = ensure_multiarch_soname_symlinks(rootfs)
        staged_host, staged_guest = stage_thunks(rootfs, host_thunks, guest_thunks, preserve_real_x11=args.include_xwayland)
        created_ld_link = ensure_dynamic_linker_symlink(rootfs)
        created_wine_links = ensure_wine_launcher_symlinks(rootfs)
        created_wine_paths = ensure_wine_paths(rootfs)
        wine_unix_drivers = inspect_wine_unix_drivers(rootfs)

        preseeded_targets = []
        preseeded_disabled_services = 0
        if args.preseed_prefix is not None:
            preseeded_targets, preseeded_disabled_services = stage_preseed_prefix(rootfs, args.preseed_prefix)
            for prefix_rel in preseeded_targets:
                ensure_wine_user_reg_defaults(
                    rootfs / prefix_rel,
                    graphics_drivers=graphics_drivers,
                    virtual_desktop=not args.no_desktop,
                )

        dxvk_tarball_path = args.dxvk_tarball.resolve(strict=True) if args.dxvk_tarball is not None else None
        if dxvk_tarball_path is not None:
            if not dxvk_tarball_path.is_file():
                raise ValueError(f"--dxvk-tarball must be a regular file: {dxvk_tarball_path}")
            if dxvk_tarball_path.stat().st_size == 0:
                raise ValueError(f"--dxvk-tarball must not be empty: {dxvk_tarball_path}")
        if dxvk_tarball_path is None and args.download_dxvk:
            cache_dir = work_dir / "cache"
            cache_dir.mkdir(parents=True, exist_ok=True)
            dxvk_tarball_path = cache_dir / f"dxvk-{DXVK_VERSION}.tar.gz"
            if not dxvk_tarball_path.is_file():
                tmp_fd, tmp_name = tempfile.mkstemp(prefix=f"dxvk-{DXVK_VERSION}-", suffix=".tar.gz.tmp", dir=cache_dir)
                os.close(tmp_fd)
                tmp_dl = Path(tmp_name)
                try:
                    urllib.request.urlretrieve(DXVK_URL, tmp_dl)
                    if not tmp_dl.is_file() or tmp_dl.stat().st_size == 0:
                        raise RuntimeError(f"Downloaded DXVK tarball is empty: {DXVK_URL}")
                    os.replace(tmp_dl, dxvk_tarball_path)
                except BaseException:
                    tmp_dl.unlink(missing_ok=True)
                    raise

        staged_dxvk_dlls = []
        if dxvk_tarball_path is not None:
            staged_dxvk_dlls = stage_dxvk(
                rootfs,
                dxvk_tarball_path,
                preseeded_targets,
                graphics_drivers=graphics_drivers,
                virtual_desktop=not args.no_desktop,
            )

        ensure_wine_zlib_dll(rootfs)
        if args.slim_rootfs and args.preseed_prefix is not None:
            deduped_system32_dlls = dedupe_system32_dlls(rootfs)

        staged_wineserver_wasm64 = None
        if ws_src_resolved is not None:
            ws_dst = rootfs / "usr/local/bin/wineserver-wasm64"
            ws_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ws_src_resolved, ws_dst)
            ws_dst.chmod(0o755)
            staged_wineserver_wasm64 = "usr/local/bin/wineserver-wasm64"

        def stage_file(src_path: Path, rel_dst: str, mode: int) -> str:
            dst_path = rootfs / rel_dst
            dst_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_path, dst_path)
            dst_path.chmod(mode)
            return rel_dst

        def stage_optional_pe(src_arg: Path | None, flag_name: str, rel_dst: str) -> str | None:
            if src_arg is None:
                return None
            resolved = src_arg.resolve(strict=True)
            if not resolved.is_file():
                raise ValueError(f"{flag_name} must be a regular file: {resolved}")
            if resolved.stat().st_size == 0:
                raise ValueError(f"{flag_name} must not be empty: {resolved}")
            return stage_file(resolved, rel_dst, 0o755)

        staged_dxvk_probe = stage_optional_pe(
            args.dxvk_probe, "--dxvk-probe", "tmp/wineprefix/drive_c/dxvk_probe.exe"
        )
        staged_dxvk_present = None
        staged_dxvk_config = None
        if args.dxvk_probe is not None and args.dxvk_present is None:
            staged_dxvk_present = stage_optional_pe(
                args.dxvk_probe, "--dxvk-probe", "tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe"
            )
        if args.dxvk_present is not None:
            staged_dxvk_present = stage_optional_pe(
                args.dxvk_present, "--dxvk-present", "tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe"
            )
        staged_d3d9_triangle = stage_optional_pe(
            args.d3d9_triangle, "--d3d9-triangle", "tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe"
        )
        staged_d3d9_triangle_nodraw = stage_optional_pe(
            args.d3d9_triangle_nodraw,
            "--d3d9-triangle-nodraw",
            "tmp/wineprefix/drive_c/windows/system32/d3d9_triangle_nodraw.exe",
        )
        staged_d3d11_triangle = stage_optional_pe(
            args.d3d11_triangle, "--d3d11-triangle", "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe"
        )
        staged_d3d11_triangle_nodraw = stage_optional_pe(
            args.d3d11_triangle_nodraw,
            "--d3d11-triangle-nodraw",
            "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle_nodraw.exe",
        )
        if args.dxvk_config is not None:
            cfg_src = args.dxvk_config.resolve(strict=True)
            if not cfg_src.is_file():
                raise ValueError(f"--dxvk-config must be a regular file: {cfg_src}")
            staged_dxvk_config = stage_file(cfg_src, "etc/dxvk.conf", 0o644)
        staged_dxvk_runner_profile = None
        if args.dxvk_runner_profile is not None:
            prof_dst = rootfs / "etc/dxvk-runner-profile"
            prof_dst.parent.mkdir(parents=True, exist_ok=True)
            prof_dst.write_text(f"{args.dxvk_runner_profile}\n", encoding="utf-8")
            prof_dst.chmod(0o644)
            staged_dxvk_runner_profile = "etc/dxvk-runner-profile"

        if out_ext4 is not None:
            out_ext4.parent.mkdir(parents=True, exist_ok=True)
            free_bytes = shutil.disk_usage(out_ext4.parent).free
            min_free_override = int(os.environ.get("ASSEMBLE_ROOTFS_MIN_FREE_BYTES", "0") or 0)
            required_bytes = max(min(args.size_mib * 1024 * 1024, 64 * 1024 * 1024), min_free_override)
            if free_bytes < required_bytes:
                raise RuntimeError(
                    f"Insufficient disk space in {out_ext4.parent} for {out_ext4.name}: "
                    f"need {required_bytes} bytes, only {free_bytes} bytes available"
                )
            tmp_dir = rootfs / "tmp"
            tmp_dir.mkdir(parents=True, exist_ok=True)
            for entry in list(tmp_dir.iterdir()):
                if entry.name == "wineprefix":
                    continue
                if entry.name.startswith(".wine-") or entry.name.startswith("wine-"):
                    remove_path_if_exists(entry)
            tmp_dir.chmod(0o1777)
            try:
                subprocess.run(
                    [
                        "mke2fs",
                        "-t",
                        "ext4",
                        "-O",
                        "^metadata_csum",
                        "-E",
                        "root_owner=0:0",
                        "-d",
                        str(rootfs),
                        "-m",
                        "0",
                        "-F",
                        str(out_ext4),
                        f"{args.size_mib}M",
                    ],
                    check=True,
                )
            except BaseException:
                out_ext4.unlink(missing_ok=True)
                raise
            if args.prune_work_after_ext4:
                def _chmod_retry(func, p, _exc_info):
                    try:
                        os.chmod(p, 0o700)
                        func(p)
                    except OSError:
                        pass

                shutil.rmtree(debs_dir, onerror=_chmod_retry)
                shutil.rmtree(rootfs, onerror=_chmod_retry)
    else:
        staged_host = [f"usr/local/lib/fex-emu/HostThunks/{p.name}" for p in host_thunks]
        staged_guest = [f"usr/lib/x86_64-linux-gnu/{guest_thunk_target_name(p.name)}" for p in guest_thunks]
        if args.local_debs is not None and args.local_debs.is_dir():
            extracted_debs = sorted(p.name for p in args.local_debs.glob("*.deb"))
        preseeded_targets = ["tmp/wineprefix"] if args.preseed_prefix is not None else []
        preseeded_disabled_services = 0
        staged_dxvk_dlls = []
        dxvk_tarball_path = args.dxvk_tarball.resolve() if args.dxvk_tarball is not None else None
        staged_wineserver_wasm64 = "usr/local/bin/wineserver-wasm64" if args.wineserver_wasm64 is not None else None
        staged_dxvk_probe = "tmp/wineprefix/drive_c/dxvk_probe.exe" if args.dxvk_probe is not None else None
        staged_dxvk_present = (
            "tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe"
            if (args.dxvk_present is not None or args.dxvk_probe is not None)
            else None
        )
        staged_d3d9_triangle = (
            "tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe"
            if args.d3d9_triangle is not None
            else None
        )
        staged_d3d9_triangle_nodraw = (
            "tmp/wineprefix/drive_c/windows/system32/d3d9_triangle_nodraw.exe"
            if args.d3d9_triangle_nodraw is not None
            else None
        )
        staged_d3d11_triangle = (
            "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe"
            if args.d3d11_triangle is not None
            else None
        )
        staged_d3d11_triangle_nodraw = (
            "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle_nodraw.exe"
            if args.d3d11_triangle_nodraw is not None
            else None
        )
        staged_dxvk_config = "etc/dxvk.conf" if args.dxvk_config is not None else None
        staged_dxvk_runner_profile = (
            "etc/dxvk-runner-profile" if args.dxvk_runner_profile is not None else None
        )
        staged_wow64_files = []
        wine_unix_drivers = []

    preseed_resolved = args.preseed_prefix.resolve() if args.preseed_prefix is not None else None
    preseed_has_kernel32 = bool(
        preseed_resolved and (preseed_resolved / "drive_c/windows/system32/kernel32.dll").is_file()
    )
    preseed_has_notepad = bool(
        preseed_resolved and (preseed_resolved / "drive_c/windows/system32/notepad.exe").is_file()
    )
    sysreg_bytes, sysreg_has_header = inspect_preseed_system_reg(args.preseed_prefix)

    manifest = {
        "schemaVersion": 1,
        "dryRun": args.dry_run,
        "workDir": str(work_dir),
        "rootfsDir": str(rootfs),
        "outputExt4": str(args.output_ext4.resolve()) if args.output_ext4 else None,
        "prunedWorkAfterExt4": bool(args.prune_work_after_ext4 and args.output_ext4 is not None and not args.dry_run),
        "slimRootfs": bool(args.slim_rootfs),
        "dedupedSystem32Dlls": deduped_system32_dlls,
        "sizeMib": args.size_mib,
        "downloadApt": args.download_apt,
        "includeXwayland": args.include_xwayland,
        "includeWow64": bool(args.include_wow64),
        "wow64PeFiles": staged_wow64_files,
        "aptPackages": apt_packages if args.download_apt else [],
        "extractedDebs": extracted_debs,
        "hostThunks": staged_host,
        "guestThunks": staged_guest,
        "dxvkTarball": str(dxvk_tarball_path) if dxvk_tarball_path else None,
        "dxvkDlls": staged_dxvk_dlls,
        "dxvkProbe": staged_dxvk_probe,
        "dxvkPresent": staged_dxvk_present,
        "d3d9Triangle": staged_d3d9_triangle,
        "d3d9TriangleNodraw": staged_d3d9_triangle_nodraw,
        "d3d11Triangle": staged_d3d11_triangle,
        "d3d11TriangleNodraw": staged_d3d11_triangle_nodraw,
        "dxvkConfig": staged_dxvk_config,
        "dxvkRunnerProfile": staged_dxvk_runner_profile,
        "dxvkRunnerProfileValue": args.dxvk_runner_profile,
        "preseedPrefix": str(preseed_resolved) if preseed_resolved else None,
        "preseededTargets": preseeded_targets,
        "preseededDisabledServices": preseeded_disabled_services,
        "preseededHasKernel32": preseed_has_kernel32,
        "preseededHasNotepad": preseed_has_notepad,
        "preseededSystemRegBytes": sysreg_bytes,
        "preseededSystemRegHasHeader": sysreg_has_header,
        "preseededDisableTimestamp": bool(preseed_has_kernel32 and sysreg_has_header),
        "wineserverWasm64": staged_wineserver_wasm64,
        "wineUnixDrivers": wine_unix_drivers,
        "wineFastRun": "usr/local/bin/wine-fast-run",
        "wineDesktopWarm": "usr/local/bin/wine-desktop-warm",
        "wineWaylandRun": "usr/local/bin/wine-wayland-run",
        "wineX11Run": "usr/local/bin/wine-x11-run",
        "shTarget": "/usr/bin/dash",
        "createdAt": datetime.now(timezone.utc).isoformat(),
    }
    manifest_out.parent.mkdir(parents=True, exist_ok=True)
    manifest_payload = json.dumps(manifest, indent=2) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=f".{manifest_out.name}.tmp.", dir=str(manifest_out.parent))
    tmp_manifest = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(manifest_payload)
        os.replace(tmp_manifest, manifest_out)
    except BaseException:
        tmp_manifest.unlink(missing_ok=True)
        raise
    print(json.dumps(manifest))


if __name__ == "__main__":
    main()
