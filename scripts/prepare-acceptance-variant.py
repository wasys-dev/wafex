#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Clone a base ext4 rootfs image and inject Wave 119 acceptance variant files via debugfs.

Examples:
  # D3D9 Negative Test A (--no-draw):
  python3 scripts/prepare-acceptance-variant.py \\
    --base /tmp/w99-wine-d3d9.ext4 --output /tmp/w119-wine-d3d9-nodraw.ext4 \\
    --profile d3d9-triangle --inject /tmp/d3d9-triangle-nodraw.exe --negative

  # D3D11 Negative Test (--no-draw, removing any stale d3d11-triangle.exe):
  python3 scripts/prepare-acceptance-variant.py \\
    --base /tmp/w99-wine-d3d9.ext4 --output /tmp/w119-wine-d11-nodraw.ext4 \\
    --profile d3d11-triangle --inject /tmp/d3d11-triangle-nodraw.exe --negative
"""

import argparse
import fnmatch
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tarfile
import tempfile

PROFILE_DEFAULT_TARGETS = {
    "d3d9-triangle": "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe",
    "d3d9-cube": "/tmp/wineprefix/drive_c/windows/system32/d3d9_cube.exe",
    "d3d11-triangle": "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe",
    "d3d11-cube": "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe",
    "d3d11-scene": "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe",
    "d3d11-minigame": "/tmp/wineprefix/drive_c/windows/system32/d3d11_minigame.exe",
    "wow64-probe": "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe",
    "input-probe": "/tmp/wineprefix/drive_c/windows/system32/input_probe.exe",
    "audio-probe": "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe",
    "startup-split": "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe",
    "vulkan-readback": "/usr/local/bin/vulkan-readback-guest",
}

PROFILE_STALE_HYPHEN_PES = {
    "d3d9-triangle": "/tmp/wineprefix/drive_c/windows/system32/d3d9-triangle.exe",
    "d3d9-cube": "/tmp/wineprefix/drive_c/windows/system32/d3d9-cube.exe",
    "d3d11-triangle": "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe",
    "d3d11-cube": "/tmp/wineprefix/drive_c/windows/system32/d3d11-cube.exe",
    "d3d11-scene": "/tmp/wineprefix/drive_c/windows/system32/d3d11-scene.exe",
    "d3d11-minigame": "/tmp/wineprefix/drive_c/windows/system32/d3d11-minigame.exe",
    "wow64-probe": "/tmp/wineprefix/drive_c/windows/system32/wow64-probe.exe",
    "input-probe": "/tmp/wineprefix/drive_c/windows/system32/input-probe.exe",
    "audio-probe": "/tmp/wineprefix/drive_c/windows/system32/audio-probe.exe",
}

PROFILE_BUILD_SCRIPTS = {
    "d3d9-triangle": ("BUILD_D3D9_SCRIPT", "build-d3d9-triangle.py"),
    "d3d9-cube": ("BUILD_D3D9_CUBE_SCRIPT", "build-d3d9-cube.py"),
    "d3d11-triangle": ("BUILD_D3D11_SCRIPT", "build-d3d11-triangle.py"),
    "d3d11-cube": ("BUILD_D3D11_CUBE_SCRIPT", "build-d3d11-cube.py"),
    "d3d11-scene": ("BUILD_D3D11_SCENE_SCRIPT", "build-d3d11-scene.py"),
    "d3d11-minigame": ("BUILD_D3D11_MINIGAME_SCRIPT", "build-d3d11-minigame.py"),
    "vulkan-readback": ("BUILD_VULKAN_READBACK_SCRIPT", "build-vulkan-readback-guest.py"),
}

FAST_FONTCONFIG_XML = """<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/usr/share/fonts/truetype/dejavu</dir>
  <cachedir>/tmp/fontconfig-cache</cachedir>
  <cachedir>/var/cache/fontconfig</cachedir>
  <rescan><int>3600</int></rescan>
</fontconfig>
"""

WINESERVER_TARGET = "/usr/lib/wine/wineserver64"
WINESERVER_BACKUP = "/usr/lib/wine/wineserver64.x86_64.bak"
WINESERVER_WASM64_TARGET = "/usr/local/bin/wineserver-wasm64"
WAYLAND_GUEST_THUNK_TARGET = "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0"
LIBVULKAN_GUEST_TARGET = "/usr/lib/x86_64-linux-gnu/libvulkan.so.1"
LIBVULKAN_HOST_TARGET = "/usr/local/lib/fex-emu/HostThunks/libvulkan-host.so"
WINE_X11_RUN_TARGET = "/usr/local/bin/wine-x11-run"
GUI_SUBSYSTEM_PROFILES = {"d3d9-triangle", "d3d9-cube", "d3d11-cube", "d3d11-scene", "d3d11-minigame"}
FAST_BOOT_DISABLE_CONHOST_PROFILES = GUI_SUBSYSTEM_PROFILES | {"wow64-probe", "startup-split"}
DXVK_CONF_TARGET = "/etc/dxvk.conf"
DXVK_LOG_LEVEL_TARGET = "/etc/dxvk-log-level"
FEX_TRACE_SPIN_TARGET = "/etc/fex-trace-spin"
FEX_EXPLORER_X11_TRACE_TARGET = "/etc/fex-explorer-x11-trace"
DXVK_LOG_LEVEL_CHOICES = ("none", "error", "warn", "info", "debug")
WOW64_DXVK_CONF = (
    "dxvk.enableStateCache = False\n"
    "dxvk.numCompilerThreads = 1\n"
    "d3d11.enableContextLock = False\n"
)
WINE_USER_REG_TARGET = "/tmp/wineprefix/user.reg"
WINE_SYSTEM_REG_TARGET = "/tmp/wineprefix/system.reg"
WINE_X11_READY_TARGET = "/tmp/wineprefix/.fex-x11-ready"
WINE_UPDATE_TIMESTAMP_TARGET = "/tmp/wineprefix/.update-timestamp"
HEAVY_AUTOSTART_SERVICES = {
    "winedevice",
    "plugplay",
    "spooler",
    "rpcss",
    "schedule",
    "schedsvc",
    "winmgmt",
    "termsrv",
    "wuauserv",
    "bits",
    "cryptsvc",
    "fontcache",
    "msiserver",
    "stisvc",
    "wineusb",
    "mountmgr",
    "eventlog",
    "nsiproxy",
    "wersvc",
    "lanmanserver",
    "lanmanworkstation",
    "themes",
    "windefend",
    "diagtrack",
    "wsearch",
    "dnscache",
    "sharedaccess",
    "winhttpautoproxysvc",
    "dhcp",
    "lmhosts",
    "netprofm",
    "iphlpsvc",
    "winrm",
    "wecsvc",
    "netlogon",
    "browser",
    "seclogon",
    "trkwks",
    "policyagent",
    "netman",
    "rasman",
    "tapisrv",
    "hidserv",
    "tabletinputservice",
    "uxsms",
    "w32time",
    "sens",
    "sppsvc",
    "scardsvr",
    "upnphost",
    "ssdpsrv",
    "webclient",
    "shellhwdetection",
    "nlasvc",
    "wevtsvc",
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
_WINEMENUBUILDER_VAL_RE = re.compile(r'^"winemenubuilder(?:\.exe)?"\s*=', re.IGNORECASE)
ASOUND_CONF_TARGET = "/etc/asound.conf"
AUDIO_ASOUND_CONF = """pcm.!default {
    type hw
    card 0
}
ctl.!default {
    type hw
    card 0
}
"""

WINESERVER_WASM64_WRAPPER = """#!/bin/sh
has_f=0
for a in "$@"; do
  [ "$a" = "-f" ] && has_f=1 && break
done
if [ "$has_f" -eq 0 ]; then
  for _s in /run/user/*/wine/server-*/socket /tmp/.wine-*/server-*/socket; do
    [ -S "$_s" ] && exit 0
  done
  set -- -f "$@"
fi
ws_bin="${WINESERVER_WASM64_BIN:-/usr/local/bin/wineserver-wasm64}"
prefix_dir="${WINEPREFIX:-/tmp/wineprefix}"
tmp_root="${WINESERVER_TMP_ROOT:-/tmp}"
uid_val="$(id -u 2>/dev/null || echo 0)"
expected_wine_dir="$tmp_root/.wine-$uid_val"
if [ -d "$prefix_dir" ] && command -v stat >/dev/null 2>&1; then
  dev_hex="$(stat -c '%D' "$prefix_dir" 2>/dev/null || true)"
  ino_dec="$(stat -c '%i' "$prefix_dir" 2>/dev/null || true)"
  expected_srv=""
  if [ -n "$dev_hex" ] && [ -n "$ino_dec" ]; then
    ino_hex="$(printf '%x' "$ino_dec" 2>/dev/null || true)"
    expected_srv="server-${dev_hex}-${ino_hex}"
    if [ "$has_f" -eq 0 ] && { [ -S "$expected_wine_dir/$expected_srv/socket" ] || [ -S "/run/user/$uid_val/wine/$expected_srv/socket" ]; }; then
      exit 0
    fi
  fi
  "$ws_bin" "$@" &
  ws_pid=$!
  if [ -n "$expected_srv" ]; then
    i=0
    while [ "$i" -lt 200 ]; do
      for sock in "$tmp_root"/.wine-*/server-*/socket "$tmp_root"/wine-*/server-*/socket; do
        if [ -S "$sock" ] || [ -e "$sock" ]; then
          actual_srv_dir="${sock%/socket}"
          actual_wine_dir="${actual_srv_dir%/*}"
          actual_srv_name="${actual_srv_dir##*/}"
          chmod 0700 "$actual_wine_dir" 2>/dev/null || true
          if [ "$actual_wine_dir" != "$expected_wine_dir" ] || [ "$actual_srv_name" != "$expected_srv" ]; then
            mkdir -p "$expected_wine_dir/$expected_srv" 2>/dev/null || true
            chmod 0700 "$expected_wine_dir" "$expected_wine_dir/$expected_srv" 2>/dev/null || true
            ln -f "$sock" "$expected_wine_dir/$expected_srv/socket" 2>/dev/null || \
              ln -sf "$sock" "$expected_wine_dir/$expected_srv/socket" 2>/dev/null || true
            if [ -e "$actual_srv_dir/lock" ]; then
              ln -f "$actual_srv_dir/lock" "$expected_wine_dir/$expected_srv/lock" 2>/dev/null || \
                ln -sf "$actual_srv_dir/lock" "$expected_wine_dir/$expected_srv/lock" 2>/dev/null || true
            fi
          fi
          wait "$ws_pid"
          exit $?
        fi
      done
      if ! kill -0 "$ws_pid" 2>/dev/null; then
        break
      fi
      sleep 0.05 2>/dev/null || sleep 1
      i=$((i + 1))
    done
  fi
  wait "$ws_pid"
  exit $?
fi
exec "$ws_bin" "$@"
"""

FAST_WINE_X11_RUN = """#!/bin/sh
set -eu
export PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}"
unset WAYLAND_DISPLAY
export DISPLAY="${DISPLAY:-:0}"
export WINEDEBUG="${WINEDEBUG:--all}"
export WINE_DISABLE_BOOT="${WINE_DISABLE_BOOT:-1}"
export WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d8,d3d9,d3d10core,d3d11,dxgi=n}"
if [ -f /etc/dxvk.conf ]; then
  export DXVK_CONFIG_FILE="${DXVK_CONFIG_FILE:-/etc/dxvk.conf}"
fi
if [ -f /etc/fonts/fonts.conf ]; then
  export FONTCONFIG_FILE="${FONTCONFIG_FILE:-/etc/fonts/fonts.conf}"
fi
if [ -n "${WINEPREFIX:-}" ] && [ ! -f "$WINEPREFIX/.fex-x11-ready" ] && [ -f "$WINEPREFIX/user.reg" ]; then
  if command -v grep >/dev/null 2>&1 && grep -qx '"Graphics"="x11"' "$WINEPREFIX/user.reg" 2>/dev/null; then
    :
  elif command -v awk >/dev/null 2>&1; then
    tmp_reg="$WINEPREFIX/user.reg.tmp.$$"
    awk -v drv='x11' '
      BEGIN { found_drv = 0; in_drv = 0; replaced = 0 }
      index($0, "[Software\\\\\\\\Wine\\\\\\\\Drivers]") == 1 {
        found_drv = 1; in_drv = 1; print; next
      }
      /^\\[/ {
        if (in_drv && !replaced) {
          printf "\\"Graphics\\"=\\"%s\\"\\n", drv
          replaced = 1
        }
        in_drv = 0; print; next
      }
      /^"Graphics"=/ {
        if (in_drv) {
          printf "\\"Graphics\\"=\\"%s\\"\\n", drv
          replaced = 1
          next
        }
      }
      { print }
      END {
        if (in_drv && !replaced) {
          printf "\\"Graphics\\"=\\"%s\\"\\n", drv
        }
        if (!found_drv) {
          printf "\\n[Software\\\\\\\\Wine\\\\\\\\Drivers]\\n\\"Graphics\\"=\\"%s\\"\\n", drv
        }
      }
    ' "$WINEPREFIX/user.reg" > "$tmp_reg"
    mv -f "$tmp_reg" "$WINEPREFIX/user.reg"
  elif command -v sed >/dev/null 2>&1; then
    tmp_reg="$WINEPREFIX/user.reg.tmp.$$"
    sed 's/^"Graphics"=.*/"Graphics"="x11"/' "$WINEPREFIX/user.reg" > "$tmp_reg"
    mv -f "$tmp_reg" "$WINEPREFIX/user.reg"
  else
    printf '\\n[Software\\Wine\\Drivers]\\n"Graphics"="%s"\\n' 'x11' >> "$WINEPREFIX/user.reg"
  fi
  : > "$WINEPREFIX/.fex-x11-ready" 2>/dev/null || true
fi
exec /usr/local/bin/wine-fast-run "$@"
"""


def build_wine_x11_run_script(
    *,
    profile: str | None = None,
    app_winedebug: str | None = None,
    app_trace_spin: bool = False,
    use_wasm64_wineserver: bool = False,
    disable_conhost: bool = False,
    dxvk_log_level: str | None = None,
) -> str:
    """Build /usr/local/bin/wine-x11-run with profile-specific environment exports."""
    x11_script = FAST_WINE_X11_RUN
    if app_winedebug:
        escaped_wd = app_winedebug.replace("'", "'\"'\"'")
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            f'export WINEDEBUG="${{WINEDEBUG:--all}}"\nif [ "$WINEDEBUG" = "-all" ]; then\n  export WINEDEBUG=\'{escaped_wd}\'\nfi\n',
            1,
        )
    if profile == "audio-probe":
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            'export WINEDEBUG="${WINEDEBUG:--all}"\n'
            'export FEX_ALSA_DEBUG="${FEX_ALSA_DEBUG:-1}"\n'
            'export FEX_TRACE_GUEST_FAULTS="${FEX_TRACE_GUEST_FAULTS:-1}"\n',
            1,
        )
    elif profile == "custom-app":
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            'export WINEDEBUG="${WINEDEBUG:--all}"\n'
            'export FEX_ALSA_MAX_RATE="${FEX_ALSA_MAX_RATE:-44100}"\n'
            'export FEX_ALSA_MIN_PERIOD_US="${FEX_ALSA_MIN_PERIOD_US:-20000}"\n',
            1,
        )
    if app_trace_spin:
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            'export WINEDEBUG="${WINEDEBUG:--all}"\ncase "${1:-}" in *explorer.exe*) export FEX_WASM_TRACE_SPIN=0 ;; *) export FEX_WASM_TRACE_SPIN=1 ;; esac\n',
            1,
        )
    if use_wasm64_wineserver:
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            'export WINEDEBUG="${WINEDEBUG:--all}"\nexport FEX_USE_WASM64_WINESERVER=1\n',
            1,
        )
    if disable_conhost:
        x11_script = x11_script.replace(
            'export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d8,d3d9,d3d10core,d3d11,dxgi=n}"\n',
            'export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d8,d3d9,d3d10core,d3d11,dxgi=n}"\ncase ",${WINEDLLOVERRIDES:-}," in *conhost.exe*) ;; *) export WINEDLLOVERRIDES="${WINEDLLOVERRIDES};conhost.exe=" ;; esac\n',
            1,
        )
    if dxvk_log_level:
        x11_script = x11_script.replace(
            'export WINEDEBUG="${WINEDEBUG:--all}"\n',
            f'export WINEDEBUG="${{WINEDEBUG:--all}}"\nexport DXVK_LOG_LEVEL="${{DXVK_LOG_LEVEL:-{dxvk_log_level}}}"\nexport DXVK_LOG_PATH="${{DXVK_LOG_PATH:-none}}"\n',
            1,
        )
    return x11_script


def set_user_reg_value(reg_text: str, section: str, key: str, value: str) -> str:
    """Ensure <section> has "<key>"="<value>" in user.reg."""
    target_line = f'"{key}"="{value}"'
    lines = reg_text.splitlines()
    out: list[str] = []
    found_sec = False
    in_sec = False
    replaced = False
    key_prefix = f'"{key}"='
    for line in lines:
        if line.startswith(section):
            found_sec = True
            in_sec = True
            out.append(line)
        elif line.startswith("["):
            if in_sec and not replaced:
                out.append(target_line)
                replaced = True
            in_sec = False
            out.append(line)
        elif in_sec and line.startswith(key_prefix):
            if not replaced:
                out.append(target_line)
                replaced = True
        else:
            out.append(line)

    if in_sec and not replaced:
        out.append(target_line)
    if not found_sec:
        if out and out[-1] != "":
            out.append("")
        out.append(section)
        out.append(target_line)
    return "\n".join(out) + "\n"


def set_user_reg_driver(reg_text: str, key: str, value: str) -> str:
    """Ensure [Software\\\\Wine\\\\Drivers] has "<key>"="<value>" in user.reg."""
    return set_user_reg_value(reg_text, "[Software\\\\Wine\\\\Drivers]", key, value)


def set_user_reg_graphics_driver(reg_text: str, driver: str = "x11") -> str:
    """Ensure [Software\\\\Wine\\\\Drivers] has "Graphics"="<driver>" in user.reg."""
    return set_user_reg_driver(reg_text, "Graphics", driver)


def strip_autorun_winemenubuilder_text(reg_text: str) -> tuple[str, int]:
    """Remove winemenubuilder.exe autorun entries from a Wine .reg file."""
    lines = reg_text.splitlines()
    out_lines: list[str] = []
    in_autorun = False
    removed = 0
    for line in lines:
        if line.startswith("["):
            in_autorun = bool(_AUTORUN_SECTION_RE.match(line))
            out_lines.append(line)
            continue
        if in_autorun and (_WINEMENUBUILDER_VAL_RE.match(line) or "winemenubuilder.exe" in line.lower()):
            removed += 1
            continue
        out_lines.append(line)
    if removed == 0:
        return reg_text, 0
    return "\n".join(out_lines) + "\n", removed


DEFAULT_WINEVULKAN_JSON = (
    '{\n'
    '    "file_format_version": "1.0.0",\n'
    '    "ICD": {\n'
    '        "library_path": ".\\\\winevulkan.dll",\n'
    '        "api_version": "1.3.272"\n'
    '    }\n'
    '}\n'
)


def ensure_wow64_vulkan_drivers_text(sys_reg_text: str) -> tuple[str, int]:
    """Ensure Wow6432Node\\Khronos\\Vulkan\\Drivers points at syswow64\\winevulkan.json."""
    lower = sys_reg_text.lower()
    if (
        "[software\\\\wow6432node\\\\khronos\\\\vulkan\\\\drivers]" in lower
        and "syswow64\\\\winevulkan.json" in lower
    ):
        return sys_reg_text, 0
    prefix = "" if (not sys_reg_text or sys_reg_text.endswith("\n")) else "\n"
    addition = (
        f'{prefix}\n'
        '[Software\\\\Wow6432Node\\\\Khronos\\\\Vulkan\\\\Drivers] 1796350528\n'
        '"C:\\\\windows\\\\syswow64\\\\winevulkan.json"=dword:00000000\n'
    )
    return sys_reg_text + addition, 1


_WOW64_AUDIO_COM_CLSIDS = (
    (
        "{BCDE0395-E52F-467C-8E3D-C4579291692E}",
        "MMDeviceEnumerator class",
        "C:\\\\windows\\\\system32\\\\mmdevapi.dll",
    ),
    (
        "{47D4D946-62E8-11CF-93BC-444553540000}",
        "DirectSound Object",
        "C:\\\\windows\\\\system32\\\\dsound.dll",
    ),
    (
        "{3901CC3F-84B5-4FA4-BA35-AA8172B8A09B}",
        "DirectSound 8.0 Object",
        "C:\\\\windows\\\\system32\\\\dsound.dll",
    ),
)


def ensure_wow64_mmdevapi_com_reg(reg_text: str) -> tuple[str, bool]:
    """Ensure Wow6432Node\\CLSID entries for mmdevapi.dll and dsound.dll are registered."""
    lower = reg_text.lower()
    prefix = "" if (not reg_text or reg_text.endswith("\n")) else "\n"
    addition = ""
    for clsid, label, dll_path in _WOW64_AUDIO_COM_CLSIDS:
        clsid_lower = clsid.lower()
        clsid_key = f"[software\\\\classes\\\\wow6432node\\\\clsid\\\\{clsid_lower}]"
        inproc_key = f"[software\\\\classes\\\\wow6432node\\\\clsid\\\\{clsid_lower}\\\\inprocserver32]"
        if clsid_key not in lower:
            addition += (
                f"{prefix}\n"
                f"[Software\\\\Classes\\\\Wow6432Node\\\\CLSID\\\\{clsid}] 1796568152\n"
                f"@=\"{label}\"\n"
            )
            prefix = ""
        if inproc_key not in lower:
            addition += (
                f"{prefix}\n"
                f"[Software\\\\Classes\\\\Wow6432Node\\\\CLSID\\\\{clsid}\\\\InprocServer32] 1796568152\n"
                f"@=\"{dll_path}\"\n"
                "\"ThreadingModel\"=\"Both\"\n"
            )
            prefix = ""
    if not addition:
        return reg_text, False
    return reg_text + addition, True


def disable_heavy_autostart_services_text(sys_reg_text: str) -> tuple[str, int]:
    """Set Start=4 for heavy Wine autostart services and strip winemenubuilder autorun."""
    lines = sys_reg_text.splitlines()
    out_lines: list[str] = []
    in_target_service = False
    in_autorun = False
    rewritten = 0
    for line in lines:
        if line.startswith("["):
            match = _SERVICE_SECTION_RE.match(line)
            in_target_service = bool(match and match.group(1).lower() in HEAVY_AUTOSTART_SERVICES)
            in_autorun = bool(_AUTORUN_SECTION_RE.match(line))
            out_lines.append(line)
            continue
        if in_target_service:
            start_match = _START_AUTO_RE.match(line)
            if start_match:
                out_lines.append(f"{start_match.group(1)}00000004{start_match.group(2)}")
                rewritten += 1
                continue
        if in_autorun and (_WINEMENUBUILDER_VAL_RE.match(line) or "winemenubuilder.exe" in line.lower()):
            rewritten += 1
            continue
        out_lines.append(line)
    if rewritten == 0:
        return sys_reg_text, 0
    return "\n".join(out_lines) + "\n", rewritten


WINE_FONT_REGISTRY_SECTIONS = (
    "[Software\\\\Wine\\\\Fonts\\\\External Fonts]",
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Fonts]",
    "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\Fonts]",
)


def prune_wine_registry_fonts_text(
    reg_text: str, *, minimal_fonts: bool = False
) -> tuple[str, int]:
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
                if minimal_fonts:
                    keep = (
                        low.endswith('dejavu\\\\dejavusans.ttf"')
                        or low.endswith('dejavu\\dejavusans.ttf"')
                    )
                else:
                    keep = (
                        "\\\\truetype\\\\dejavu\\\\" in low
                        or "\\truetype\\dejavu\\" in low
                    )
                if not keep:
                    removed += 1
                    continue
        out_lines.append(line)
    if removed == 0:
        return reg_text, 0
    trailing_nl = "\n" if reg_text.endswith("\n") else ""
    return "\n".join(out_lines) + trailing_nl, removed


SIZE_RE = re.compile(r"\bSize:\s*(\d+)\b")
MODE_RE = re.compile(r"\bMode:\s*([0-7]+)\b")


def normalize_ext4_path(raw: str) -> str:
    cleaned = "/" + raw.strip().lstrip("/")
    parts = [p for p in cleaned.split("/") if p and p != "."]
    if not parts or any(p == ".." for p in parts):
        raise ValueError(f"Invalid ext4 path: {raw!r}")
    return "/" + "/".join(parts)


def find_debugfs() -> str:
    override = os.environ.get("DEBUGFS", "").strip()
    if override:
        if Path(override).is_file() and os.access(override, os.X_OK):
            return override
        raise RuntimeError(f"debugfs not found or not executable: {override}")
    for candidate in (shutil.which("debugfs"), "/usr/sbin/debugfs", "/sbin/debugfs"):
        if candidate and Path(candidate).is_file() and os.access(candidate, os.X_OK):
            return candidate
    raise RuntimeError("debugfs not found in PATH or /usr/sbin/debugfs (install e2fsprogs)")


def validate_pe_file(pe_path: Path, label: str) -> None:
    size = pe_path.stat().st_size
    if size == 0:
        raise ValueError(f"{label} is empty (0 bytes): {pe_path}")
    with pe_path.open("rb") as f:
        magic = f.read(2)
    if magic != b"MZ":
        raise ValueError(f"{label} is corrupted or not a valid PE file (missing MZ header): {pe_path}")


def validate_wineserver_binary(ws_path: Path) -> None:
    size = ws_path.stat().st_size
    if size == 0:
        raise ValueError(f"--wineserver-wasm64 is empty (0 bytes): {ws_path}")
    with ws_path.open("rb") as f:
        magic = f.read(4)
    if magic not in (b"\x00asm", b"\x7fELF"):
        raise ValueError(
            f"--wineserver-wasm64 must be a valid Wasm (\\0asm) or ELF binary: {ws_path}"
        )


def validate_elf_shared_object(so_path: Path, flag: str) -> None:
    size = so_path.stat().st_size
    if size == 0:
        raise ValueError(f"{flag} is empty (0 bytes): {so_path}")
    with so_path.open("rb") as f:
        magic = f.read(4)
    if magic != b"\x7fELF":
        raise ValueError(
            f"{flag} must be a valid ELF shared object (\\x7fELF): {so_path}"
        )


def validate_elf64_shared_object(so_path: Path, flag: str) -> None:
    size = so_path.stat().st_size
    if size == 0:
        raise ValueError(f"{flag} is empty (0 bytes): {so_path}")
    with so_path.open("rb") as f:
        ident = f.read(6)
    if len(ident) < 5 or ident[:4] != b"\x7fELF" or ident[4] != 2:
        raise ValueError(
            f"{flag} must be a valid ELF64 shared object (\\x7fELF class=2): {so_path}"
        )


def validate_wasm_or_elf_binary(bin_path: Path, flag: str) -> None:
    size = bin_path.stat().st_size
    if size == 0:
        raise ValueError(f"{flag} is empty (0 bytes): {bin_path}")
    with bin_path.open("rb") as f:
        magic = f.read(4)
    if magic not in (b"\x00asm", b"\x7fELF"):
        raise ValueError(
            f"{flag} must be a valid Wasm (\\0asm) or ELF binary: {bin_path}"
        )


def resolve_wayland_guest_thunk_auto(repo_root: Path) -> Path:
    """Resolve the newest valid libwayland-client.so.w* ELF shared object under .swarm-tmp."""
    search_dirs: list[Path] = []
    for candidate_dir in (
        repo_root / ".swarm-tmp",
        repo_root.parent / ".swarm-tmp",
        repo_root.parent.parent / ".swarm-tmp",
    ):
        resolved = candidate_dir.resolve()
        if resolved not in search_dirs:
            search_dirs.append(resolved)

    candidates: list[tuple[float, int, str, Path]] = []
    for base_dir in search_dirs:
        if not base_dir.is_dir():
            continue
        for entry in base_dir.glob("libwayland-client.so.w*"):
            if not entry.is_file():
                continue
            try:
                resolved_entry = entry.resolve(strict=True)
                validate_elf_shared_object(resolved_entry, "--wayland-guest-thunk")
                m_wave = re.search(r"\.w(\d+)", entry.name)
                wave_num = int(m_wave.group(1)) if m_wave else -1
                candidates.append((resolved_entry.stat().st_mtime, wave_num, str(resolved_entry), resolved_entry))
            except (OSError, ValueError):
                continue

    if not candidates:
        raise FileNotFoundError(
            "Could not auto-locate a valid libwayland-client.so.w* ELF shared object under .swarm-tmp"
        )
    candidates.sort(key=lambda item: (item[0], item[1], item[2]), reverse=True)
    return candidates[0][3]


def resolve_wow64_debs_auto(repo_root: Path) -> list[Path]:
    """Resolve cached i386 Wine .deb packages (libwine_*_i386.deb / wine*_i386.deb) if present."""
    wow64_deb_override = os.environ.get("PREPARE_VARIANT_WOW64_DEB_DIR", "").strip()
    cand_dirs = (
        (Path(wow64_deb_override),)
        if wow64_deb_override
        else (
            repo_root / ".swarm-tmp/wow64-debs",
            repo_root.parent / ".swarm-tmp/wow64-debs",
            repo_root.parent.parent / ".swarm-tmp/wow64-debs",
            repo_root / ".swarm-tmp/w78-deb-cache/debs",
            repo_root.parent / "w78-deb-cache/debs",
            repo_root.parent / ".swarm-tmp/w78-deb-cache/debs",
            repo_root.parent.parent / ".swarm-tmp/w78-deb-cache/debs",
            repo_root.parent.parent / "w78-deb-cache/debs",
            repo_root.parent / ".swarm-tmp",
            repo_root / ".swarm-tmp",
            Path("/tmp/w132c-wow64-debs"),
            Path("/tmp"),
        )
    )
    for cand_dir in cand_dirs:
        if cand_dir.is_dir():
            found = sorted(
                {
                    p
                    for pattern in ("libwine_*_i386.deb", "wine*_i386.deb")
                    for p in cand_dir.glob(pattern)
                    if p.is_file()
                }
            )
            if found:
                return found
    return []


def extract_wow64_pe_from_debs(deb_paths: list[Path], stage_dir: Path) -> list[tuple[Path, str, str]]:
    """Extract i386-windows Wine PE DLLs/binaries from .deb packages for WoW64 injection."""
    out: list[tuple[Path, str, str]] = []
    seen_names: set[str] = set()
    for idx, deb_path in enumerate(deb_paths):
        extract_root = stage_dir / f"deb-{idx}"
        extract_root.mkdir(parents=True, exist_ok=True)
        extract_root_resolved = extract_root.resolve()
        subprocess.run(["dpkg-deb", "-x", str(deb_path), str(extract_root)], check=True)
        for i386_dir in sorted(extract_root.glob("usr/lib/**/i386-windows")):
            if not i386_dir.is_dir():
                continue
            for item in sorted(i386_dir.iterdir()):
                if item.is_symlink():
                    link_target = os.readlink(item)
                    resolved = (
                        (extract_root / link_target.lstrip("/")).resolve()
                        if os.path.isabs(link_target)
                        else (item.parent / link_target).resolve()
                    )
                    if not resolved.is_relative_to(extract_root_resolved) or not resolved.is_file():
                        continue
                    src_file = resolved
                elif item.is_file():
                    src_file = item
                else:
                    continue
                if item.name in seen_names:
                    continue
                seen_names.add(item.name)
                out.append((src_file, f"/usr/lib/x86_64-linux-gnu/wine/i386-windows/{item.name}", "0100755"))
                out.append((src_file, f"/tmp/wineprefix/drive_c/windows/syswow64/{item.name}", "0100755"))
    return out


def extract_dxvk_x32_from_tarball(tarball_path: Path, stage_dir: Path) -> list[tuple[Path, str, str]]:
    """Extract 32-bit DXVK DLLs (x32/*.dll) from a DXVK tarball for syswow64 injection."""
    x32_dir = stage_dir / "dxvk-x32"
    x32_dir.mkdir(parents=True, exist_ok=True)
    out: list[tuple[Path, str, str]] = []
    seen: set[str] = set()
    with tarfile.open(tarball_path, "r:*") as tf:
        for member in tf.getmembers():
            if not member.isfile():
                continue
            parts = Path(member.name).parts
            if len(parts) >= 2 and parts[-2] == "x32" and parts[-1].lower().endswith(".dll"):
                dll_name = parts[-1]
                if dll_name in seen:
                    continue
                seen.add(dll_name)
                src_fh = tf.extractfile(member)
                if src_fh is None:
                    continue
                dst_file = x32_dir / dll_name
                dst_file.write_bytes(src_fh.read())
                out.append((dst_file, f"/tmp/wineprefix/drive_c/windows/syswow64/{dll_name}", "0100755"))
    return out


def dump_ext4_file(image_path: Path, ext4_path: str, host_dst: Path) -> None:
    res = run_debugfs_read(image_path, f'dump "{ext4_path}" "{host_dst}"')
    if res.returncode != 0 or not host_dst.is_file():
        raise RuntimeError(
            f"debugfs dump {ext4_path} failed: {res.stderr.strip() or res.stdout.strip()}"
        )


def run_debugfs_read(image_path: Path, command: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [find_debugfs(), "-R", command, str(image_path)],
        capture_output=True,
        text=True,
        check=False,
    )


def run_debugfs_write(image_path: Path, commands: list[str]) -> None:
    script = "\n".join(commands) + "\n"
    res = subprocess.run(
        [find_debugfs(), "-w", "-f", "-", str(image_path)],
        input=script,
        capture_output=True,
        text=True,
        check=False,
    )
    err_lines = [
        line.strip()
        for line in res.stderr.splitlines()
        if line.strip() and not line.strip().startswith("debugfs ")
    ]
    fatal_tokens = (
        "could not allocate block",
        "ext2_et_",
        "no space left",
        "no free space in the directory",
        "make_link:",
        "file not found",
        "file exists",
        "permission denied",
        "directory block",
        "usage:",
    )
    fatal_errs = [line for line in err_lines if any(tok in line.lower() for tok in fatal_tokens)]
    if res.returncode != 0 or fatal_errs:
        detail = "; ".join(fatal_errs) if fatal_errs else (res.stderr.strip() or res.stdout.strip())
        raise RuntimeError(f"debugfs -w failed (rc={res.returncode}): {detail}")


def _compute_auto_grow_target_mb(cur_bytes: int, free_inside: int, required_bytes: int) -> int:
    headroom = 64 * 1024 * 1024
    target_bytes = cur_bytes + (required_bytes - free_inside) + headroom
    align = 4 * 1024 * 1024
    return ((target_bytes + align - 1) // align) * 4


def ensure_ext4_capacity(image_path: Path, required_bytes: int, required_inodes: int = 0) -> None:
    """Grow a cloned ext4 image with resize2fs if free blocks or inodes cannot fit requirements."""
    if required_bytes <= 0 and required_inodes <= 0:
        return
    stats = inspect_ext4_free_space(image_path)
    free_inside = int(stats["freeBytesInsideImage"])
    has_free_inodes = "freeInodes" in stats and stats["freeInodes"] is not None
    free_inodes = int(stats["freeInodes"]) if has_free_inodes else 0
    inodes_ok = (required_inodes <= 0) if not has_free_inodes else (free_inodes >= required_inodes)
    if free_inside >= required_bytes and inodes_ok:
        return
    resize2fs = shutil.which("resize2fs") or "/usr/sbin/resize2fs"
    e2fsck = shutil.which("e2fsck") or "/usr/sbin/e2fsck"
    if not (Path(resize2fs).is_file() and Path(e2fsck).is_file()):
        raise RuntimeError(
            f"Insufficient free space/inodes inside ext4 image {image_path}: "
            f"need {required_bytes} bytes / {required_inodes} inodes, "
            f"only {free_inside} bytes / {free_inodes} inodes free (and resize2fs/e2fsck not found)"
        )
    cur_bytes = image_path.stat().st_size
    effective_required = max(
        required_bytes,
        free_inside + max(0, required_inodes - free_inodes) * 16384,
    )
    target_mb = _compute_auto_grow_target_mb(cur_bytes, free_inside, effective_required)
    grow_bytes = max(0, target_mb * 1024 * 1024 - cur_bytes)
    host_free = shutil.disk_usage(image_path.parent).free
    if host_free < grow_bytes:
        raise RuntimeError(
            f"Insufficient host disk space in {image_path.parent} to grow {image_path}: "
            f"need {grow_bytes} extra bytes, only {host_free} bytes available"
        )
    fsck_res = subprocess.run([e2fsck, "-f", "-p", str(image_path)], capture_output=True, text=True, check=False)
    if fsck_res.returncode not in (0, 1):
        raise RuntimeError(f"e2fsck failed (rc={fsck_res.returncode}): {fsck_res.stderr.strip() or fsck_res.stdout.strip()}")
    resize_res = subprocess.run([resize2fs, str(image_path), f"{target_mb}M"], capture_output=True, text=True, check=False)
    if resize_res.returncode != 0:
        raise RuntimeError(
            f"resize2fs failed (rc={resize_res.returncode}): {resize_res.stderr.strip() or resize_res.stdout.strip()}"
        )


def ext4_path_exists(image_path: Path, ext4_path: str) -> bool:
    res = run_debugfs_read(image_path, f'stat "{ext4_path}"')
    return res.returncode == 0 and "Inode:" in res.stdout


def inspect_ext4_free_space(
    image_path: Path,
    required_bytes: int = 0,
    required_inodes: int = 0,
    allow_auto_grow: bool = False,
    host_free_bytes: int | None = None,
) -> dict:
    """Inspect ext4 superblock free blocks/inodes via debugfs stats and validate headroom."""
    res = run_debugfs_read(image_path, "stats")
    if res.returncode != 0:
        raise RuntimeError(
            f"debugfs stats failed on {image_path}: {res.stderr.strip() or res.stdout.strip()}"
        )
    out = res.stdout
    free_blocks_m = re.search(r"^Free blocks:\s*(\d+)", out, re.MULTILINE)
    free_inodes_m = re.search(r"^Free inodes:\s*(\d+)", out, re.MULTILINE)
    block_size_m = re.search(r"^Block size:\s*(\d+)", out, re.MULTILINE)
    if not (free_blocks_m and free_inodes_m and block_size_m):
        raise RuntimeError(f"Unable to parse debugfs stats output for {image_path}")
    free_blocks = int(free_blocks_m.group(1))
    free_inodes = int(free_inodes_m.group(1))
    block_size = int(block_size_m.group(1))
    free_bytes = free_blocks * block_size
    auto_grow_required = False
    auto_grow_bytes = 0
    if free_bytes < required_bytes:
        if not allow_auto_grow:
            raise RuntimeError(
                f"Insufficient free space inside ext4 image {image_path}: "
                f"need {required_bytes} bytes, only {free_bytes} bytes free ({free_blocks} blocks * {block_size})"
            )
        resize2fs = shutil.which("resize2fs") or "/usr/sbin/resize2fs"
        e2fsck = shutil.which("e2fsck") or "/usr/sbin/e2fsck"
        if not (Path(resize2fs).is_file() and Path(e2fsck).is_file()):
            raise RuntimeError(
                f"Insufficient free space inside ext4 image {image_path}: "
                f"need {required_bytes} bytes, only {free_bytes} bytes free (and resize2fs/e2fsck not found)"
            )
        cur_bytes = image_path.stat().st_size
        target_mb = _compute_auto_grow_target_mb(cur_bytes, free_bytes, required_bytes)
        target_bytes = target_mb * 1024 * 1024
        auto_grow_bytes = max(0, target_bytes - cur_bytes)
        if host_free_bytes is not None and host_free_bytes < target_bytes:
            raise RuntimeError(
                f"Insufficient host disk space for auto-grow of {image_path}: "
                f"need {target_bytes} bytes, only {host_free_bytes} bytes available"
            )
        auto_grow_required = True
    if free_inodes < required_inodes and not auto_grow_required:
        raise RuntimeError(
            f"Insufficient free inodes inside ext4 image {image_path}: "
            f"need {required_inodes}, only {free_inodes} free"
        )
    return {
        "freeBlocks": free_blocks,
        "freeInodes": free_inodes,
        "blockSize": block_size,
        "freeBytesInsideImage": free_bytes,
        "requiredInjectionBytes": required_bytes,
        "requiredInodes": required_inodes,
        "autoGrowRequired": auto_grow_required,
        "autoGrowBytes": auto_grow_bytes,
        "ok": True,
    }


def ensure_ext4_parents(image_path: Path, ext4_path: str) -> None:
    parts = ext4_path.strip("/").split("/")[:-1]
    cur = ""
    missing_dirs = []
    for part in parts:
        cur = f"{cur}/{part}"
        if not ext4_path_exists(image_path, cur):
            missing_dirs.append(cur)
    if missing_dirs:
        run_debugfs_write(image_path, [f'mkdir "{d}"' for d in missing_dirs])


def ensure_ext4_dir(image_path: Path, ext4_dir: str, mode_octal: str = "041777") -> None:
    """Create ext4 directory (and missing parents) if absent and ensure its mode."""
    ensure_ext4_parents(image_path, ext4_dir)
    cmds = []
    if not ext4_path_exists(image_path, ext4_dir):
        cmds.append(f'mkdir "{ext4_dir}"')
    cmds.append(f'set_inode_field "{ext4_dir}" mode {mode_octal}')
    run_debugfs_write(image_path, cmds)


DEJAVU_FONT_DIR_EXT4 = "/usr/share/fonts/truetype/dejavu"
MINIMAL_FONT_KEEP = "DejaVuSans.ttf"


def list_ext4_font_files(image_path: Path, font_dir_ext4: str = DEJAVU_FONT_DIR_EXT4) -> list[str]:
    if not ext4_path_exists(image_path, font_dir_ext4):
        return []
    ls_res = run_debugfs_read(image_path, f"ls -l {font_dir_ext4}")
    if ls_res.returncode != 0:
        return []
    font_names: list[str] = []
    for line in ls_res.stdout.splitlines():
        parts = line.split()
        if not parts:
            continue
        name = parts[-1]
        if name in (".", ".."):
            continue
        if name.lower().endswith((".ttf", ".otf", ".ttc")):
            font_names.append(name)
    return font_names


def prune_minimal_fonts(image_path: Path, font_dir_ext4: str = DEJAVU_FONT_DIR_EXT4) -> list[dict]:
    """Remove all font files in font_dir_ext4 except DejaVuSans.ttf."""
    removed: list[dict] = []
    for name in list_ext4_font_files(image_path, font_dir_ext4):
        if name != MINIMAL_FONT_KEEP:
            removed.append(remove_and_verify_file(image_path, f"{font_dir_ext4}/{name}"))
    return removed


def prebuild_fontconfig_cache(image_path: Path, work_tmp: Path) -> list[Path]:
    """Pre-generate binary fontconfig cache for /usr/share/fonts/truetype/dejavu."""
    fc_cache_bin = shutil.which("fc-cache")
    if not fc_cache_bin:
        return []
    font_dir_ext4 = DEJAVU_FONT_DIR_EXT4
    font_names = list_ext4_font_files(image_path, font_dir_ext4)
    if not font_names:
        return []

    dir_mtime_ns: int | None = None
    stat_res = run_debugfs_read(image_path, f"stat {font_dir_ext4}")
    if stat_res.returncode == 0:
        m = re.search(r"mtime:\s*0x([0-9a-fA-F]+)(?::([0-9a-fA-F]+))?", stat_res.stdout)
        if m:
            sec = int(m.group(1), 16)
            extra = int(m.group(2), 16) if m.group(2) else 0
            # ext4 encodes (nsec << 2) | epoch_bits in the 32-bit mtime_extra field.
            nsec = (extra >> 2) & 0x3FFFFFFF
            if nsec >= 1_000_000_000:
                nsec = 0
            dir_mtime_ns = sec * 1_000_000_000 + nsec

    sysroot = work_tmp / "fc-sysroot"
    sysroot_etc = sysroot / "etc" / "fonts"
    sysroot_fonts = sysroot / "usr" / "share" / "fonts" / "truetype" / "dejavu"
    sysroot_cache = sysroot / "tmp" / "fontconfig-cache"
    sysroot_etc.mkdir(parents=True, exist_ok=True)
    sysroot_fonts.mkdir(parents=True, exist_ok=True)
    sysroot_cache.mkdir(parents=True, exist_ok=True)
    (sysroot_etc / "fonts.conf").write_text(FAST_FONTCONFIG_XML, encoding="utf-8")

    for name in font_names:
        dump_ext4_file(image_path, f"{font_dir_ext4}/{name}", sysroot_fonts / name)
    if dir_mtime_ns is not None:
        os.utime(sysroot_fonts, ns=(dir_mtime_ns, dir_mtime_ns))

    env = os.environ.copy()
    env["FONTCONFIG_FILE"] = "/etc/fonts/fonts.conf"
    env["FONTCONFIG_PATH"] = "/etc/fonts"
    res = subprocess.run(
        [fc_cache_bin, "-y", str(sysroot), "-f"],
        capture_output=True,
        text=True,
        env=env,
    )
    if res.returncode != 0:
        return []
    return sorted(p for p in sysroot_cache.iterdir() if p.is_file())


def write_and_verify_file(image_path: Path, local_src: Path, ext4_dst: str, mode_octal: str) -> dict:
    expected_size = local_src.stat().st_size
    ensure_ext4_parents(image_path, ext4_dst)

    cmds = []
    if ext4_path_exists(image_path, ext4_dst):
        cmds.append(f'rm "{ext4_dst}"')
    cmds.append(f'write "{local_src}" "{ext4_dst}"')
    cmds.append(f'set_inode_field "{ext4_dst}" mode {mode_octal}')
    run_debugfs_write(image_path, cmds)

    stat_res = run_debugfs_read(image_path, f'stat "{ext4_dst}"')
    if stat_res.returncode != 0 or "Inode:" not in stat_res.stdout:
        raise RuntimeError(
            f"Verification failed: stat {ext4_dst} failed: {stat_res.stderr.strip() or stat_res.stdout.strip()}"
        )
    if "Type: regular" not in stat_res.stdout:
        raise RuntimeError(f"Verification failed: {ext4_dst} is not a regular file:\n{stat_res.stdout}")

    size_match = SIZE_RE.search(stat_res.stdout)
    actual_size = int(size_match.group(1)) if size_match else -1
    if actual_size != expected_size:
        raise RuntimeError(
            f"Verification failed: {ext4_dst} size mismatch (expected {expected_size}, got {actual_size})"
        )

    mode_match = MODE_RE.search(stat_res.stdout)
    actual_mode = mode_match.group(1) if mode_match else ""
    return {
        "ext4Path": ext4_dst,
        "sourcePath": str(local_src),
        "sizeBytes": actual_size,
        "mode": actual_mode,
        "verified": True,
    }


def remove_and_verify_file(image_path: Path, ext4_path: str) -> dict:
    existed = ext4_path_exists(image_path, ext4_path)
    if existed:
        run_debugfs_write(image_path, [f'rm "{ext4_path}"'])
        if ext4_path_exists(image_path, ext4_path):
            raise RuntimeError(f"Verification failed: {ext4_path} still exists after rm")
    return {
        "ext4Path": ext4_path,
        "removed": existed,
        "verifiedAbsent": True,
    }


def parse_inject_dir_spec(spec: str) -> tuple[Path, str]:
    if ":" not in spec:
        raise ValueError(f"--inject-dir must be HOST_DIR:EXT4_DIR, got: {spec!r}")
    src_raw, dst_raw = spec.rsplit(":", 1)
    if not src_raw.strip():
        raise ValueError(f"--inject-dir source directory must not be empty: {spec!r}")
    dst_dir = normalize_ext4_path(dst_raw)
    raw_path = Path(src_raw)
    if not raw_path.exists():
        raise FileNotFoundError(f"--inject-dir source not found: {src_raw}")
    src_dir = raw_path.resolve(strict=True)
    if not src_dir.is_dir():
        raise ValueError(f"--inject-dir source must be a directory: {src_dir}")
    return src_dir, dst_dir


def _is_excluded_name(name: str, excludes: list[str]) -> bool:
    return any(fnmatch.fnmatch(name, pat) for pat in excludes)


def collect_inject_dir_entries(
    host_dir: Path, ext4_dir: str, excludes: list[str]
) -> tuple[list[str], list[tuple[Path, str, str]], int]:
    """Walk host_dir and return (ext4_dirs, [(src_file, dst_ext4, mode)], total_bytes)."""
    ext4_root = ext4_dir.rstrip("/") or "/"
    dirs_to_create: list[str] = [ext4_root]
    files: list[tuple[Path, str, str]] = []
    total_bytes = 0
    for root, dirnames, filenames in os.walk(host_dir):
        dirnames[:] = sorted(d for d in dirnames if not _is_excluded_name(d, excludes))
        rel_root = Path(root).relative_to(host_dir)
        cur_ext4 = ext4_root if rel_root == Path(".") else f"{ext4_root}/{rel_root.as_posix()}"
        for d in dirnames:
            dirs_to_create.append(f"{cur_ext4}/{d}")
        for fname in sorted(filenames):
            if _is_excluded_name(fname, excludes):
                continue
            src_file = Path(root) / fname
            if not src_file.is_file():
                continue
            mode = "0100755" if os.access(src_file, os.X_OK) else "0100644"
            files.append((src_file, f"{cur_ext4}/{fname}", mode))
            total_bytes += src_file.stat().st_size
    return dirs_to_create, files, total_bytes


def write_dir_entries_batched(
    image_path: Path, dirs: list[str], files: list[tuple[Path, str, str]]
) -> list[dict]:
    """Batch-create directories and write files into ext4 via debugfs -w."""
    existing_dirs: set[str] = set()
    new_dirs: list[str] = []
    if dirs:
        root_dir = dirs[0]
        ensure_ext4_dir(image_path, root_dir, "040755")
        existing_dirs.add(root_dir)
        for d in dirs[1:]:
            if ext4_path_exists(image_path, d):
                existing_dirs.add(d)
            else:
                new_dirs.append(d)
    mkdir_cmds: list[str] = []
    for d in new_dirs:
        mkdir_cmds.append(f'mkdir "{d}"')
        mkdir_cmds.append(f'set_inode_field "{d}" mode 040755')
        mkdir_cmds.append(f'set_inode_field "{d}" uid 0')
        mkdir_cmds.append(f'set_inode_field "{d}" gid 0')
    for idx in range(0, len(mkdir_cmds), 200):
        run_debugfs_write(image_path, mkdir_cmds[idx : idx + 200])

    existing_files_by_dir: dict[str, set[str]] = {}
    for d in existing_dirs:
        ls_res = run_debugfs_read(image_path, f'ls -l "{d}"')
        names: set[str] = set()
        if ls_res.returncode == 0:
            for line in ls_res.stdout.splitlines():
                parts = line.strip().split()
                if parts and parts[-1] not in (".", ".."):
                    names.add(parts[-1])
        existing_files_by_dir[d] = names

    write_cmds: list[str] = []
    entries: list[dict] = []
    for src_p, dst_p, mode_octal in files:
        parent_ext4 = dst_p.rsplit("/", 1)[0] or "/"
        fname = dst_p.rsplit("/", 1)[-1]
        if fname in existing_files_by_dir.get(parent_ext4, ()):
            write_cmds.append(f'rm "{dst_p}"')
        write_cmds.append(f'write "{src_p}" "{dst_p}"')
        write_cmds.append(f'set_inode_field "{dst_p}" mode {mode_octal}')
        write_cmds.append(f'set_inode_field "{dst_p}" uid 0')
        write_cmds.append(f'set_inode_field "{dst_p}" gid 0')
        entries.append({"ext4Path": dst_p, "mode": mode_octal, "size": src_p.stat().st_size, "batched": True})
    for idx in range(0, len(write_cmds), 200):
        run_debugfs_write(image_path, write_cmds[idx : idx + 200])
    return entries


def parse_inject_spec(spec: str, profile: str | None = None) -> tuple[Path, str]:
    if ":" in spec:
        src_raw, dst_raw = spec.rsplit(":", 1)
        dst_path = normalize_ext4_path(dst_raw)
    elif profile in PROFILE_DEFAULT_TARGETS:
        src_raw = spec
        dst_path = PROFILE_DEFAULT_TARGETS[profile]
    else:
        raise ValueError(
            f"--inject must be SRC:EXT4_DST (or bare SRC when --profile is set), got: {spec!r}"
        )
    if not src_raw.strip():
        raise ValueError(f"--inject source path must not be empty: {spec!r}")
    raw_path = Path(src_raw)
    if not raw_path.exists():
        raise FileNotFoundError(f"--inject source not found: {src_raw}")
    src_path = raw_path.resolve(strict=True)
    if not src_path.is_file():
        raise ValueError(f"--inject source must be a regular file: {src_path}")
    return src_path, dst_path


def build_profile_pe(
    profile: str,
    work_tmp: Path,
    no_draw: bool = False,
    dry_run: bool = False,
    extra_args: list[str] | None = None,
) -> tuple[Path, dict]:
    env_key, script_name = PROFILE_BUILD_SCRIPTS[profile]
    override = os.environ.get(env_key, "").strip()
    builder = Path(override).resolve() if override else (Path(__file__).resolve().parent / script_name)
    if not builder.is_file():
        raise FileNotFoundError(f"Builder script for {profile} not found: {builder}")

    suffix = "-nodraw" if no_draw else ""
    ext = "" if profile == "vulkan-readback" else ".exe"
    exe_path = work_tmp / f"{profile}{suffix}{ext}"
    manifest_path = work_tmp / f"{profile}{suffix}.json"
    cmd = [
        "python3",
        str(builder),
        "--output",
        str(exe_path),
        "--manifest-out",
        str(manifest_path),
    ]
    if no_draw:
        cmd.append("--no-draw")
    if dry_run:
        cmd.append("--dry-run")
    if extra_args:
        cmd.extend(extra_args)
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    if not dry_run:
        if profile == "vulkan-readback":
            raw_elf = exe_path.read_bytes()
            if len(raw_elf) < 20 or raw_elf[:4] != b"\x7fELF":
                raise RuntimeError(f"Built vulkan-readback binary is not an ELF: {exe_path}")
        else:
            validate_pe_file(exe_path, f"built {profile}{suffix} PE")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if no_draw and not manifest.get("noDraw"):
        raise RuntimeError(f"Builder manifest for {profile} did not confirm noDraw=true: {manifest_path}")
    return exe_path, manifest


def build_negative_pe(
    profile: str,
    work_tmp: Path,
    dry_run: bool = False,
    extra_args: list[str] | None = None,
) -> tuple[Path, dict]:
    return build_profile_pe(profile, work_tmp, no_draw=True, dry_run=dry_run, extra_args=extra_args)


def build_external_input_probe(work_tmp: Path, dry_run: bool = False) -> tuple[Path, dict]:
    override = os.environ.get("BUILD_INPUT_PROBE_SCRIPT", "").strip()
    builder = Path(override).resolve() if override else (Path(__file__).resolve().parent / "build-input-probe.py")
    if not builder.is_file():
        raise FileNotFoundError(f"Builder script for input-probe not found: {builder}")

    exe_path = work_tmp / "input_probe.exe"
    manifest_path = work_tmp / "input_probe.json"
    cmd = [
        "python3",
        str(builder),
        "--output",
        str(exe_path),
        "--external",
        "--manifest-out",
        str(manifest_path),
    ]
    if dry_run:
        cmd.append("--dry-run")
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    if not dry_run:
        validate_pe_file(exe_path, "built input-probe --external PE")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not manifest.get("external"):
        raise RuntimeError(f"Builder manifest for input-probe did not confirm external=true: {manifest_path}")
    return exe_path, manifest


def build_audio_probe(
    work_tmp: Path, subsystem: str = "console", dry_run: bool = False
) -> tuple[Path, dict]:
    override = os.environ.get("BUILD_AUDIO_PROBE_SCRIPT", "").strip()
    builder = Path(override).resolve() if override else (Path(__file__).resolve().parent / "build-audio-probe.py")
    if not builder.is_file():
        raise FileNotFoundError(f"Builder script for audio-probe not found: {builder}")

    exe_path = work_tmp / "audio_probe.exe"
    manifest_path = work_tmp / "audio_probe.json"
    cmd = [
        "python3",
        str(builder),
        "--output",
        str(exe_path),
        "--manifest-out",
        str(manifest_path),
    ]
    if subsystem != "console":
        cmd.extend(["--subsystem", subsystem])
    if dry_run:
        cmd.append("--dry-run")
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    if not dry_run:
        validate_pe_file(exe_path, "built audio-probe PE")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    return exe_path, manifest


def build_wow64_probe(
    work_tmp: Path,
    mode: str = "d3d11",
    subsystem: str = "console",
    dry_run: bool = False,
    thread_diag: bool = False,
) -> tuple[Path, dict]:
    override = os.environ.get("BUILD_WOW64_PROBE_SCRIPT", "").strip()
    builder = Path(override).resolve() if override else (Path(__file__).resolve().parent / "build-wow64-probe.py")
    if not builder.is_file():
        raise FileNotFoundError(f"Builder script for wow64-probe not found: {builder}")

    exe_path = work_tmp / "wow64_probe.exe"
    manifest_path = work_tmp / "wow64_probe.json"
    cmd = [
        "python3",
        str(builder),
        "--output",
        str(exe_path),
        "--manifest-out",
        str(manifest_path),
    ]
    if mode in ("gui", "d3d9", "d3d11", "d3d9-draw", "d3d11-draw"):
        cmd.append(f"--{mode}")
    if thread_diag:
        cmd.append("--thread-diag")
    if subsystem != "console":
        cmd.extend(["--subsystem", subsystem])
    if dry_run:
        cmd.append("--dry-run")
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    if not dry_run:
        validate_pe_file(exe_path, f"built wow64-probe ({mode}) PE")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    return exe_path, manifest


def build_startup_split_probe(
    work_tmp: Path,
    win_subsystem: str = "console",
    user32_mode: str = "static",
    dry_run: bool = False,
) -> tuple[Path, Path, dict]:
    override = os.environ.get("BUILD_STARTUP_SPLIT_SCRIPT", "").strip()
    builder = Path(override).resolve() if override else (Path(__file__).resolve().parent / "build-startup-split-probe.py")
    if not builder.is_file():
        raise FileNotFoundError(f"Builder script for startup-split not found: {builder}")

    out_dir = work_tmp / "startup-split"
    noop_path = out_dir / "pe_noop.exe"
    win_path = out_dir / "pe_win.exe"
    manifest_path = work_tmp / "startup-split.json"
    cmd = [
        "python3",
        str(builder),
        "--output-dir",
        str(out_dir),
        "--manifest-out",
        str(manifest_path),
        "--win-subsystem",
        win_subsystem,
    ]
    if user32_mode != "static":
        cmd.extend(["--user32-mode", user32_mode])
    if dry_run:
        cmd.append("--dry-run")
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    if not dry_run:
        validate_pe_file(noop_path, "built startup-split pe_noop.exe")
        validate_pe_file(win_path, "built startup-split pe_win.exe")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    return noop_path, win_path, manifest


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Clone a base ext4 image and inject Wave 119 PE / runner-profile overrides via debugfs.",
        epilog=(
            "D3D11 negative example: "
            "--base /tmp/base.ext4 --output /tmp/d11-nodraw.ext4 "
            "--profile d3d11-triangle --negative no-draw"
        ),
    )
    parser.add_argument("--base", type=Path, required=True, help="Base ext4 image path (never modified).")
    parser.add_argument("--output", type=Path, required=True, help="Output cloned ext4 image path.")
    parser.add_argument(
        "--profile",
        choices=sorted(set(PROFILE_DEFAULT_TARGETS.keys()) | {"custom-app"}),
        help="Optional /etc/dxvk-runner-profile value to write.",
    )
    parser.add_argument("--custom-pe", help="Guest PE path for --profile custom-app (/etc/dxvk-runner-custom-pe).")
    parser.add_argument("--custom-cwd", help="Guest working directory for --profile custom-app (/etc/dxvk-runner-custom-cwd).")
    parser.add_argument(
        "--custom-arg",
        action="append",
        default=[],
        help="Argument for --profile custom-app (repeatable, written to /etc/dxvk-runner-custom-args).",
    )
    parser.add_argument(
        "--custom-env",
        action="append",
        default=[],
        help="KEY=VAL env var for --profile custom-app (repeatable, written to /etc/dxvk-runner-custom-env).",
    )
    parser.add_argument(
        "--inject-dir",
        action="append",
        default=[],
        help="HOST_DIR:EXT4_DIR recursive directory injection (repeatable).",
    )
    parser.add_argument(
        "--inject-dir-exclude",
        action="append",
        default=[],
        help="Basename or fnmatch glob pattern to exclude from --inject-dir (repeatable).",
    )
    parser.add_argument("--inject-pe", type=Path, help="Optional Win64 PE executable to inject.")
    parser.add_argument(
        "--target-path",
        help="Target ext4 path for --inject-pe (defaults from --profile if omitted).",
    )
    parser.add_argument(
        "--inject",
        action="append",
        default=[],
        help="SRC:EXT4_DST file injection, or bare SRC defaulting to --profile target (repeatable).",
    )
    parser.add_argument(
        "--remove",
        action="append",
        default=[],
        help="Ext4 file path to remove if present (repeatable).",
    )
    parser.add_argument(
        "--negative",
        nargs="?",
        const="no-draw",
        default=None,
        choices=("no-draw",),
        help="Mark variant as a negative (--no-draw) test, auto-build --no-draw PE if none injected, and remove stale hyphenated PE.",
    )
    parser.add_argument(
        "--no-draw",
        action="store_true",
        help="Shorthand alias for --negative no-draw.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Plan variant removals/injections and emit JSON summary without cloning --base or writing --output.",
    )
    parser.add_argument(
        "--fast-fontconfig",
        action="store_true",
        help="Write minimal /etc/fonts/fonts.conf to eliminate per-process fontconfig XML scan overhead.",
    )
    parser.add_argument(
        "--minimal-fonts",
        action="store_true",
        help="Keep only DejaVuSans.ttf in /usr/share/fonts/truetype/dejavu and rebuild fontconfig cache for it.",
    )
    parser.add_argument(
        "--no-minimal-fonts",
        action="store_true",
        help="Disable automatic --minimal-fonts pruning when --fast-boot is used.",
    )
    parser.add_argument(
        "--disable-conhost",
        action="store_true",
        help="Append conhost.exe= to WINEDLLOVERRIDES in wine-x11-run (auto-enabled with --fast-boot for WINDOWS_GUI profiles).",
    )
    parser.add_argument(
        "--fast-wine-x11",
        action="store_true",
        help="Inject optimized /usr/local/bin/wine-x11-run (no 1-byte read() spin) and pre-set Graphics=x11 in /tmp/wineprefix/user.reg.",
    )
    parser.add_argument(
        "--fast-boot",
        action="store_true",
        help="Enable both --fast-fontconfig and --fast-wine-x11 for fast Wine/X11 startup.",
    )
    parser.add_argument(
        "--app-winedebug",
        default=None,
        help="Override WINEDEBUG in wine-x11-run when WINEDEBUG is '-all' (leaves explorer's '-all,trace+explorer' untouched).",
    )
    parser.add_argument(
        "--app-trace-spin",
        action="store_true",
        help="Inject export FEX_WASM_TRACE_SPIN=\"${FEX_WASM_TRACE_SPIN:-1}\" into /usr/local/bin/wine-x11-run.",
    )
    parser.add_argument(
        "--explorer-x11-trace",
        action="store_true",
        help="Stage /etc/fex-explorer-x11-trace (1) so dxvk-guest-runner enables opt-in explorer x11drv_init tracing.",
    )
    parser.add_argument(
        "--runner-timeout",
        type=int,
        default=None,
        help="Optional guest runner timeout in seconds (60..7200) written to /etc/dxvk-runner-timeout.",
    )
    parser.add_argument(
        "--dxvk-log-level",
        choices=DXVK_LOG_LEVEL_CHOICES,
        default=None,
        help="Optional DXVK_LOG_LEVEL (none|error|warn|info|debug) written to /etc/dxvk-log-level and exported in wine-x11-run.",
    )
    parser.add_argument(
        "--wineserver-wasm64",
        type=Path,
        help="Inject replacement wineserver64 (Wasm \\0asm or ELF) after backing up existing /usr/lib/wine/wineserver64.",
    )
    parser.add_argument(
        "--wayland-guest-thunk",
        type=str,
        default=None,
        help="Optional guest Wayland thunk .so (or 'auto' for newest ../.swarm-tmp/libwayland-client.so.w*) to replace /usr/lib/x86_64-linux-gnu/libwayland-client.so.0 (mode 0755).",
    )
    parser.add_argument(
        "--libvulkan-guest",
        type=Path,
        default=None,
        help=f"Optional guest libvulkan.so.1 (ELF64) to inject at {LIBVULKAN_GUEST_TARGET} (mode 0755).",
    )
    parser.add_argument(
        "--libvulkan-host",
        type=Path,
        default=None,
        help=f"Optional host libvulkan-host.so (Wasm \\0asm or ELF) to inject at {LIBVULKAN_HOST_TARGET} (mode 0755).",
    )
    parser.add_argument(
        "--wow64-deb",
        type=str,
        action="append",
        default=[],
        help="Extract i386-windows Wine PE DLLs from .deb (or 'auto' for cached libwine_*_i386.deb / wine*_i386.deb) and inject into i386-windows and syswow64 (repeatable).",
    )
    parser.add_argument(
        "--include-wow64",
        action="store_true",
        help="Enable WoW64 32-bit DLL injection (auto-detects libwine_*_i386.deb and dxvk-2.4.1.tar.gz x32/*.dll if omitted).",
    )
    parser.add_argument(
        "--wow64-mode",
        choices=("console", "gui", "d3d9", "d3d11", "d3d9-draw", "d3d11-draw"),
        default="d3d11",
        help="Mode for auto-built wow64_probe.exe when --profile wow64-probe is used without --inject (default: d3d11).",
    )
    parser.add_argument(
        "--wow64-d3d11-thread-diag",
        action="store_true",
        help="Pass --thread-diag to build-wow64-probe.py for pre-D3D11CreateDevice CreateThread+TEB/PEB diagnostics.",
    )
    parser.add_argument(
        "--win-subsystem",
        choices=("console", "windows"),
        default="console",
        help="PE subsystem for pe_win.exe when --profile startup-split is used without --inject (default: console).",
    )
    parser.add_argument(
        "--startup-split-user32-mode",
        choices=("static", "loadlibrary"),
        default="static",
        help="How pe_win.exe links user32.dll when --profile startup-split is used without --inject (default: static).",
    )
    parser.add_argument(
        "--app-subsystem",
        choices=("console", "windows"),
        default="console",
        help="PE subsystem for auto-built d3d9-cube, d3d11-cube, d3d11-scene, audio-probe, or wow64-probe (default: console).",
    )
    parser.add_argument(
        "--dxvk-tarball",
        type=Path,
        help="Optional DXVK tarball path from which x32/*.dll are extracted into syswow64 when WoW64 is enabled.",
    )
    parser.add_argument(
        "--input-probe-external",
        action="store_true",
        help="Build and inject external-input input_probe.exe (INPUT_PROBE_SELF_POST=0) for Chrome CDP input testing.",
    )
    parser.add_argument(
        "--bcn",
        action="store_true",
        help="Forward --bcn (DXGI_FORMAT_BC1_UNORM) when auto-building --profile d3d11-cube or d3d11-scene.",
    )
    parser.add_argument(
        "--bc3",
        action="store_true",
        help="Forward --bc3 (DXGI_FORMAT_BC3_UNORM) when auto-building --profile d3d11-cube or d3d11-scene.",
    )
    parser.add_argument(
        "--dynamic-vb",
        action="store_true",
        help="Forward --dynamic-vb when auto-building --profile d3d11-scene or d3d9-cube.",
    )
    parser.add_argument(
        "--interactive",
        action="store_true",
        help="Forward --interactive when auto-building --profile d3d11-scene.",
    )
    parser.add_argument(
        "--pre-check",
        action="store_true",
        help="Inspect ext4 free blocks/inodes via debugfs stats and fail fast if headroom is insufficient.",
    )
    parser.add_argument("--json-out", type=Path, help="Optional JSON summary output path.")
    args = parser.parse_args()
    if args.runner_timeout is not None and (args.runner_timeout < 60 or args.runner_timeout > 7200):
        parser.error("--runner-timeout must be between 60 and 7200")
    negative_mode = args.negative or ("no-draw" if args.no_draw else None)

    base_path = args.base.resolve(strict=True)
    if not base_path.is_file():
        raise ValueError(f"--base must be a regular file: {base_path}")
    if base_path.stat().st_size == 0:
        raise ValueError(f"--base ext4 image is empty (0 bytes): {base_path}")
    out_path = args.output.resolve()
    if out_path == base_path or (out_path.exists() and os.path.samefile(base_path, out_path)):
        raise ValueError("--output must differ from --base to keep the base image immutable")
    if out_path.exists() and out_path.is_dir():
        raise ValueError(f"--output must not be a directory: {out_path}")
    if args.json_out is not None:
        json_resolved = args.json_out.resolve()
        if json_resolved == base_path or json_resolved == out_path:
            raise ValueError(f"--json-out must not collide with --base or --output: {json_resolved}")
    out_path.parent.mkdir(parents=True, exist_ok=True)

    injections: list[tuple[Path, str, str]] = []
    if args.inject_pe is not None:
        pe_src = args.inject_pe.resolve(strict=True)
        if not pe_src.is_file():
            raise ValueError(f"--inject-pe must be a regular file: {pe_src}")
        validate_pe_file(pe_src, "--inject-pe")
        if args.target_path:
            pe_dst = normalize_ext4_path(args.target_path)
        elif args.profile in PROFILE_DEFAULT_TARGETS:
            pe_dst = PROFILE_DEFAULT_TARGETS[args.profile]
        else:
            raise ValueError("--target-path is required when --inject-pe is used without --profile")
        injections.append((pe_src, pe_dst, "0100755"))

    for spec in args.inject:
        src_p, dst_p = parse_inject_spec(spec, args.profile)
        if dst_p.lower().endswith((".exe", ".dll")):
            validate_pe_file(src_p, f"--inject ({dst_p})")
        injections.append((src_p, dst_p, "0100755"))

    ws_src = None
    if args.wineserver_wasm64 is not None:
        raw_ws = args.wineserver_wasm64
        if not raw_ws.exists():
            raise FileNotFoundError(f"--wineserver-wasm64 not found: {raw_ws}")
        ws_src = raw_ws.resolve(strict=True)
        if not ws_src.is_file():
            raise ValueError(f"--wineserver-wasm64 must be a regular file: {ws_src}")
        validate_wineserver_binary(ws_src)

    wayland_thunk_src = None
    if args.wayland_guest_thunk is not None:
        if args.wayland_guest_thunk == "auto":
            wayland_thunk_src = resolve_wayland_guest_thunk_auto(Path(__file__).resolve().parent.parent)
        else:
            raw_thunk = Path(args.wayland_guest_thunk)
            if not raw_thunk.exists():
                raise FileNotFoundError(f"--wayland-guest-thunk not found: {raw_thunk}")
            wayland_thunk_src = raw_thunk.resolve(strict=True)
            if not wayland_thunk_src.is_file():
                raise ValueError(f"--wayland-guest-thunk must be a regular file: {wayland_thunk_src}")
            validate_elf_shared_object(wayland_thunk_src, "--wayland-guest-thunk")
        injections.append((wayland_thunk_src, WAYLAND_GUEST_THUNK_TARGET, "0100755"))

    libvulkan_guest_src = None
    if args.libvulkan_guest is not None:
        if not args.libvulkan_guest.exists():
            raise FileNotFoundError(f"--libvulkan-guest not found: {args.libvulkan_guest}")
        libvulkan_guest_src = args.libvulkan_guest.resolve(strict=True)
        if not libvulkan_guest_src.is_file():
            raise ValueError(f"--libvulkan-guest must be a regular file: {libvulkan_guest_src}")
        validate_elf64_shared_object(libvulkan_guest_src, "--libvulkan-guest")
        injections.append((libvulkan_guest_src, LIBVULKAN_GUEST_TARGET, "0100755"))

    libvulkan_host_src = None
    if args.libvulkan_host is not None:
        if not args.libvulkan_host.exists():
            raise FileNotFoundError(f"--libvulkan-host not found: {args.libvulkan_host}")
        libvulkan_host_src = args.libvulkan_host.resolve(strict=True)
        if not libvulkan_host_src.is_file():
            raise ValueError(f"--libvulkan-host must be a regular file: {libvulkan_host_src}")
        validate_wasm_or_elf_binary(libvulkan_host_src, "--libvulkan-host")
        injections.append((libvulkan_host_src, LIBVULKAN_HOST_TARGET, "0100755"))

    if args.input_probe_external:
        if args.profile is None:
            args.profile = "input-probe"
        elif args.profile != "input-probe":
            raise ValueError("--input-probe-external requires --profile input-probe")
    if args.bcn and args.bc3:
        raise ValueError("--bcn and --bc3 are mutually exclusive")
    if args.bcn:
        if args.profile is None:
            args.profile = "d3d11-cube"
        elif args.profile not in ("d3d11-cube", "d3d11-scene"):
            raise ValueError("--bcn requires --profile d3d11-cube or d3d11-scene")
    if args.bc3:
        if args.profile is None:
            args.profile = "d3d11-cube"
        elif args.profile not in ("d3d11-cube", "d3d11-scene"):
            raise ValueError("--bc3 requires --profile d3d11-cube or d3d11-scene")
    if args.dynamic_vb and args.profile not in ("d3d11-scene", "d3d9-cube"):
        raise ValueError("--dynamic-vb requires --profile d3d11-scene or d3d9-cube")
    if args.interactive:
        if args.profile is None:
            args.profile = "d3d11-scene"
        elif args.profile != "d3d11-scene":
            raise ValueError("--interactive requires --profile d3d11-scene")

    removals_raw = [normalize_ext4_path(p) for p in args.remove]
    if (negative_mode or args.input_probe_external or args.bcn or args.bc3 or args.profile in ("audio-probe", "wow64-probe", "d3d9-triangle", "d3d11-triangle", "d3d11-scene", "d3d9-cube", "d3d11-minigame")) and args.profile in PROFILE_STALE_HYPHEN_PES:
        removals_raw.append(PROFILE_STALE_HYPHEN_PES[args.profile])
    removals = list(dict.fromkeys(removals_raw))

    if args.app_winedebug is not None:
        if not args.app_winedebug.strip() or "\n" in args.app_winedebug or "\r" in args.app_winedebug:
            raise ValueError("--app-winedebug must be a non-empty single-line Wine debug specification")

    fast_fontconfig = bool(args.fast_fontconfig or args.fast_boot)
    minimal_fonts = bool((args.minimal_fonts or args.fast_boot) and not args.no_minimal_fonts)
    disable_conhost = bool(args.disable_conhost or (args.fast_boot and args.profile in FAST_BOOT_DISABLE_CONHOST_PROFILES))
    fast_wine_x11 = bool(args.fast_wine_x11 or args.fast_boot or args.app_winedebug or args.app_trace_spin or disable_conhost or args.dxvk_log_level)
    audio_alsa = args.profile in ("audio-probe", "custom-app")

    repo_root = Path(__file__).resolve().parent.parent
    wow64_debs: list[Path] = []
    wow64_deb_auto = False
    for raw_deb in args.wow64_deb:
        if raw_deb == "auto":
            wow64_deb_auto = True
            for deb_p in resolve_wow64_debs_auto(repo_root):
                if deb_p not in wow64_debs:
                    wow64_debs.append(deb_p)
            continue
        deb_p = Path(raw_deb).resolve(strict=True)
        if not deb_p.is_file():
            raise ValueError(f"--wow64-deb must be a regular file: {deb_p}")
        if deb_p not in wow64_debs:
            wow64_debs.append(deb_p)

    include_wow64 = bool(args.include_wow64 or wow64_debs or wow64_deb_auto)
    if include_wow64 and not wow64_debs:
        wow64_debs.extend(resolve_wow64_debs_auto(repo_root))
    dxvk_tarball_path: Path | None = None
    if args.dxvk_tarball is not None:
        dxvk_tarball_path = args.dxvk_tarball.resolve(strict=True)
        if not dxvk_tarball_path.is_file():
            raise ValueError(f"--dxvk-tarball must be a regular file: {dxvk_tarball_path}")
    elif include_wow64:
        for cand_dxvk in (
            repo_root / ".swarm-tmp/w78-deb-cache/dxvk-2.4.1.tar.gz",
            repo_root.parent / "w78-deb-cache/dxvk-2.4.1.tar.gz",
            repo_root.parent / ".swarm-tmp/w78-deb-cache/dxvk-2.4.1.tar.gz",
            repo_root.parent.parent / ".swarm-tmp/w78-deb-cache/dxvk-2.4.1.tar.gz",
            repo_root.parent.parent / "w78-deb-cache/dxvk-2.4.1.tar.gz",
        ):
            if cand_dxvk.is_file():
                dxvk_tarball_path = cand_dxvk
                break

    inject_dir_plans: list[tuple[Path, str, list[str], list[tuple[Path, str, str]], int]] = []
    for dir_spec in args.inject_dir:
        host_dir, dst_dir = parse_inject_dir_spec(dir_spec)
        d_list, f_list, d_bytes = collect_inject_dir_entries(host_dir, dst_dir, args.inject_dir_exclude)
        inject_dir_plans.append((host_dir, dst_dir, d_list, f_list, d_bytes))

    if args.profile == "custom-app":
        if not (args.custom_pe and args.custom_pe.strip()) and not args.dry_run:
            raise ValueError("--custom-pe is required when --profile custom-app is used")
    for env_entry in args.custom_env:
        if "=" not in env_entry or env_entry.startswith("=") or "\n" in env_entry or "\r" in env_entry:
            raise ValueError(f"--custom-env must be single-line KEY=VAL, got: {env_entry!r}")

    if not args.profile and not injections and not inject_dir_plans and not removals and not fast_fontconfig and not minimal_fonts and not fast_wine_x11 and ws_src is None and not args.pre_check and not include_wow64 and not args.explorer_x11_trace:
        raise ValueError(
            "Specify at least one of --profile, --inject-pe, --inject, --inject-dir, --remove, --no-draw, --fast-fontconfig, --minimal-fonts, --fast-wine-x11, --fast-boot, --wineserver-wasm64, --wow64-deb, --include-wow64, or --pre-check"
        )

    if args.json_out is not None:
        json_out_path = args.json_out.resolve()
        if json_out_path.exists() and json_out_path.is_dir():
            raise ValueError(f"--json-out points to a directory: {json_out_path}")
        if json_out_path == base_path or json_out_path == out_path:
            raise ValueError(f"--json-out must not point to --base or --output: {json_out_path}")

    # Fail fast before cloning if debugfs is unavailable or disk space is insufficient.
    find_debugfs()
    if include_wow64 and not wow64_debs and not args.dry_run:
        has_i386_ntdll = ext4_path_exists(
            base_path, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll"
        ) or ext4_path_exists(base_path, "/usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll")
        if not has_i386_ntdll:
            raise FileNotFoundError(
                "No libwine_*_i386.deb found for --include-wow64 and base image lacks i386-windows/ntdll.dll "
                "(pass --wow64-deb <path> or place libwine_*_i386.deb in .swarm-tmp/wow64-debs, .swarm-tmp/w78-deb-cache/debs, or /tmp/w132c-wow64-debs)"
            )
    free_bytes = shutil.disk_usage(out_path.parent).free
    min_free_override = int(os.environ.get("PREPARE_VARIANT_MIN_FREE_BYTES", "0") or 0)
    required_bytes = max(base_path.stat().st_size, min_free_override)
    if free_bytes < required_bytes:
        raise RuntimeError(
            f"Insufficient disk space in {out_path.parent} for cloned ext4 image: "
            f"need {required_bytes} bytes, only {free_bytes} bytes available"
        )

    built_manifest = None
    built_profile_manifest = None
    built_input_probe_manifest = None
    built_audio_probe_manifest = None
    built_wow64_probe_manifest = None
    built_startup_split_manifest = None
    removed_entries = []
    verified_entries = []
    fontconfig_cache_files: list[str] = []
    pruned_registry_font_entries = 0
    pre_check_report = None
    wow64_staged_count = 0
    dxvk_x32_staged: list[str] = []
    env_tmpdir = (os.environ.get("TMPDIR") or "").strip()
    if env_tmpdir:
        Path(env_tmpdir).mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix="prep-variant-", dir=env_tmpdir or None))
    wrote_out_image = False
    prev_sigterm = None

    def _handle_sigterm(signum, _frame):
        raise KeyboardInterrupt(f"Interrupted by signal {signum}")

    if hasattr(signal, "SIGTERM"):
        try:
            prev_sigterm = signal.signal(signal.SIGTERM, _handle_sigterm)
        except ValueError:
            prev_sigterm = None
    try:
        if args.input_probe_external and not any(
            dst_p == PROFILE_DEFAULT_TARGETS["input-probe"] for _, dst_p, _ in injections
        ):
            built_input_pe, built_input_probe_manifest = build_external_input_probe(tmp_dir, dry_run=args.dry_run)
            injections.append((built_input_pe, PROFILE_DEFAULT_TARGETS["input-probe"], "0100755"))
        if args.profile == "audio-probe" and not any(
            dst_p == PROFILE_DEFAULT_TARGETS["audio-probe"] for _, dst_p, _ in injections
        ):
            built_audio_pe, built_audio_probe_manifest = build_audio_probe(
                tmp_dir, subsystem=args.app_subsystem, dry_run=args.dry_run
            )
            injections.append((built_audio_pe, PROFILE_DEFAULT_TARGETS["audio-probe"], "0100755"))
        if args.profile == "wow64-probe" and not any(
            dst_p == PROFILE_DEFAULT_TARGETS["wow64-probe"] for _, dst_p, _ in injections
        ):
            built_wow64_pe, built_wow64_probe_manifest = build_wow64_probe(
                tmp_dir,
                mode=args.wow64_mode,
                subsystem=args.app_subsystem,
                dry_run=args.dry_run,
                thread_diag=bool(args.wow64_d3d11_thread_diag),
            )
            injections.append((built_wow64_pe, PROFILE_DEFAULT_TARGETS["wow64-probe"], "0100755"))
        if args.profile == "startup-split" and not any(
            dst_p in (
                "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe",
                "/tmp/wineprefix/drive_c/windows/system32/pe_win.exe",
            )
            for _, dst_p, _ in injections
        ):
            built_noop_pe, built_win_pe, built_startup_split_manifest = build_startup_split_probe(
                tmp_dir,
                win_subsystem=args.win_subsystem,
                user32_mode=args.startup_split_user32_mode,
                dry_run=args.dry_run,
            )
            injections.append((built_noop_pe, "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe", "0100755"))
            injections.append((built_win_pe, "/tmp/wineprefix/drive_c/windows/system32/pe_win.exe", "0100755"))
        profile_extra_args: list[str] = []
        if args.bcn:
            profile_extra_args.append("--bcn")
        if args.bc3:
            profile_extra_args.append("--bc3")
        if args.dynamic_vb:
            profile_extra_args.append("--dynamic-vb")
        if args.interactive:
            profile_extra_args.append("--interactive")
        if args.app_subsystem != "console" and args.profile in ("d3d9-triangle", "d3d11-scene", "d3d9-cube", "d3d11-cube", "d3d11-minigame"):
            sub_arg = "gui" if (args.profile == "d3d9-triangle" and args.app_subsystem == "windows") else args.app_subsystem
            profile_extra_args.extend(["--subsystem", sub_arg])
        if (
            args.profile in ("d3d9-triangle", "d3d11-triangle", "d3d11-scene", "d3d9-cube", "d3d11-cube", "d3d11-minigame", "vulkan-readback")
            and (
                args.dry_run
                or args.dynamic_vb
                or args.interactive
                or args.bcn
                or args.bc3
                or args.app_subsystem != "console"
                or not ext4_path_exists(base_path, PROFILE_DEFAULT_TARGETS[args.profile])
            )
        ) and not negative_mode and not any(
            dst_p == PROFILE_DEFAULT_TARGETS[args.profile] for _, dst_p, _ in injections
        ):
            built_prof_pe, built_profile_manifest = build_profile_pe(
                args.profile,
                tmp_dir,
                no_draw=False,
                dry_run=args.dry_run,
                extra_args=profile_extra_args or None,
            )
            injections.append((built_prof_pe, PROFILE_DEFAULT_TARGETS[args.profile], "0100755"))
        if include_wow64:
            wow64_stage = tmp_dir / "wow64-stage"
            wow64_stage.mkdir(parents=True, exist_ok=True)
            wow64_by_dst: dict[str, tuple[Path, str, str]] = {}
            wow64_hl_candidates: dict[str, str] = {}
            if wow64_debs:
                extracted_wow64 = extract_wow64_pe_from_debs(wow64_debs, wow64_stage)
                if args.wow64_deb and not extracted_wow64:
                    raise ValueError("No i386-windows PE files found in --wow64-deb package(s)")
                for src_p, dst_p, mode_octal in extracted_wow64:
                    if dst_p.startswith("/tmp/wineprefix/drive_c/windows/syswow64/"):
                        wow64_hl_candidates[dst_p] = f"/usr/lib/x86_64-linux-gnu/wine/i386-windows/{Path(dst_p).name}"
                    else:
                        wow64_by_dst[dst_p] = (src_p, dst_p, mode_octal)
                    wow64_staged_count += 1
            if dxvk_tarball_path is not None:
                for src_p, dst_p, mode_octal in extract_dxvk_x32_from_tarball(dxvk_tarball_path, wow64_stage):
                    wow64_hl_candidates.pop(dst_p, None)
                    wow64_by_dst[dst_p] = (src_p, dst_p, mode_octal)
                    dxvk_x32_staged.append(Path(dst_p).name)
            injections.extend(wow64_by_dst.values())
            wow64_hardlinks = [(src_ext4, dst_ext4) for dst_ext4, src_ext4 in wow64_hl_candidates.items()]
        else:
            wow64_hardlinks = []

        if negative_mode == "no-draw" and (
            not args.profile
            or not any(dst_p == PROFILE_DEFAULT_TARGETS.get(args.profile) for _, dst_p, _ in injections)
        ):
            if args.profile not in PROFILE_BUILD_SCRIPTS:
                raise ValueError(
                    f"--negative no-draw auto-build requires --profile in {', '.join(sorted(PROFILE_BUILD_SCRIPTS))} (got {args.profile!r})"
                )
            built_pe, built_manifest = build_negative_pe(
                args.profile,
                tmp_dir,
                dry_run=args.dry_run,
                extra_args=profile_extra_args or None,
            )
            injections.append((built_pe, PROFILE_DEFAULT_TARGETS[args.profile], "0100755"))

        stage_wow64_dxvk_conf = bool(
            (include_wow64 or args.profile == "wow64-probe")
            and not any(dst_p == DXVK_CONF_TARGET for _, dst_p, _ in injections)
        )

        cached_inj_bytes: int | None = None
        dir_inj_bytes = sum(p[4] for p in inject_dir_plans)
        dir_inj_inodes = sum(len(p[2]) + len(p[3]) for p in inject_dir_plans)
        if args.pre_check:
            cached_inj_bytes = sum(src_p.stat().st_size if src_p.is_file() else 0 for src_p, _, _ in injections)
            inj_bytes = cached_inj_bytes + dir_inj_bytes
            if ws_src is not None and ws_src.is_file():
                inj_bytes += ws_src.stat().st_size
            if fast_fontconfig:
                inj_bytes += 128 * 1024
            inj_inodes = (
                len(injections)
                + dir_inj_inodes
                + (2 if ws_src is not None else 0)
                + (2 if include_wow64 else 0)
                + (2 if fast_fontconfig else 0)
                + (2 if fast_wine_x11 else 0)
                + (1 if audio_alsa else 0)
                + (1 if stage_wow64_dxvk_conf else 0)
                + (1 if args.runner_timeout is not None else 0)
                + (1 if args.dxvk_log_level else 0)
                + (1 if args.app_trace_spin else 0)
                + (1 if args.explorer_x11_trace else 0)
                + (1 if args.profile else 0)
                + (1 if args.custom_pe else 0)
                + (1 if args.custom_cwd else 0)
                + (1 if args.custom_arg else 0)
                + (1 if args.custom_env else 0)
            )
            pre_check_report = inspect_ext4_free_space(
                base_path,
                required_bytes=inj_bytes,
                required_inodes=inj_inodes,
                allow_auto_grow=include_wow64,
                host_free_bytes=free_bytes,
            )
            pre_check_report["hostFreeBytes"] = free_bytes
            pre_check_report["baseSizeBytes"] = base_path.stat().st_size

        if not args.dry_run:
            wrote_out_image = True
            subprocess.run(["cp", "--reflink=auto", "-f", str(base_path), str(out_path)], check=True)
            os.chmod(out_path, 0o644)
            total_inj_bytes = (
                cached_inj_bytes
                if cached_inj_bytes is not None
                else sum(src_p.stat().st_size for src_p, _, _ in injections if src_p.is_file())
            ) + dir_inj_bytes
            if ws_src is not None and ws_src.is_file():
                total_inj_bytes += ws_src.stat().st_size
            if fast_fontconfig:
                total_inj_bytes += 128 * 1024
            ensure_ext4_capacity(out_path, total_inj_bytes, required_inodes=dir_inj_inodes + len(injections))

            removed_entries = [remove_and_verify_file(out_path, rem_p) for rem_p in removals]
            if minimal_fonts:
                removed_entries.extend(prune_minimal_fonts(out_path))
            if args.profile:
                profile_file = tmp_dir / "dxvk-runner-profile"
                profile_file.write_text(f"{args.profile}\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, profile_file, "/etc/dxvk-runner-profile", "0100644")
                )
            if args.custom_pe:
                cpe_file = tmp_dir / "dxvk-runner-custom-pe"
                cpe_file.write_text(f"{args.custom_pe.strip()}\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, cpe_file, "/etc/dxvk-runner-custom-pe", "0100644")
                )
            if args.custom_cwd:
                ccwd_file = tmp_dir / "dxvk-runner-custom-cwd"
                ccwd_file.write_text(f"{args.custom_cwd.strip()}\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, ccwd_file, "/etc/dxvk-runner-custom-cwd", "0100644")
                )
            if args.custom_arg:
                cargs_file = tmp_dir / "dxvk-runner-custom-args"
                cargs_file.write_text("".join(f"{a}\n" for a in args.custom_arg), encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, cargs_file, "/etc/dxvk-runner-custom-args", "0100644")
                )
            if args.custom_env:
                cenv_file = tmp_dir / "dxvk-runner-custom-env"
                cenv_file.write_text("".join(f"{e}\n" for e in args.custom_env), encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, cenv_file, "/etc/dxvk-runner-custom-env", "0100644")
                )
            for _, _, d_list, f_list, _ in inject_dir_plans:
                verified_entries.extend(write_dir_entries_batched(out_path, d_list, f_list))
            if args.runner_timeout is not None:
                timeout_file = tmp_dir / "dxvk-runner-timeout"
                timeout_file.write_text(f"{args.runner_timeout}\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, timeout_file, "/etc/dxvk-runner-timeout", "0100644")
                )
            if args.dxvk_log_level:
                dxvk_ll_file = tmp_dir / "dxvk-log-level"
                dxvk_ll_file.write_text(f"{args.dxvk_log_level}\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, dxvk_ll_file, DXVK_LOG_LEVEL_TARGET, "0100644")
                )
            if args.app_trace_spin:
                ts_spin_file = tmp_dir / "fex-trace-spin"
                ts_spin_file.write_text("1\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, ts_spin_file, FEX_TRACE_SPIN_TARGET, "0100644")
                )
            if args.explorer_x11_trace:
                exp_x11_file = tmp_dir / "fex-explorer-x11-trace"
                exp_x11_file.write_text("1\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, exp_x11_file, FEX_EXPLORER_X11_TRACE_TARGET, "0100644")
                )
            if fast_fontconfig:
                fc_file = tmp_dir / "fonts.conf"
                fc_file.write_text(FAST_FONTCONFIG_XML, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, fc_file, "/etc/fonts/fonts.conf", "0100644")
                )
                ensure_ext4_dir(out_path, "/tmp/fontconfig-cache", "041777")
                ensure_ext4_dir(out_path, "/var/cache/fontconfig", "040755")
                for cache_file in prebuild_fontconfig_cache(out_path, tmp_dir):
                    dst_cache = f"/tmp/fontconfig-cache/{cache_file.name}"
                    verified_entries.append(write_and_verify_file(out_path, cache_file, dst_cache, "0100644"))
                    fontconfig_cache_files.append(dst_cache)
                    var_cache = f"/var/cache/fontconfig/{cache_file.name}"
                    verified_entries.append(write_and_verify_file(out_path, cache_file, var_cache, "0100644"))
                    fontconfig_cache_files.append(var_cache)
                conf_avail = "/usr/share/fontconfig/conf.avail"
                conf_avail_bak = "/usr/share/fontconfig/conf.avail.bak"
                if ext4_path_exists(out_path, conf_avail) and not ext4_path_exists(out_path, conf_avail_bak):
                    run_debugfs_write(
                        out_path,
                        [
                            f'ln "{conf_avail}" "{conf_avail_bak}"',
                            f'unlink "{conf_avail}"',
                        ],
                    )
                    ensure_ext4_dir(out_path, conf_avail, "040755")
            if fast_wine_x11:
                x11_file = tmp_dir / "wine-x11-run"
                x11_script = build_wine_x11_run_script(
                    profile=args.profile,
                    app_winedebug=args.app_winedebug,
                    app_trace_spin=bool(args.app_trace_spin),
                    use_wasm64_wineserver=(ws_src is not None),
                    disable_conhost=disable_conhost,
                    dxvk_log_level=args.dxvk_log_level,
                )
                x11_file.write_text(x11_script, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, x11_file, WINE_X11_RUN_TARGET, "0100755")
                )
            if audio_alsa:
                asound_file = tmp_dir / "asound.conf"
                asound_file.write_text(AUDIO_ASOUND_CONF, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, asound_file, ASOUND_CONF_TARGET, "0100644")
                )
            if stage_wow64_dxvk_conf:
                dxvk_conf_file = tmp_dir / "dxvk.conf"
                dxvk_conf_file.write_text(WOW64_DXVK_CONF, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, dxvk_conf_file, DXVK_CONF_TARGET, "0100644")
                )
            has_user_reg = (
                ext4_path_exists(out_path, WINE_USER_REG_TARGET)
                if (fast_wine_x11 or fast_fontconfig or audio_alsa)
                else False
            )
            if has_user_reg:
                reg_host = tmp_dir / "user.reg"
                dump_ext4_file(out_path, WINE_USER_REG_TARGET, reg_host)
                updated_reg = reg_host.read_text(encoding="utf-8", errors="replace")
                reg_changed = False
                if fast_wine_x11:
                    updated_reg = set_user_reg_graphics_driver(updated_reg, "x11")
                    updated_reg, _ = strip_autorun_winemenubuilder_text(updated_reg)
                    if not audio_alsa:
                        updated_reg = set_user_reg_driver(updated_reg, "Audio", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\X11 Driver]", "UseXIM", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\X11 Driver]", "UseXVidMode", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\X11 Driver]", "UseXRandR", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\X11 Driver]", "UsePrimarySelection", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\X11 Driver]", "UseXFixes", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\Explorer]", "ShowSystray", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\FileOpenAssociations]", "Enable", "N")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "winemenubuilder.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "winedbg.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "winebrowser.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "spoolsv.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "iexplore.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "tabtip.exe", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "mscoree", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Software\\\\Wine\\\\DllOverrides]", "mshtml", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "FontSmoothing", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "DragFullWindows", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "MenuShowDelay", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "Wallpaper", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "Pattern", "")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "TileWallpaper", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "CursorBlinkRate", "-1")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "ScreenSaveActive", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "LowPowerActive", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "PowerOffActive", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "HungAppTimeout", "1000")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "WaitToKillAppTimeout", "1000")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "AutoEndTasks", "1")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop]", "SmoothScroll", "0")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Desktop\\\\WindowMetrics]", "MinAnimate", "0")
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "ShowInfoTip",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "TaskbarAnimations",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "ListviewAlphaSelect",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "EnableBalloonTips",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "Start_TrackDocs",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Advanced]",
                        "Start_TrackProgs",
                        "0",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Wine\\\\AppDefaults\\\\explorer.exe\\\\Drivers]",
                        "Audio",
                        "",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\AeDebug]",
                        "Debugger",
                        "",
                    )
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\AeDebug]",
                        "Auto",
                        "0",
                    )
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Sound]", "Beep", "no")
                    updated_reg = set_user_reg_value(updated_reg, "[Control Panel\\\\Sound]", "ExtendedSounds", "no")
                    updated_reg = set_user_reg_value(
                        updated_reg,
                        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\ThemeManager]",
                        "ThemeActive",
                        "0",
                    )
                    reg_changed = True
                if fast_fontconfig:
                    updated_reg, user_font_removed = prune_wine_registry_fonts_text(
                        updated_reg, minimal_fonts=minimal_fonts
                    )
                    pruned_registry_font_entries += user_font_removed
                    if user_font_removed > 0:
                        reg_changed = True
                if audio_alsa:
                    updated_reg = set_user_reg_driver(updated_reg, "Audio", "alsa")
                    reg_changed = True
                if reg_changed:
                    reg_host.write_text(updated_reg, encoding="utf-8")
                    verified_entries.append(
                        write_and_verify_file(out_path, reg_host, WINE_USER_REG_TARGET, "0100644")
                    )
            if (fast_wine_x11 or fast_fontconfig or include_wow64) and ext4_path_exists(out_path, WINE_SYSTEM_REG_TARGET):
                sys_host = tmp_dir / "system.reg"
                dump_ext4_file(out_path, WINE_SYSTEM_REG_TARGET, sys_host)
                updated_sys = sys_host.read_text(encoding="utf-8", errors="replace")
                sys_changed = 0
                if fast_wine_x11:
                    updated_sys, svc_changed = disable_heavy_autostart_services_text(updated_sys)
                    sys_changed += svc_changed
                if fast_fontconfig:
                    updated_sys, sys_font_removed = prune_wine_registry_fonts_text(
                        updated_sys, minimal_fonts=minimal_fonts
                    )
                    pruned_registry_font_entries += sys_font_removed
                    sys_changed += sys_font_removed
                if include_wow64:
                    updated_sys, vk_changed = ensure_wow64_vulkan_drivers_text(updated_sys)
                    sys_changed += vk_changed
                    updated_sys, mm_changed = ensure_wow64_mmdevapi_com_reg(updated_sys)
                    if mm_changed:
                        sys_changed += 1
                if sys_changed > 0:
                    sys_host.write_text(updated_sys, encoding="utf-8")
                    verified_entries.append(
                        write_and_verify_file(out_path, sys_host, WINE_SYSTEM_REG_TARGET, "0100644")
                    )
            if fast_wine_x11 and has_user_reg:
                ready_file = tmp_dir / ".fex-x11-ready"
                ready_file.write_text("x11\n", encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, ready_file, WINE_X11_READY_TARGET, "0100644")
                )
                ts_value = "disable\n"
                if ext4_path_exists(out_path, "/usr/share/wine/wine.inf"):
                    inf_stat = run_debugfs_read(out_path, 'stat "/usr/share/wine/wine.inf"')
                    if inf_stat.returncode == 0:
                        m_mtime = re.search(r"\bmtime:\s*0x([0-9a-fA-F]+)\b", inf_stat.stdout)
                        if m_mtime:
                            ts_value = f"{int(m_mtime.group(1), 16)}\n"
                ts_file = tmp_dir / ".update-timestamp"
                ts_file.write_text(ts_value, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, ts_file, WINE_UPDATE_TIMESTAMP_TARGET, "0100644")
                )
            if ws_src is not None:
                if ext4_path_exists(out_path, WINESERVER_TARGET) and not ext4_path_exists(out_path, WINESERVER_BACKUP):
                    bak_host = tmp_dir / "wineserver64.x86_64.bak"
                    dump_ext4_file(out_path, WINESERVER_TARGET, bak_host)
                    verified_entries.append(
                        write_and_verify_file(out_path, bak_host, WINESERVER_BACKUP, "0100755")
                    )
                verified_entries.append(
                    write_and_verify_file(out_path, ws_src, WINESERVER_WASM64_TARGET, "0100755")
                )
                ws_wrapper = tmp_dir / "wineserver64-wrapper"
                ws_wrapper.write_text(WINESERVER_WASM64_WRAPPER, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, ws_wrapper, WINESERVER_TARGET, "0100755")
                )
            for src_p, dst_p, mode_octal in injections:
                verified_entries.append(write_and_verify_file(out_path, src_p, dst_p, mode_octal))
            if wow64_hardlinks:
                syswow64_dir = "/tmp/wineprefix/drive_c/windows/syswow64"
                ensure_ext4_dir(out_path, syswow64_dir, "040755")
                ls_res = run_debugfs_read(out_path, f'ls -l "{syswow64_dir}"')
                existing_syswow64: set[str] = set()
                if ls_res.returncode == 0:
                    for line in ls_res.stdout.splitlines():
                        parts = line.strip().split()
                        if parts and parts[-1] not in (".", ".."):
                            existing_syswow64.add(parts[-1])
                stat_dir_res = run_debugfs_read(out_path, f'stat "{syswow64_dir}"')
                cur_dir_size = 4096
                if stat_dir_res.returncode == 0:
                    size_m = SIZE_RE.search(stat_dir_res.stdout)
                    if size_m:
                        cur_dir_size = max(4096, int(size_m.group(1)))
                cur_blocks = max(1, cur_dir_size // 4096)
                needed_blocks = max(1, (len(wow64_hardlinks) + len(existing_syswow64) + 59) // 60) + 1
                if needed_blocks > cur_blocks:
                    expand_cmds = [f'expand_dir "{syswow64_dir}"'] * (needed_blocks - cur_blocks)
                    for idx in range(0, len(expand_cmds), 64):
                        run_debugfs_write(out_path, expand_cmds[idx : idx + 64])
                hl_cmds: list[str] = []
                for src_ext4, dst_ext4 in wow64_hardlinks:
                    if Path(dst_ext4).name in existing_syswow64:
                        hl_cmds.append(f'rm "{dst_ext4}"')
                    hl_cmds.append(f'ln "{src_ext4}" "{dst_ext4}"')
                    hl_cmds.append(f'set_inode_field "{src_ext4}" links_count 2')
                for idx in range(0, len(hl_cmds), 200):
                    run_debugfs_write(out_path, hl_cmds[idx : idx + 200])
                verify_dsts = {wow64_hardlinks[0][1], wow64_hardlinks[-1][1]}
                for _, dst_ext4 in wow64_hardlinks:
                    if Path(dst_ext4).name.lower() in ("kernel32.dll", "kernelbase.dll", "ntdll.dll"):
                        verify_dsts.add(dst_ext4)
                for dst_ext4 in sorted(verify_dsts):
                    if not ext4_path_exists(out_path, dst_ext4):
                        raise RuntimeError(f"WoW64 hardlink missing after debugfs write: {dst_ext4}")
                for src_ext4, dst_ext4 in wow64_hardlinks:
                    verified_entries.append(
                        {"ext4Path": dst_ext4, "hardlinkTarget": src_ext4, "verified": True}
                    )
            if include_wow64:
                syswow64_dir = "/tmp/wineprefix/drive_c/windows/syswow64"
                ensure_ext4_dir(out_path, syswow64_dir, "040755")
                sys32_vk_json = "/tmp/wineprefix/drive_c/windows/system32/winevulkan.json"
                syswow64_vk_json = f"{syswow64_dir}/winevulkan.json"
                vk_json_host = tmp_dir / "winevulkan.json"
                if ext4_path_exists(out_path, sys32_vk_json):
                    dump_ext4_file(out_path, sys32_vk_json, vk_json_host)
                else:
                    vk_json_host.write_text(DEFAULT_WINEVULKAN_JSON, encoding="utf-8")
                verified_entries.append(
                    write_and_verify_file(out_path, vk_json_host, syswow64_vk_json, "0100644")
                )
                for wine_i386_link in ("/usr/lib/wine/i386-windows", "/usr/lib/i386-linux-gnu/wine/i386-windows"):
                    ensure_ext4_parents(out_path, wine_i386_link)
                    if ext4_path_exists(out_path, wine_i386_link):
                        link_stat = run_debugfs_read(out_path, f'stat "{wine_i386_link}"')
                        if link_stat.returncode == 0 and "Type: directory" in link_stat.stdout:
                            dir_ls = run_debugfs_read(out_path, f'ls -l "{wine_i386_link}"')
                            dir_entries = [
                                line.strip().split()[-1]
                                for line in dir_ls.stdout.splitlines()
                                if line.strip() and line.strip().split()[-1] not in (".", "..")
                            ]
                            if not dir_entries:
                                run_debugfs_write(out_path, [f'rmdir "{wine_i386_link}"'])
                    if not ext4_path_exists(out_path, wine_i386_link):
                        run_debugfs_write(
                            out_path,
                            [f'symlink "{wine_i386_link}" "/usr/lib/x86_64-linux-gnu/wine/i386-windows"'],
                        )
                    verified_entries.append(
                        {
                            "ext4Path": wine_i386_link,
                            "symlinkTarget": "/usr/lib/x86_64-linux-gnu/wine/i386-windows",
                            "verified": True,
                        }
                    )
    except BaseException:
        if wrote_out_image:
            out_path.unlink(missing_ok=True)
        raise
    finally:
        def _chmod_retry(func, p, _exc_info):
            try:
                os.chmod(p, 0o700)
                func(p)
            except OSError:
                pass

        shutil.rmtree(tmp_dir, onerror=_chmod_retry)
        if prev_sigterm is not None and hasattr(signal, "SIGTERM"):
            try:
                signal.signal(signal.SIGTERM, prev_sigterm)
            except ValueError:
                pass

    planned_writes = (
        (["/etc/dxvk-runner-profile"] if args.profile else [])
        + (["/etc/dxvk-runner-custom-pe"] if args.custom_pe else [])
        + (["/etc/dxvk-runner-custom-cwd"] if args.custom_cwd else [])
        + (["/etc/dxvk-runner-custom-args"] if args.custom_arg else [])
        + (["/etc/dxvk-runner-custom-env"] if args.custom_env else [])
        + (["/etc/dxvk-runner-timeout"] if args.runner_timeout is not None else [])
        + (["/etc/fonts/fonts.conf"] if fast_fontconfig else [])
        + ([WINE_X11_RUN_TARGET] if fast_wine_x11 else [])
        + ([ASOUND_CONF_TARGET] if audio_alsa else [])
        + ([DXVK_CONF_TARGET] if stage_wow64_dxvk_conf else [])
        + ([DXVK_LOG_LEVEL_TARGET] if args.dxvk_log_level else [])
        + ([FEX_TRACE_SPIN_TARGET] if args.app_trace_spin else [])
        + ([FEX_EXPLORER_X11_TRACE_TARGET] if args.explorer_x11_trace else [])
        + ([WINESERVER_WASM64_TARGET, WINESERVER_TARGET] if ws_src is not None else [])
        + [dst_p for _, dst_p, _ in injections]
        + [dst_p for _, _, _, f_list, _ in inject_dir_plans for _, dst_p, _ in f_list]
        + [dst_ext4 for _, dst_ext4 in wow64_hardlinks]
        + (["/usr/lib/wine/i386-windows", "/usr/lib/i386-linux-gnu/wine/i386-windows"] if include_wow64 else [])
    )
    summary = {
        "base": str(base_path),
        "output": str(out_path),
        "dryRun": bool(args.dry_run),
        "profile": args.profile,
        "negative": bool(negative_mode),
        "negativeMode": negative_mode,
        "fastFontconfig": fast_fontconfig,
        "minimalFonts": minimal_fonts,
        "prunedRegistryFontEntries": pruned_registry_font_entries,
        "fontconfigCacheFiles": fontconfig_cache_files,
        "fastWineX11": fast_wine_x11,
        "fastBoot": bool(args.fast_boot),
        "disableConhost": disable_conhost,
        "dxvkConf": DXVK_CONF_TARGET if stage_wow64_dxvk_conf else None,
        "dxvkLogLevel": args.dxvk_log_level,
        "appWinedebug": args.app_winedebug,
        "appTraceSpin": bool(args.app_trace_spin),
        "explorerX11Trace": bool(args.explorer_x11_trace),
        "runnerTimeoutSec": args.runner_timeout,
        "wineserverWasm64": str(ws_src) if ws_src is not None else None,
        "waylandGuestThunk": str(wayland_thunk_src) if wayland_thunk_src is not None else None,
        "libvulkanGuest": str(libvulkan_guest_src) if libvulkan_guest_src is not None else None,
        "libvulkanHost": str(libvulkan_host_src) if libvulkan_host_src is not None else None,
        "includeWow64": include_wow64,
        "wow64StagedCount": wow64_staged_count,
        "dxvkX32Staged": dxvk_x32_staged,
        "preCheck": pre_check_report,
        "inputProbeExternal": bool(args.input_probe_external),
        "bcn": bool(args.bcn),
        "bc3": bool(args.bc3),
        "dynamicVb": bool(args.dynamic_vb),
        "interactive": bool(args.interactive),
        "wow64Mode": args.wow64_mode if args.profile == "wow64-probe" else None,
        "winSubsystem": args.win_subsystem if args.profile == "startup-split" else None,
        "startupSplitUser32Mode": args.startup_split_user32_mode if args.profile == "startup-split" else None,
        "appSubsystem": (
            args.app_subsystem
            if args.profile in ("d3d9-triangle", "d3d9-cube", "d3d11-cube", "d3d11-scene", "d3d11-minigame", "audio-probe", "wow64-probe")
            else None
        ),
        "builtInputProbeManifest": built_input_probe_manifest,
        "builtAudioProbeManifest": built_audio_probe_manifest,
        "builtWow64ProbeManifest": built_wow64_probe_manifest,
        "builtStartupSplitManifest": built_startup_split_manifest,
        "builtProfileManifest": built_profile_manifest,
        "builtNegativeManifest": built_manifest,
        "plannedRemovals": removals,
        "plannedWrites": planned_writes,
        "removedFiles": removed_entries,
        "verifiedFiles": verified_entries,
    }
    if args.json_out is not None:
        json_out = args.json_out.resolve()
        json_out.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps(summary, indent=2) + "\n"
        fd, tmp_name = tempfile.mkstemp(prefix=f".{json_out.name}.tmp.", dir=str(json_out.parent))
        tmp_json = Path(tmp_name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                fh.write(payload)
            os.replace(tmp_json, json_out)
        except BaseException:
            tmp_json.unlink(missing_ok=True)
            raise
    print(json.dumps(summary))


if __name__ == "__main__":
    main()
