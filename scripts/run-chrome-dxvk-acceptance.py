#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Chrome 153 DXVK WebGPU/Vulkan acceptance harness and strict result evaluator."""

from __future__ import annotations

import argparse
import base64
import http.server
import importlib.util
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time


def _pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])

PROFILE_REQUIRED_MARKERS: dict[str, list[str]] = {
    "d3d11-probe": [
        "DXVK_CREATEWIN_OK",
        "DXVK_D3D11_DEVICE_OK",
        "DXVK_D3D11_SWAPCHAIN_OK",
        "DXVK_PRESENT_FRAME0_OK",
        "DXVK_PRESENT_FRAMES_OK",
    ],
    "d3d9-triangle": [
        "DX9_CREATEWIN_OK",
        "DX9_CREATE9_OK",
        "DX9_DEVICE_OK",
        "DX9_FRAME0_OK",
        "DX9_FRAMES_OK",
    ],
    "d3d9-cube": [
        "DX9_CUBE_CREATEWIN_OK",
        "DX9_CUBE_CREATE9_OK",
        "DX9_CUBE_DEVICE_OK",
        "DX9_CUBE_RESOURCES_OK",
        "DX9_CUBE_FRAME0_OK",
        "DX9_CUBE_FRAMES_OK",
    ],
    "d3d11-triangle": [
        "DX11_CREATEWIN_OK",
        "DX11_DEVICE_OK",
        "DX11_SWAPCHAIN_OK",
        "DX11_SHADERS_OK",
        "DX11_FRAME0_OK",
        "DX11_FRAMES_OK",
    ],
    "d3d11-cube": [
        "DX11_CUBE_CREATEWIN_OK",
        "DX11_CUBE_DEVICE_OK",
        "DX11_CUBE_SWAPCHAIN_OK",
        "DX11_CUBE_RESOURCES_OK",
        "DX11_CUBE_SHADERS_OK",
        "DX11_CUBE_FRAME0_OK",
        "DX11_CUBE_FRAMES_OK",
    ],
    "d3d11-scene": [
        "DX11_SCENE_CREATEWIN_OK",
        "DX11_SCENE_DEVICE_OK",
        "DX11_SCENE_SWAPCHAIN_OK",
        "DX11_SCENE_RESOURCES_OK",
        "DX11_SCENE_SHADERS_OK",
        "DX11_SCENE_FRAME0_OK",
        "DX11_SCENE_FRAMES_OK",
    ],
    "d3d11-minigame": [
        "MINIGAME_READY_OK",
        "MINIGAME_INPUT_CHANGED_FRAME_OK",
        "MINIGAME_EXIT_OK",
    ],
    "wow64-probe": [
        "WOW64_PROBE_OK",
    ],
    "input-probe": [
        "INPUT_PROBE_OK",
    ],
    "audio-probe": [
        "AUDIO_PROBE_OPEN_OK",
        "AUDIO_PROBE_WRITE_OK",
        "AUDIO_PROBE_OK",
    ],
    "startup-split": [
        "SPLIT_NOOP_LAUNCH",
        "SPLIT_NOOP_ENTRY",
        "SPLIT_NOOP_EXIT",
        "SPLIT_WIN_LAUNCH",
        "SPLIT_WIN_ENTRY",
        "SPLIT_WIN_CREATEWIN_OK",
        "SPLIT_WIN_FIRST_MSG_OK",
        "SPLIT_WIN_EXIT",
        "STARTUP_SPLIT_OK",
    ],
    "vulkan-readback": [
        "VK_READBACK_COHERENT_OK",
    ],
    "custom-app": [],
}
DEFAULT_REQUIRED_MARKERS = PROFILE_REQUIRED_MARKERS["d3d11-probe"]
TRIANGLE_PROFILES = {"d3d9-triangle", "d3d11-triangle"}
CUBE_PROFILES = {"d3d9-cube", "d3d11-cube", "d3d11-scene"}
D3D11_SCENE_INTERACTIVE_CLEAR_RGB = (25, 191, 89)
PIXEL_PROFILES = TRIANGLE_PROFILES | CUBE_PROFILES | {"d3d11-minigame"}
PROBE_PROFILES = {"wow64-probe", "input-probe", "audio-probe", "startup-split", "vulkan-readback"}

WOW64_MODE_MARKERS: dict[str, str] = {
    "console": "WOW64_PROBE_OK",
    "gui": "WOW64_GUI_PROBE_OK",
    "d3d9": "WOW64_D3D9_PROBE_OK",
    "d3d11": "WOW64_D3D11_PROBE_OK",
    "d3d9-draw": "WOW64_D3D9_DRAW_OK",
    "d3d11-draw": "WOW64_D3D11_DRAW_OK",
}

_GPU_PRESENTS_RE = re.compile(r"\bpresents=(\d+)\b")
_DIAG_FAIL_MARKER_RE = re.compile(r"\b(?:DX11|DX9|DXVK|AUDIO_PROBE|WOW64|SPLIT_WIN|MINIGAME)_[A-Z0-9_]*FAIL(?:=[^\s,;]+)?")
_MINIGAME_FRAME_STATE_RE = re.compile(r"\bMINIGAME_FRAME_STATE=([^\s]+)")
_MINIGAME_INPUT_DELTA_RE = re.compile(r"\bMINIGAME_INPUT_DELTA=([^\s]+)")
_MINIGAME_PIXEL_CHANGE_RE = re.compile(r"\bMINIGAME_PIXEL_CHANGE=([01]|true|false)\b", re.IGNORECASE)
_MINIGAME_PIXEL_READBACK_RE = re.compile(r"\bMINIGAME_PIXEL_READBACK=([^\s]+)")


def merge_console_texts(primary: str, extra: str) -> str:
    """Merge two console logs line-by-line, preserving order without duplicating identical lines."""
    if not extra:
        return primary
    if not primary:
        return extra
    primary_lines = primary.splitlines()
    seen = set(primary_lines)
    extra_unique = [ln for ln in extra.splitlines() if ln not in seen and not seen.add(ln)]
    if not extra_unique:
        return primary
    return "\n".join([*extra_unique, *primary_lines])


def merge_round_streamed_console_text(
    rounds_data: object,
    console_lines: list[str],
    round_console_ranges: dict[int, tuple[int, int]],
) -> None:
    """Merge real-time streamed console_lines per round into rounds_data[i]['console_text'] so DOM rollover never drops early markers."""
    if not isinstance(rounds_data, list):
        return
    for idx, r_entry in enumerate(rounds_data):
        if not isinstance(r_entry, dict):
            continue
        r_num = int(r_entry.get("round") or (idx + 1))
        bounds = round_console_ranges.get(r_num)
        if bounds is None:
            continue
        s_idx, e_idx = bounds
        streamed = "\n".join(console_lines[max(0, s_idx) : max(0, e_idx)])
        if streamed:
            r_entry["console_text"] = merge_console_texts(str(r_entry.get("console_text") or ""), streamed)


def extract_minigame_frame_states(text: str) -> list[str]:
    """Extract ordered MINIGAME_FRAME_STATE=<state> tokens from console/log text."""
    states: list[str] = []
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        for m in _MINIGAME_FRAME_STATE_RE.finditer(ln):
            st = m.group(1).strip()
            if st:
                states.append(st)
    return states


def extract_minigame_input_deltas(text: str) -> list[str]:
    """Extract ordered MINIGAME_INPUT_DELTA=<delta> tokens from console/log text."""
    deltas: list[str] = []
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        for m in _MINIGAME_INPUT_DELTA_RE.finditer(ln):
            dt = m.group(1).strip()
            if dt:
                deltas.append(dt)
    return deltas


def extract_minigame_pixel_change(text: str) -> bool | None:
    """Extract MINIGAME_PIXEL_CHANGE={0,1} boolean from console/log text."""
    seen: list[bool] = []
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        for m in _MINIGAME_PIXEL_CHANGE_RE.finditer(ln):
            seen.append(m.group(1).lower() in ("1", "true"))
    if not seen:
        return None
    return any(seen)


def extract_minigame_pixel_readbacks(text: str) -> list[dict[str, object]]:
    """Extract structured MINIGAME_PIXEL_READBACK= entries from console/log text."""
    out: list[dict[str, object]] = []
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        for m in _MINIGAME_PIXEL_READBACK_RE.finditer(ln):
            raw = m.group(1).strip()
            if not raw:
                continue
            entry: dict[str, object] = {"raw": raw}
            for part in raw.split(","):
                if ":" in part:
                    k, v = part.split(":", 1)
                    k = k.strip()
                    v = v.strip()
                    if k == "changed":
                        entry["changed"] = v.lower() in ("1", "true")
                    elif k in ("bg", "player"):
                        entry[k] = v
            out.append(entry)
    return out


def _is_nonzero_hex_pixel(val: object) -> bool | None:
    if not isinstance(val, str):
        return None
    s = val.strip()
    if not s:
        return None
    try:
        return int(s, 16) != 0
    except ValueError:
        return None
_WINESERVER_EXITED_RE = re.compile(
    r"\bDXVK_WINESERVER_EXITED(?:\s+status=(-?\d+)(?:\s+phase=([A-Za-z0-9_-]+))?|=([^\s,;]+))?"
)
_C000007B_RE = re.compile(r"\bc000007b\b", re.IGNORECASE)
_WINESERVER_TIMEOUT_RE = re.compile(
    r"\b(?:DXVK_WINESERVER_READY=0[^\r\n]*timeout|wineserver-wasm64[^\r\n]*timeout|timed?\s*out[^\r\n]*wineserver-wasm64)",
    re.IGNORECASE,
)
_RUNNER_START_PROFILE_RE = re.compile(r"\bDXVK_RUNNER_START\b[^\r\n]*?\bprofile=([A-Za-z0-9_-]+)")


def detect_runner_profile_mismatch(text_or_lines: str | list[str], expected_profile: str | None) -> str | None:
    if not expected_profile:
        return None
    lines = text_or_lines.splitlines() if isinstance(text_or_lines, str) else text_or_lines
    for line in lines:
        m = _RUNNER_START_PROFILE_RE.search(line)
        if m:
            actual = m.group(1)
            if actual != expected_profile:
                return (
                    f"runner profile mismatch: DXVK_RUNNER_START reported profile={actual!r}, "
                    f"expected --profile {expected_profile!r}"
                )
    return None
_DXVK_TIMING_RE = re.compile(
    r"\bDXVK_TIMING\s+xwayland_s=([0-9]+(?:\.[0-9]+)?)\s+explorer_s=([0-9]+(?:\.[0-9]+)?)\s+app_s=([0-9]+(?:\.[0-9]+)?)"
)


def parse_dxvk_timing(text: str) -> dict[str, float] | None:
    matches = _DXVK_TIMING_RE.findall(text)
    if not matches:
        return None
    xw_s, exp_s, app_s = matches[-1]
    return {
        "xwayland_s": float(xw_s),
        "explorer_s": float(exp_s),
        "app_s": float(app_s),
    }


def extract_diag_fail_markers(text: str, markers: object = None) -> list[str]:
    found: list[str] = []
    seen: set[str] = set()
    sources = [*(str(m) for m in markers)] if isinstance(markers, list) else []
    sources.append(text)
    for src in sources:
        for match in _DIAG_FAIL_MARKER_RE.findall(src):
            if match not in seen:
                seen.add(match)
                found.append(match)
        for m in _WINESERVER_EXITED_RE.finditer(src):
            status, phase, eq_val = m.groups()
            if status is not None and phase is not None:
                tok = f"DXVK_WINESERVER_EXITED(status={status},phase={phase})"
            elif status is not None:
                tok = f"DXVK_WINESERVER_EXITED(status={status})"
            elif eq_val is not None:
                tok = f"DXVK_WINESERVER_EXITED={eq_val}"
            else:
                tok = "DXVK_WINESERVER_EXITED"
            if tok not in seen:
                seen.add(tok)
                found.append(tok)
        if _C000007B_RE.search(src) and "c000007b" not in seen:
            seen.add("c000007b")
            found.append("c000007b")
        if _WINESERVER_TIMEOUT_RE.search(src) and "WINESERVER_WASM64_TIMEOUT" not in seen:
            seen.add("WINESERVER_WASM64_TIMEOUT")
            found.append("WINESERVER_WASM64_TIMEOUT")
    return found


_WINE_ERROR_TOKENS = (
    "ShellExecuteEx failed:",
    "err:",
    "winediag:",
    "Application could not be started",
)

_WASM_ERROR_TOKENS = (
    "[fex-code-arena] publish failed:",
    "error running user module:",
    "RuntimeError:",
)

_GPU_ERROR_TOKENS = (
    "[fex-gpu-error]",
    "[fex-gpu-service] uncapturederror",
)


def _extract_unique_matching_lines(text: str, tokens: tuple[str, ...], limit: int = 20) -> list[str]:
    """Extract up to `limit` unique lines containing any token in `tokens`."""
    found: list[str] = []
    seen: set[str] = set()
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if any(tok in line for tok in tokens):
            if line not in seen:
                seen.add(line)
                found.append(line)
                if len(found) >= limit:
                    break
    return found


def extract_wine_error_lines(text: str, limit: int = 20) -> list[str]:
    """Extract up to `limit` unique Wine diagnostic/error lines from round logs."""
    return _extract_unique_matching_lines(text, _WINE_ERROR_TOKENS, limit=limit)


def extract_wasm_error_lines(text: str, limit: int = 20) -> list[str]:
    """Extract up to `limit` unique Wasm/JIT compilation or RuntimeError lines from round logs."""
    return _extract_unique_matching_lines(text, _WASM_ERROR_TOKENS, limit=limit)


def extract_gpu_error_lines(text: str, limit: int = 20) -> list[str]:
    """Extract up to `limit` unique WebGPU error / uncapturederror lines from logs."""
    return _extract_unique_matching_lines(text, _GPU_ERROR_TOKENS, limit=limit)


def first_fatal_gpu_error(text: str) -> str | None:
    """Keep runtime GPU failures even if earlier validation warnings filled the diagnostic sample."""
    for line in text.splitlines():
        if not any(tag in line for tag in ("[fex-gpu-service]", "[fex-gpu-error]", "[fex-webgpu]")):
            continue
        if any(marker in line for marker in ("VK_ERROR_OUT_OF_DEVICE_MEMORY", "[Device] is lost", "device.lost (unknown)")):
            return line.strip()
    return None


_DXVK_WINESERVER_WASM64_RE = re.compile(r"\bDXVK_WINESERVER_WASM64=(0|1)\b")


def extract_wineserver_mode(text: str) -> str | None:
    """Infer 'wasm64' or 'x86_64' from DXVK_WINESERVER_WASM64=1|0 in console/log text."""
    matches = _DXVK_WINESERVER_WASM64_RE.findall(text)
    if not matches:
        return None
    return "wasm64" if matches[-1] == "1" else "x86_64"


def extract_gpu_trace_lines(text: str) -> list[str]:
    """Extract [fex-gpu-trace] lines in chronological order from console/log text."""
    return [ln.strip() for ln in text.splitlines() if "[fex-gpu-trace]" in ln and ln.strip()]


_PRESENT_MODE_RE = re.compile(r"\bpresentMode=([^\s,;]+)")


def extract_present_modes(lines: list[str]) -> list[str]:
    """Extract unique presentMode=<mode> values in order from GPU trace lines."""
    out: list[str] = []
    seen: set[str] = set()
    for ln in lines:
        for m in _PRESENT_MODE_RE.finditer(ln):
            val = m.group(1).strip()
            if val and val not in seen:
                seen.add(val)
                out.append(val)
    return out


def extract_gpu_present_pixel_samples(text: str) -> list[object]:
    """Extract [fex-gpu-present-px] payloads (parsed JSON dict when valid, else raw line)."""
    samples: list[object] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if "[fex-gpu-present-px]" not in line:
            continue
        after = line.split("[fex-gpu-present-px]", 1)[1].strip()
        if after.startswith("{"):
            try:
                parsed = json.loads(after)
                if isinstance(parsed, dict):
                    samples.append(parsed)
                    continue
            except json.JSONDecodeError:
                pass
        samples.append(line)
    return samples


def count_startup_split_samples(text: str) -> tuple[int, int]:
    """Count [APP] and [EXPLORER] [fex-sample] lines in console/log text."""
    app_count = 0
    explorer_count = 0
    for ln in text.splitlines():
        if "[fex-sample]" not in ln:
            continue
        if "[APP]" in ln:
            app_count += 1
        elif "[EXPLORER]" in ln:
            explorer_count += 1
    return app_count, explorer_count


def emit_live_gpu_console_lines(
    line: str,
    *,
    gpu_trace: bool,
    gpu_trace_lines: list[str],
    log_f: object | None = None,
) -> None:
    """Print live GPU error/present-px/trace lines and mirror them to --log-path."""
    emitted_to_log: list[str] = []
    if any(tok in line for tok in _GPU_ERROR_TOKENS):
        err_line = f"GPU_ERROR_LIVE: {line}"
        print(err_line, file=sys.stderr, flush=True)
        emitted_to_log.append(err_line)
    if "[fex-gpu-present-px]" in line:
        px_line = f"GPU_PRESENT_PX_LIVE: {line.strip()}"
        print(px_line, flush=True)
        emitted_to_log.append(px_line)
    if "[fex-gpu-trace]" in line:
        gpu_trace_lines.append(line.strip())
        if gpu_trace:
            if len(gpu_trace_lines) <= 80:
                tr_line = f"GPU_TRACE_LIVE: {line.strip()}"
                print(tr_line, flush=True)
                emitted_to_log.append(tr_line)
            elif len(gpu_trace_lines) == 81:
                trunc_line = "GPU_TRACE_LIVE: ... truncated after 80 lines ..."
                print(trunc_line, flush=True)
                emitted_to_log.append(trunc_line)
    if log_f is not None and emitted_to_log:
        for out_ln in emitted_to_log:
            log_f.write(out_ln + "\n")
        log_f.flush()


def extract_gpu_backend_from_status(gs_text: str) -> str | None:
    """Extract GPU backend identifier from #gpu-status or gpu_backend_info text."""
    s = gs_text.strip()
    if not s:
        return None
    m = re.search(r"\bgpu=([^\s;]+)", s)
    if m:
        return m.group(1)
    m_wb = re.search(r"(webgpu:[^\s;]+)", s)
    if m_wb:
        return m_wb.group(1)
    m_be = re.search(r"\bbackend=([^\s;]+)", s)
    if m_be:
        return m_be.group(1)
    return s


def emit_live_gpu_backend_to_log(
    gs_text: str,
    *,
    seen_backends: set[str],
    log_f: object | None = None,
) -> str | None:
    """Emit GPU_BACKEND_LIVE: <backend> once per unique backend and mirror to --log-path."""
    backend = extract_gpu_backend_from_status(gs_text)
    if not backend or backend in seen_backends:
        return None
    seen_backends.add(backend)
    out_line = f"GPU_BACKEND_LIVE: {backend}"
    print(out_line, flush=True)
    if log_f is not None:
        log_f.write(out_line + "\n")
        log_f.flush()
    return out_line
MILESTONE_SUBSTRINGS = (
    "DXVK_XWAYLAND_READY",
    "EXPLORER_STAGE=",
    "DXVK_EXPLORER_READY",
    "DXVK_WINESERVER_STAGE=",
    "DXVK_WINESERVER_EXITED",
    "c000007b",
    "WINE_READY_OK",
    "INPUT_PROBE_",
    "INPUT_KEY_",
    "INPUT_MOUSE_",
    "AUDIO_PROBE_",
    "WOW64_",
    "SPLIT_",
    "STARTUP_SPLIT_",
    "[fex-alsa]",
    "[fex-wl]",
    "DX9_",
    "DX11_",
    "MINIGAME_",
    "DXVK_APP_EXIT",
    "DXVK_TIMING",
    "DXVK_RUNNER_",
    "D3D11InternalCreateDevice",
    "[fex-gpu-trace]",
    "uncapturederror",
    "::vm-test::",
)


def format_milestone_line(line: str, elapsed_s: float) -> str | None:
    clean = line.rstrip("\r\n")
    if any(tok in clean for tok in MILESTONE_SUBSTRINGS):
        return f"[+{elapsed_s:7.2f}s] {clean}"
    return None


def extract_milestone_lines(text: str, elapsed_s: float) -> list[str]:
    out: list[str] = []
    for subline in text.splitlines():
        formatted = format_milestone_line(subline, elapsed_s)
        if formatted is not None:
            out.append(formatted)
    return out


DIAG_LINE_SUBSTRINGS = (
    "DXVK_",
    "DXVK_WINESERVER_STAGE=",
    "EXPLORER_STAGE=",
    "WINE_READY_OK",
    "SPLIT_",
    "STARTUP_SPLIT_",
    "DX9_",
    "DX11_",
    "[fex-vk",
    "[fex-thr]",
    "[fex-sample]",
    "[fex-slow-sys]",
    "[fex-mmap",
    "[vulkan-webgpu]",
    "[fex-webgpu]",
    "[fex-gpu-worker]",
    "[TID",
    "loaddll",
    "DXVK_RUNNER_",
    "err:",
    "warn:",
    "info:",
    "debug:",
    "::vm-test::",
    "[fex-code-arena] publish failed:",
    "error running user module:",
    "RuntimeError:",
)


def extract_diag_lines(all_text: str) -> list[str]:
    """Return deduplicated diagnostic lines from console/tail text for stdout emission."""
    seen: set[str] = set()
    out: list[str] = []
    for line in all_text.splitlines():
        if any(k in line for k in DIAG_LINE_SUBSTRINGS) and line not in seen:
            seen.add(line)
            out.append(line)
    return out


STAGE_LOG_SUBSTRINGS = ("EXPLORER_STAGE=", "DXVK_WINESERVER_STAGE=")
_ROUND_TAG_PREFIX_RE = re.compile(r"^(?:\[\+\s*[0-9]+(?:\.[0-9]+)?s\]\s*)?Round\s+(\d+):\s*(.*)$")


def _normalize_stage_log_line(
    ln: str, default_round: int | None = None
) -> tuple[int | None, str]:
    """Return (round_num_or_none, stripped_stage_payload) for deduplicating stage log lines."""
    s = ln.strip()
    if m := _ROUND_TAG_PREFIX_RE.match(s):
        return int(m.group(1)), m.group(2).strip()
    if s.startswith("[+") and "] " in s:
        s = s.split("] ", 1)[1].strip()
    return default_round, s


def flush_stage_lines_to_log(
    log_f: object,
    console_lines: list[str],
    tail_text: str,
    rounds_data: object = None,
) -> int:
    """Persist any EXPLORER_STAGE= / DXVK_WINESERVER_STAGE= lines from rounds_data or tail_text to log_f once per round."""
    if log_f is None:
        return 0
    seen_keys: set[tuple[int | None, str]] = set()
    payload_counts: dict[str, int] = {}
    for cl in console_lines:
        if any(tok in cl for tok in STAGE_LOG_SUBSTRINGS):
            r_tag, payload = _normalize_stage_log_line(cl)
            key = (r_tag, payload)
            if key not in seen_keys:
                seen_keys.add(key)
                payload_counts[payload] = payload_counts.get(payload, 0) + 1

    written = 0
    if isinstance(rounds_data, list):
        for idx, r in enumerate(rounds_data):
            if not isinstance(r, dict):
                continue
            raw_r = r.get("round", idx + 1)
            r_num = int(raw_r) if isinstance(raw_r, int) and not isinstance(raw_r, bool) else (idx + 1)
            for field in ("console_text", "log_text"):
                val = r.get(field)
                if not (isinstance(val, str) and val):
                    continue
                for ln in val.splitlines():
                    if not any(tok in ln for tok in STAGE_LOG_SUBSTRINGS):
                        continue
                    r_tag, payload = _normalize_stage_log_line(ln, default_round=r_num)
                    key = (r_tag, payload)
                    if key in seen_keys or (None, payload) in seen_keys:
                        continue
                    seen_keys.add(key)
                    payload_counts[payload] = payload_counts.get(payload, 0) + 1
                    out_ln = ln if _ROUND_TAG_PREFIX_RE.match(ln.strip()) else f"Round {r_num}: {payload}"
                    log_f.write(out_ln + "\n")
                    written += 1

    untagged_tail_seen: dict[str, int] = {}
    for ln in (tail_text or "").splitlines():
        if not any(tok in ln for tok in STAGE_LOG_SUBSTRINGS):
            continue
        r_tag, payload = _normalize_stage_log_line(ln)
        if r_tag is not None:
            key = (r_tag, payload)
            if key in seen_keys:
                continue
            seen_keys.add(key)
            payload_counts[payload] = payload_counts.get(payload, 0) + 1
            log_f.write(ln + "\n")
            written += 1
        else:
            occ = untagged_tail_seen.get(payload, 0) + 1
            untagged_tail_seen[payload] = occ
            if occ <= payload_counts.get(payload, 0):
                continue
            payload_counts[payload] = payload_counts.get(payload, 0) + 1
            seen_keys.add((None, payload))
            log_f.write(ln + "\n")
            written += 1

    if written > 0 and hasattr(log_f, "flush"):
        log_f.flush()
    return written


def _atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp.", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        os.replace(tmp_path, path)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def _atomic_write_text(path: Path, text: str) -> None:
    _atomic_write_bytes(path, text.encode("utf-8"))


def round_png_path(capture_png: Path, round_num: int) -> Path:
    suffix = capture_png.suffix or ".png"
    return capture_png.with_name(f"{capture_png.stem}.round{round_num}{suffix}")


def save_round_png_from_entry(r_entry: dict[str, object], capture_png: Path, round_num: int) -> Path | None:
    data_url = r_entry.get("canvas_png_data_url")
    if isinstance(data_url, str) and data_url.startswith("data:image/png;base64,"):
        dest = round_png_path(capture_png, round_num)
        _atomic_write_bytes(dest, base64.b64decode(data_url.split(",", 1)[1]))
        return dest
    return None


_VERIFY_PIXELS_MOD = None


def _get_verify_pixels_module():
    global _VERIFY_PIXELS_MOD
    if _VERIFY_PIXELS_MOD is None:
        mod_path = Path(__file__).resolve().parent / "verify-triangle-pixels.py"
        spec = importlib.util.spec_from_file_location("verify_triangle_pixels", mod_path)
        if spec is None or spec.loader is None:
            raise RuntimeError(f"Cannot load {mod_path}")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _VERIFY_PIXELS_MOD = mod
    return _VERIFY_PIXELS_MOD


_VERIFY_CUBE_PIXELS_MOD = None


def _get_verify_cube_pixels_module():
    global _VERIFY_CUBE_PIXELS_MOD
    if _VERIFY_CUBE_PIXELS_MOD is None:
        mod_path = Path(__file__).resolve().with_name("verify-cube-pixels.py")
        spec = importlib.util.spec_from_file_location("verify_cube_pixels", mod_path)
        if spec is None or spec.loader is None:
            raise RuntimeError(f"Cannot load {mod_path}")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _VERIFY_CUBE_PIXELS_MOD = mod
    return _VERIFY_CUBE_PIXELS_MOD


def verify_triangle_png_file(png_path: Path) -> dict[str, object]:
    try:
        mod = _get_verify_pixels_module()
        width, height, rgb = mod.load_image_rgb(png_path)
        return mod.verify_triangle_pixels(width, height, rgb)
    except Exception as exc:
        return {"ok": False, "error": str(exc), "path": str(png_path)}


def verify_cube_png_file(png_path: Path, bg_color: tuple[int, int, int] | None = None) -> dict[str, object]:
    try:
        mod = _get_verify_cube_pixels_module()
        width, height, rgb = mod.load_image_rgb(png_path)
        if bg_color is not None:
            return mod.verify_cube_pixels(width, height, rgb, bg_color=bg_color)
        return mod.verify_cube_pixels(width, height, rgb)
    except Exception as exc:
        return {"ok": False, "error": str(exc), "path": str(png_path)}


def verify_wow64_draw_png_file(png_path: Path) -> dict[str, object]:
    """Verify that a wow64-probe draw PNG contains rendered non-background pixels."""
    try:
        mod = _get_verify_pixels_module()
        width, height, rgb = mod.load_image_rgb(png_path)
        total_px = width * height
        if total_px <= 0 or len(rgb) < total_px * 3:
            return {"ok": False, "error": "empty or truncated PNG pixel buffer", "path": str(png_path)}
        br_off = (total_px - 1) * 3
        bg = (rgb[br_off], rgb[br_off + 1], rgb[br_off + 2])
        non_bg = 0
        non_zero = 0
        for i in range(0, total_px * 3, 3):
            r_px, g_px, b_px = rgb[i], rgb[i + 1], rgb[i + 2]
            if r_px > 0 or g_px > 0 or b_px > 0:
                non_zero += 1
            if abs(r_px - bg[0]) + abs(g_px - bg[1]) + abs(b_px - bg[2]) > 12:
                non_bg += 1
        return {
            "ok": non_bg > 1 and non_zero > 1,
            "nonBgCount": non_bg,
            "nonZeroCount": non_zero,
            "width": width,
            "height": height,
            "bgRgb": list(bg),
            "path": str(png_path),
        }
    except Exception as exc:
        return {"ok": False, "error": str(exc), "path": str(png_path)}


def compare_minigame_phase_pngs(ready_png: Path, input_changed_png: Path) -> dict[str, object]:
    """Compare ready vs input_changed PNGs for d3d11-minigame visual change."""
    try:
        mod = _get_verify_pixels_module()
        w1, h1, rgb1 = mod.load_image_rgb(ready_png)
        w2, h2, rgb2 = mod.load_image_rgb(input_changed_png)
        if w1 != w2 or h1 != h2:
            return {
                "ok": False,
                "error": f"dimension mismatch: {w1}x{h1} vs {w2}x{h2}",
                "differingPixels": 0,
                "readyNonZero": 0,
                "inputChangedNonZero": 0,
                "width": w1,
                "height": h1,
            }
        total_px = w1 * h1
        if total_px <= 0 or len(rgb1) < total_px * 3 or len(rgb2) < total_px * 3:
            return {
                "ok": False,
                "error": "empty or truncated PNG pixel buffer",
                "differingPixels": 0,
                "readyNonZero": 0,
                "inputChangedNonZero": 0,
                "width": w1,
                "height": h1,
            }
        ready_nz = 0
        ic_nz = 0
        diff_px = 0
        for i in range(0, total_px * 3, 3):
            r1, g1, b1 = rgb1[i], rgb1[i + 1], rgb1[i + 2]
            r2, g2, b2 = rgb2[i], rgb2[i + 1], rgb2[i + 2]
            if r1 > 0 or g1 > 0 or b1 > 0:
                ready_nz += 1
            if r2 > 0 or g2 > 0 or b2 > 0:
                ic_nz += 1
            if abs(r1 - r2) + abs(g1 - g2) + abs(b1 - b2) > 12:
                diff_px += 1
        return {
            "ok": ready_nz > 1 and ic_nz > 1 and diff_px > 10,
            "differingPixels": diff_px,
            "readyNonZero": ready_nz,
            "inputChangedNonZero": ic_nz,
            "width": w1,
            "height": h1,
        }
    except Exception as exc:
        return {
            "ok": False,
            "error": str(exc),
            "differingPixels": 0,
            "readyNonZero": 0,
            "inputChangedNonZero": 0,
            "width": 0,
            "height": 0,
        }


def verify_profile_png_file(png_path: Path, profile: str, interactive: bool = False) -> dict[str, object]:
    if profile in ("wow64-probe", "d3d11-minigame"):
        res = verify_wow64_draw_png_file(png_path)
    elif profile in CUBE_PROFILES:
        if profile == "d3d11-scene" and interactive:
            res = verify_cube_png_file(png_path, bg_color=D3D11_SCENE_INTERACTIVE_CLEAR_RGB)
        else:
            res = verify_cube_png_file(png_path)
    else:
        res = verify_triangle_png_file(png_path)
    if profile == "d3d11-minigame" and isinstance(res, dict) and res.get("ok"):
        w = res.get("width")
        h = res.get("height")
        if not isinstance(w, int) or isinstance(w, bool) or not isinstance(h, int) or isinstance(h, bool) or w < 64 or h < 64:
            return {
                **res,
                "ok": False,
                "error": f"PNG dimensions {w}x{h} < 64x64 (cursor canvas rejected)",
            }
    return res


def parse_gpu_presents(gpu_status: str | None, fallback: int | None = None) -> int:
    if isinstance(gpu_status, str):
        m = _GPU_PRESENTS_RE.search(gpu_status)
        if m:
            return int(m.group(1))
    if isinstance(fallback, int) and not isinstance(fallback, bool):
        return fallback
    return 0


def _evaluate_geometry_check(
    geom: object,
    prefix: str,
    failures: list[str],
) -> None:
    if not isinstance(geom, dict):
        failures.append(f"{prefix}missing geometry_check object for triangle profile")
        return
    if geom.get("ok") is not True:
        failures.append(f"{prefix}geometry_check.ok is {geom.get('ok')!r}, expected True")
        return
    non_zero = geom.get("nonZero")
    if isinstance(non_zero, int) and not isinstance(non_zero, bool) and non_zero <= 1:
        failures.append(f"{prefix}geometry_check.nonZero={non_zero}, expected > 1")
    non_bg = geom.get("nonBg")
    if isinstance(non_bg, int) and not isinstance(non_bg, bool) and non_bg <= 1:
        failures.append(f"{prefix}geometry_check.nonBg={non_bg}, expected > 1")


def format_pixel_failure_detail(pixel_check: dict[str, object]) -> str:
    if pixel_check.get("error"):
        return str(pixel_check["error"])
    parts = [
        f"nonBgCount={pixel_check.get('nonBgCount')!r}",
        f"nonBgBBox={pixel_check.get('nonBgBBox')!r}",
        f"cornersOk={pixel_check.get('cornersOk')!r}",
        f"centerOk={pixel_check.get('centerOk')!r}",
    ]
    if "verticesOk" in pixel_check:
        parts.append(f"verticesOk={pixel_check.get('verticesOk')!r}")
    if "colorsOk" in pixel_check:
        parts.append(f"colorsOk={pixel_check.get('colorsOk')!r}")
    if isinstance(pixel_check.get("presentColors"), list):
        parts.append(f"presentColors={pixel_check.get('presentColors')!r}")
    verts = pixel_check.get("vertices")
    if isinstance(verts, list) and verts:
        v_desc = ",".join(
            f"{v.get('name')}={v.get('rgb')}" for v in verts if isinstance(v, dict)
        )
        if v_desc:
            parts.append(f"vertices=[{v_desc}]")
    reasons = pixel_check.get("failureReasons")
    if isinstance(reasons, list) and reasons:
        parts.append(f"reasons={','.join(str(x) for x in reasons)}")
    return ", ".join(parts)


def compute_multi_round_timing_delta(round_summaries: list[dict[str, object]]) -> dict[str, object] | None:
    timings = [rs["timing"] for rs in round_summaries if isinstance(rs.get("timing"), dict)]
    if len(timings) < 2:
        return None
    t1, t2 = timings[0], timings[1]
    out: dict[str, object] = {}
    for key in ("xwayland_s", "explorer_s", "app_s"):
        v1 = t1.get(key)
        v2 = t2.get(key)
        if (
            isinstance(v1, (int, float))
            and not isinstance(v1, bool)
            and isinstance(v2, (int, float))
            and not isinstance(v2, bool)
        ):
            f1 = float(v1)
            f2 = float(v2)
            out[f"round1_{key}"] = round(f1, 3)
            out[f"round2_{key}"] = round(f2, 3)
            out[f"{key}_delta"] = round(f2 - f1, 3)
            out[f"{key}_speedup"] = round(f1 / f2, 3) if f2 > 0 else None
    return out or None


def compute_r1_to_r2_speedup(
    rounds: object,
    timing_delta: dict[str, object] | None,
) -> dict[str, float] | None:
    """Compute compact Round 1 -> Round 2 warm-cache speedup ratios."""
    if not isinstance(rounds, list) or len(rounds) < 2:
        return None
    out: dict[str, float] = {}
    if isinstance(timing_delta, dict):
        exp_sp = timing_delta.get("explorer_s_speedup")
        if isinstance(exp_sp, (int, float)) and not isinstance(exp_sp, bool):
            out["explorer_speedup"] = round(float(exp_sp), 3)
        app_sp = timing_delta.get("app_s_speedup")
        if isinstance(app_sp, (int, float)) and not isinstance(app_sp, bool):
            out["app_speedup"] = round(float(app_sp), 3)
    r1, r2 = rounds[0], rounds[1]
    if isinstance(r1, dict) and isinstance(r2, dict):
        ss1 = extract_startup_split_summary(
            f"{r1.get('console_text') or ''}\n{r1.get('log_text') or ''}",
            payload=r1,
        )
        ss2 = extract_startup_split_summary(
            f"{r2.get('console_text') or ''}\n{r2.get('log_text') or ''}",
            payload=r2,
        )
        if isinstance(ss1, dict) and isinstance(ss2, dict):
            for src_key, dst_key in (("noop_ms", "noop_speedup"), ("win_ms", "win_speedup")):
                v1 = ss1.get(src_key)
                v2 = ss2.get(src_key)
                if (
                    isinstance(v1, (int, float))
                    and not isinstance(v1, bool)
                    and isinstance(v2, (int, float))
                    and not isinstance(v2, bool)
                    and float(v2) > 0
                ):
                    out[dst_key] = round(float(v1) / float(v2), 3)
        cc1 = r1.get("codeCacheStats") if r1.get("codeCacheStats") is not None else r1.get("code_cache_stats")
        cc2 = r2.get("codeCacheStats") if r2.get("codeCacheStats") is not None else r2.get("code_cache_stats")
        if isinstance(cc1, dict) and isinstance(cc2, dict):
            m1 = cc1.get("misses")
            m2 = cc2.get("misses")
            if (
                isinstance(m1, (int, float))
                and not isinstance(m1, bool)
                and isinstance(m2, (int, float))
                and not isinstance(m2, bool)
                and float(m2) > 0
            ):
                out["misses_speedup"] = round(float(m1) / float(m2), 3)
            hr1 = (
                cc1.get("hitRate")
                if isinstance(cc1.get("hitRate"), (int, float)) and not isinstance(cc1.get("hitRate"), bool)
                else _compute_hit_rate(cc1)
            )
            hr2 = (
                cc2.get("hitRate")
                if isinstance(cc2.get("hitRate"), (int, float)) and not isinstance(cc2.get("hitRate"), bool)
                else _compute_hit_rate(cc2)
            )
            if hr1 is not None and hr2 is not None:
                out["r1_hit_rate"] = round(float(hr1), 4)
                out["r2_hit_rate"] = round(float(hr2), 4)
                out["hit_rate_delta"] = round(float(hr2) - float(hr1), 4)
                if float(hr1) > 0:
                    out["hit_rate_speedup"] = round(float(hr2) / float(hr1), 3)
    return out or None


def _parse_status_kv(status_str: str) -> dict[str, object]:
    """Parse space-separated key=value tokens into a typed dict."""
    kv: dict[str, object] = {}
    for tok in status_str.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            kv[k] = int(v) if v.isdigit() else v
    return kv


def validate_audio_status(
    payload: dict[str, object],
    profile: str,
    mode: str,
    failures: list[str],
) -> tuple[str | None, dict[str, object] | None]:
    raw_status = payload.get("audio_status")
    status_str = str(raw_status).strip() if raw_status is not None else ""
    kv: dict[str, object] = _parse_status_kv(status_str) if status_str else {}
    if profile == "audio-probe" and mode == "accept" and raw_status is not None:
        if not status_str:
            failures.append("audio_status is empty")
        else:
            state_val = str(kv.get("state") or "").lower()
            err_val = str(kv.get("error") or "").lower()
            if state_val in ("error", "closed") or err_val not in ("", "none", "0"):
                failures.append(f"audio_status unhealthy: {status_str!r}")
            elif isinstance(kv.get("frames"), int) and kv["frames"] <= 0:
                failures.append(f"audio_status frames={kv['frames']}, expected > 0")
    text_sources: list[str] = [str(payload.get("console_text") or ""), str(payload.get("log_text") or "")]
    rounds = payload.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict) and r.get("console_text"):
                text_sources.append(str(r["console_text"]))
    combined_audio_text = "\n".join(text_sources)
    m_whdr = re.findall(r"\bAUDIO_PROBE_WHDR_DONE=([01])\b", combined_audio_text)
    if m_whdr:
        kv["whdr_done"] = m_whdr[-1] == "1"
    m_wait = re.findall(r"\bAUDIO_PROBE_WAIT_MS=(\d+)\b", combined_audio_text)
    if m_wait:
        kv["wait_ms"] = int(m_wait[-1])
    if raw_status is None and not kv:
        return None, None
    return (status_str or None), (kv or None)


def _extract_wayland_compositor_detected(payload: dict[str, object]) -> bool | None:
    raw = payload.get("wayland_compositor_detected")
    if isinstance(raw, bool):
        return raw
    texts = [
        str(payload.get("console_text") or ""),
        str(payload.get("log_text") or ""),
    ]
    rounds = payload.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict):
                texts.append(str(r.get("console_text") or ""))
                texts.append(str(r.get("log_text") or ""))
    combined = "\n".join(t for t in texts if t)
    matches = re.findall(r"\bINPUT_PROBE_CDP_DISPATCHED\b[^\n]*?\bhasWayland=(True|False)\b", combined)
    if "True" in matches:
        return True
    if "False" in matches:
        return False
    return None


def validate_input_status(
    payload: dict[str, object],
    profile: str,
    mode: str,
    failures: list[str],
    interactive: bool = False,
) -> tuple[str | None, dict[str, object] | None]:
    wayland_detected = _extract_wayland_compositor_detected(payload)
    raw_status = payload.get("input_status")
    if raw_status is None:
        if wayland_detected is not None or profile in ("d3d11-minigame", "input-probe") or interactive:
            return None, {"wayland_compositor_detected": wayland_detected}
        return None, None
    status_str = str(raw_status).strip()
    kv = _parse_status_kv(status_str)
    if (profile == "input-probe" or (profile == "d3d11-scene" and interactive)) and mode == "accept":
        if not status_str:
            failures.append("input_status is empty")
        else:
            state_val = str(kv.get("state") or "").lower()
            if state_val in ("error", "closed", "disabled") or "error=" in status_str.lower():
                failures.append(f"input_status unhealthy: {status_str!r}")
            elif isinstance(kv.get("events"), int) and kv["events"] <= 0:
                failures.append(f"input_status events={kv['events']}, expected > 0")
            elif isinstance(kv.get("keys"), int) and isinstance(kv.get("mouse"), int) and kv["keys"] <= 0 and kv["mouse"] <= 0:
                failures.append("input_status keys=0 mouse=0, expected > 0")
    summary_dict: dict[str, object] | None = dict(kv) if kv else None
    if summary_dict is not None:
        if wayland_detected is not None:
            summary_dict["wayland_compositor_detected"] = wayland_detected
    elif wayland_detected is not None or profile in ("d3d11-minigame", "input-probe") or interactive:
        summary_dict = {"wayland_compositor_detected": wayland_detected}
    return (status_str or None), summary_dict


def _find_missing_markers(
    required_markers: list[str],
    marker_set: set[str],
    text: str,
    profile: str,
) -> list[str]:
    if profile == "wow64-probe" and required_markers == PROFILE_REQUIRED_MARKERS["wow64-probe"]:
        if any(m in marker_set or m in text for m in WOW64_MODE_MARKERS.values()):
            return []
        return ["WOW64_PROBE_OK"]
    return [m for m in required_markers if m not in marker_set and m not in text]


def _evaluate_single_round(
    r: dict[str, object],
    idx: int,
    required_markers: list[str],
    require_gpu_presents: int,
    mode: str,
    profile: str,
    failures: list[str],
    geom_failures: list[str] | None = None,
    interactive: bool = False,
    wow64_mode: str | None = None,
) -> None:
    prefix = f"round {r.get('round', idx + 1)}: "
    if r.get("result") != "PASS":
        failures.append(f"{prefix}result is {r.get('result')!r}, expected 'PASS'")
    if r.get("app_exit") != 0:
        failures.append(f"{prefix}app_exit is {r.get('app_exit')!r}, expected 0")
    if r.get("machine_closed") is not True:
        failures.append(f"{prefix}machine_closed is {r.get('machine_closed')!r}, expected True")
    # Older recordings lack both fields. A current runner publishes the
    # device results before reporting an application failure.
    if "devices_closed" in r or "devices_count" in r:
        if r.get("devices_closed") is not True:
            failures.append(f"{prefix}devices_closed is {r.get('devices_closed')!r}, expected True")
        count = r.get("devices_count")
        if type(count) is not int or count < 1:
            failures.append(f"{prefix}invalid devices_count {count!r}")
    if bool(r.get("timed_out", False)):
        failures.append(f"{prefix}timed out")
    if bool(r.get("stalled", False)):
        failures.append(f"{prefix}stalled")

    r_console = str(r.get("console_text") or "")
    if "::vm-test::fail" in r_console or "WINE_READY_FAIL" in r_console:
        failures.append(f"{prefix}observed failure marker in round output")
    diag_fails = extract_diag_fail_markers(r_console, r.get("markers"))
    if diag_fails:
        failures.append(f"{prefix}diagnostic failure marker(s): {', '.join(diag_fails)}")

    r_markers = set(str(m) for m in (r.get("markers") or []))
    for marker in _find_missing_markers(required_markers, r_markers, r_console, profile):
        failures.append(f"{prefix}missing required marker: {marker}")

    if profile == "d3d11-minigame" and mode == "accept":
        raw_states = r.get("minigame_frame_states")
        r_states = [str(s).strip() for s in raw_states if str(s).strip()] if isinstance(raw_states, list) else extract_minigame_frame_states(r_console)
        distinct_states = list(dict.fromkeys(r_states))
        if len(distinct_states) < 2:
            failures.append(
                f"{prefix}d3d11-minigame requires >= 2 distinct MINIGAME_FRAME_STATE= states, got {len(distinct_states)} ({distinct_states!r})"
            )

    r_presents = r.get("gpu_presents_delta")
    if not isinstance(r_presents, int) or isinstance(r_presents, bool) or r_presents < require_gpu_presents:
        failures.append(f"{prefix}gpu_presents_delta={r_presents!r} < required {require_gpu_presents}")

    r_page_errors = r.get("page_errors")
    if not isinstance(r_page_errors, list) or len(r_page_errors) > 0:
        failures.append(f"{prefix}page_errors must be empty, got {r_page_errors!r}")

    gf = geom_failures if geom_failures is not None else failures
    is_wow64_draw = profile == "wow64-probe" and wow64_mode in ("d3d9-draw", "d3d11-draw")
    is_non_bg_pixel_profile = is_wow64_draw or profile == "d3d11-minigame"
    if (profile in PIXEL_PROFILES or is_wow64_draw) and mode == "accept":
        if profile in PIXEL_PROFILES and profile != "d3d11-minigame":
            _evaluate_geometry_check(r.get("geometry_check"), prefix, gf)
        elif profile == "d3d11-minigame" and "geometry_check" in r:
            _evaluate_geometry_check(r.get("geometry_check"), prefix, gf)
        if is_non_bg_pixel_profile and "canvas_non_zero" in r:
            r_cnz = r.get("canvas_non_zero")
            if not isinstance(r_cnz, int) or isinstance(r_cnz, bool) or r_cnz <= 0:
                gf.append(f"{prefix}canvas_non_zero={r_cnz!r}, expected > 0")
        pixel_check = r.get("pixel_check")
        if pixel_check is None and isinstance(r.get("png_path"), str) and r["png_path"]:
            pixel_check = verify_profile_png_file(Path(r["png_path"]), profile, interactive=interactive)
            r["pixel_check"] = pixel_check
        if pixel_check is None:
            if is_non_bg_pixel_profile:
                label = f"wow64-probe {wow64_mode}" if is_wow64_draw else profile
                gf.append(f"{prefix}missing pixel evidence (pixel_check or png_path) for {label}")
        else:
            if not isinstance(pixel_check, dict) or pixel_check.get("ok") is not True:
                err_detail = (
                    format_pixel_failure_detail(pixel_check)
                    if isinstance(pixel_check, dict)
                    else "invalid pixel_check"
                )
                gf.append(f"{prefix}pixel_check failed ({profile}): {err_detail}")
            else:
                nb_count = pixel_check.get("nonBgCount")
                if (is_non_bg_pixel_profile and (not isinstance(nb_count, int) or isinstance(nb_count, bool) or nb_count <= 1)) or (
                    isinstance(nb_count, int) and not isinstance(nb_count, bool) and nb_count <= 1
                ):
                    gf.append(f"{prefix}pixel_check.nonBgCount={nb_count!r}, expected > 1")
                if profile == "d3d11-minigame" and ("width" in pixel_check or "height" in pixel_check):
                    pw, ph = pixel_check.get("width"), pixel_check.get("height")
                    if not isinstance(pw, int) or isinstance(pw, bool) or not isinstance(ph, int) or isinstance(ph, bool) or pw < 64 or ph < 64:
                        gf.append(f"{prefix}pixel_check dimensions {pw}x{ph} < 64x64 (cursor canvas rejected)")


def _diagnostic_fps_window(r: dict[str, object], requested_frames: int, actual_frames: int | None) -> dict[str, object] | None:
    """Return an FPS sample captured by this round only."""
    samples = r.get("gpu_fps_samples")
    if not isinstance(samples, list):
        return None
    eligible = [
        sample for sample in samples
        if isinstance(sample, dict)
        and isinstance(sample.get("present"), int)
        and not isinstance(sample.get("present"), bool)
        and sample["present"] <= (actual_frames if actual_frames is not None else requested_frames)
    ]
    if not eligible:
        return None
    sample = max(eligible, key=lambda item: item["present"])
    return {
        "present": sample["present"],
        "window_start_present": sample.get("windowStartPresent"),
        "window_frames": sample.get("windowFrames"),
        "interval_ms": sample.get("intervalMs"),
        "avg_frame_ms": sample.get("avgFrameMs"),
        "steady_fps": sample.get("steadyFps"),
    }


def _benchmark_check(state: dict[str, bool], issues: list[str], condition: bool,
                     message: str, *, missing: bool = False) -> None:
    if not condition:
        issues.append(message)
        state["incomplete" if missing else "failed"] = True


def evaluate_diagnostic_frame_benchmark(
    payload: dict[str, object], requested_frames: int, expected_rounds: int | None
) -> dict[str, object]:
    """Evaluate frame-stop evidence separately from strict app acceptance."""
    state = {"failed": False, "incomplete": False}
    issues: list[str] = []
    rounds = payload.get("rounds")
    rounds = rounds if isinstance(rounds, list) else []
    round_target = expected_rounds if expected_rounds is not None else len(rounds)

    _benchmark_check(state, issues, len(rounds) == round_target, f"expected {round_target} rounds, got {len(rounds)}")
    _benchmark_check(state, issues, round_target > 0, "no per-round frame evidence")
    for key, label in (("timed_out", "timeout"), ("stalled", "stall")):
        if key not in payload:
            _benchmark_check(state, issues, False, f"run {label} evidence is missing", missing=True)
        else:
            _benchmark_check(state, issues, payload.get(key) is False, f"run {label} detected")
    result = payload.get("result")
    if isinstance(result, str) and result.startswith("FAIL"):
        _benchmark_check(state, issues, False, "runner result is FAIL")
    elif result != "DIAG_STOP":
        _benchmark_check(state, issues, False, "runner did not report DIAG_STOP", missing=True)
    if payload.get("profile_mismatch"):
        _benchmark_check(state, issues, False, "runner profile mismatch")
    errors = payload.get("page_errors")
    _benchmark_check(state, issues, isinstance(errors, list), "run page-error evidence is missing", missing=True)
    if isinstance(errors, list) and errors:
        _benchmark_check(state, issues, False, f"run page errors: {len(errors)}")

    benchmark_rounds: list[dict[str, object]] = []
    for index, raw in enumerate(rounds):
        number = index + 1
        entry = raw if isinstance(raw, dict) else {}
        round_state = {"failed": False, "incomplete": False}
        round_issues: list[str] = []
        _benchmark_check(round_state, round_issues, isinstance(raw, dict), "round entry is not an object")

        actual = entry.get("actual_frames")
        actual = actual if isinstance(actual, int) and not isinstance(actual, bool) and actual >= 0 else None
        for key, expected in (
            ("round", number), ("actual_frames", requested_frames),
            ("stop_after_presents", requested_frames), ("stop_trigger_presents", requested_frames),
        ):
            if key not in entry or (key == "actual_frames" and actual is None):
                _benchmark_check(round_state, round_issues, False, f"{key} evidence is missing", missing=True)
            else:
                got = actual if key == "actual_frames" else entry.get(key)
                _benchmark_check(round_state, round_issues, got == expected,
                                 f"{key} is {got!r}, expected {expected}")

        if "stop_cause" not in entry or "stopped_after_presents" not in entry:
            _benchmark_check(round_state, round_issues, False, "stop cause evidence is missing", missing=True)
        else:
            _benchmark_check(round_state, round_issues,
                             entry.get("stop_cause") == "diagnostic-presents" and entry.get("stopped_after_presents") is True,
                             f"stop cause is {entry.get('stop_cause')!r}, expected diagnostic-presents")
        if "app_exit" not in entry:
            _benchmark_check(round_state, round_issues, False, "application-exit evidence is missing", missing=True)
        elif entry.get("app_exit") is not None:
            _benchmark_check(round_state, round_issues, False, f"application exited with code {entry.get('app_exit')!r}")

        for key, label in (("timed_out", "timeout"), ("stalled", "stall")):
            if key not in entry:
                _benchmark_check(round_state, round_issues, False, f"round {label} evidence is missing", missing=True)
            elif entry.get(key) is True:
                detail = f" at {actual}/{requested_frames} frames" if key == "timed_out" else ""
                _benchmark_check(round_state, round_issues, False, f"round {label}{detail}")
        result = entry.get("result")
        if result == "FAIL":
            _benchmark_check(round_state, round_issues, False, "runner round result is FAIL")
        elif result != "DIAGNOSTIC_STOP":
            _benchmark_check(round_state, round_issues, False, "runner round result is missing", missing=True)

        errors = entry.get("page_errors")
        _benchmark_check(round_state, round_issues, isinstance(errors, list), "round page-error evidence is missing", missing=True)
        if isinstance(errors, list) and errors:
            _benchmark_check(round_state, round_issues, False, f"round page errors: {len(errors)}")
        for key, label in (("machine_closed", "machine"), ("devices_closed", "devices")):
            if key not in entry:
                _benchmark_check(round_state, round_issues, False, f"{label}-close evidence is missing", missing=True)
            else:
                _benchmark_check(round_state, round_issues, entry.get(key) is True, f"{label} did not close cleanly")
        device_count = entry.get("devices_count")
        _benchmark_check(round_state, round_issues,
                         isinstance(device_count, int) and not isinstance(device_count, bool) and device_count > 0,
                         "attached-device count is missing or invalid", missing=True)

        fps = _diagnostic_fps_window(entry, requested_frames, actual)
        if fps is None:
            _benchmark_check(round_state, round_issues, False, "per-round frame interval/FPS sample is missing", missing=True)
        elif fps.get("present") == requested_frames:
            window_frames, interval = fps.get("window_frames"), fps.get("interval_ms")
            measured = (
                isinstance(window_frames, int) and not isinstance(window_frames, bool) and window_frames > 0
                and isinstance(interval, (int, float)) and not isinstance(interval, bool) and interval > 0
            )
            _benchmark_check(round_state, round_issues, measured,
                             "no measurable interval (a one-frame stop has no interval)", missing=True)
        elif actual == requested_frames:
            _benchmark_check(round_state, round_issues, False, "FPS sample misses the requested frame", missing=True)

        round_status = "FAIL" if round_state["failed"] else ("INCOMPLETE" if round_state["incomplete"] else "PASS")
        state["failed"] |= round_state["failed"]
        state["incomplete"] |= round_state["incomplete"]
        issues.extend(f"round {number}: {message}" for message in round_issues)
        machine_closed, devices_closed = entry.get("machine_closed") is True, entry.get("devices_closed") is True
        benchmark_rounds.append({
            "round": number, "status": round_status, "requested_frames": requested_frames,
            "requested_stop_cause": "diagnostic-presents", "stop_cause": entry.get("stop_cause"),
            "stop_trigger_presents": entry.get("stop_trigger_presents"), "actual_frames": actual,
            "app_exit": entry.get("app_exit"), "machine_closed": machine_closed,
            "devices_closed": devices_closed, "devices_count": device_count,
            "clean_close": machine_closed and devices_closed, "timed_out": entry.get("timed_out") is True,
            "page_errors_count": len(errors) if isinstance(errors, list) else None,
            "fps_window": fps, "issues": round_issues,
        })

    status = "FAIL" if state["failed"] else ("INCOMPLETE" if state["incomplete"] else "PASS")
    return {
        "name": "diagnostic-frame-stop", "status": status,
        "requested_frames_per_round": requested_frames, "expected_rounds": round_target,
        "rounds_count": len(rounds), "rounds": benchmark_rounds, "issues": issues,
    }


def evaluate_acceptance(
    payload: dict[str, object],
    required_markers: list[str],
    require_gpu_presents: int | None = None,
    mode: str = "accept",
    profile: str = "d3d11-probe",
    expect_negative: str | None = None,
    expected_rounds: int | None = None,
    gpu_trace: bool = False,
    wow64_mode: str | None = None,
    wineserver_mode: str | None = None,
    bcn: bool = False,
    dynamic_vb: bool = False,
    bc3: bool = False,
    chrome_low_mem: bool = False,
    input_probe_external: bool = False,
    interactive: bool = False,
    diagnostic_stop_after_presents: int = 0,
) -> tuple[bool, list[str], dict[str, object]]:
    eff_wow64_mode = wow64_mode or (payload.get("wow64_mode") if isinstance(payload.get("wow64_mode"), str) else None)
    is_wow64_draw = profile == "wow64-probe" and eff_wow64_mode in ("d3d9-draw", "d3d11-draw")
    if require_gpu_presents is None:
        if profile == "d3d11-minigame":
            require_gpu_presents = 2
        else:
            require_gpu_presents = 1 if (profile not in PROBE_PROFILES or is_wow64_draw) else 0
    eff_interactive = bool(interactive or payload.get("interactive") is True)
    effective_markers = list(required_markers)
    if (
        profile == "wow64-probe"
        and wow64_mode in WOW64_MODE_MARKERS
        and effective_markers == PROFILE_REQUIRED_MARKERS["wow64-probe"]
    ):
        effective_markers = [WOW64_MODE_MARKERS[wow64_mode]]
    if eff_interactive and profile == "d3d11-scene" and mode == "accept" and "DX11_SCENE_INTERACTIVE_INPUT_OK" not in effective_markers:
        effective_markers.append("DX11_SCENE_INTERACTIVE_INPUT_OK")
    failures: list[str] = []
    geom_failures: list[str] = []
    rounds_missing_geom_failure: list[int] = []

    result_val = payload.get("result")
    if result_val != "PASS":
        failures.append(f"result is {result_val!r}, expected 'PASS'")

    timed_out = bool(payload.get("timed_out", False))
    stalled = bool(payload.get("stalled", False))
    if timed_out:
        failures.append("run timed out")
    if stalled:
        failures.append("run stalled")
    explicit_mismatch = payload.get("profile_mismatch")
    if isinstance(explicit_mismatch, str) and explicit_mismatch:
        failures.append(explicit_mismatch)
    else:
        combined_mismatch_src = [
            str(payload.get("console_text") or ""),
            str(payload.get("log_text") or ""),
        ]
        if isinstance(payload.get("rounds"), list):
            for r in payload["rounds"]:
                if isinstance(r, dict) and r.get("console_text"):
                    combined_mismatch_src.append(str(r["console_text"]))
        detected_mismatch = detect_runner_profile_mismatch("\n".join(combined_mismatch_src), profile)
        if detected_mismatch:
            failures.append(detected_mismatch)

    page_errors = payload.get("page_errors")
    if not isinstance(page_errors, list) or len(page_errors) > 0:
        failures.append(f"page_errors must be empty, got {page_errors!r}")

    round_summaries: list[dict[str, object]] = []
    rounds = payload.get("rounds")
    if expected_rounds is not None and (expected_rounds > 1 or (isinstance(rounds, list) and len(rounds) > 0)):
        actual_rounds = len(rounds) if isinstance(rounds, list) else 0
        if actual_rounds != expected_rounds:
            failures.append(f"expected {expected_rounds} rounds, got {actual_rounds}")
    top_console_str = str(payload.get("console_text") or "")
    top_log_str = str(payload.get("log_text") or "")
    top_page_errs = payload.get("page_errors")
    top_page_err_str = "\n".join(str(pe) for pe in top_page_errs) if isinstance(top_page_errs, list) else ""

    if isinstance(rounds, list) and len(rounds) > 0:
        if len(rounds) == 1 and isinstance(rounds[0], dict) and payload.get("console_text"):
            rounds[0]["console_text"] = merge_console_texts(
                str(rounds[0].get("console_text") or ""),
                str(payload.get("console_text") or ""),
            )
        seen_round_nums: set[int] = set()
        for idx, r in enumerate(rounds):
            if not isinstance(r, dict):
                failures.append(f"round {idx + 1}: entry must be an object")
                continue
            r_num = r.get("round", idx + 1)
            if isinstance(r_num, int) and not isinstance(r_num, bool):
                if r_num in seen_round_nums:
                    failures.append(f"duplicate round number {r_num}")
                seen_round_nums.add(r_num)
            round_geom_failures: list[str] = []
            _evaluate_single_round(
                r,
                idx,
                effective_markers,
                require_gpu_presents,
                mode,
                profile,
                failures,
                round_geom_failures,
                interactive=eff_interactive,
                wow64_mode=eff_wow64_mode,
            )
            geom_failures.extend(round_geom_failures)
            if len(round_geom_failures) == 0:
                rounds_missing_geom_failure.append(int(r.get("round", idx + 1)))
            geom = r.get("geometry_check")
            px = r.get("pixel_check")
            non_bg_count = None
            non_bg_bbox = None
            if isinstance(px, dict):
                if isinstance(px.get("nonBgCount"), int) and not isinstance(px.get("nonBgCount"), bool):
                    non_bg_count = px.get("nonBgCount")
                if isinstance(px.get("nonBgBBox"), list) or px.get("nonBgBBox") is None:
                    non_bg_bbox = px.get("nonBgBBox")
            if non_bg_count is None and isinstance(geom, dict):
                if isinstance(geom.get("nonBg"), int) and not isinstance(geom.get("nonBg"), bool):
                    non_bg_count = geom.get("nonBg")
            r_console_str = str(r.get("console_text") or "")
            r_log_str = str(r.get("log_text") or "")
            r_page_errs = r.get("page_errors")
            r_page_err_str = "\n".join(str(pe) for pe in r_page_errs) if isinstance(r_page_errs, list) else ""
            r_diag_fails = extract_diag_fail_markers(r_console_str, r.get("markers"))
            r_wine_errors = extract_wine_error_lines(f"{r_console_str}\n{r_log_str}")
            r_wasm_errors = extract_wasm_error_lines(
                f"{r_console_str}\n{r_log_str}\n{r_page_err_str}\n{top_console_str}\n{top_log_str}\n{top_page_err_str}"
            )
            r_gpu_errors = extract_gpu_error_lines(
                f"{r_console_str}\n{r_log_str}\n{r_page_err_str}"
            )
            r_timing = parse_dxvk_timing(r_console_str)
            r_gpu_trace = r.get("gpu_trace")
            r_trace_count = (
                len(r_gpu_trace)
                if isinstance(r_gpu_trace, list)
                else r_console_str.count("[fex-gpu-trace]")
            )
            r_entry_summary: dict[str, object] = {
                "round": r.get("round", idx + 1),
                "result": r.get("result"),
                "app_exit": r.get("app_exit"),
                "gpu_presents": r.get("gpu_presents_delta"),
                "gpu_trace_count": r_trace_count,
                "machine_closed": r.get("machine_closed") is True,
                "devices_closed": r.get("devices_closed") if isinstance(r.get("devices_closed"), bool) else None,
                "devices_count": r.get("devices_count") if type(r.get("devices_count")) is int else None,
                "png_path": r.get("png_path") if isinstance(r.get("png_path"), str) else None,
                "nonBgCount": non_bg_count,
                "nonBgBBox": non_bg_bbox,
                "vertices": px.get("vertices") if isinstance(px, dict) and isinstance(px.get("vertices"), list) else None,
                "pixel_failures": px.get("failureReasons") if isinstance(px, dict) and isinstance(px.get("failureReasons"), list) else None,
                "diag_failures": r_diag_fails or None,
                "geometry_ok": geom.get("ok") if isinstance(geom, dict) else None,
                "pixel_ok": px.get("ok") if isinstance(px, dict) else None,
            }
            if isinstance(px, dict) and "colorsOk" in px:
                r_entry_summary["colorsOk"] = px.get("colorsOk")
            if isinstance(px, dict) and isinstance(px.get("presentColors"), list):
                r_entry_summary["presentColors"] = px.get("presentColors")
            if r_wine_errors:
                r_entry_summary["wine_errors"] = r_wine_errors
            if r_wasm_errors:
                r_entry_summary["wasm_errors"] = r_wasm_errors
            if r_gpu_errors:
                r_entry_summary["gpu_errors"] = r_gpu_errors
            if profile == "d3d11-minigame":
                r_diff = r.get("minigame_frame_diff")
                if not isinstance(r_diff, dict) and isinstance(r.get("png_path"), str) and r["png_path"]:
                    rp = Path(r["png_path"])
                    rp_ready = rp.with_name(f"{rp.stem}.ready{rp.suffix or '.png'}")
                    rp_ic = rp.with_name(f"{rp.stem}.input_changed{rp.suffix or '.png'}")
                    if rp_ready.is_file() and rp_ic.is_file():
                        r_diff = compare_minigame_phase_pngs(rp_ready, rp_ic)
                if isinstance(r_diff, dict):
                    r_entry_summary["minigame_frame_diff"] = r_diff
            if profile == "vulkan-readback" and mode == "accept" and "VK_READBACK_MISMATCH" in r_console_str:
                failures.append(f"round {r.get('round', idx + 1)}: VK_READBACK_MISMATCH detected")
            if r_timing is not None:
                r_entry_summary["timing"] = r_timing
            r_ws_ready_ms = extract_wineserver_ready_ms(f"{r_console_str}\n{r_log_str}")
            if r_ws_ready_ms is not None:
                r_entry_summary["wineserver_ready_ms"] = r_ws_ready_ms
            r_cc_stats = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
            if r_cc_stats is not None:
                r_entry_summary["codeCacheStats"] = r_cc_stats
            round_summaries.append(r_entry_summary)
        app_exit = payload.get("app_exit", rounds[-1].get("app_exit") if isinstance(rounds[-1], dict) else None)
        gpu_presents = sum(
            r.get("gpu_presents_delta", 0)
            for r in rounds
            if isinstance(r, dict) and isinstance(r.get("gpu_presents_delta"), int) and not isinstance(r.get("gpu_presents_delta"), bool)
        )
        canvas_non_zero = payload.get("canvas_non_zero")
        total_gpu_trace_count = sum(int(rs.get("gpu_trace_count") or 0) for rs in round_summaries)
        round_timings = [rs["timing"] for rs in round_summaries if isinstance(rs.get("timing"), dict)]
        if round_timings:
            top_timing = {
                "xwayland_s": round(sum(float(t["xwayland_s"]) for t in round_timings), 3),
                "explorer_s": round(sum(float(t["explorer_s"]) for t in round_timings), 3),
                "app_s": round(sum(float(t["app_s"]) for t in round_timings), 3),
            }
        else:
            top_timing = parse_dxvk_timing(f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}")
    else:
        app_exit = payload.get("app_exit")
        if app_exit != 0:
            failures.append(f"app_exit is {app_exit!r}, expected 0")

        console_text = str(payload.get("console_text") or "")
        log_text = str(payload.get("log_text") or "")
        combined_text = f"{console_text}\n{log_text}"
        if "::vm-test::fail" in combined_text or "WINE_READY_FAIL" in combined_text:
            failures.append("observed ::vm-test::fail or WINE_READY_FAIL marker in guest output")
        diag_fails = extract_diag_fail_markers(combined_text, payload.get("markers"))
        if diag_fails:
            failures.append(f"diagnostic failure marker(s): {', '.join(diag_fails)}")

        marker_set = set(str(m) for m in (payload.get("markers") or []))
        for marker in _find_missing_markers(effective_markers, marker_set, combined_text, profile):
            failures.append(f"missing required marker: {marker}")

        if profile == "d3d11-minigame" and mode == "accept":
            raw_states = payload.get("minigame_frame_states")
            top_states = [str(s).strip() for s in raw_states if str(s).strip()] if isinstance(raw_states, list) else extract_minigame_frame_states(combined_text)
            distinct_states = list(dict.fromkeys(top_states))
            if len(distinct_states) < 2:
                failures.append(
                    f"d3d11-minigame requires >= 2 distinct MINIGAME_FRAME_STATE= states, got {len(distinct_states)} ({distinct_states!r})"
                )

        gpu_status = payload.get("gpu_status")
        gpu_presents = parse_gpu_presents(
            gpu_status if isinstance(gpu_status, str) else None,
            payload.get("gpu_presents") if isinstance(payload.get("gpu_presents"), int) else None,
        )
        if gpu_presents < require_gpu_presents:
            failures.append(f"gpu_presents={gpu_presents} < required {require_gpu_presents}")

        canvas_non_zero = payload.get("canvas_non_zero")
        if (profile not in PROBE_PROFILES or (is_wow64_draw and "canvas_non_zero" in payload)) and (
            not isinstance(canvas_non_zero, int) or isinstance(canvas_non_zero, bool) or canvas_non_zero <= 0
        ):
            failures.append(f"canvas_non_zero={canvas_non_zero!r}, expected > 0")

        is_non_bg_pixel_profile = is_wow64_draw or profile == "d3d11-minigame"
        if profile in PIXEL_PROFILES and mode == "accept" and "geometry_check" in payload:
            _evaluate_geometry_check(payload.get("geometry_check"), "", geom_failures)
        if (profile in PIXEL_PROFILES or is_wow64_draw) and mode == "accept":
            pixel_check = payload.get("pixel_check")
            if pixel_check is None and isinstance(payload.get("png_path"), str) and payload["png_path"]:
                pixel_check = verify_profile_png_file(Path(payload["png_path"]), profile, interactive=eff_interactive)
                payload["pixel_check"] = pixel_check
            if pixel_check is None:
                if is_non_bg_pixel_profile:
                    label = f"wow64-probe {eff_wow64_mode}" if is_wow64_draw else profile
                    geom_failures.append(f"missing pixel evidence (pixel_check or png_path) for {label}")
            else:
                if not isinstance(pixel_check, dict) or pixel_check.get("ok") is not True:
                    err_detail = (
                        format_pixel_failure_detail(pixel_check)
                        if isinstance(pixel_check, dict)
                        else "invalid pixel_check"
                    )
                    geom_failures.append(f"pixel_check failed ({profile}): {err_detail}")
                else:
                    nb_count = pixel_check.get("nonBgCount")
                    if (is_non_bg_pixel_profile and (not isinstance(nb_count, int) or isinstance(nb_count, bool) or nb_count <= 1)) or (
                        isinstance(nb_count, int) and not isinstance(nb_count, bool) and nb_count <= 1
                    ):
                        geom_failures.append(f"pixel_check.nonBgCount={nb_count!r}, expected > 1")
                    if profile == "d3d11-minigame" and ("width" in pixel_check or "height" in pixel_check):
                        pw, ph = pixel_check.get("width"), pixel_check.get("height")
                        if not isinstance(pw, int) or isinstance(pw, bool) or not isinstance(ph, int) or isinstance(ph, bool) or pw < 64 or ph < 64:
                            geom_failures.append(f"pixel_check dimensions {pw}x{ph} < 64x64 (cursor canvas rejected)")
        if mode == "accept" and profile == "vulkan-readback" and "VK_READBACK_MISMATCH" in combined_text:
            failures.append("VK_READBACK_MISMATCH detected")
        p_gpu_trace = payload.get("gpu_trace")
        total_gpu_trace_count = (
            len(p_gpu_trace) if isinstance(p_gpu_trace, list) else combined_text.count("[fex-gpu-trace]")
        )
        top_timing = parse_dxvk_timing(combined_text)

    negative_matched = False
    if expect_negative == "no-draw":
        if profile not in PIXEL_PROFILES or mode != "accept":
            failures.append(f"expect_negative=no-draw requires triangle/cube profile and accept mode (got profile={profile}, mode={mode})")
        elif len(geom_failures) == 0:
            failures.append("expected no-draw negative test to fail geometry/pixel check, but it passed")
        elif len(rounds_missing_geom_failure) > 0:
            failures.append(
                f"expected no-draw negative test to fail geometry/pixel check in every round, but passed in round(s) {rounds_missing_geom_failure}"
            )
        elif len(failures) == 0:
            negative_matched = True
    else:
        failures.extend(geom_failures)

    if profile == "custom-app":
        # Streamed console output, saved round logs and offline summaries can
        # each be the only surviving evidence of a loss before a clean shutdown.
        gpu_sources = [top_console_str, top_log_str, top_page_err_str]
        for entry in rounds if isinstance(rounds, list) else ():
            if isinstance(entry, dict):
                gpu_sources.extend(str(entry.get(key) or "") for key in ("console_text", "log_text"))
                if isinstance(entry.get("gpu_errors"), list):
                    gpu_sources.extend(str(error) for error in entry["gpu_errors"])
        if isinstance(payload.get("gpu_errors"), list):
            gpu_sources.extend(str(error) for error in payload["gpu_errors"])
        for source in gpu_sources:
            error = first_fatal_gpu_error(source)
            if error:
                failures.append(f"fatal GPU error during application run: {error}")
                break

    audio_status_str, audio_summary = validate_audio_status(payload, profile, mode, failures)
    input_status_str, input_summary = validate_input_status(payload, profile, mode, failures, interactive=eff_interactive)
    timing_delta = compute_multi_round_timing_delta(round_summaries)

    top_gpu_status = payload.get("gpu_status") if isinstance(payload.get("gpu_status"), str) else ""
    all_trace_lines: list[str] = []
    if isinstance(payload.get("gpu_trace_lines"), list):
        all_trace_lines = [str(ln).strip() for ln in payload["gpu_trace_lines"] if str(ln).strip()]
    else:
        for r_item in (rounds if isinstance(rounds, list) else []):
            if isinstance(r_item, dict):
                if isinstance(r_item.get("gpu_trace"), list):
                    all_trace_lines.extend(str(ln).strip() for ln in r_item["gpu_trace"] if str(ln).strip())
                else:
                    all_trace_lines.extend(extract_gpu_trace_lines(str(r_item.get("console_text") or "")))
        if isinstance(payload.get("gpu_trace"), list):
            for ln in payload["gpu_trace"]:
                s_ln = str(ln).strip()
                if s_ln and s_ln not in all_trace_lines:
                    all_trace_lines.append(s_ln)
        else:
            for ln in extract_gpu_trace_lines(f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"):
                if ln not in all_trace_lines:
                    all_trace_lines.append(ln)
    if all_trace_lines:
        total_gpu_trace_count = max(total_gpu_trace_count, len(all_trace_lines))

    summary = {
        "mode": mode,
        "profile": profile,
        "expect_negative": expect_negative,
        "negative_matched": negative_matched,
        "ok": len(failures) == 0,
        "result": result_val,
        "app_exit": app_exit,
        "rounds_count": len(rounds) if isinstance(rounds, list) else 0,
        "rounds": round_summaries,
        "gpu_status": top_gpu_status,
        "gpu_presents": gpu_presents,
        "gpu_trace": bool(gpu_trace),
        "gpu_trace_count": total_gpu_trace_count,
        "canvas_non_zero": canvas_non_zero,
        "page_errors_count": len(page_errors) if isinstance(page_errors, list) else -1,
        "failures": failures,
    }
    if gpu_trace or all_trace_lines:
        summary["gpu_trace_lines"] = all_trace_lines
    present_modes = extract_present_modes(all_trace_lines)
    if present_modes:
        summary["present_modes"] = present_modes
        summary["presentMode"] = present_modes[-1]
    if top_timing is not None:
        summary["timing"] = top_timing
    if timing_delta is not None:
        summary["timing_delta"] = timing_delta
    top_cc_stats = payload.get("codeCacheStats") if payload.get("codeCacheStats") is not None else payload.get("code_cache_stats")
    if top_cc_stats is None:
        round_cc_list = [rs["codeCacheStats"] for rs in round_summaries if rs.get("codeCacheStats") is not None]
        if round_cc_list:
            top_cc_stats = round_cc_list[-1]
    if top_cc_stats is not None:
        summary["codeCacheStats"] = top_cc_stats
        cc_summary = summarize_code_cache_stats(top_cc_stats, round_summaries)
        if cc_summary is not None:
            summary["codeCacheSummary"] = cc_summary
    eff_wow64_mode = wow64_mode or (payload.get("wow64_mode") if isinstance(payload.get("wow64_mode"), str) else None)
    if eff_wow64_mode:
        summary["wow64_mode"] = eff_wow64_mode
    if profile == "d3d11-minigame":
        all_states: list[str] = []
        if isinstance(rounds, list) and rounds:
            for r in rounds:
                if isinstance(r, dict):
                    if isinstance(r.get("minigame_frame_states"), list):
                        all_states.extend(str(s).strip() for s in r["minigame_frame_states"] if str(s).strip())
                    else:
                        all_states.extend(extract_minigame_frame_states(str(r.get("console_text") or "")))
        if not all_states:
            if isinstance(payload.get("minigame_frame_states"), list):
                all_states.extend(str(s).strip() for s in payload["minigame_frame_states"] if str(s).strip())
            else:
                top_text = f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"
                all_states.extend(extract_minigame_frame_states(top_text))
        summary["minigame_frame_states"] = list(dict.fromkeys(all_states))

        all_deltas: list[str] = []
        px_changes: list[bool] = []
        if isinstance(rounds, list) and rounds:
            for r in rounds:
                if isinstance(r, dict):
                    if isinstance(r.get("minigame_input_deltas"), list):
                        all_deltas.extend(str(d).strip() for d in r["minigame_input_deltas"] if str(d).strip())
                    else:
                        all_deltas.extend(extract_minigame_input_deltas(str(r.get("console_text") or "")))
                    if isinstance(r.get("minigame_pixel_change"), bool):
                        px_changes.append(r["minigame_pixel_change"])
                    else:
                        r_pxc = extract_minigame_pixel_change(str(r.get("console_text") or ""))
                        if r_pxc is not None:
                            px_changes.append(r_pxc)
        if not all_deltas:
            if isinstance(payload.get("minigame_input_deltas"), list):
                all_deltas.extend(str(d).strip() for d in payload["minigame_input_deltas"] if str(d).strip())
            else:
                top_text = f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"
                all_deltas.extend(extract_minigame_input_deltas(top_text))
        if not px_changes:
            if isinstance(payload.get("minigame_pixel_change"), bool):
                px_changes.append(payload["minigame_pixel_change"])
            else:
                top_text = f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"
                t_pxc = extract_minigame_pixel_change(top_text)
                if t_pxc is not None:
                    px_changes.append(t_pxc)
        summary["minigame_input_deltas"] = list(dict.fromkeys(all_deltas))
        summary["minigame_pixel_change"] = any(px_changes) if px_changes else None

        all_readbacks: list[dict[str, object]] = []
        if isinstance(rounds, list) and rounds:
            for r in rounds:
                if isinstance(r, dict):
                    if isinstance(r.get("minigame_pixel_readbacks"), list):
                        all_readbacks.extend(rb for rb in r["minigame_pixel_readbacks"] if isinstance(rb, dict))
                    else:
                        all_readbacks.extend(extract_minigame_pixel_readbacks(str(r.get("console_text") or "")))
        if not all_readbacks:
            if isinstance(payload.get("minigame_pixel_readbacks"), list):
                all_readbacks.extend(rb for rb in payload["minigame_pixel_readbacks"] if isinstance(rb, dict))
            else:
                top_text = f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"
                all_readbacks.extend(extract_minigame_pixel_readbacks(top_text))
        summary["minigame_pixel_readbacks"] = all_readbacks
        rb_changed_vals = [bool(rb.get("changed")) for rb in all_readbacks if "changed" in rb]
        summary["readback_changed"] = any(rb_changed_vals) if rb_changed_vals else None
        rb_nonzero_vals: list[bool] = []
        for rb in all_readbacks:
            for key in ("bg", "player"):
                nz = _is_nonzero_hex_pixel(rb.get(key))
                if nz is not None:
                    rb_nonzero_vals.append(nz)
        summary["readback_nonzero"] = any(rb_nonzero_vals) if rb_nonzero_vals else None
        round_diffs = [
            rs["minigame_frame_diff"]
            for rs in round_summaries
            if isinstance(rs, dict) and isinstance(rs.get("minigame_frame_diff"), dict)
        ]
        top_diff = payload.get("minigame_frame_diff") if isinstance(payload.get("minigame_frame_diff"), dict) else None
        if top_diff is None and not round_diffs and isinstance(payload.get("png_path"), str) and payload["png_path"]:
            pp = Path(payload["png_path"])
            pp_ready = pp.with_name(f"{pp.stem}.ready{pp.suffix or '.png'}")
            pp_ic = pp.with_name(f"{pp.stem}.input_changed{pp.suffix or '.png'}")
            if pp_ready.is_file() and pp_ic.is_file():
                top_diff = compare_minigame_phase_pngs(pp_ready, pp_ic)
        eff_diff = top_diff if top_diff is not None else (round_diffs[-1] if round_diffs else None)
        if eff_diff is not None:
            summary["minigame_frame_diff"] = eff_diff
        if mode == "accept":
            if isinstance(rounds, list) and rounds:
                if canvas_non_zero is not None:
                    cnz_ok = isinstance(canvas_non_zero, int) and not isinstance(canvas_non_zero, bool) and canvas_non_zero > 0
                    if not cnz_ok:
                        failures.append(f"canvas_non_zero={canvas_non_zero!r}, expected > 0")
                else:
                    cnz_ok = all(
                        isinstance(r, dict)
                        and isinstance(r.get("canvas_non_zero"), int)
                        and not isinstance(r.get("canvas_non_zero"), bool)
                        and r["canvas_non_zero"] > 0
                        for r in rounds
                    )
                    if not cnz_ok:
                        failures.append("canvas_non_zero is required (> 0) for d3d11-minigame")
            else:
                cnz_ok = isinstance(canvas_non_zero, int) and not isinstance(canvas_non_zero, bool) and canvas_non_zero > 0
            all_diffs = [*round_diffs, *([top_diff] if top_diff is not None else [])]
            diffs_ok = bool(all_diffs) and all(d.get("ok") is True for d in all_diffs)
            for d in all_diffs:
                if not d.get("ok"):
                    err_msg = d.get("error") or (
                        f"differingPixels={d.get('differingPixels')!r}, "
                        f"readyNonZero={d.get('readyNonZero')!r}, "
                        f"inputChangedNonZero={d.get('inputChangedNonZero')!r}"
                    )
                    failures.append(f"minigame_frame_diff failed: {err_msg}")
                    break
            has_canvas_diff_proof = cnz_ok and diffs_ok
            if all_readbacks and all(
                str(rb.get("bg") or "").strip().lower() == "0x00000000"
                and str(rb.get("player") or "").strip().lower() == "0x00000000"
                for rb in all_readbacks
            ):
                if not has_canvas_diff_proof:
                    failures.append("MINIGAME_PIXEL_READBACK all-zero (bg=0x00000000, player=0x00000000)")
            summary["ok"] = len(failures) == 0
    all_ws_text = "\n".join(
        [
            str(payload.get("console_text") or ""),
            str(payload.get("log_text") or ""),
            *[
                f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
                for r in (rounds if isinstance(rounds, list) else [])
                if isinstance(r, dict)
            ],
        ]
    )
    if profile == "vulkan-readback":
        if "VK_READBACK_MISMATCH" in all_ws_text:
            summary["vk_readback"] = "mismatch"
        elif "VK_READBACK_COHERENT_OK" in all_ws_text:
            summary["vk_readback"] = "ok"
    inferred_ws_mode = extract_wineserver_mode(all_ws_text)
    raw_ws_mode = wineserver_mode or (payload.get("wineserver_mode") if isinstance(payload.get("wineserver_mode"), str) else None)
    eff_ws_mode = inferred_ws_mode if (raw_ws_mode in (None, "", "auto") and inferred_ws_mode) else raw_ws_mode
    if eff_ws_mode:
        summary["wineserver_mode"] = eff_ws_mode
        summary["wineserver"] = {"mode": eff_ws_mode}
    if bcn or payload.get("bcn") is True:
        summary["bcn"] = True
    if bc3 or payload.get("bc3") is True:
        summary["bc3"] = True
    if dynamic_vb or payload.get("dynamicVb") is True or payload.get("dynamic_vb") is True:
        summary["dynamicVb"] = True
    if chrome_low_mem or payload.get("chrome_low_mem") is True:
        summary["chrome_low_mem"] = True
    if input_probe_external or payload.get("input_probe_external") is True:
        summary["input_probe_external"] = True
    if interactive or payload.get("interactive") is True:
        summary["interactive"] = True
    if audio_status_str is not None:
        summary["audio_status"] = audio_status_str
    if audio_summary is not None:
        summary["audio_summary"] = audio_summary
    if input_status_str is not None:
        summary["input_status"] = input_status_str
    if input_summary is not None:
        summary["input_summary"] = input_summary
    if diagnostic_stop_after_presents > 0 and mode == "diag":
        summary["benchmark_outcome"] = evaluate_diagnostic_frame_benchmark(
            payload,
            diagnostic_stop_after_presents,
            expected_rounds,
        )
    startup_combined_text = "\n".join(
        [
            str(payload.get("console_text") or ""),
            str(payload.get("log_text") or ""),
            *[str(rs.get("console_text") or "") for rs in round_summaries if isinstance(rs, dict)],
            *[
                f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
                for r in (rounds if isinstance(rounds, list) else [])
                if isinstance(r, dict)
            ],
        ]
    )
    startup_split_summary = extract_startup_split_summary(startup_combined_text, payload=payload)
    if startup_split_summary is not None:
        summary["startup_split"] = startup_split_summary
    explorer_stages_summary = extract_explorer_stages(startup_combined_text, payload=payload)
    if explorer_stages_summary is not None:
        summary["explorer_stages"] = explorer_stages_summary
    ws_ready_by_round = {
        f"round{rs.get('round')}": rs["wineserver_ready_ms"]
        for rs in round_summaries
        if isinstance(rs, dict) and isinstance(rs.get("wineserver_ready_ms"), int) and not isinstance(rs.get("wineserver_ready_ms"), bool)
    }
    if ws_ready_by_round:
        summary["wineserver_ready_ms"] = next(iter(ws_ready_by_round.values()))
        if len(ws_ready_by_round) >= 2:
            summary["wineserver_ready_ms_by_round"] = ws_ready_by_round
    else:
        top_ws_ready_ms = extract_wineserver_ready_ms(startup_combined_text)
        if top_ws_ready_ms is None:
            raw_ws_r = payload.get("wineserver_ready_ms")
            if isinstance(raw_ws_r, int) and not isinstance(raw_ws_r, bool):
                top_ws_ready_ms = raw_ws_r
        if top_ws_ready_ms is not None:
            summary["wineserver_ready_ms"] = top_ws_ready_ms
        raw_ws_br = payload.get("wineserver_ready_ms_by_round")
        if isinstance(raw_ws_br, dict) and raw_ws_br and "wineserver_ready_ms_by_round" not in summary:
            summary["wineserver_ready_ms_by_round"] = dict(raw_ws_br)
    r1_to_r2 = compute_r1_to_r2_speedup(rounds, timing_delta)
    if r1_to_r2 is not None:
        summary["r1_to_r2"] = r1_to_r2
    if profile == "startup-split":
        top_sample_text = f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}"
        if top_sample_text.strip():
            app_samples, explorer_samples = count_startup_split_samples(top_sample_text)
        else:
            round_sample_text = "\n".join(
                f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
                for r in (rounds if isinstance(rounds, list) else [])
                if isinstance(r, dict)
            )
            app_samples, explorer_samples = count_startup_split_samples(round_sample_text)
        summary["app_sample_count"] = app_samples
        summary["explorer_sample_count"] = explorer_samples
    if profile == "wow64-probe":
        wow64_probe_summary = extract_wow64_probe_summary(
            "\n".join(
                [
                    str(payload.get("console_text") or ""),
                    str(payload.get("log_text") or ""),
                    *[str(rs.get("console_text") or "") for rs in round_summaries if isinstance(rs, dict)],
                ]
            ),
            payload=payload,
            wow64_mode=eff_wow64_mode,
        )
        if wow64_probe_summary is not None:
            summary["wow64_probe"] = wow64_probe_summary
    host_mem = payload.get("host_mem") if isinstance(payload.get("host_mem"), dict) else payload.get("hostMem")
    if isinstance(host_mem, dict) and host_mem:
        summary["host_mem"] = host_mem
    all_diag_fails: list[str] = []
    seen_diag: set[str] = set()
    for rs in round_summaries:
        for df in rs.get("diag_failures") or []:
            if df not in seen_diag:
                seen_diag.add(df)
                all_diag_fails.append(df)
    for df in extract_diag_fail_markers(str(payload.get("console_text") or "")):
        if df not in seen_diag:
            seen_diag.add(df)
            all_diag_fails.append(df)
    if all_diag_fails:
        summary["diag_failures"] = all_diag_fails
    all_gpu_errors: list[str] = []
    seen_gpu_errs: set[str] = set()
    for rs in round_summaries:
        for ge in rs.get("gpu_errors") or []:
            if ge not in seen_gpu_errs:
                seen_gpu_errs.add(ge)
                all_gpu_errors.append(ge)
    top_gpu_text = "\n".join(
        [
            str(payload.get("console_text") or ""),
            str(payload.get("log_text") or ""),
            "\n".join(str(pe) for pe in page_errors) if isinstance(page_errors, list) else "",
        ]
    )
    for ge in extract_gpu_error_lines(top_gpu_text):
        if ge not in seen_gpu_errs:
            seen_gpu_errs.add(ge)
            all_gpu_errors.append(ge)
    if isinstance(payload.get("gpu_errors"), list):
        for ge in payload["gpu_errors"]:
            s_ge = str(ge).strip()
            if s_ge and s_ge not in seen_gpu_errs:
                seen_gpu_errs.add(s_ge)
                all_gpu_errors.append(s_ge)
    if all_gpu_errors:
        summary["gpu_errors"] = all_gpu_errors
    all_syscall_faults = extract_handle_syscall_fault_lines(
        "\n".join(
            [
                str(payload.get("console_text") or ""),
                str(payload.get("log_text") or ""),
                *[
                    f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
                    for r in (rounds if isinstance(rounds, list) else [])
                    if isinstance(r, dict)
                ],
                *[str(rs.get("console_text") or "") for rs in round_summaries if isinstance(rs, dict)],
            ]
        )
    )
    if all_syscall_faults:
        summary["handle_syscall_faults"] = all_syscall_faults
    all_dxvk_mem_errors = extract_dxvk_memory_errors(
        "\n".join(
            [
                str(payload.get("console_text") or ""),
                str(payload.get("log_text") or ""),
                *[
                    f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
                    for r in (rounds if isinstance(rounds, list) else [])
                    if isinstance(r, dict)
                ],
                *[str(rs.get("console_text") or "") for rs in round_summaries if isinstance(rs, dict)],
            ]
        )
    )
    if all_dxvk_mem_errors:
        summary["dxvk_memory_errors"] = all_dxvk_mem_errors
    all_present_px: list[object] = []
    if isinstance(payload.get("gpu_present_pixel_samples"), list):
        all_present_px.extend(payload["gpu_present_pixel_samples"])
    else:
        for r_item in (rounds if isinstance(rounds, list) else []):
            if isinstance(r_item, dict):
                if isinstance(r_item.get("gpu_present_pixel_samples"), list):
                    all_present_px.extend(r_item["gpu_present_pixel_samples"])
                else:
                    all_present_px.extend(extract_gpu_present_pixel_samples(str(r_item.get("console_text") or "")))
        if not all_present_px:
            all_present_px.extend(
                extract_gpu_present_pixel_samples(f"{payload.get('console_text') or ''}\n{payload.get('log_text') or ''}")
            )
    if all_present_px:
        summary["gpu_present_pixel_samples"] = all_present_px
    return len(failures) == 0, failures, summary


def _fmt_cell(val: object, default: str = "-") -> str:
    return default if val is None else str(val)


def _format_benchmark_table(outcome: object) -> list[str]:
    if not isinstance(outcome, dict):
        return []
    lines = [
        "",
        f"benchmark_outcome: {outcome.get('name')} status={outcome.get('status')} "
        f"requested_frames={outcome.get('requested_frames_per_round')} rounds={outcome.get('rounds_count')}/{outcome.get('expected_rounds')}",
    ]
    rounds = outcome.get("rounds")
    if not isinstance(rounds, list) or not rounds:
        lines.append("(no benchmark round entries)")
    else:
        for entry in rounds:
            if not isinstance(entry, dict):
                continue
            frames = f"{_fmt_cell(entry.get('actual_frames'))}/{_fmt_cell(entry.get('requested_frames'))}"
            fps = entry.get("fps_window")
            window = "-"
            if isinstance(fps, dict):
                interval = fps.get("interval_ms")
                fps_value = fps.get("steady_fps")
                frames_in_window = fps.get("window_frames")
                window = f"{_fmt_cell(frames_in_window)}f"
                if isinstance(interval, (int, float)) and not isinstance(interval, bool):
                    window += f"/{interval:g}ms"
                if isinstance(fps_value, (int, float)) and not isinstance(fps_value, bool):
                    window += f"/{fps_value:g}fps"
            lines.append(
                f"round {entry.get('round')}: {entry.get('status')} frames={frames} "
                f"requested_stop={entry.get('requested_stop_cause')} stop={_fmt_cell(entry.get('stop_cause'))} "
                f"trigger={_fmt_cell(entry.get('stop_trigger_presents'))} window={window} "
                f"devices={_fmt_cell(entry.get('devices_count'))} "
                f"clean_close={'yes' if entry.get('clean_close') is True else 'no'}"
            )
    issues = outcome.get("issues")
    if isinstance(issues, list) and issues:
        lines.append("benchmark issues: " + "; ".join(str(issue) for issue in issues))
    return lines


def _fmt_bool_status(val: object) -> str:
    if val is True:
        return "PASS"
    if val is False:
        return "FAIL"
    return "-"


def format_acceptance_table(summary: dict[str, object]) -> str:
    """Format a concise human-readable per-round table alongside ACCEPTANCE_SUMMARY."""
    expect_neg = summary.get("expect_negative") or "none"
    failures = summary.get("failures") if isinstance(summary.get("failures"), list) else []
    header = (
        f"ok={summary.get('ok')} mode={summary.get('mode')} profile={summary.get('profile')} "
        f"expect_negative={expect_neg} negative_matched={summary.get('negative_matched')} "
        f"rounds={summary.get('rounds_count')} presents={summary.get('gpu_presents')} "
        f"failures={len(failures)}"
    )
    if summary.get("gpu_trace") is True:
        header += f" gpu_trace={summary.get('gpu_trace_count', 0)}"
    pm = summary.get("presentMode")
    if not isinstance(pm, str) or not pm:
        pms = summary.get("present_modes")
        if isinstance(pms, list) and pms:
            pm = ",".join(str(x) for x in pms if str(x).strip())
    if isinstance(pm, str) and pm:
        header += f" presentMode={pm}"
    if summary.get("bcn") is True:
        header += " bcn=true"
    if summary.get("bc3") is True:
        header += " bc3=true"
    if summary.get("dynamicVb") is True:
        header += " dynamic_vb=true"
    if summary.get("chrome_low_mem") is True:
        header += " chrome_low_mem=true"
    if summary.get("input_probe_external") is True:
        header += " input_probe_external=true"
    ws_mode = summary.get("wineserver_mode")
    if isinstance(ws_mode, str) and ws_mode:
        header += f" wineserver_mode={ws_mode} wineserver={ws_mode}"
    ws_by_round = summary.get("wineserver_ready_ms_by_round")
    if (
        isinstance(ws_by_round, dict)
        and isinstance(ws_by_round.get("round1"), int)
        and not isinstance(ws_by_round.get("round1"), bool)
        and isinstance(ws_by_round.get("round2"), int)
        and not isinstance(ws_by_round.get("round2"), bool)
    ):
        header += f" wineserver_ready_ms={ws_by_round['round1']}->{ws_by_round['round2']}"
    elif isinstance(summary.get("wineserver_ready_ms"), int) and not isinstance(summary.get("wineserver_ready_ms"), bool):
        header += f" wineserver_ready_ms={summary['wineserver_ready_ms']}"
    vk_rb = summary.get("vk_readback")
    if isinstance(vk_rb, str) and vk_rb:
        header += f" vk_readback={vk_rb}"
    audio_sum = summary.get("audio_summary")
    if isinstance(audio_sum, dict):
        if "frames" in audio_sum:
            header += f" audio_frames={audio_sum['frames']}"
        if "state" in audio_sum:
            header += f" audio_state={audio_sum['state']}"
    input_sum = summary.get("input_summary")
    if isinstance(input_sum, dict):
        if "events" in input_sum:
            header += f" input_events={input_sum['events']}"
        if "state" in input_sum:
            header += f" input_state={input_sum['state']}"
    if summary.get("profile") == "d3d11-minigame":
        mg_states = summary.get("minigame_frame_states")
        if isinstance(mg_states, list):
            header += f" minigame_states={len(mg_states)}"
            if mg_states:
                header += f" minigame_frame_states={','.join(str(s) for s in mg_states[:8])}"
        mg_deltas = summary.get("minigame_input_deltas")
        if isinstance(mg_deltas, list) and mg_deltas:
            header += f" minigame_input_delta={','.join(str(d) for d in mg_deltas[:8])}"
        elif summary.get("minigame_input_delta") is not None:
            header += f" minigame_input_delta={summary['minigame_input_delta']}"
        mg_px_chg = summary.get("minigame_pixel_change")
        if isinstance(mg_px_chg, bool):
            header += f" minigame_pixel_change={'true' if mg_px_chg else 'false'}"
    mg_diff = summary.get("minigame_frame_diff")
    if isinstance(mg_diff, dict) and "differingPixels" in mg_diff:
        header += f" minigame_diff={mg_diff['differingPixels']}"
    gpu_errs = summary.get("gpu_errors")
    if isinstance(gpu_errs, list) and len(gpu_errs) > 0:
        header += f" gpu_errors={len(gpu_errs)}"
    sc_faults = summary.get("handle_syscall_faults")
    if isinstance(sc_faults, list) and len(sc_faults) > 0:
        header += f" syscall_faults={len(sc_faults)}"
    dxvk_mem_errs = summary.get("dxvk_memory_errors")
    if isinstance(dxvk_mem_errs, list) and len(dxvk_mem_errs) > 0:
        header += f" dxvk_mem_errs={len(dxvk_mem_errs)}"
    wow_probe = summary.get("wow64_probe")
    if isinstance(wow_probe, dict):
        d3d_stage = wow_probe.get("wow64_d3d_stage")
        if isinstance(d3d_stage, dict):
            for k in ("create_device_ms", "create_swapchain_ms", "draw_ms", "present_ms"):
                val = d3d_stage.get(k)
                if isinstance(val, int) and not isinstance(val, bool):
                    header += f" wow64_{k}={val}"
    td = summary.get("timing_delta")
    if isinstance(td, dict) and td.get("app_s_delta") is not None:
        header += f" app_delta={td['app_s_delta']}s"
        if td.get("app_s_speedup") is not None:
            header += f" app_speedup={td['app_s_speedup']}x"
    if summary.get("profile") == "startup-split":
        timing = summary.get("timing")
        if isinstance(timing, dict):
            exp_s = timing.get("explorer_s")
            if isinstance(exp_s, (int, float)) and not isinstance(exp_s, bool):
                header += f" explorer_s={exp_s}"
        ss = summary.get("startup_split")
        if isinstance(ss, dict):
            by_round = ss.get("by_round") if isinstance(ss.get("by_round"), dict) else None
            r1_ss = by_round.get("round1") if isinstance(by_round, dict) and isinstance(by_round.get("round1"), dict) else None
            r2_ss = by_round.get("round2") if isinstance(by_round, dict) and isinstance(by_round.get("round2"), dict) else None
            for k in ("noop_ms", "win_ms"):
                v1 = r1_ss.get(k) if isinstance(r1_ss, dict) else None
                v2 = r2_ss.get(k) if isinstance(r2_ss, dict) else None
                if (
                    isinstance(v1, (int, float))
                    and not isinstance(v1, bool)
                    and isinstance(v2, (int, float))
                    and not isinstance(v2, bool)
                ):
                    header += f" {k}={v1}->{v2}"
                else:
                    val = ss.get(k)
                    if isinstance(val, (int, float)) and not isinstance(val, bool):
                        header += f" {k}={val}"
            pe1 = r1_ss.get("pe_win_ms") if isinstance(r1_ss, dict) else None
            pe2 = r2_ss.get("pe_win_ms") if isinstance(r2_ss, dict) else None
            if (
                isinstance(pe1, (int, float))
                and not isinstance(pe1, bool)
                and isinstance(pe2, (int, float))
                and not isinstance(pe2, bool)
            ):
                header += f" pe_win_ms={pe1}->{pe2}"
            else:
                pe_win_ms = ss.get("pe_win_ms")
                if not (isinstance(pe_win_ms, (int, float)) and not isinstance(pe_win_ms, bool)):
                    pe_win_ms = ss.get("win_overhead_ms")
                if not (isinstance(pe_win_ms, (int, float)) and not isinstance(pe_win_ms, bool)):
                    n_v, w_v = ss.get("noop_ms"), ss.get("win_ms")
                    if (
                        isinstance(n_v, (int, float))
                        and not isinstance(n_v, bool)
                        and isinstance(w_v, (int, float))
                        and not isinstance(w_v, bool)
                    ):
                        pe_win_ms = w_v - n_v
                if isinstance(pe_win_ms, (int, float)) and not isinstance(pe_win_ms, bool):
                    header += f" pe_win_ms={pe_win_ms}"
    exp_stages = summary.get("explorer_stages")
    if isinstance(exp_stages, dict):
        r1_es = exp_stages.get("round1") if isinstance(exp_stages.get("round1"), dict) else None
        r2_es = exp_stages.get("round2") if isinstance(exp_stages.get("round2"), dict) else None
        for st_key, hdr_key in (
            ("first_trace", "explorer_first_trace_ms"),
            ("desktop_create", "explorer_desktop_create_ms"),
            ("x11drv_init", "explorer_x11drv_init_ms"),
            ("display_settings", "explorer_display_settings_ms"),
            ("systray_init", "explorer_systray_init_ms"),
            ("ready", "explorer_ready_ms"),
        ):
            flat_v = exp_stages.get(st_key)
            if isinstance(flat_v, int) and not isinstance(flat_v, bool):
                header += f" {hdr_key}={flat_v}"
            else:
                v1 = r1_es.get(st_key) if isinstance(r1_es, dict) else None
                v2 = r2_es.get(st_key) if isinstance(r2_es, dict) else None
                if isinstance(v1, int) and not isinstance(v1, bool) and isinstance(v2, int) and not isinstance(v2, bool):
                    header += f" {hdr_key}={v1}->{v2}"
                elif isinstance(v1, int) and not isinstance(v1, bool):
                    header += f" {hdr_key}={v1}"
    r12 = summary.get("r1_to_r2")
    if isinstance(r12, dict):
        for k in ("explorer_speedup", "app_speedup", "noop_speedup", "win_speedup", "misses_speedup", "hit_rate_speedup"):
            val = r12.get(k)
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                if k == "app_speedup" and " app_speedup=" in header:
                    continue
                header += f" {k}={val}x"
        if (
            summary.get("profile") == "startup-split"
            and isinstance(r12.get("r1_hit_rate"), (int, float))
            and not isinstance(r12.get("r1_hit_rate"), bool)
            and isinstance(r12.get("r2_hit_rate"), (int, float))
            and not isinstance(r12.get("r2_hit_rate"), bool)
        ):
            header += f" r1_to_r2_hit_rate={r12['r1_hit_rate']:.4f}->{r12['r2_hit_rate']:.4f}"
    hm = summary.get("host_mem")
    if isinstance(hm, dict):
        for key in (
            "peak_chrome_rss_mib",
            "peak_swap_used_mib",
            "min_mem_available_mib",
            "chrome_rss_mib_delta",
            "swap_used_mib_delta",
        ):
            if hm.get(key) is not None:
                header += f" {key}={hm[key]}"
    cc_sum = summary.get("codeCacheSummary")
    if isinstance(cc_sum, dict):
        for key in (
            "round1_idb_committed",
            "round2_hydrated",
            "lazyMaterializations",
            "lazyMaterializeMs",
            "gc_nudges",
            "gc_uncollected",
            "gc_idle_drops",
        ):
            if cc_sum.get(key) is not None:
                header += f" {key}={cc_sum[key]}"
        if cc_sum.get("compiledModuleShares") is not None:
            header += f" mod_shares={cc_sum['compiledModuleShares']}"
        if cc_sum.get("compiledModuleFallbacks") is not None:
            header += f" mod_fallbacks={cc_sum['compiledModuleFallbacks']}"
        if cc_sum.get("precompiledModules") is not None:
            header += f" precomp_mods={cc_sum['precompiledModules']}"
        if cc_sum.get("precompileMs") is not None:
            header += f" precomp_ms={cc_sum['precompileMs']}"
        if cc_sum.get("packedRebuilds") is not None:
            header += f" packed_rebuilds={cc_sum['packedRebuilds']}"
        elif isinstance(summary.get("hostHydrateStats"), dict) and summary["hostHydrateStats"].get("packedRebuilds") is not None:
            header += f" packed_rebuilds={summary['hostHydrateStats']['packedRebuilds']}"
        if cc_sum.get("packedAppends") is not None:
            header += f" packed_appends={cc_sum['packedAppends']}"
        elif isinstance(summary.get("hostHydrateStats"), dict) and summary["hostHydrateStats"].get("packedAppends") is not None:
            header += f" packed_appends={summary['hostHydrateStats']['packedAppends']}"
        if cc_sum.get("sharedModuleHits") is not None:
            header += f" shared_mod_hits={cc_sum['sharedModuleHits']}"
        if isinstance(cc_sum.get("hitRate"), (int, float)) and not isinstance(cc_sum.get("hitRate"), bool):
            header += f" hit_rate={cc_sum['hitRate']:.4f}"
        if (
            summary.get("profile") == "startup-split"
            and isinstance(cc_sum.get("misses"), int)
            and not isinstance(cc_sum.get("misses"), bool)
        ):
            header += f" misses={cc_sum['misses']}"
        if isinstance(cc_sum.get("evictions"), int) and not isinstance(cc_sum.get("evictions"), bool) and cc_sum["evictions"] >= 0:
            header += f" evictions={cc_sum['evictions']}"
        skip_reason = cc_sum.get("skipReason")
        if not isinstance(skip_reason, str) or not skip_reason:
            hd = cc_sum.get("hydrateDebug")
            if isinstance(hd, dict) and isinstance(hd.get("skipReason"), str):
                skip_reason = hd.get("skipReason")
        if isinstance(skip_reason, str) and skip_reason:
            header += f" skip_reason={skip_reason}"
    elif isinstance(summary.get("hostHydrateStats"), dict):
        if summary["hostHydrateStats"].get("packedRebuilds") is not None:
            header += f" packed_rebuilds={summary['hostHydrateStats']['packedRebuilds']}"
        if summary["hostHydrateStats"].get("packedAppends") is not None:
            header += f" packed_appends={summary['hostHydrateStats']['packedAppends']}"
    rounds = summary.get("rounds")
    if not isinstance(rounds, list) or len(rounds) == 0:
        lines = [header, "(no per-round entries)"]
        if failures:
            lines.append("failures: " + "; ".join(str(f) for f in failures))
        lines.extend(_format_benchmark_table(summary.get("benchmark_outcome")))
        return "\n".join(lines)

    cols = ("round", "result", "exit", "presents", "closed", "geom", "pixel", "nonBg", "bbox")
    rows: list[tuple[str, ...]] = []
    for r in rounds:
        if not isinstance(r, dict):
            continue
        px_status = _fmt_bool_status(r.get("pixel_ok"))
        px_failures = r.get("pixel_failures")
        if px_status == "FAIL" and isinstance(px_failures, list) and px_failures:
            px_status = f"FAIL({','.join(str(x) for x in px_failures)})"
        bbox = r.get("nonBgBBox")
        bbox_str = json.dumps(bbox) if isinstance(bbox, list) else "-"
        rows.append(
            (
                _fmt_cell(r.get("round")),
                _fmt_cell(r.get("result")),
                _fmt_cell(r.get("app_exit")),
                _fmt_cell(r.get("gpu_presents")),
                "yes" if r.get("machine_closed") is True else "no",
                _fmt_bool_status(r.get("geometry_ok")),
                px_status,
                _fmt_cell(r.get("nonBgCount")),
                bbox_str,
            )
        )

    if not rows:
        lines = [header, "(no per-round entries)"]
        if failures:
            lines.append("failures: " + "; ".join(str(f) for f in failures))
        return "\n".join(lines)

    widths = [max(len(cols[i]), *(len(row[i]) for row in rows)) for i in range(len(cols))]
    fmt_row = lambda cells: " | ".join(cells[i].ljust(widths[i]) for i in range(len(cols)))
    sep = "-+-".join("-" * w for w in widths)
    lines = [header, fmt_row(cols), sep, *(fmt_row(row) for row in rows)]
    if failures:
        lines.append("failures: " + "; ".join(str(f) for f in failures))
    lines.extend(_format_benchmark_table(summary.get("benchmark_outcome")))
    return "\n".join(lines)


def validate_output_paths(args: argparse.Namespace) -> None:
    out_flags: list[tuple[str, Path]] = []
    for flag, attr in (
        ("--log-path", "log_path"),
        ("--capture-png", "capture_png"),
        ("--json-out", "json_out"),
    ):
        val = getattr(args, attr, None)
        if val is None:
            continue
        if val.exists() and val.is_dir():
            raise ValueError(f"{flag} points to a directory: {val}")
        out_flags.append((flag, val))

    seen_out: dict[Path, str] = {}
    for flag, val in out_flags:
        resolved = val.resolve()
        if resolved in seen_out:
            raise ValueError(f"{seen_out[resolved]} and {flag} must not point to the same file")
        seen_out[resolved] = flag

    for in_flag, in_attr in (
        ("--self-test-eval", "self_test_eval"),
        ("--initramfs", "initramfs"),
        ("--disk-img", "disk_img"),
    ):
        in_val = getattr(args, in_attr, None)
        if in_val is None:
            continue
        in_resolved = in_val.resolve()
        if in_resolved in seen_out:
            raise ValueError(f"{seen_out[in_resolved]} must not point to the same file as {in_flag}")


def write_json_summary(path: Path | None, summary: dict[str, object]) -> None:
    if path is None:
        return
    if path.exists() and path.is_dir():
        raise ValueError(f"--json-out points to a directory: {path}")
    _atomic_write_text(path, json.dumps(summary, indent=2) + "\n")


WOW64_DRAW_RUNTIME_MODES = frozenset({"d3d9-draw", "d3d11-draw"})
WOW64_LONG_RUNTIME_MODES = frozenset({"d3d9", "d3d11"})
CUSTOM_APP_MAX_RUNTIME_SECONDS = 86400
DEFAULT_MAX_RUNTIME_SECONDS = 2400


def max_runtime_seconds_for_profile(profile: str | None) -> int:
    return CUSTOM_APP_MAX_RUNTIME_SECONDS if profile == "custom-app" else DEFAULT_MAX_RUNTIME_SECONDS


class _AcceptanceArgParser(argparse.ArgumentParser):
    def parse_args(self, args=None, namespace=None):
        ns = super().parse_args(args=args, namespace=namespace)
        if getattr(ns, "runtime_seconds", None) is None:
            prof = getattr(ns, "profile", None)
            if prof == "vulkan-readback":
                ns.runtime_seconds = 300
            elif prof == "wow64-probe":
                wm = getattr(ns, "wow64_mode", None)
                if wm == "d3d11-draw":
                    ns.runtime_seconds = 2400
                elif wm in WOW64_DRAW_RUNTIME_MODES:
                    ns.runtime_seconds = 2100
                elif wm in WOW64_LONG_RUNTIME_MODES:
                    ns.runtime_seconds = 1800
                else:
                    ns.runtime_seconds = 1500
            else:
                ns.runtime_seconds = 1500
        max_runtime = max_runtime_seconds_for_profile(getattr(ns, "profile", None))
        if ns.runtime_seconds < 1 or ns.runtime_seconds > max_runtime:
            self.error(f"--runtime-seconds must be in 1..{max_runtime} for profile {ns.profile}")
        return ns


def build_parser() -> argparse.ArgumentParser:
    parser = _AcceptanceArgParser(description=__doc__)
    parser.add_argument("--initramfs", type=Path, help="Path to initramfs.cpio")
    parser.add_argument("--disk-img", type=Path, help="Path to rootfs/disk image")
    parser.add_argument("--log-path", type=Path, help="Optional path to write acceptance JSON/log summary")
    parser.add_argument("--json-out", type=Path, help="Optional path to write structured acceptance JSON summary")
    parser.add_argument("--capture-png", type=Path, help="Optional path to save #fex-display screenshot PNG")
    parser.add_argument("--rounds", type=int, choices=[1, 2], default=1, help="Runner rounds (default: 1)")
    parser.add_argument(
        "--runtime-seconds",
        type=int,
        default=None,
        help="Guest runtimeSeconds budget (default: 2400 for wow64-probe d3d11-draw, 2100 for d3d9-draw, 1800 for d3d9/d3d11, 300 for vulkan-readback, 1500 otherwise; maximum 86400 for custom-app and 2400 otherwise)",
    )
    parser.add_argument(
        "--require-marker",
        action="append",
        dest="require_markers",
        default=None,
        help="Required stage marker (repeatable; defaults to DXVK 5-stage markers)",
    )
    parser.add_argument(
        "--require-gpu-presents",
        type=int,
        default=None,
        help="Minimum #gpu-status presents count (default: 0 for wow64-probe/input-probe/audio-probe, 1 otherwise)",
    )
    parser.add_argument("--mode", choices=["accept", "diag"], default="accept", help="Evaluation mode")
    parser.add_argument(
        "--profile",
        choices=["d3d9-triangle", "d3d9-cube", "d3d11-triangle", "d3d11-cube", "d3d11-scene", "d3d11-minigame", "d3d11-probe", "wow64-probe", "input-probe", "audio-probe", "startup-split", "vulkan-readback", "custom-app"],
        default="d3d11-probe",
        help="Runner & marker profile (default: d3d11-probe)",
    )
    parser.add_argument(
        "--disk-mode",
        choices=["opfs", "http-cow"],
        default="opfs",
        help="Browser guest disk mode: opfs (default) or http-cow (HTTP Range COW)",
    )
    parser.add_argument(
        "--wow64-mode",
        choices=sorted(WOW64_MODE_MARKERS.keys()),
        default=None,
        help="Optional wow64-probe mode to require a specific WOW64_*_PROBE_OK marker",
    )
    parser.add_argument(
        "--wineserver-mode",
        choices=["auto", "x86_64", "wasm64"],
        default=None,
        help="Optional wineserver mode metadata (e.g. x86_64 or wasm64) recorded in summary JSON",
    )
    parser.add_argument(
        "--bcn",
        action="store_true",
        help="Optional metadata flag indicating BCn texture compression is enabled",
    )
    parser.add_argument(
        "--bc3",
        action="store_true",
        help="Optional metadata flag indicating BC3_UNORM texture compression is enabled",
    )
    parser.add_argument(
        "--dynamic-vb",
        action="store_true",
        help="Optional metadata flag indicating dynamic vertex buffer updates are enabled",
    )
    parser.add_argument("--gpu-trace", action="store_true", help="Append &gpuTrace=1 to runner URL")
    parser.add_argument(
        "--diag-stop-after-presents",
        type=int,
        default=0,
        help="Run an explicitly requested diagnostic frame stop after N presents per round; acceptance remains strict",
    )
    parser.add_argument(
        "--chrome-low-mem",
        action="store_true",
        help="Enable memory-bounded Chrome/V8 flags (2 GiB JS heap, renderer-process-limit=1, round-end pressure GC)",
    )
    parser.add_argument(
        "--chrome-tmp-dir",
        type=Path,
        default=None,
        help="Directory for temporary Chrome user-data-dir (defaults to TMPDIR / tempfile.gettempdir())",
    )
    parser.add_argument(
        "--input-probe-external",
        action="store_true",
        help="Metadata flag indicating input-probe expects external CDP keyboard/mouse injection",
    )
    parser.add_argument(
        "--expect-negative",
        choices=["no-draw"],
        default=None,
        help="Expect a specific negative test outcome (e.g. 'no-draw')",
    )
    parser.add_argument(
        "--interactive",
        action="store_true",
        help="Enable interactive d3d11-scene CDP input dispatch and require DX11_SCENE_INTERACTIVE_INPUT_OK",
    )
    parser.add_argument(
        "--custom-poke-seconds",
        type=int,
        default=0,
        help="For custom-app, dispatch a generic CDP click + Escape/Space/Enter poke after N elapsed seconds (0 disables)",
    )
    parser.add_argument("--self-test-eval", type=Path, help="Evaluate a saved acceptance JSON payload and exit")
    return parser


def sanitize_opfs_name(disk_img: Path) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", disk_img.name).strip("._")
    if not cleaned:
        return "dxvk-accept.img"
    return cleaned[:96]


def resolve_live_paths(initramfs: Path, disk_img: Path | None) -> tuple[Path, Path | None]:
    resolved_initramfs = initramfs.resolve()
    if not resolved_initramfs.is_file():
        raise ValueError("--initramfs must point to an existing file")
    if resolved_initramfs.stat().st_size <= 0:
        raise ValueError("--initramfs file must be non-empty")

    resolved_disk: Path | None = None
    if disk_img is not None:
        resolved_disk = disk_img.resolve()
        if not resolved_disk.is_file():
            raise ValueError("--disk-img must point to an existing file")
        disk_size = resolved_disk.stat().st_size
        if disk_size <= 0 or (disk_size % 512) != 0:
            raise ValueError("--disk-img must be non-empty and 512-byte sector-aligned")
    return resolved_initramfs, resolved_disk


def find_debugfs_binary() -> str | None:
    override = os.environ.get("DEBUGFS_BIN")
    if override:
        return override if os.access(override, os.X_OK) else None
    for candidate in (shutil.which("debugfs"), "/usr/sbin/debugfs", "/sbin/debugfs"):
        if candidate and os.access(candidate, os.X_OK):
            return candidate
    return None


def preflight_disk_img_profile(
    disk_img: Path | None,
    expected_profile: str | None,
    debugfs_bin: str | None = None,
) -> str | None:
    if disk_img is None or not expected_profile or not disk_img.is_file():
        return None
    dbg = debugfs_bin if debugfs_bin is not None else find_debugfs_binary()
    if not dbg:
        return None
    try:
        res = subprocess.run(
            [dbg, "-R", 'cat "/etc/dxvk-runner-profile"', str(disk_img)],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    stderr_lower = (res.stderr or "").lower()
    if res.returncode != 0 or "file not found" in stderr_lower or "bad magic number" in stderr_lower:
        return None
    lines = [ln.strip() for ln in (res.stdout or "").splitlines() if ln.strip()]
    if not lines:
        return None
    actual = lines[0]
    if actual != expected_profile:
        return (
            f"disk-img /etc/dxvk-runner-profile mismatch: {disk_img} has profile={actual!r}, "
            f"expected --profile {expected_profile!r}"
        )
    return None


def resolve_chrome_tmp_dir(chrome_tmp_dir: Path | None = None) -> Path:
    """Resolve directory for Chrome user-data-dir, honoring --chrome-tmp-dir or TMPDIR."""
    if chrome_tmp_dir is not None:
        resolved = chrome_tmp_dir.expanduser().resolve()
        resolved.mkdir(parents=True, exist_ok=True)
        return resolved
    env_tmp = (os.environ.get("TMPDIR") or "").strip()
    if env_tmp:
        resolved = Path(env_tmp).expanduser().resolve()
        resolved.mkdir(parents=True, exist_ok=True)
        return resolved
    return Path(tempfile.gettempdir())


def _detect_mount_fs_type(target: Path, mounts_text: str | None = None) -> str | None:
    """Return the filesystem type (e.g. 'tmpfs', 'fuseblk') for `target` from /proc/mounts."""
    if mounts_text is None:
        try:
            mounts_text = Path("/proc/mounts").read_text(encoding="utf-8", errors="replace")
        except OSError:
            return None
    resolved = str(target.resolve())
    best_len = -1
    best_fs: str | None = None
    for line in mounts_text.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        mount_point = parts[1].replace("\\040", " ").replace("\\011", "\t")
        fs_type = parts[2]
        if mount_point == "/":
            matched = True
        else:
            matched = resolved == mount_point or resolved.startswith(mount_point.rstrip("/") + "/")
        if matched and len(mount_point) > best_len:
            best_len = len(mount_point)
            best_fs = fs_type
    return best_fs


def check_temp_disk_headroom(min_mib: int = 128, path: Path | None = None) -> None:
    target = path or resolve_chrome_tmp_dir()
    free_bytes = shutil.disk_usage(target).free
    min_bytes = min_mib * 1024 * 1024
    free_mib = free_bytes / (1024.0 * 1024.0)
    if free_bytes < min_bytes:
        raise ValueError(f"insufficient free space in {target} ({free_mib:.1f} MiB < {min_mib} MiB required)")
    print(f"CHROME_TMP_DIR: {target} free_mib={free_mib:.1f}", flush=True)
    fs_type = _detect_mount_fs_type(target)
    if fs_type == "fuseblk":
        print(
            f"WARN: CHROME_TMP_DIR {target} is on fuseblk; consider --chrome-tmp-dir /dev/shm (tmpfs) for Chrome/OPFS",
            file=sys.stderr,
            flush=True,
        )


def build_static_assets(
    jit_root: Path,
    swarm_root: Path,
    runtime_dir: Path,
    kernel_dir: Path,
    initramfs_path: Path,
    disk_img_path: Path | None,
) -> dict[str, tuple[Path, str]]:
    env_check_candidates = [
        runtime_dir / "display/browser-env-check.js",
        kernel_dir / "dist/display/browser-env-check.js",
        jit_root / "node_modules/@wasys-dev/web-devices/src/display/browser-env-check.js",
    ]
    if os.environ.get("WAFEX_DISTRO_DIR"):
        env_check_candidates.append(
            Path(os.environ["WAFEX_DISTRO_DIR"]) / "packages/web-devices/src/display/browser-env-check.js"
        )
    env_check_candidates.append(
        jit_root.parent / "linux-wasm-builder/sources/distro/packages/web-devices/src/display/browser-env-check.js"
    )
    env_check_path = next((p for p in env_check_candidates if p.is_file()), env_check_candidates[-1])
    assets: dict[str, tuple[Path, str]] = {
        "/": (runtime_dir / "fex-browser-runner.html", "text/html; charset=utf-8"),
        "/index.html": (runtime_dir / "fex-browser-runner.html", "text/html; charset=utf-8"),
        "/env-check.js": (env_check_path, "application/javascript; charset=utf-8"),
        "/naga_spv_wgsl.wasm": (swarm_root / "naga_spv_wgsl.wasm", "application/wasm"),
        "/kernel/vmlinux.wasm": (kernel_dir / "vmlinux.wasm", "application/wasm"),
        "/bytes.js": (
            next(
                (
                    p
                    for p in (
                        kernel_dir / "node_modules/@wasys-dev/bytes/dist/index.js",
                        kernel_dir / "node_modules/@lowland/bytes/dist/index.js",
                    )
                    if p.is_file()
                ),
                kernel_dir / "node_modules/@wasys-dev/bytes/dist/index.js",
            ),
            "application/javascript; charset=utf-8",
        ),
        "/initramfs.cpio": (initramfs_path, "application/octet-stream"),
    }
    if disk_img_path is not None:
        assets["/disk.img"] = (disk_img_path, "application/octet-stream")
    return assets


def build_runner_url(port: int, args: argparse.Namespace) -> str:
    disk_mode = getattr(args, "disk_mode", "opfs") or "opfs"
    if disk_mode == "http-cow":
        disk_q = "&disk=http-cow"
    elif args.disk_img is not None:
        opfs_name = sanitize_opfs_name(args.disk_img)
        disk_q = f"&disk=opfs&opfsName={opfs_name}&opfsReset=1"
    else:
        disk_q = ""
    gpu_trace_q = "&gpuTrace=1" if getattr(args, "gpu_trace", False) else ""
    stop_presents = int(getattr(args, "diag_stop_after_presents", 0) or 0)
    stop_presents_q = f"&stopAfterPresents={stop_presents}" if stop_presents > 0 else ""
    profile = getattr(args, "profile", None)
    profile_q = f"&profile={profile}" if profile else ""
    return (
        f"http://127.0.0.1:{port}/"
        f"?cpus=4&rounds={args.rounds}&runtimeSeconds={args.runtime_seconds}&display=1&gpu=1{profile_q}{disk_q}{gpu_trace_q}{stop_presents_q}"
    )


_CANVAS_STATS_JS = """() => {
  const MIN_CANVAS_DIM = 64;
  const isVisible = (el) => {
    if (!el) return false;
    if (el.closest && el.closest('[hidden]')) return false;
    const cs = typeof getComputedStyle === 'function' ? getComputedStyle(el) : null;
    if (cs && (cs.display === 'none' || cs.visibility === 'hidden')) return false;
    return true;
  };
  const main = document.querySelector('#fex-display');
  const multi = Array.from(document.querySelectorAll('#multi-windows canvas'));
  let c = null;
  let bestArea = -1;
  const consider = (el) => {
    if (!el || !isVisible(el)) return;
    const w = el.width | 0;
    const h = el.height | 0;
    if (w < MIN_CANVAS_DIM || h < MIN_CANVAS_DIM) return;
    const area = w * h;
    if (area > bestArea) {
      c = el;
      bestArea = area;
    }
  };
  consider(main);
  for (let i = 0; i < multi.length; i++) consider(multi[i]);
  if (!c) c = main;
  const ds = document.querySelector('#display-status')?.textContent || '';
  const gs = document.querySelector('#gpu-status')?.textContent || '';
  const as = document.querySelector('#audio-status')?.textContent || '';
  const inEl = document.querySelector('#input-status');
  const ins = inEl ? (inEl.textContent || '') : null;
  const res = document.querySelector('#result')?.textContent || '';
  const m = ds.match(/presents=(\\d+)/);
  const presents = m ? Number(m[1]) : 0;
  if (!c || c.width === 0 || c.height === 0) {
    return { width: 0, height: 0, nonZero: 0, sum: 0, uniq: 0, hash: '', presents, ds, gs, as, ins, res };
  }
  const ctx = c.getContext('2d');
  if (!ctx) {
    return { width: c.width, height: c.height, nonZero: -1, sum: 0, uniq: 0, hash: 'no2d', presents, ds, gs, as, ins, res };
  }
  const img = ctx.getImageData(0, 0, c.width, c.height);
  const d = img.data;
  let nonZero = 0, sum = 0;
  const uniqSet = new Set();
  let h = 2166136261 >>> 0;
  for (let i = 0; i < d.length; i += 4) {
    const r = d[i], g = d[i+1], b = d[i+2], a = d[i+3];
    const v = (r << 24) | (g << 16) | (b << 8) | a;
    h ^= v;
    h = Math.imul(h, 16777619) >>> 0;
    if (r || g || b) {
      nonZero++;
      sum += r + g + b;
      if (uniqSet.size < 256) uniqSet.add(v >>> 0);
    }
  }
  return {
    width: c.width, height: c.height, nonZero, sum, uniq: uniqSet.size,
    hash: h.toString(16).padStart(8, '0'), presents, ds, gs, as, ins, res
  };
}"""


def build_chrome_launch_command(
    cdp_port: int,
    user_data_dir: Path,
    use_xvfb: bool,
    *,
    low_mem: bool = False,
) -> list[str]:
    js_flags = "--js-flags=--max-old-space-size=2048 --optimize-for-size" if low_mem else "--js-flags=--max-old-space-size=4096"
    chrome_args = [
        "--enable-features=Vulkan",
        "--enable-unsafe-webgpu",
        "--ignore-gpu-blocklist",
        "--unlimited-storage",
        "--no-sandbox",
        "--disable-dev-shm-usage",
        "--disable-extensions",
        "--disable-component-update",
        "--disable-sync",
        "--metrics-recording-only",
        "--no-pings",
        "--disable-domain-reliability",
        js_flags,
    ]
    if low_mem:
        chrome_args.extend([
            "--renderer-process-limit=1",
            "--disable-features=BackForwardCache,Translate",
            "--disable-breakpad",
            "--no-service-autorun",
        ])
    if not use_xvfb:
        chrome_args.insert(0, "--headless=new")
    return [
        "/usr/bin/google-chrome",
        f"--remote-debugging-port={cdp_port}",
        f"--user-data-dir={user_data_dir}",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-networking",
        *chrome_args,
    ]


def build_input_probe_cdp_sequence(canvas_box: dict[str, float] | None = None) -> list[tuple[str, dict[str, object]]]:
    if isinstance(canvas_box, dict) and canvas_box.get("width", 0) > 0 and canvas_box.get("height", 0) > 0:
        cx = float(canvas_box["x"]) + min(float(canvas_box["width"]) * 0.5, 128.0)
        cy = float(canvas_box["y"]) + min(float(canvas_box["height"]) * 0.5, 128.0)
    else:
        cx, cy = 640.0, 400.0
    return [
        ("Input.dispatchMouseEvent", {"type": "mouseMoved", "x": cx, "y": cy}),
        ("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left", "buttons": 1, "clickCount": 1}),
        ("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left", "buttons": 0, "clickCount": 1}),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyDown",
                "key": "a",
                "code": "KeyA",
                "text": "a",
                "windowsVirtualKeyCode": 65,
                "nativeVirtualKeyCode": 65,
            },
        ),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyUp",
                "key": "a",
                "code": "KeyA",
                "windowsVirtualKeyCode": 65,
                "nativeVirtualKeyCode": 65,
            },
        ),
    ]


def build_minigame_cdp_sequence(
    canvas_box: dict[str, float] | None = None,
) -> tuple[list[tuple[str, dict[str, object]]], list[tuple[str, dict[str, object]]]]:
    """Return (gameplay_events, exit_events) CDP sequences for d3d11-minigame."""
    if isinstance(canvas_box, dict) and canvas_box.get("width", 0) > 0 and canvas_box.get("height", 0) > 0:
        cx = float(canvas_box["x"]) + min(float(canvas_box["width"]) * 0.5, 320.0)
        cy = float(canvas_box["y"]) + min(float(canvas_box["height"]) * 0.5, 240.0)
    else:
        cx, cy = 320.0, 240.0
    gameplay = [
        ("Input.dispatchMouseEvent", {"type": "mouseMoved", "x": cx, "y": cy}),
        ("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left", "buttons": 1, "clickCount": 1}),
        ("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left", "buttons": 0, "clickCount": 1}),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyDown",
                "key": "ArrowRight",
                "code": "ArrowRight",
                "windowsVirtualKeyCode": 39,
                "nativeVirtualKeyCode": 39,
            },
        ),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyUp",
                "key": "ArrowRight",
                "code": "ArrowRight",
                "windowsVirtualKeyCode": 39,
                "nativeVirtualKeyCode": 39,
            },
        ),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyDown",
                "key": "d",
                "code": "KeyD",
                "text": "d",
                "windowsVirtualKeyCode": 68,
                "nativeVirtualKeyCode": 68,
            },
        ),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyUp",
                "key": "d",
                "code": "KeyD",
                "windowsVirtualKeyCode": 68,
                "nativeVirtualKeyCode": 68,
            },
        ),
    ]
    exit_seq = [
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyDown",
                "key": "Escape",
                "code": "Escape",
                "windowsVirtualKeyCode": 27,
                "nativeVirtualKeyCode": 27,
            },
        ),
        (
            "Input.dispatchKeyEvent",
            {
                "type": "keyUp",
                "key": "Escape",
                "code": "Escape",
                "windowsVirtualKeyCode": 27,
                "nativeVirtualKeyCode": 27,
            },
        ),
    ]
    return gameplay, exit_seq


def read_code_cache_stats_from_page(page: object) -> object:
    try:
        raw = page.evaluate(
            "() => (typeof window !== 'undefined' && window.__fexCodeCacheStats != null) ? JSON.parse(JSON.stringify(window.__fexCodeCacheStats)) : null"
        )
        if isinstance(raw, (dict, list)) and len(raw) > 0:
            return raw
    except Exception:
        pass
    return None


def extract_round_code_cache_stats(r_entry: dict[str, object], page_stats: object = None, idx: int = 0) -> object:
    existing = r_entry.get("codeCacheStats") if r_entry.get("codeCacheStats") is not None else r_entry.get("code_cache_stats")
    if existing is not None:
        return existing
    if isinstance(page_stats, dict):
        r_num = r_entry.get("round") or (idx + 1)
        for key in (f"round{r_num}", str(r_num)):
            if key in page_stats:
                return page_stats[key]
        return page_stats
    if isinstance(page_stats, list):
        r_num = r_entry.get("round") or (idx + 1)
        if any(isinstance(e, dict) and "round" in e for e in page_stats):
            r_entries = [e for e in page_stats if isinstance(e, dict) and e.get("round") == r_num]
            if r_entries:
                return r_entries
        if 0 <= idx < len(page_stats):
            return page_stats[idx]
    return None


def _compute_hit_rate(cc: dict[str, object]) -> float | None:
    if isinstance(cc.get("hitRate"), (int, float)) and not isinstance(cc.get("hitRate"), bool):
        return float(cc["hitRate"])
    hits = cc.get("hits")
    misses = cc.get("misses")
    if (
        isinstance(hits, (int, float))
        and not isinstance(hits, bool)
        and isinstance(misses, (int, float))
        and not isinstance(misses, bool)
        and (hits + misses) > 0
    ):
        return round(float(hits) / float(hits + misses), 4)
    return None


def _extract_gc_and_lazy_peaks(entries: list[dict[str, object]]) -> dict[str, object]:
    nudges: list[int] = []
    uncollected: list[int] = []
    idle_drops: list[int] = []
    lazy_ms: list[float] = []
    lazy_mats: list[int] = []
    mod_shares: list[int] = []
    mod_fallbacks: list[int] = []
    precompiled_mods: list[int] = []
    precompile_ms: list[float] = []
    packed_rebuilds: list[int] = []
    packed_appends: list[int] = []
    shared_mod_hits: list[int] = []
    evictions_vals: list[int] = []
    for e in entries:
        ev = e.get("evictions")
        if isinstance(ev, (int, float)) and not isinstance(ev, bool):
            evictions_vals.append(int(ev))
        lm = e.get("lazyMaterializations")
        if isinstance(lm, (int, float)) and not isinstance(lm, bool):
            lazy_mats.append(int(lm))
        lms = e.get("lazyMaterializeMs")
        if isinstance(lms, (int, float)) and not isinstance(lms, bool):
            lazy_ms.append(float(lms))
        smh = e.get("sharedModuleHits")
        if isinstance(smh, (int, float)) and not isinstance(smh, bool):
            shared_mod_hits.append(int(smh))
        gs = e.get("gcStats")
        if isinstance(gs, dict):
            if isinstance(gs.get("nudges"), (int, float)) and not isinstance(gs.get("nudges"), bool):
                nudges.append(int(gs["nudges"]))
            if isinstance(gs.get("uncollected"), (int, float)) and not isinstance(gs.get("uncollected"), bool):
                uncollected.append(int(gs["uncollected"]))
            if isinstance(gs.get("idleModuleDrops"), (int, float)) and not isinstance(gs.get("idleModuleDrops"), bool):
                idle_drops.append(int(gs["idleModuleDrops"]))
        hh = e.get("hostHydrateStats")
        if isinstance(hh, dict):
            if isinstance(hh.get("compiledModuleShares"), (int, float)) and not isinstance(hh.get("compiledModuleShares"), bool):
                mod_shares.append(int(hh["compiledModuleShares"]))
            if isinstance(hh.get("compiledModuleFallbacks"), (int, float)) and not isinstance(hh.get("compiledModuleFallbacks"), bool):
                mod_fallbacks.append(int(hh["compiledModuleFallbacks"]))
            if isinstance(hh.get("precompiledModules"), (int, float)) and not isinstance(hh.get("precompiledModules"), bool):
                precompiled_mods.append(int(hh["precompiledModules"]))
            if isinstance(hh.get("precompileMs"), (int, float)) and not isinstance(hh.get("precompileMs"), bool):
                precompile_ms.append(float(hh["precompileMs"]))
            if isinstance(hh.get("packedRebuilds"), (int, float)) and not isinstance(hh.get("packedRebuilds"), bool):
                packed_rebuilds.append(int(hh["packedRebuilds"]))
            if isinstance(hh.get("packedAppends"), (int, float)) and not isinstance(hh.get("packedAppends"), bool):
                packed_appends.append(int(hh["packedAppends"]))
    res: dict[str, object] = {}
    if lazy_mats:
        res["lazyMaterializations"] = max(lazy_mats)
    if lazy_ms:
        res["lazyMaterializeMs"] = max(lazy_ms)
    if nudges:
        res["gc_nudges"] = max(nudges)
    if uncollected:
        res["gc_uncollected"] = max(uncollected)
    if idle_drops:
        res["gc_idle_drops"] = max(idle_drops)
    if mod_shares:
        res["compiledModuleShares"] = max(mod_shares)
    if mod_fallbacks:
        res["compiledModuleFallbacks"] = max(mod_fallbacks)
    if precompiled_mods:
        res["precompiledModules"] = max(precompiled_mods)
    if precompile_ms:
        res["precompileMs"] = max(precompile_ms)
    if packed_rebuilds:
        res["packedRebuilds"] = max(packed_rebuilds)
    if packed_appends:
        res["packedAppends"] = max(packed_appends)
    if shared_mod_hits:
        res["sharedModuleHits"] = max(shared_mod_hits)
    if evictions_vals:
        res["evictions"] = max(evictions_vals)
    return res


def summarize_code_cache_stats(
    code_cache_stats: object,
    round_summaries: list[dict[str, object]] | None = None,
) -> dict[str, object] | None:
    if isinstance(code_cache_stats, list):
        entries = [e for e in code_cache_stats if isinstance(e, dict)]
        if not entries:
            return None
        out = _extract_gc_and_lazy_peaks(entries)
        live = [e for e in entries if e.get("phase") == "live"]
        post = [e for e in entries if e.get("phase") == "post-round"]
        pool = live or post or entries

        def _entry_rank(e: dict[str, object]) -> tuple[int, int, int]:
            h = e.get("hits") if isinstance(e.get("hits"), int) and not isinstance(e.get("hits"), bool) else 0
            m = e.get("misses") if isinstance(e.get("misses"), int) and not isinstance(e.get("misses"), bool) else 0
            hyd = e.get("hydratedEntries") if isinstance(e.get("hydratedEntries"), int) and not isinstance(e.get("hydratedEntries"), bool) else 0
            return (h, h + m, hyd)

        has_activity = any((_entry_rank(e)[1] > 0) for e in pool)
        selected = max(pool, key=_entry_rank) if has_activity else pool[-1]
        for k in ("hits", "misses", "stores", "entries", "hydratedEntries", "bytesSaved", "hitRate"):
            if k in selected and k not in out:
                out[k] = selected[k]
        if "hitRate" not in out:
            hr = _compute_hit_rate(out)
            if hr is not None:
                out["hitRate"] = hr
        if isinstance(selected.get("hydrateDebug"), dict):
            out["hydrateDebug"] = dict(selected["hydrateDebug"])
            if isinstance(out["hydrateDebug"].get("skipReason"), str) and out["hydrateDebug"]["skipReason"]:
                out["skipReason"] = out["hydrateDebug"]["skipReason"]
        else:
            for e in reversed(pool):
                if isinstance(e.get("hydrateDebug"), dict):
                    out["hydrateDebug"] = dict(e["hydrateDebug"])
                    if isinstance(out["hydrateDebug"].get("skipReason"), str) and out["hydrateDebug"]["skipReason"]:
                        out["skipReason"] = out["hydrateDebug"]["skipReason"]
                    break
        if "skipReason" not in out:
            for e in reversed(pool):
                hd = e.get("hydrateDebug")
                if isinstance(hd, dict) and isinstance(hd.get("skipReason"), str) and hd["skipReason"]:
                    out["anySkipReason"] = hd["skipReason"]
                    break
        return out or None
    if not isinstance(code_cache_stats, dict):
        return None
    out: dict[str, object] = {}
    for k in (
        "hits",
        "misses",
        "stores",
        "entries",
        "idbTransactions",
        "idbCommittedTransactions",
        "idbDroppedPendingOps",
        "hydratedEntries",
        "lazyMaterializations",
        "lazyMaterializeMs",
        "bytesSaved",
        "hitRate",
        "sharedModuleHits",
        "evictions",
    ):
        if k in code_cache_stats:
            out[k] = code_cache_stats[k]
    if isinstance(code_cache_stats.get("hydrateDebug"), dict):
        out["hydrateDebug"] = dict(code_cache_stats["hydrateDebug"])
        if isinstance(out["hydrateDebug"].get("skipReason"), str) and out["hydrateDebug"]["skipReason"]:
            out["skipReason"] = out["hydrateDebug"]["skipReason"]
    peak_entries: list[dict[str, object]] = [code_cache_stats]
    if isinstance(round_summaries, list):
        for rs in round_summaries:
            if isinstance(rs, dict) and isinstance(rs.get("codeCacheStats"), dict):
                peak_entries.append(rs["codeCacheStats"])
    peaks = _extract_gc_and_lazy_peaks(peak_entries)
    for pk in (
        "lazyMaterializeMs",
        "gc_nudges",
        "gc_uncollected",
        "gc_idle_drops",
        "compiledModuleShares",
        "compiledModuleFallbacks",
        "precompiledModules",
        "precompileMs",
        "packedRebuilds",
        "packedAppends",
        "sharedModuleHits",
    ):
        if pk in peaks:
            out[pk] = peaks[pk]
    if "hitRate" not in out:
        hr = _compute_hit_rate(out)
        if hr is not None:
            out["hitRate"] = hr
    if isinstance(round_summaries, list):
        for idx, rs in enumerate(round_summaries):
            if not isinstance(rs, dict):
                continue
            r_cc = rs.get("codeCacheStats")
            if not isinstance(r_cc, dict):
                continue
            r_num = rs.get("round", idx + 1)
            if r_num == 1 and r_cc.get("idbCommittedTransactions") is not None:
                out["round1_idb_committed"] = r_cc["idbCommittedTransactions"]
            if r_num == 2:
                hyd = r_cc.get("hydratedEntries") if "hydratedEntries" in r_cc else r_cc.get("hydrated")
                if hyd is not None:
                    out["round2_hydrated"] = hyd
    if isinstance(round_summaries, list) and len(round_summaries) >= 2:
        round_rates: dict[str, float] = {}
        ordered_rates: list[float] = []
        for idx, rs in enumerate(round_summaries):
            if not isinstance(rs, dict):
                continue
            r_cc = rs.get("codeCacheStats")
            if not isinstance(r_cc, dict):
                continue
            r_hr = _compute_hit_rate(r_cc)
            if r_hr is not None:
                r_num = rs.get("round", idx + 1)
                round_rates[f"round{r_num}"] = r_hr
                ordered_rates.append(r_hr)
        if len(ordered_rates) >= 2:
            out["roundHitRates"] = round_rates
            out["round1HitRate"] = ordered_rates[0]
            out["round2HitRate"] = ordered_rates[1]
            out["hitRateDelta"] = round(ordered_rates[1] - ordered_rates[0], 4)
    return out or None


def format_code_cache_summary_line(
    code_cache_summary: object,
    summary: dict[str, object] | None = None,
) -> str | None:
    if not isinstance(code_cache_summary, dict) or not code_cache_summary:
        return None
    payload = dict(code_cache_summary)
    if isinstance(summary, dict):
        if summary.get("bcn") is True:
            payload["bcn"] = True
        if summary.get("bc3") is True:
            payload["bc3"] = True
        if summary.get("dynamicVb") is True:
            payload["dynamicVb"] = True
        ws_mode = summary.get("wineserver_mode")
        if isinstance(ws_mode, str) and ws_mode:
            payload["wineserver_mode"] = ws_mode
        if summary.get("chrome_low_mem") is True:
            payload["chrome_low_mem"] = True
        hm = summary.get("host_mem")
        if isinstance(hm, dict):
            for key in ("peak_chrome_rss_mib", "peak_swap_used_mib", "min_mem_available_mib"):
                if hm.get(key) is not None:
                    payload[key] = hm[key]
    return f"CODE_CACHE_SUMMARY: {json.dumps(payload, sort_keys=True)}"


def format_code_cache_stats_line(code_cache_stats: object) -> str | None:
    if code_cache_stats is None:
        return None
    return f"CODE_CACHE_STATS: {json.dumps(code_cache_stats, sort_keys=True)}"


def read_proc_meminfo(meminfo_path: Path | str = Path("/proc/meminfo")) -> dict[str, float]:
    """Read MemTotal/MemAvailable/SwapTotal/SwapFree from /proc/meminfo in MiB."""
    try:
        text = Path(meminfo_path).read_text(encoding="utf-8")
    except OSError:
        return {}
    kb_vals: dict[str, int] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, rest = line.split(":", 1)
        if key not in ("MemTotal", "MemAvailable", "SwapTotal", "SwapFree"):
            continue
        parts = rest.strip().split()
        if parts and parts[0].isdigit():
            kb_vals[key] = int(parts[0])
    out: dict[str, float] = {}
    if "MemTotal" in kb_vals:
        out["mem_total_mib"] = round(kb_vals["MemTotal"] / 1024.0, 1)
    if "MemAvailable" in kb_vals:
        out["mem_available_mib"] = round(kb_vals["MemAvailable"] / 1024.0, 1)
    if "SwapTotal" in kb_vals:
        out["swap_total_mib"] = round(kb_vals["SwapTotal"] / 1024.0, 1)
    if "SwapFree" in kb_vals:
        out["swap_free_mib"] = round(kb_vals["SwapFree"] / 1024.0, 1)
    if "SwapTotal" in kb_vals and "SwapFree" in kb_vals:
        out["swap_used_mib"] = round(max(0, kb_vals["SwapTotal"] - kb_vals["SwapFree"]) / 1024.0, 1)
    return out


def read_process_tree_rss_mib(
    root_pid: int | None,
    proc_root: Path | str = Path("/proc"),
) -> dict[str, object]:
    """Sum VmRSS (in MiB) across root_pid and all its descendant processes."""
    if not isinstance(root_pid, int) or root_pid <= 0:
        return {}
    proc_dir = Path(proc_root)
    try:
        entries = list(proc_dir.iterdir())
    except OSError:
        return {}
    children: dict[int, list[int]] = {}
    seen_pids: set[int] = set()
    for entry in entries:
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        try:
            stat_text = (entry / "stat").read_text(encoding="utf-8")
        except OSError:
            continue
        rparen = stat_text.rfind(")")
        if rparen < 0:
            continue
        fields = stat_text[rparen + 1 :].split()
        if len(fields) < 2 or not fields[1].lstrip("-").isdigit():
            continue
        ppid = int(fields[1])
        seen_pids.add(pid)
        children.setdefault(ppid, []).append(pid)
    if root_pid not in seen_pids:
        return {}
    tree_pids: list[int] = []
    stack = [root_pid]
    visited: set[int] = set()
    while stack:
        cur = stack.pop()
        if cur in visited:
            continue
        visited.add(cur)
        tree_pids.append(cur)
        stack.extend(children.get(cur, ()))
    total_rss_kb = 0
    for pid in tree_pids:
        try:
            status_text = (proc_dir / str(pid) / "status").read_text(encoding="utf-8")
        except OSError:
            continue
        for line in status_text.splitlines():
            if line.startswith("VmRSS:"):
                parts = line.split(":", 1)[1].strip().split()
                if parts and parts[0].isdigit():
                    total_rss_kb += int(parts[0])
                break
    return {
        "chrome_rss_mib": round(total_rss_kb / 1024.0, 1),
        "chrome_procs": len(tree_pids),
    }


def sample_host_mem(
    root_pid: int | None = None,
    *,
    meminfo_path: Path | str = Path("/proc/meminfo"),
    proc_root: Path | str = Path("/proc"),
) -> dict[str, object]:
    """Sample host MemAvailable/SwapFree and Chrome process-tree RSS."""
    sample: dict[str, object] = {}
    meminfo = read_proc_meminfo(meminfo_path)
    for k in ("mem_available_mib", "swap_free_mib", "swap_used_mib"):
        if k in meminfo:
            sample[k] = meminfo[k]
    rss_info = read_process_tree_rss_mib(root_pid, proc_root)
    sample.update(rss_info)
    return sample


def format_host_mem_line(sample: dict[str, object], round_num: int | None = None) -> str:
    """Format a concise single-line HOST_MEM telemetry log."""
    parts: list[str] = []
    if round_num is not None:
        parts.append(f"round={round_num}")
    for key in ("mem_available_mib", "swap_free_mib", "swap_used_mib", "chrome_rss_mib", "chrome_procs"):
        if key in sample:
            parts.append(f"{key}={sample[key]}")
    return "HOST_MEM: " + (" ".join(parts) if parts else "unavailable")


def summarize_host_mem(
    baseline: dict[str, object] | None,
    samples: list[dict[str, object]],
) -> dict[str, object] | None:
    """Aggregate peak and before/after host memory, swap, and Chrome RSS deltas."""
    all_samples: list[dict[str, object]] = []
    if isinstance(baseline, dict) and baseline:
        all_samples.append(baseline)
    for s in samples:
        if isinstance(s, dict) and s:
            all_samples.append(s)
    if not all_samples:
        return None
    out: dict[str, object] = {}
    if isinstance(baseline, dict) and baseline:
        out["baseline"] = dict(baseline)
    round_entries = [dict(s) for s in samples if isinstance(s, dict) and s]
    if round_entries:
        out["samples"] = round_entries
        out["after"] = dict(round_entries[-1])
    elif isinstance(baseline, dict) and baseline:
        out["after"] = dict(baseline)

    def _nums(key: str) -> list[float]:
        return [float(s[key]) for s in all_samples if isinstance(s.get(key), (int, float))]

    mem_avails = _nums("mem_available_mib")
    if mem_avails:
        out["min_mem_available_mib"] = min(mem_avails)
    swap_frees = _nums("swap_free_mib")
    if swap_frees:
        out["min_swap_free_mib"] = min(swap_frees)
    swap_useds = _nums("swap_used_mib")
    if swap_useds:
        out["peak_swap_used_mib"] = max(swap_useds)
    rss_vals = _nums("chrome_rss_mib")
    if rss_vals:
        out["peak_chrome_rss_mib"] = max(rss_vals)

    after = out.get("after")
    if isinstance(baseline, dict) and isinstance(after, dict):
        for key in ("mem_available_mib", "swap_free_mib", "swap_used_mib", "chrome_rss_mib"):
            b_val = baseline.get(key)
            a_val = after.get(key)
            if isinstance(b_val, (int, float)) and isinstance(a_val, (int, float)):
                out[f"{key}_delta"] = round(float(a_val) - float(b_val), 1)
    return out


_SPLIT_NOOP_EXIT_DT_RE = re.compile(r"\bSPLIT_NOOP_EXIT\b[^\r\n]*\bdt_ms=(\d+)")
_SPLIT_WIN_EXIT_DT_RE = re.compile(r"\bSPLIT_WIN_EXIT\b[^\r\n]*\bdt_ms=(\d+)")
_SPLIT_WIN_STAGE_RE = re.compile(r"\bSPLIT_WIN_STAGE=([A-Za-z0-9_.-]+)([^\r\n]*)")
_STARTUP_SPLIT_OK_RE = re.compile(r"\bSTARTUP_SPLIT_OK\b([^\r\n]*)")
_LOG_PREFIX_TS_RE = re.compile(r"\[\+\s*([0-9]+(?:\.[0-9]+)?)s\]")


def _parse_split_win_stages(text: str) -> dict[str, dict[str, int]]:
    """Parse SPLIT_WIN_STAGE=<stage> dt_ms=<N> total_ms=<N> markers from text."""
    stages: dict[str, dict[str, int]] = {}
    for m in _SPLIT_WIN_STAGE_RE.finditer(text):
        stage = m.group(1)
        tail = m.group(2)
        m_dt = re.search(r"\bdt_ms=(\d+)\b", tail)
        m_tot = re.search(r"\btotal_ms=(\d+)\b", tail)
        if m_dt and m_tot and stage not in stages:
            stages[stage] = {
                "dt_ms": int(m_dt.group(1)),
                "total_ms": int(m_tot.group(1)),
            }
    return stages


_EXPLORER_STAGE_RE = re.compile(r"\bEXPLORER_STAGE=([A-Za-z0-9_.-]+)([^\r\n]*)")
_DXVK_WINESERVER_STAGE_READY_RE = re.compile(r"\bDXVK_WINESERVER_STAGE=ready\b[^\r\n]*\bdt_ms=(\d+)\b")


def extract_wineserver_ready_ms(text: str) -> int | None:
    """Extract DXVK_WINESERVER_STAGE=ready dt_ms=<N> from guest console/log text."""
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        if m := _DXVK_WINESERVER_STAGE_READY_RE.search(ln):
            return int(m.group(1))
    return None
EXPLORER_STAGE_ORDER = (
    "launch",
    "first_trace",
    "desktop_create",
    "x11drv_init",
    "rpcss",
    "display_settings",
    "work_area",
    "systray_init",
    "desktop_loop",
    "ready",
)


def _parse_explorer_stages(text: str) -> dict[str, int]:
    """Parse EXPLORER_STAGE=<stage> dt_ms=<N> markers from text in canonical stage order."""
    raw: dict[str, int] = {}
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        m = _EXPLORER_STAGE_RE.search(ln)
        if not m:
            continue
        stage = m.group(1)
        tail = m.group(2)
        if stage in raw:
            continue
        if m_dt := re.search(r"\bdt_ms=(\d+)\b", tail):
            raw[stage] = int(m_dt.group(1))
        elif m_dts := re.search(r"\bdt_s=([0-9]+(?:\.[0-9]+)?)\b", tail):
            raw[stage] = round(float(m_dts.group(1)) * 1000)
    ordered: dict[str, int] = {}
    for st in EXPLORER_STAGE_ORDER:
        if st in raw:
            ordered[st] = raw[st]
    for st, val in raw.items():
        if st not in ordered:
            ordered[st] = val
    return ordered


def extract_explorer_stages(text: str, payload: dict[str, object] | None = None) -> dict[str, object] | None:
    """Extract EXPLORER_STAGE dt_ms timings per round (or flat for single-text) when present."""
    rounds_payload = payload.get("rounds") if isinstance(payload, dict) else None
    if isinstance(rounds_payload, list) and rounds_payload:
        per_round: dict[str, dict[str, int]] = {}
        for idx, r in enumerate(rounds_payload):
            if not isinstance(r, dict):
                continue
            r_text = f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
            r_stages = _parse_explorer_stages(r_text)
            if r_stages:
                r_num = r.get("round", idx + 1)
                per_round[f"round{r_num}"] = r_stages
        if per_round:
            return dict(per_round)
    flat = _parse_explorer_stages(text)
    if flat:
        return dict(flat)
    if isinstance(payload, dict) and isinstance(payload.get("explorer_stages"), dict) and payload["explorer_stages"]:
        return dict(payload["explorer_stages"])
    return None


def _extract_noop_win_ms(text: str) -> tuple[int | None, int | None]:
    """Extract (noop_ms, win_ms) from STARTUP_SPLIT_OK or SPLIT_NOOP_EXIT/SPLIT_WIN_EXIT lines."""
    noop_ms: int | None = None
    win_ms: int | None = None
    if m_ok := _STARTUP_SPLIT_OK_RE.search(text):
        tail = m_ok.group(1)
        if m_n := re.search(r"\bnoop_ms=(\d+)", tail):
            noop_ms = int(m_n.group(1))
        if m_w := re.search(r"\bwin_ms=(\d+)", tail):
            win_ms = int(m_w.group(1))
    if noop_ms is None and (m_noop := _SPLIT_NOOP_EXIT_DT_RE.search(text)):
        noop_ms = int(m_noop.group(1))
    if win_ms is None and (m_win := _SPLIT_WIN_EXIT_DT_RE.search(text)):
        win_ms = int(m_win.group(1))
    return noop_ms, win_ms


def extract_startup_split_summary(text: str, payload: dict[str, object] | None = None) -> dict[str, object] | None:
    """Extract startup_split timing fields (noop_ms, win_ms, win_overhead_ms, ok, and sub-stage ms) from payload/console text."""
    existing = None
    if isinstance(payload, dict):
        cand = payload.get("startup_split") if isinstance(payload.get("startup_split"), dict) else payload.get("startupSplit")
        if isinstance(cand, dict) and cand:
            existing = dict(cand)
    noop_ms, win_ms = _extract_noop_win_ms(text)
    ok_flag = bool(re.search(r"\bSTARTUP_SPLIT_OK\b", text))

    stage_ts_s: dict[str, float] = {}
    stage_names = (
        "SPLIT_NOOP_LAUNCH",
        "SPLIT_NOOP_ENTRY",
        "SPLIT_WIN_LAUNCH",
        "SPLIT_WIN_ENTRY",
        "SPLIT_WIN_CREATEWIN_OK",
        "SPLIT_WIN_FIRST_MSG_OK",
    )
    for ln in text.splitlines():
        if "DXVK_RUNNER_START" in ln:
            continue
        ts_m = _LOG_PREFIX_TS_RE.search(ln)
        if not ts_m:
            continue
        ts_val = float(ts_m.group(1))
        for st in stage_names:
            if st not in stage_ts_s and re.search(rf"\b{st}\b", ln):
                stage_ts_s[st] = ts_val

    substage_pairs = (
        ("split_noop_entry_ms", "SPLIT_NOOP_ENTRY", "SPLIT_NOOP_LAUNCH"),
        ("split_win_pre_entry_ms", "SPLIT_WIN_ENTRY", "SPLIT_WIN_LAUNCH"),
        ("split_win_createwin_ms", "SPLIT_WIN_CREATEWIN_OK", "SPLIT_WIN_ENTRY"),
        ("split_win_first_msg_ms", "SPLIT_WIN_FIRST_MSG_OK", "SPLIT_WIN_CREATEWIN_OK"),
    )
    substages: dict[str, int] = {}
    for field, end_tag, start_tag in substage_pairs:
        if end_tag in stage_ts_s and start_tag in stage_ts_s:
            substages[field] = round((stage_ts_s[end_tag] - stage_ts_s[start_tag]) * 1000)

    win_stages: dict[str, object] = {}
    by_round: dict[str, dict[str, int]] = {}
    rounds_payload = payload.get("rounds") if isinstance(payload, dict) else None
    if isinstance(rounds_payload, list) and rounds_payload:
        for idx, r in enumerate(rounds_payload):
            if not isinstance(r, dict):
                continue
            r_num = r.get("round", idx + 1)
            r_text = f"{r.get('console_text') or ''}\n{r.get('log_text') or ''}"
            r_stages = _parse_split_win_stages(r_text)
            if r_stages:
                win_stages[f"round{r_num}"] = r_stages
            r_noop, r_win = _extract_noop_win_ms(r_text)
            if r_noop is not None or r_win is not None:
                r_entry: dict[str, int] = {}
                if r_noop is not None:
                    r_entry["noop_ms"] = r_noop
                if r_win is not None:
                    r_entry["win_ms"] = r_win
                if r_noop is not None and r_win is not None:
                    r_entry["pe_win_ms"] = r_win - r_noop
                by_round[f"round{r_num}"] = r_entry
    if not win_stages:
        win_stages = dict(_parse_split_win_stages(text))

    if existing is None and noop_ms is None and win_ms is None and not ok_flag and not substages and not win_stages:
        return None

    out: dict[str, object] = existing if existing is not None else {}
    if noop_ms is not None and out.get("noop_ms") is None:
        out["noop_ms"] = noop_ms
    if win_ms is not None and out.get("win_ms") is None:
        out["win_ms"] = win_ms
    if out.get("ok") is None:
        out["ok"] = ok_flag
    n_val = out.get("noop_ms")
    w_val = out.get("win_ms")
    if (
        out.get("win_overhead_ms") is None
        and isinstance(n_val, int)
        and not isinstance(n_val, bool)
        and isinstance(w_val, int)
        and not isinstance(w_val, bool)
    ):
        out["win_overhead_ms"] = w_val - n_val
    for field, val in substages.items():
        if out.get(field) is None:
            out[field] = val
    if win_stages and out.get("win_stages") is None:
        out["win_stages"] = win_stages
    if by_round and out.get("by_round") is None:
        out["by_round"] = by_round
    return out


_FEX_COMPILE_FAIL_RE = re.compile(r"\[fex-compile-fail\]\s+(.*)")


def extract_handle_syscall_fault_lines(text: str, limit: int = 32) -> list[str]:
    """Extract deduplicated Wine handle_syscall_fault lines from guest output."""
    out: list[str] = []
    seen: set[str] = set()
    for raw_ln in text.splitlines():
        if "handle_syscall_fault" not in raw_ln:
            continue
        cleaned = re.sub(r"^(?:Round\s+\d+:\s*)?(?:\[APP\]\s*)?", "", raw_ln.strip()).strip()
        if cleaned and cleaned not in seen:
            seen.add(cleaned)
            out.append(cleaned)
            if len(out) >= limit:
                break
    return out


def extract_dxvk_memory_errors(text: str, limit: int = 32) -> list[str]:
    """Extract deduplicated DxvkMemoryAllocator / VK_ERROR_OUT_OF_HOST_MEMORY / 32-bit pointer overflow lines."""
    out: list[str] = []
    seen: set[str] = set()
    for raw_ln in text.splitlines():
        if not (
            "DxvkMemoryAllocator" in raw_ln
            or "VK_ERROR_OUT_OF_HOST_MEMORY" in raw_ln
            or "does not fit 32-bit pointer" in raw_ln
        ):
            continue
        cleaned = re.sub(r"^(?:Round\s+\d+:\s*)?(?:\[APP\]\s*)?", "", raw_ln.strip()).strip()
        if cleaned and cleaned not in seen:
            seen.add(cleaned)
            out.append(cleaned)
            if len(out) >= limit:
                break
    return out


def extract_wow64_probe_summary(
    text: str,
    payload: dict[str, object] | None = None,
    wow64_mode: str | None = None,
) -> dict[str, object] | None:
    """Extract wow64-probe milestone booleans and [fex-compile-fail] diagnostics."""
    existing = payload.get("wow64_probe") if isinstance(payload, dict) and isinstance(payload.get("wow64_probe"), dict) else None
    if existing is not None:
        out_existing = dict(existing)
        if wow64_mode and not out_existing.get("mode"):
            out_existing["mode"] = wow64_mode
        return out_existing

    marker_names = (
        "WOW64_CONSOLE_OK",
        "WOW64_GUI_OK",
        "WOW64_GUI_PROBE_OK",
        "WOW64_D3D9_OK",
        "WOW64_D3D9_PROBE_OK",
        "WOW64_D3D9_DRAW_OK",
        "WOW64_D3D11_OK",
        "WOW64_D3D11_PROBE_OK",
        "WOW64_D3D11_DRAW_OK",
        "WOW64_PROBE_OK",
    )
    found: set[str] = set()
    fail_markers: list[str] = []
    seh_failures: list[dict[str, str]] = []
    seen_seh: set[tuple[str, str, str]] = set()
    if isinstance(payload, dict):
        for m in payload.get("markers") or []:
            ms = str(m).strip()
            if ms in marker_names:
                found.add(ms)
            elif ms.startswith("WOW64_") and "_FAIL" in ms and ms not in fail_markers:
                fail_markers.append(ms)
        for r in payload.get("rounds") or []:
            if isinstance(r, dict):
                for m in r.get("markers") or []:
                    ms = str(m).strip()
                    if ms in marker_names:
                        found.add(ms)
                    elif ms.startswith("WOW64_") and "_FAIL" in ms and ms not in fail_markers:
                        fail_markers.append(ms)

    compile_fails: list[str] = []
    wow64_d3d_stage: dict[str, int] = {}
    for ln in text.splitlines():
        if m_cf := _FEX_COMPILE_FAIL_RE.search(ln):
            raw_cf = m_cf.group(1).strip()
            if raw_cf and len(compile_fails) < 16:
                compile_fails.append(raw_cf)
            continue
        if "DXVK_RUNNER_START" in ln:
            continue
        for mname in marker_names:
            if re.search(rf"\b{mname}\b", ln):
                found.add(mname)
        if m_st := re.search(r"\bWOW64_(?:D3D9|D3D11)_STAGE=([a-z0-9_]+)\b[^\r\n]*?\bdt_ms=(\d+)\b", ln):
            wow64_d3d_stage[f"{m_st.group(1)}_ms"] = int(m_st.group(2))
        for m_seh in re.finditer(
            r"\b(WOW64_[A-Z0-9_]*_FAIL)=seh(?:\s+code=([^\s,;]+))?(?:\s+addr=([^\s,;]+))?",
            ln,
        ):
            seh_marker = m_seh.group(1)
            seh_code = m_seh.group(2) or ""
            seh_addr = m_seh.group(3) or ""
            seh_raw = m_seh.group(0).strip()
            seh_key = (seh_marker, seh_code, seh_addr)
            if seh_key not in seen_seh:
                seen_seh.add(seh_key)
                entry: dict[str, str] = {"marker": seh_marker, "reason": "seh", "raw": seh_raw}
                if seh_code:
                    entry["code"] = seh_code
                if seh_addr:
                    entry["addr"] = seh_addr
                seh_failures.append(entry)
            if seh_raw not in fail_markers:
                fail_markers.append(seh_raw)
        for fm in re.findall(r"\bWOW64_[A-Z0-9_]*_FAIL(?:=[^\s,;]+)?", ln):
            if fm.endswith("=seh") and any(s["marker"] == fm.split("=", 1)[0] and ("code" in s or "addr" in s) for s in seh_failures):
                continue
            if fm not in fail_markers:
                fail_markers.append(fm)

    console_ok = "WOW64_CONSOLE_OK" in found or "WOW64_PROBE_OK" in found
    gui_ok = "WOW64_GUI_OK" in found or "WOW64_GUI_PROBE_OK" in found
    d3d9_draw_ok = "WOW64_D3D9_DRAW_OK" in found
    d3d11_draw_ok = "WOW64_D3D11_DRAW_OK" in found
    d3d9_ok = "WOW64_D3D9_OK" in found or "WOW64_D3D9_PROBE_OK" in found or d3d9_draw_ok
    d3d11_ok = "WOW64_D3D11_OK" in found or "WOW64_D3D11_PROBE_OK" in found or d3d11_draw_ok
    probe_ok = "WOW64_PROBE_OK" in found or console_ok or gui_ok or d3d9_ok or d3d11_ok

    eff_mode = wow64_mode
    if not eff_mode:
        if d3d11_draw_ok:
            eff_mode = "d3d11-draw"
        elif d3d9_draw_ok:
            eff_mode = "d3d9-draw"
        elif d3d11_ok:
            eff_mode = "d3d11"
        elif d3d9_ok:
            eff_mode = "d3d9"
        elif gui_ok:
            eff_mode = "gui"
        elif console_ok:
            eff_mode = "console"

    return {
        "mode": eff_mode,
        "probe_ok": probe_ok,
        "console_ok": console_ok,
        "gui_ok": gui_ok,
        "d3d9_ok": d3d9_ok,
        "d3d11_ok": d3d11_ok,
        "d3d9_draw_ok": d3d9_draw_ok,
        "d3d11_draw_ok": d3d11_draw_ok,
        "markers": sorted(found),
        "fail_markers": fail_markers,
        "seh_failures": seh_failures,
        "syscall_faults": extract_handle_syscall_fault_lines(text),
        "dxvk_memory_errors": extract_dxvk_memory_errors(text),
        "wow64_d3d_stage": wow64_d3d_stage,
        "compile_fail_count": len(compile_fails),
        "compile_fails": compile_fails,
    }


def should_dispatch_input_probe(
    console_lines: list[str],
    round_console_start: int = 0,
    interactive: bool = False,
    profile: str = "",
) -> bool:
    """Only dispatch CDP input-probe events after the guest window itself is ready."""
    lines = [ln for ln in console_lines[round_console_start:] if "DXVK_RUNNER_START" not in ln]
    if profile == "d3d11-minigame":
        return any("MINIGAME_READY_OK" in ln for ln in lines)
    if interactive:
        return any("DX11_SCENE_INTERACTIVE_READY" in ln for ln in lines)
    return any(
        ("INPUT_PROBE_READY" in ln or "INPUT_PROBE_CREATEWIN_OK" in ln)
        for ln in lines
    )


def has_minigame_input_changed(
    console_lines: list[str],
    round_console_start: int = 0,
) -> bool:
    """Return True once MINIGAME_INPUT_CHANGED_FRAME_OK has appeared in the current round's console lines."""
    lines = [ln for ln in console_lines[round_console_start:] if "DXVK_RUNNER_START" not in ln]
    return any(re.search(r"(?:^|[\s\]])MINIGAME_INPUT_CHANGED_FRAME_OK\b", ln) for ln in lines)


def has_input_probe_finished(
    console_lines: list[str],
    round_console_start: int = 0,
    interactive: bool = False,
    profile: str = "",
) -> bool:
    """Return True once the input probe has emitted a terminal result for this round."""
    lines = [ln for ln in console_lines[round_console_start:] if "DXVK_RUNNER_START" not in ln]
    if profile == "d3d11-minigame":
        return any(
            re.search(r"(?:^|[\s\]])MINIGAME_(?:EXIT_OK|FAIL)\b", ln)
            for ln in lines
        )
    if interactive:
        return any(
            re.search(
                r"(?:^|[\s\]])(?:DX11_SCENE_INTERACTIVE_(?:INPUT_OK|FAIL)|D3D11_SCENE_(?:INTERACTIVE|INPUT)_OK)\b",
                ln,
            )
            for ln in lines
        )
    return any(
        re.search(r"(?:^|[\s\]])INPUT_PROBE_(?:OK|FAIL)\b", ln)
        for ln in lines
    )


def should_retry_input_probe(
    console_lines: list[str],
    round_console_start: int = 0,
    attempts: int = 0,
    max_attempts: int = 3,
    interactive: bool = False,
    profile: str = "",
) -> bool:
    """Retry external CDP injection while the probe is ready and not yet finished."""
    if attempts >= max_attempts:
        return False
    if has_input_probe_finished(console_lines, round_console_start, interactive=interactive, profile=profile):
        return False
    return should_dispatch_input_probe(console_lines, round_console_start, interactive=interactive, profile=profile)


def inspect_input_probe_canvas(page: object) -> dict[str, object]:
    """Locate and focus the active visible display canvas (>= 64x64, never tiny cursor canvases)."""
    raw = page.evaluate(
        """() => {
  const MIN_CANVAS_DIM = 64;
  const isVisible = (el) => {
    if (!el) return false;
    if (el.closest && el.closest('[hidden]')) return false;
    const cs = typeof getComputedStyle === 'function' ? getComputedStyle(el) : null;
    if (cs && (cs.display === 'none' || cs.visibility === 'hidden')) return false;
    return true;
  };
  const main = document.querySelector('#fex-display');
  const multi = Array.from(document.querySelectorAll('#multi-windows canvas'));
  const mainW = main ? (main.width | 0) : 0;
  const mainH = main ? (main.height | 0) : 0;
  const mainVisible = isVisible(main);
  let best = null;
  let bestArea = -1;
  let bestIsMain = false;
  if (main && mainVisible && mainW >= MIN_CANVAS_DIM && mainH >= MIN_CANVAS_DIM) {
    best = main;
    bestArea = mainW * mainH;
    bestIsMain = true;
  }
  for (let i = 0; i < multi.length; i++) {
    const mc = multi[i];
    if (!mc || !isVisible(mc)) continue;
    const mw = mc.width | 0;
    const mh = mc.height | 0;
    if (mw < MIN_CANVAS_DIM || mh < MIN_CANVAS_DIM) continue;
    const area = mw * mh;
    if (area > bestArea) {
      best = mc;
      bestArea = area;
      bestIsMain = false;
    }
  }
  if (best) {
    if (bestIsMain) {
      if (typeof best.focus === 'function') best.focus();
      return { ready: true, selector: '#fex-display', width: mainW, height: mainH, hidden: false, multiCanvasCount: multi.length };
    }
    for (let i = 0; i < multi.length; i++) {
      if (multi[i] && multi[i] !== best && typeof multi[i].removeAttribute === 'function') {
        multi[i].removeAttribute('data-fex-cdp-target');
      }
    }
    if (best.tabIndex < 0) best.tabIndex = 0;
    if (typeof best.focus === 'function') best.focus();
    best.setAttribute('data-fex-cdp-target', '1');
    return { ready: true, selector: '#multi-windows canvas[data-fex-cdp-target="1"]', width: best.width | 0, height: best.height | 0, hidden: false, multiCanvasCount: multi.length };
  }
  return { ready: false, selector: '#fex-display', width: mainW, height: mainH, hidden: !mainVisible, multiCanvasCount: multi.length };
}"""
    )
    if isinstance(raw, bool):
        return {"ready": raw, "selector": "#fex-display", "width": 0, "height": 0, "hidden": not raw, "multiCanvasCount": 0}
    return raw if isinstance(raw, dict) else {"ready": False, "selector": "#fex-display", "width": 0, "height": 0, "hidden": True, "multiCanvasCount": 0}


def capture_canvas_png_from_page(page: object, dest_path: Path) -> bool:
    """Capture PNG from the largest visible >=64x64 canvas (falling back to #fex-display)."""
    try:
        dest_path.parent.mkdir(parents=True, exist_ok=True)
        res = page.evaluate(
            """() => {
  const MIN_CANVAS_DIM = 64;
  const isVisible = (el) => {
    if (!el) return false;
    if (el.closest && el.closest('[hidden]')) return false;
    const cs = typeof getComputedStyle === 'function' ? getComputedStyle(el) : null;
    if (cs && (cs.display === 'none' || cs.visibility === 'hidden')) return false;
    return true;
  };
  const main = document.querySelector('#fex-display');
  const multi = Array.from(document.querySelectorAll('#multi-windows canvas'));
  let best = null;
  let bestArea = -1;
  let bestIsMain = false;
  if (main && isVisible(main) && (main.width | 0) >= MIN_CANVAS_DIM && (main.height | 0) >= MIN_CANVAS_DIM) {
    best = main;
    bestArea = (main.width | 0) * (main.height | 0);
    bestIsMain = true;
  }
  for (let i = 0; i < multi.length; i++) {
    const mc = multi[i];
    if (!mc || !isVisible(mc)) continue;
    const mw = mc.width | 0;
    const mh = mc.height | 0;
    if (mw < MIN_CANVAS_DIM || mh < MIN_CANVAS_DIM) continue;
    const area = mw * mh;
    if (area > bestArea) {
      best = mc;
      bestArea = area;
      bestIsMain = false;
    }
  }
  let selector = '#fex-display';
  const target = best || main;
  if (best && !bestIsMain) {
    for (let i = 0; i < multi.length; i++) {
      if (multi[i] && multi[i] !== best && typeof multi[i].removeAttribute === 'function') {
        multi[i].removeAttribute('data-fex-cdp-target');
      }
    }
    if (typeof best.setAttribute === 'function') best.setAttribute('data-fex-cdp-target', '1');
    selector = '#multi-windows canvas[data-fex-cdp-target="1"]';
  }
  const dataUrl = (target && (target.width | 0) > 0 && (target.height | 0) > 0 && typeof target.toDataURL === 'function')
    ? target.toDataURL('image/png')
    : '';
  return { selector, dataUrl };
}"""
        )
        selector = "#fex-display"
        data_url = ""
        if isinstance(res, dict):
            selector = str(res.get("selector") or "#fex-display")
            raw_url = res.get("dataUrl")
            if isinstance(raw_url, str):
                data_url = raw_url
        elif isinstance(res, str):
            data_url = res
        if data_url.startswith("data:image/png;base64,"):
            _atomic_write_bytes(dest_path, base64.b64decode(data_url.split(",", 1)[1]))
            return True
        canvas_loc = page.locator(selector)
        if canvas_loc.is_visible():
            canvas_loc.screenshot(path=str(dest_path))
            return True
    except Exception as cap_err:
        print(f"CAPTURE_PNG_WARN: {cap_err}", file=sys.stderr, flush=True)
    return False


def dispatch_input_probe_cdp(
    cdp_session: object,
    page: object,
    profile: str = "",
    minigame_phase: str = "gameplay",
) -> bool:
    info = inspect_input_probe_canvas(page)
    if not info.get("ready"):
        return False
    selector = str(info.get("selector") or "#fex-display")
    box = page.locator(selector).bounding_box()
    if profile == "d3d11-minigame":
        gameplay_seq, exit_seq = build_minigame_cdp_sequence(box)
        seq = exit_seq if minigame_phase == "exit" else gameplay_seq
        for method, params in seq:
            cdp_session.send(method, params)
        return True
    for method, params in build_input_probe_cdp_sequence(box):
        cdp_session.send(method, params)
    return True


def build_custom_poke_cdp_sequence(
    canvas_box: dict[str, float] | None = None,
) -> list[tuple[str, dict[str, object]]]:
    """Generic center click + Escape/Space/Enter poke sequence for custom-app diagnostics."""
    cx = float(canvas_box["x"] + canvas_box["width"] * 0.5) if canvas_box else 320.0
    cy = float(canvas_box["y"] + canvas_box["height"] * 0.5) if canvas_box else 240.0
    seq: list[tuple[str, dict[str, object]]] = [
        ("Input.dispatchMouseEvent", {"type": "mouseMoved", "x": cx, "y": cy}),
        ("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left", "buttons": 1, "clickCount": 1}),
        ("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left", "buttons": 0, "clickCount": 1}),
    ]
    for key_name, code_name, vk in (
        ("Escape", "Escape", 27),
        (" ", "Space", 32),
        ("Enter", "Enter", 13),
    ):
        seq.append(("Input.dispatchKeyEvent", {"type": "keyDown", "key": key_name, "code": code_name, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk}))
        seq.append(("Input.dispatchKeyEvent", {"type": "keyUp", "key": key_name, "code": code_name, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk}))
    return seq


def maybe_dispatch_custom_poke(
    *,
    profile: str,
    custom_poke_seconds: int,
    elapsed_s: float,
    poke_count: int,
    last_poke_ts: float,
    cdp_session: object,
    page: object,
    now_fn: object = None,
) -> tuple[int, float]:
    """Dispatch a generic CDP click + key poke for custom-app once elapsed_s >= custom_poke_seconds."""
    if profile != "custom-app" or custom_poke_seconds <= 0 or poke_count >= 2:
        return poke_count, last_poke_ts
    if elapsed_s < float(custom_poke_seconds):
        return poke_count, last_poke_ts
    get_now = now_fn if callable(now_fn) else time.monotonic
    now = float(get_now())
    if poke_count > 0 and (now - last_poke_ts) < 20.0:
        return poke_count, last_poke_ts
    info = inspect_input_probe_canvas(page)
    if not info.get("ready"):
        return poke_count, last_poke_ts
    selector = str(info.get("selector") or "#fex-display")
    box = page.locator(selector).bounding_box()
    for method, params in build_custom_poke_cdp_sequence(box):
        cdp_session.send(method, params)
    inp_diag = read_input_probe_diagnostics(page)
    push_count = inp_diag.get("pushCount")
    print(
        f"CUSTOM_POKE_CDP_DISPATCHED attempt={poke_count + 1} elapsed={elapsed_s:.1f}s pushCount={push_count}",
        flush=True,
    )
    return poke_count + 1, now


def read_input_probe_diagnostics(page: object) -> dict[str, object]:
    """Read optional browser input-probe counters (#input-status, __fexInputPushCount, __fexInputRingCount, __fexInputState)."""
    try:
        raw = page.evaluate(
            """() => ({
  inputStatus: document.querySelector('#input-status')?.textContent || '',
  pushCount: typeof window.__fexInputPushCount === 'number' ? window.__fexInputPushCount : null,
  ringCount: typeof window.__fexInputRingCount === 'function' ? window.__fexInputRingCount() : null,
  hasWaylandCompositor: !!globalThis.__fexWaylandCompositor,
  inputState: (globalThis.__fexInputState && typeof globalThis.__fexInputState === 'object')
    ? JSON.parse(JSON.stringify(globalThis.__fexInputState))
    : null,
})"""
        )
        return raw if isinstance(raw, dict) else {}
    except Exception:
        return {}


def maybe_dispatch_input_probe(
    *,
    profile: str,
    interactive: bool,
    done_count: object,
    console_lines: list[str],
    round_console_start: int,
    injected_attempts: dict[int, int],
    last_push_count_by_round: dict[int, int],
    not_ready_logged_rounds: set[int],
    cdp_session: object,
    page: object,
    last_dispatch_ts_by_round: dict[int, float] | None = None,
    minigame_phase_by_round: dict[int, str] | None = None,
    min_retry_interval_s: float = 2.0,
    max_attempts: int = 8,
    now_fn: object = None,
    wayland_state: dict[str, object] | None = None,
) -> bool:
    """Dispatch external CDP input if readiness marker is present for the current round."""
    if not (profile == "input-probe" or profile == "d3d11-minigame" or (profile == "d3d11-scene" and interactive)):
        return False
    cur_round = (done_count + 1) if isinstance(done_count, int) else 1
    cur_attempts = injected_attempts.get(cur_round, 0)
    minigame_phase = (
        ("exit" if has_minigame_input_changed(console_lines, round_console_start) else "gameplay")
        if profile == "d3d11-minigame"
        else ""
    )
    phase_transitioned = (
        profile == "d3d11-minigame"
        and minigame_phase == "exit"
        and minigame_phase_by_round is not None
        and minigame_phase_by_round.get(cur_round) != "exit"
    )
    if phase_transitioned:
        cur_attempts = 0
        injected_attempts[cur_round] = 0
    if not should_retry_input_probe(
        console_lines,
        round_console_start,
        cur_attempts,
        max_attempts,
        interactive=interactive,
        profile=profile,
    ):
        return False
    get_now = now_fn if callable(now_fn) else time.monotonic
    now = float(get_now())
    if cur_attempts > 0 and not phase_transitioned and last_dispatch_ts_by_round is not None:
        if cur_round in last_dispatch_ts_by_round and (now - last_dispatch_ts_by_round[cur_round]) < min_retry_interval_s:
            return False
    try:
        if dispatch_input_probe_cdp(cdp_session, page, profile=profile, minigame_phase=minigame_phase or "gameplay"):
            inp_diag = read_input_probe_diagnostics(page)
            push_count = inp_diag.get("pushCount")
            ring_count = inp_diag.get("ringCount")
            prev_push = last_push_count_by_round.get(cur_round, 0)
            if isinstance(push_count, int):
                last_push_count_by_round[cur_round] = push_count
            next_attempts = cur_attempts + 1
            injected_attempts[cur_round] = next_attempts
            if last_dispatch_ts_by_round is not None:
                last_dispatch_ts_by_round[cur_round] = now
            if minigame_phase_by_round is not None and minigame_phase:
                minigame_phase_by_round[cur_round] = minigame_phase
            phase_suffix = f" phase={minigame_phase}" if minigame_phase else ""
            has_wayland = inp_diag.get("hasWaylandCompositor")
            print(
                f"INPUT_PROBE_CDP_DISPATCHED round={cur_round} "
                f"attempt={next_attempts} "
                f"pushCount={push_count} "
                f"pushDelta={(push_count - prev_push) if isinstance(push_count, int) else 'na'} "
                f"ringCount={ring_count} "
                f"hasWayland={has_wayland}{phase_suffix}",
                flush=True,
            )
            if isinstance(has_wayland, bool):
                if wayland_state is not None:
                    if wayland_state.get("detected") is None or has_wayland:
                        wayland_state["detected"] = has_wayland
                if (profile in ("d3d11-minigame", "input-probe") or interactive) and has_wayland is False:
                    if wayland_state is None or not wayland_state.get("warned"):
                        if wayland_state is not None:
                            wayland_state["warned"] = True
                        print(
                            "WARNING: hasWayland=False on interactive profile (missing --wayland-guest-thunk in ext4 image?)",
                            file=sys.stderr,
                            flush=True,
                        )
            return True
        if cur_round not in not_ready_logged_rounds:
            not_ready_logged_rounds.add(cur_round)
            c_info = inspect_input_probe_canvas(page)
            print(
                f"INPUT_PROBE_CDP_NOT_READY round={cur_round} "
                f"width={c_info.get('width')} height={c_info.get('height')} "
                f"hidden={c_info.get('hidden')} multiCanvasCount={c_info.get('multiCanvasCount')}",
                flush=True,
            )
    except Exception as inp_err:
        print(f"INPUT_PROBE_CDP_WARN: {inp_err}", file=sys.stderr, flush=True)
    return False


def maybe_capture_live_minigame_snapshot(
    *,
    profile: str,
    done_count: object,
    console_lines: list[str],
    round_console_start: int,
    captured_phases: set[tuple[int, str]],
    best_canvas_stats: dict[str, object] | None,
    page: object,
    capture_png: Path | None = None,
    captured_rounds: dict[int, Path] | None = None,
    capture_canvas_png_fn: object = None,
    ready_presents_by_round: dict[int, int] | None = None,
    ready_hashes_by_round: dict[int, str] | None = None,
    max_present_wait_s: float = 10.0,
    poll_interval_s: float = 0.1,
    now_fn: object = None,
    sleep_fn: object = None,
) -> dict[str, object] | None:
    """Capture live _CANVAS_STATS_JS and optional PNG snapshot on MINIGAME_READY_OK / MINIGAME_INPUT_CHANGED_FRAME_OK."""
    if profile != "d3d11-minigame":
        return best_canvas_stats
    get_now = now_fn if callable(now_fn) else time.monotonic
    do_sleep = sleep_fn if callable(sleep_fn) else time.sleep
    lines = [ln for ln in console_lines[round_console_start:] if "DXVK_RUNNER_START" not in ln]
    cur_round = (done_count + 1) if isinstance(done_count, int) else 1
    best = best_canvas_stats
    for phase, marker in (
        ("ready", "MINIGAME_READY_OK"),
        ("input_changed", "MINIGAME_INPUT_CHANGED_FRAME_OK"),
    ):
        if (cur_round, phase) in captured_phases:
            continue
        if not any(re.search(rf"(?:^|[\s\]]){marker}\b", ln) for ln in lines):
            continue
        captured_phases.add((cur_round, phase))
        try:
            snap = page.evaluate(_CANVAS_STATS_JS)
        except Exception:
            snap = None
        if phase == "ready":
            def _is_non_uniform_frame(cur_snap: object) -> bool:
                if not isinstance(cur_snap, dict):
                    return False
                u = cur_snap.get("uniq")
                return isinstance(u, int) and not isinstance(u, bool) and u > 1

            if not _is_non_uniform_frame(snap) and max_present_wait_s > 0:
                deadline = get_now() + max_present_wait_s
                while not _is_non_uniform_frame(snap) and get_now() < deadline:
                    do_sleep(poll_interval_s)
                    try:
                        updated_snap = page.evaluate(_CANVAS_STATS_JS)
                        if isinstance(updated_snap, dict):
                            snap = updated_snap
                    except Exception:
                        break
        if phase == "ready" and isinstance(snap, dict):
            if isinstance(ready_presents_by_round, dict):
                rp = parse_gpu_presents(
                    snap.get("gs") if isinstance(snap.get("gs"), str) else None,
                    snap.get("presents") if isinstance(snap.get("presents"), int) else 0,
                )
                ready_presents_by_round[cur_round] = rp
            if isinstance(ready_hashes_by_round, dict):
                rh = str(snap.get("hash") or "")
                if rh:
                    ready_hashes_by_round[cur_round] = rh
        if phase == "input_changed":
            ready_p = (
                ready_presents_by_round.get(cur_round)
                if isinstance(ready_presents_by_round, dict) and cur_round in ready_presents_by_round
                else (
                    best.get("presents")
                    if isinstance(best, dict) and isinstance(best.get("presents"), int) and not isinstance(best.get("presents"), bool)
                    else None
                )
            )
            ready_hash = (
                ready_hashes_by_round.get(cur_round, "")
                if isinstance(ready_hashes_by_round, dict) and cur_round in ready_hashes_by_round
                else (str(best.get("hash") or "") if isinstance(best, dict) else "")
            )

            def _has_updated_frame(cur_snap: object, cur_presents: int) -> bool:
                cur_h = str(cur_snap.get("hash") or "") if isinstance(cur_snap, dict) else ""
                if ready_hash and cur_h and cur_h != ready_hash:
                    return True
                if ready_p is not None and cur_presents > ready_p + 1:
                    return True
                return False

            if (ready_p is not None or ready_hash) and max_present_wait_s > 0:
                cur_p = parse_gpu_presents(
                    snap.get("gs") if isinstance(snap, dict) and isinstance(snap.get("gs"), str) else None,
                    snap.get("presents") if isinstance(snap, dict) and isinstance(snap.get("presents"), int) else 0,
                )
                last_checked_p = cur_p
                deadline = get_now() + max_present_wait_s
                while not _has_updated_frame(snap, cur_p) and get_now() < deadline:
                    do_sleep(poll_interval_s)
                    try:
                        gs_text = page.evaluate("() => document.querySelector('#gpu-status')?.textContent || ''")
                    except Exception:
                        break
                    cur_p = parse_gpu_presents(gs_text if isinstance(gs_text, str) else None, fallback=cur_p)
                    if cur_p > last_checked_p:
                        last_checked_p = cur_p
                        try:
                            updated_snap = page.evaluate(_CANVAS_STATS_JS)
                            if isinstance(updated_snap, dict):
                                snap = updated_snap
                        except Exception:
                            pass
        if isinstance(snap, dict):
            snap_nz = snap.get("nonZero") if isinstance(snap.get("nonZero"), int) and not isinstance(snap.get("nonZero"), bool) else 0
            best_nz = best.get("nonZero") if isinstance(best, dict) and isinstance(best.get("nonZero"), int) and not isinstance(best.get("nonZero"), bool) else 0
            if snap_nz > 0 and (best is None or snap_nz >= best_nz):
                best = dict(snap)
            print(
                f"DXVK_CANVAS_LIVE phase={phase} round={cur_round}: "
                + json.dumps({k: snap.get(k) for k in ("nonZero", "sum", "uniq", "hash", "presents")}),
                flush=True,
            )
        if capture_png is not None and callable(capture_canvas_png_fn):
            r_path = round_png_path(capture_png, cur_round)
            if capture_canvas_png_fn(r_path) and captured_rounds is not None:
                captured_rounds[cur_round] = r_path
            phase_path = capture_png.with_name(f"{capture_png.stem}.round{cur_round}.{phase}{capture_png.suffix or '.png'}")
            capture_canvas_png_fn(phase_path)
    return best


def _start_isolated_xvfb() -> tuple[subprocess.Popen[bytes] | None, str | None]:
    xvfb_bin = shutil.which("Xvfb")
    if not xvfb_bin:
        return None, None
    r_fd, w_fd = os.pipe()
    proc: subprocess.Popen[bytes] | None = None
    try:
        os.set_inheritable(w_fd, True)
        proc = subprocess.Popen(
            [xvfb_bin, "-displayfd", str(w_fd), "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
            pass_fds=(w_fd,),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        os.close(w_fd)
        w_fd = -1
        buf = b""
        deadline = time.time() + 10.0
        while time.time() < deadline:
            if proc.poll() is not None:
                raise RuntimeError(f"Xvfb exited early with code {proc.returncode}")
            chunk = os.read(r_fd, 64)
            if chunk:
                buf += chunk
                if b"\n" in buf:
                    disp_num = buf.split(b"\n", 1)[0].decode("ascii", errors="replace").strip()
                    if disp_num.isdigit():
                        return proc, f":{disp_num}"
                    raise RuntimeError(f"Unexpected Xvfb displayfd output: {disp_num!r}")
            time.sleep(0.05)
        raise RuntimeError("Timed out waiting for Xvfb -displayfd")
    except BaseException:
        if proc is not None:
            try:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            except OSError:
                pass
        raise
    finally:
        if w_fd >= 0:
            os.close(w_fd)
        os.close(r_fd)


def create_acceptance_http_server(
    static_assets: dict[str, tuple[Path, str]],
    kernel_dist: Path,
) -> socketserver.ThreadingMixIn:
    bytes_re = re.compile(rb'(\bfrom\s+|\bimport\s*(?:\(\s*)?)(["\'])(?:@wasys-dev|@lowland)/bytes\2')
    # Each server serves one staged build. Keep relative Worker imports at
    # the original URL depth so ../vmlinux.wasm still resolves correctly.
    build_id = secrets.token_hex(16)
    module_prefix = f"/kernel/dist-{build_id}/"
    bytes_url = f"/kernel/bytes-{build_id}.js"
    # Use canonical specifiers in the page as well as inside the module graph.
    # An unversioned import that redirects can otherwise get a separate ES
    # module instance from a relative import of the same dependency.
    absolute_module = re.compile(rb"""(["'`])/kernel/dist/""")
    def canonical_modules(body: bytes) -> bytes:
        return absolute_module.sub(rb"\1" + module_prefix.encode("ascii"), body)

    class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        allow_reuse_address = True

        def handle_error(self, request, client_address):
            exc = sys.exc_info()[1]
            if isinstance(exc, (BrokenPipeError, ConnectionResetError, ConnectionAbortedError)):
                return
            super().handle_error(request, client_address)

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *a):
            pass

        def end_headers(self):
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cross-Origin-Resource-Policy", "same-origin")
            self.send_header("Cache-Control", getattr(self, "cache_control", "no-store"))
            self.send_header("X-Content-Type-Options", "nosniff")
            super().end_headers()

        def do_HEAD(self):
            self._serve(False)

        def do_GET(self):
            self._serve(True)

        def _serve(self, send_body: bool):
            try:
                route = self.path.partition("?")[0]
                self.cache_control = "no-store"
                rewrite = False
                if route == bytes_url and "/bytes.js" in static_assets:
                    path, ctype = static_assets["/bytes.js"]
                elif route in static_assets:
                    path, ctype = static_assets[route]
                elif route.startswith(("/kernel/dist/", module_prefix)):
                    versioned = route.startswith(module_prefix)
                    rel = route[len(module_prefix if versioned else "/kernel/dist/"):]
                    cand = (kernel_dist / rel).resolve()
                    if not cand.is_relative_to(kernel_dist) or not cand.is_file():
                        self.send_error(404)
                        return
                    path, ctype = cand, "application/javascript; charset=utf-8"
                    rewrite = cand.suffix in (".js", ".mjs")
                    if rewrite and not versioned:
                        self.send_response(307)
                        self.send_header("Location", self.path.replace("/kernel/dist/", module_prefix, 1))
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                else:
                    self.send_error(404)
                    return
                if not path.is_file():
                    self.send_error(404)
                    return
                if rewrite or (route in ("/", "/index.html") and ctype.startswith("text/html")):
                    body = canonical_modules(path.read_bytes())
                    if rewrite:
                        body = bytes_re.sub(rb"\1\2" + bytes_url.encode("ascii") + rb"\2", body)
                        self.cache_control = "private, max-age=86400, immutable"
                    self.send_response(200)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    if send_body:
                        self.wfile.write(body)
                    return
                size = path.stat().st_size
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    spec = rng[6:].split(",")[0].strip()
                    s_part, _, e_part = spec.partition("-")
                    start = int(s_part) if s_part else 0
                    end = int(e_part) if e_part else size - 1
                    if start < 0 or end >= size or start > end:
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{size}")
                        self.end_headers()
                        return
                    length = end - start + 1
                    self.send_response(206)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                    self.send_header("Content-Length", str(length))
                    self.end_headers()
                    if send_body:
                        with path.open("rb") as f:
                            f.seek(start)
                            rem = length
                            while rem > 0:
                                chunk = f.read(min(1024 * 1024, rem))
                                if not chunk:
                                    break
                                self.wfile.write(chunk)
                                rem -= len(chunk)
                    return
                self.send_response(200)
                if route == bytes_url:
                    self.cache_control = "private, max-age=86400, immutable"
                self.send_header("Content-Type", ctype)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", str(size))
                self.end_headers()
                if send_body:
                    with path.open("rb") as f:
                        while True:
                            chunk = f.read(1024 * 1024)
                            if not chunk:
                                break
                            self.wfile.write(chunk)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                self.close_connection = True

    return ThreadedHTTPServer(("127.0.0.1", 0), Handler)


def run_chrome_live(args: argparse.Namespace, required_markers: list[str]) -> int:
    from playwright.sync_api import sync_playwright

    script_dir = Path(__file__).resolve().parent
    jit_root = script_dir.parent
    swarm_root = jit_root.parent / ".swarm-tmp"
    runtime_dir = swarm_root / "gui-smoke-runtime" / "runtime"
    kernel_dir = swarm_root / "gui-smoke-runtime" / "kernel"
    kernel_dist = (kernel_dir / "dist").resolve()

    initramfs_path, disk_img_path = resolve_live_paths(args.initramfs, args.disk_img)
    static_assets = build_static_assets(
        jit_root, swarm_root, runtime_dir, kernel_dir, initramfs_path, disk_img_path
    )

    server = create_acceptance_http_server(static_assets, kernel_dist)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()

    url = build_runner_url(port, args)

    page_errors: list[str] = []
    console_lines: list[str] = []
    log_f = None
    if args.log_path is not None:
        args.log_path.parent.mkdir(parents=True, exist_ok=True)
        log_f = args.log_path.open("w", encoding="utf-8", buffering=1)

    xvfb_proc, xvfb_display = _start_isolated_xvfb()
    use_xvfb = xvfb_display is not None
    if use_xvfb:
        launch_env = {**os.environ, "DISPLAY": xvfb_display}
        print("CHROME_DISPLAY:", xvfb_display, flush=True)
    else:
        launch_env = dict(os.environ)
        print("CHROME_DISPLAY: headless-new (Xvfb unavailable)", flush=True)

    timed_out = False
    tail_text = ""
    rounds_data: list[dict[str, Any]] = []
    gpu_trace_lines: list[str] = []
    profile_mismatch_error: str | None = None
    cdp_port = _pick_free_port()
    user_data_dir: Path | None = None
    chrome_proc: subprocess.Popen[bytes] | None = None
    prev_sigterm = None

    def _handle_sigterm(signum, _frame):
        raise KeyboardInterrupt(f"Interrupted by signal {signum}")

    if hasattr(signal, "SIGTERM"):
        try:
            prev_sigterm = signal.signal(signal.SIGTERM, _handle_sigterm)
        except ValueError:
            prev_sigterm = None
    try:
        chrome_tmp_dir = resolve_chrome_tmp_dir(getattr(args, "chrome_tmp_dir", None))
        if getattr(args, "chrome_tmp_dir", None) is not None:
            launch_env["TMPDIR"] = str(chrome_tmp_dir)
        user_data_dir = Path(tempfile.mkdtemp(prefix="fex-chrome-accept-", dir=str(chrome_tmp_dir)))
        chrome_cmd = build_chrome_launch_command(cdp_port, user_data_dir, use_xvfb, low_mem=args.chrome_low_mem)
        chrome_proc = subprocess.Popen(
            chrome_cmd,
            env=launch_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=(os.name == "posix"),
        )
        with sync_playwright() as p:
            browser = None
            for _ in range(60):
                if chrome_proc.poll() is not None:
                    raise RuntimeError(f"Chrome exited before CDP ready: rc={chrome_proc.returncode}")
                try:
                    browser = p.chromium.connect_over_cdp(f"http://127.0.0.1:{cdp_port}")
                    break
                except Exception:
                    time.sleep(0.25)
            if browser is None:
                raise RuntimeError("Timed out connecting to Chrome over CDP")
            print(f"CHROME_CDP_PORT: {cdp_port}", flush=True)
            print("CHROME_VERSION:", browser.version, flush=True)
            ctx = (
                browser.contexts[0]
                if browser.contexts
                else browser.new_context(viewport={"width": 1280, "height": 800})
            )
            page = ctx.pages[0] if ctx.pages else ctx.new_page()
            page.set_viewport_size({"width": 1280, "height": 800})
            page.on("pageerror", lambda err: page_errors.append(str(err)))
            page.on("crash", lambda: print("CHROME_PAGE_CRASHED", file=sys.stderr, flush=True))
            browser.on("disconnected", lambda: print("CHROME_BROWSER_DISCONNECTED", file=sys.stderr, flush=True))

            live_start = time.monotonic()
            seen_gpu_backends: set[str] = set()

            def on_console(msg):
                nonlocal profile_mismatch_error
                try:
                    line = msg.text
                except Exception:
                    return
                console_lines.append(line)
                if log_f is not None:
                    log_f.write(line + "\n")
                    log_f.flush()
                emit_live_gpu_console_lines(
                    line,
                    gpu_trace=bool(args.gpu_trace),
                    gpu_trace_lines=gpu_trace_lines,
                    log_f=log_f,
                )
                if "gpu_backend_info" in line or "gpu=webgpu:" in line:
                    emit_live_gpu_backend_to_log(line, seen_backends=seen_gpu_backends, log_f=log_f)
                for milestone in extract_milestone_lines(line, time.monotonic() - live_start):
                    print(milestone, flush=True)
                if profile_mismatch_error is None:
                    mismatch = detect_runner_profile_mismatch(line, args.profile)
                    if mismatch:
                        profile_mismatch_error = mismatch
                        print(f"PROFILE_MISMATCH_FAIL: {mismatch}", file=sys.stderr, flush=True)

            def on_worker(worker):
                try:
                    def on_worker_console(msg):
                        try:
                            on_console(msg)
                        except Exception:
                            pass
                    worker.on("console", on_worker_console)
                except Exception:
                    pass

            def capture_canvas_png(dest_path: Path) -> bool:
                return capture_canvas_png_from_page(page, dest_path)

            captured_rounds: dict[int, Path] = {}
            round_code_cache_stats: dict[int, object] = {}
            host_mem_samples: list[dict[str, object]] = []
            host_mem_baseline = sample_host_mem(chrome_proc.pid)
            cdp_session = ctx.new_cdp_session(page)
            injected_attempts: dict[int, int] = {}
            last_push_count_by_round: dict[int, int] = {}
            last_dispatch_ts_by_round: dict[int, float] = {}
            minigame_phase_by_round: dict[int, str] = {}
            minigame_captured_phases: set[tuple[int, str]] = set()
            minigame_ready_presents_by_round: dict[int, int] = {}
            minigame_ready_hashes_by_round: dict[int, str] = {}
            best_live_canvas_stats: dict[str, object] | None = None
            not_ready_logged_rounds: set[int] = set()
            wayland_state: dict[str, object] = {"detected": None, "warned": False}
            prev_done_count = 0
            prev_cc_len = 0
            round_console_start = 0
            round_console_ranges: dict[int, tuple[int, int]] = {}
            custom_poke_count = 0
            custom_poke_last_ts = 0.0
            custom_poke_t0 = time.monotonic()
            page.on("console", on_console)
            try:
                for existing_worker in getattr(page, "workers", ()):
                    on_worker(existing_worker)
                page.on("worker", on_worker)
            except Exception:
                pass
            page.goto(url, wait_until="domcontentloaded")
            start = time.time()
            max_wait = args.runtime_seconds * args.rounds + 60
            if args.profile == "custom-app":
                # Each round can spend bootTimeout and shutdownTimeout outside
                # its runtimeSeconds window. Keep the host watchdog beyond both.
                max_wait += args.rounds * (60 + 20) + 60
            try:
                while True:
                    done_count = page.evaluate(
                        "() => typeof window.__fexGetRounds === 'function' ? window.__fexGetRounds().length : 0"
                    )
                    if isinstance(done_count, int):
                        if done_count > prev_done_count:
                            snap_cc = read_code_cache_stats_from_page(page)
                            if isinstance(snap_cc, list):
                                has_round_tags = any(isinstance(e, dict) and "round" in e for e in snap_cc)
                                for r_num in range(prev_done_count + 1, done_count + 1):
                                    if has_round_tags:
                                        r_entries = [e for e in snap_cc if isinstance(e, dict) and e.get("round") == r_num]
                                        if r_entries:
                                            round_code_cache_stats[r_num] = r_entries
                                    else:
                                        sliced = snap_cc[prev_cc_len:]
                                        if sliced:
                                            round_code_cache_stats[r_num] = sliced
                                prev_cc_len = len(snap_cc)
                            elif snap_cc is not None:
                                for r_num in range(prev_done_count + 1, done_count + 1):
                                    round_code_cache_stats[r_num] = snap_cc
                            hm = sample_host_mem(chrome_proc.pid)
                            if hm:
                                print(format_host_mem_line(hm, round_num=done_count), flush=True)
                                host_mem_samples.append({**hm, "round": done_count})
                            prev_done_count = done_count
                            custom_poke_count = 0
                            custom_poke_last_ts = 0.0
                            custom_poke_t0 = time.monotonic()
                            cur_end = len(console_lines)
                            if done_count >= 1:
                                for r_num in range(1, done_count + 1):
                                    if r_num not in round_console_ranges:
                                        round_console_ranges[r_num] = (round_console_start, cur_end)
                            round_console_start = cur_end
                            try:
                                cdp_session.send("HeapProfiler.collectGarbage")
                                if args.chrome_low_mem:
                                    cdp_session.send("Memory.simulatePressureNotification", {"level": "critical"})
                            except Exception:
                                pass
                        if args.capture_png is not None:
                            for r_num in range(1, done_count + 1):
                                if r_num not in captured_rounds:
                                    r_path = round_png_path(args.capture_png, r_num)
                                    if capture_canvas_png(r_path):
                                        captured_rounds[r_num] = r_path
                    maybe_dispatch_input_probe(
                        profile=args.profile,
                        interactive=args.interactive,
                        done_count=done_count,
                        console_lines=console_lines,
                        round_console_start=round_console_start,
                        injected_attempts=injected_attempts,
                        last_push_count_by_round=last_push_count_by_round,
                        not_ready_logged_rounds=not_ready_logged_rounds,
                        cdp_session=cdp_session,
                        page=page,
                        last_dispatch_ts_by_round=last_dispatch_ts_by_round,
                        minigame_phase_by_round=minigame_phase_by_round,
                        wayland_state=wayland_state,
                    )
                    custom_poke_count, custom_poke_last_ts = maybe_dispatch_custom_poke(
                        profile=args.profile,
                        custom_poke_seconds=int(args.custom_poke_seconds),
                        elapsed_s=time.monotonic() - custom_poke_t0,
                        poke_count=custom_poke_count,
                        last_poke_ts=custom_poke_last_ts,
                        cdp_session=cdp_session,
                        page=page,
                    )
                    best_live_canvas_stats = maybe_capture_live_minigame_snapshot(
                        profile=args.profile,
                        done_count=done_count,
                        console_lines=console_lines,
                        round_console_start=round_console_start,
                        captured_phases=minigame_captured_phases,
                        best_canvas_stats=best_live_canvas_stats,
                        page=page,
                        capture_png=args.capture_png,
                        captured_rounds=captured_rounds,
                        capture_canvas_png_fn=capture_canvas_png,
                        ready_presents_by_round=minigame_ready_presents_by_round,
                        ready_hashes_by_round=minigame_ready_hashes_by_round,
                    )
                    res = page.evaluate("() => document.querySelector('#result')?.textContent || ''")
                    maybe_dispatch_input_probe(
                        profile=args.profile,
                        interactive=args.interactive,
                        done_count=done_count,
                        console_lines=console_lines,
                        round_console_start=round_console_start,
                        injected_attempts=injected_attempts,
                        last_push_count_by_round=last_push_count_by_round,
                        not_ready_logged_rounds=not_ready_logged_rounds,
                        cdp_session=cdp_session,
                        page=page,
                        last_dispatch_ts_by_round=last_dispatch_ts_by_round,
                        minigame_phase_by_round=minigame_phase_by_round,
                        wayland_state=wayland_state,
                    )
                    custom_poke_count, custom_poke_last_ts = maybe_dispatch_custom_poke(
                        profile=args.profile,
                        custom_poke_seconds=int(args.custom_poke_seconds),
                        elapsed_s=time.monotonic() - custom_poke_t0,
                        poke_count=custom_poke_count,
                        last_poke_ts=custom_poke_last_ts,
                        cdp_session=cdp_session,
                        page=page,
                    )
                    best_live_canvas_stats = maybe_capture_live_minigame_snapshot(
                        profile=args.profile,
                        done_count=done_count,
                        console_lines=console_lines,
                        round_console_start=round_console_start,
                        captured_phases=minigame_captured_phases,
                        best_canvas_stats=best_live_canvas_stats,
                        page=page,
                        capture_png=args.capture_png,
                        captured_rounds=captured_rounds,
                        capture_canvas_png_fn=capture_canvas_png,
                        ready_presents_by_round=minigame_ready_presents_by_round,
                        ready_hashes_by_round=minigame_ready_hashes_by_round,
                    )
                    if profile_mismatch_error is not None:
                        break
                    if res.startswith(("PASS", "FAIL", "DIAG_STOP")):
                        break
                    if time.time() - start >= max_wait:
                        timed_out = True
                        break
                    if args.profile == "input-probe" or args.interactive or args.profile == "d3d11-minigame":
                        page.wait_for_timeout(500)
                    else:
                        time.sleep(2.0)
            except Exception as poll_err:
                print(f"CHROME_POLL_ERROR: {poll_err}", file=sys.stderr, flush=True)
                print(f"PAGE_ERRORS: {page_errors}", file=sys.stderr, flush=True)
                print(f"LAST_CONSOLE_LINES: {console_lines[-20:]}", file=sys.stderr, flush=True)
                return 1

            st = page.evaluate(_CANVAS_STATS_JS)
            if isinstance(st, dict) and st.get("gs"):
                emit_live_gpu_backend_to_log(str(st.get("gs") or ""), seen_backends=seen_gpu_backends, log_f=log_f)
            if (
                isinstance(best_live_canvas_stats, dict)
                and (best_live_canvas_stats.get("nonZero") or 0) > 0
                and isinstance(st, dict)
                and (st.get("nonZero") or 0) <= 0
            ):
                for k in ("nonZero", "sum", "uniq", "hash", "presents"):
                    if best_live_canvas_stats.get(k) is not None:
                        st[k] = best_live_canvas_stats[k]
                if not st.get("gs") and best_live_canvas_stats.get("gs"):
                    st["gs"] = best_live_canvas_stats["gs"]
            rounds_data = page.evaluate("() => typeof window.__fexGetRounds === 'function' ? window.__fexGetRounds() : []")
            if isinstance(rounds_data, list):
                for idx, r_entry in enumerate(rounds_data):
                    if isinstance(r_entry, dict):
                        r_num = int(r_entry.get("round") or (idx + 1))
                        if r_num not in round_console_ranges:
                            round_console_ranges[r_num] = (round_console_start, len(console_lines))
                merge_round_streamed_console_text(rounds_data, console_lines, round_console_ranges)
            tail_text = page.evaluate(
                "() => typeof window.__fexReadConsoleTail === 'function' ? window.__fexReadConsoleTail() : ''"
            )
            page_code_cache_stats = read_code_cache_stats_from_page(page)
            host_mem_final = sample_host_mem(chrome_proc.pid)
            host_mem_summary = summarize_host_mem(
                host_mem_baseline,
                [*host_mem_samples, *([host_mem_final] if host_mem_final and not host_mem_samples else [])],
            )
            if isinstance(rounds_data, list):
                for idx, r_entry in enumerate(rounds_data):
                    if not isinstance(r_entry, dict):
                        continue
                    r_num = int(r_entry.get("round") or (idx + 1))
                    cc_stat = round_code_cache_stats.get(r_num)
                    if cc_stat is None:
                        cc_stat = extract_round_code_cache_stats(r_entry, page_code_cache_stats, idx)
                    if cc_stat is not None:
                        r_entry["codeCacheStats"] = cc_stat
            if args.capture_png is not None:
                if isinstance(rounds_data, list):
                    for idx, r_entry in enumerate(rounds_data):
                        if not isinstance(r_entry, dict):
                            continue
                        r_num = int(r_entry.get("round") or (idx + 1))
                        r_path = save_round_png_from_entry(r_entry, args.capture_png, r_num)
                        if r_path is None:
                            r_path = captured_rounds.get(r_num)
                        if r_path is None:
                            r_path = round_png_path(args.capture_png, r_num)
                            if capture_canvas_png(r_path):
                                captured_rounds[r_num] = r_path
                        if r_path is not None and r_path.is_file():
                            r_entry["png_path"] = str(r_path)
                            if args.profile in PIXEL_PROFILES or (
                                args.profile == "wow64-probe" and args.wow64_mode in ("d3d9-draw", "d3d11-draw")
                            ):
                                r_entry["pixel_check"] = verify_profile_png_file(r_path, args.profile, interactive=bool(args.interactive))
                            if args.profile == "d3d11-minigame" and args.capture_png is not None:
                                ready_p = args.capture_png.with_name(
                                    f"{args.capture_png.stem}.round{r_num}.ready{args.capture_png.suffix or '.png'}"
                                )
                                ic_p = args.capture_png.with_name(
                                    f"{args.capture_png.stem}.round{r_num}.input_changed{args.capture_png.suffix or '.png'}"
                                )
                                if ready_p.is_file() and ic_p.is_file():
                                    r_entry["minigame_frame_diff"] = compare_minigame_phase_pngs(ready_p, ic_p)
                capture_canvas_png(args.capture_png)
            try:
                cdp_session.detach()
            except Exception:
                pass
            try:
                page.close()
            except Exception:
                pass
            try:
                ctx.close()
            except Exception:
                pass
            try:
                browser.close()
            except Exception:
                pass
    finally:
        if chrome_proc is not None:
            if chrome_proc.poll() is None:
                try:
                    chrome_proc.terminate()
                    try:
                        chrome_proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        chrome_proc.kill()
                        chrome_proc.wait()
                except OSError:
                    pass
            if os.name == "posix":
                try:
                    os.killpg(chrome_proc.pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError, OSError):
                    pass
        def _chmod_retry(func, p, _exc_info):
            try:
                os.chmod(p, 0o700)
                func(p)
            except OSError:
                pass

        if user_data_dir is not None and user_data_dir.exists():
            try:
                shutil.rmtree(user_data_dir, onerror=_chmod_retry)
            except OSError:
                pass
        if xvfb_proc is not None:
            try:
                xvfb_proc.terminate()
                try:
                    xvfb_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    xvfb_proc.kill()
                    xvfb_proc.wait()
            except OSError:
                pass
        if log_f is not None:
            try:
                flush_stage_lines_to_log(log_f, console_lines, tail_text, rounds_data)
                if args.gpu_trace and len(gpu_trace_lines) > 80:
                    log_f.write(
                        f"GPU_TRACE_LIVE_SUMMARY: total={len(gpu_trace_lines)} printed=80 truncated={len(gpu_trace_lines) - 80}\n"
                    )
                    log_f.flush()
            finally:
                log_f.close()
        try:
            server.shutdown()
        finally:
            server.server_close()
            if prev_sigterm is not None and hasattr(signal, "SIGTERM"):
                try:
                    signal.signal(signal.SIGTERM, prev_sigterm)
                except ValueError:
                    pass

    all_text = "\n".join(console_lines) + "\n" + tail_text
    for line in extract_diag_lines(all_text):
        print(line, flush=True)

    app_exit = None
    m_exit = re.findall(r"DXVK_APP_EXIT=(-?\d+)", all_text)
    if m_exit:
        app_exit = int(m_exit[-1])
    stalled = ("DXVK_RUNNER_STALL_EARLY_EXIT" in all_text) or ("DXVK_RUNNER_TIMEOUT" in all_text)

    payload = {
        "result": st.get("res") or "",
        "app_exit": app_exit,
        "timed_out": timed_out,
        "stalled": stalled,
        "console_text": all_text,
        "gpu_status": st.get("gs") or "",
        "audio_status": st.get("as") or "",
        "canvas_non_zero": st.get("nonZero"),
        "page_errors": page_errors,
        "rounds": rounds_data if isinstance(rounds_data, list) else [],
        "codeCacheStats": page_code_cache_stats,
    }
    if st.get("ins") is not None:
        payload["input_status"] = st.get("ins") or ""
    if args.gpu_trace or gpu_trace_lines:
        payload["gpu_trace_lines"] = gpu_trace_lines
    if args.gpu_trace and len(gpu_trace_lines) > 80:
        print(f"GPU_TRACE_LIVE_SUMMARY: total={len(gpu_trace_lines)} printed=80 truncated={len(gpu_trace_lines) - 80}", flush=True)
    if profile_mismatch_error is not None:
        payload["profile_mismatch"] = profile_mismatch_error
    if host_mem_summary is not None:
        payload["host_mem"] = host_mem_summary
    if wayland_state.get("detected") is not None:
        payload["wayland_compositor_detected"] = wayland_state["detected"]
    ok, failures, summary = evaluate_acceptance(
        payload,
        required_markers=required_markers,
        require_gpu_presents=args.require_gpu_presents,
        mode=args.mode,
        profile=args.profile,
        expect_negative=args.expect_negative,
        expected_rounds=args.rounds,
        gpu_trace=args.gpu_trace,
        wow64_mode=args.wow64_mode,
        wineserver_mode=args.wineserver_mode,
        bcn=args.bcn,
        dynamic_vb=args.dynamic_vb,
        bc3=args.bc3,
        chrome_low_mem=args.chrome_low_mem,
        input_probe_external=args.input_probe_external,
        interactive=args.interactive,
        diagnostic_stop_after_presents=args.diag_stop_after_presents,
    )
    write_json_summary(args.json_out, summary)
    print("DXVK_CANVAS:", json.dumps({k: st[k] for k in ("nonZero", "sum", "uniq", "hash", "presents")}), flush=True)
    print("GPU_STATUS:", st.get("gs") or "", flush=True)
    if args.profile == "audio-probe" or (st.get("as") or "").strip():
        print("AUDIO_STATUS:", st.get("as") or "", flush=True)
    if args.profile == "input-probe" or args.interactive or (st.get("ins") or "").strip():
        print("INPUT_STATUS:", st.get("ins") or "", flush=True)
    print("PAGE_ERRORS:", json.dumps(page_errors), flush=True)
    cc_line = format_code_cache_stats_line(summary.get("codeCacheStats"))
    if cc_line is not None:
        print(cc_line, flush=True)
    cc_sum_line = format_code_cache_summary_line(summary.get("codeCacheSummary"), summary)
    if cc_sum_line is not None:
        print(cc_sum_line, flush=True)
    print("ACCEPTANCE_SUMMARY:", json.dumps(summary), flush=True)
    print("ACCEPTANCE_TABLE:", flush=True)
    print(format_acceptance_table(summary), flush=True)
    if not ok:
        print("FAIL: " + "; ".join(failures), file=sys.stderr, flush=True)
        return 1
    return 0


def main(argv: list[str] | None = None) -> int:
    raw_argv = sys.argv[1:] if argv is None else argv
    rounds_explicit = any(a == "--rounds" or a.startswith("--rounds=") for a in raw_argv)
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.diag_stop_after_presents < 0:
        parser.error("--diag-stop-after-presents must be non-negative")
    if args.diag_stop_after_presents > 0 and args.mode != "diag":
        parser.error("--diag-stop-after-presents requires --mode diag")
    if args.interactive and args.profile != "d3d11-scene":
        parser.error("--interactive requires --profile d3d11-scene")
    if args.wow64_mode and args.profile != "wow64-probe":
        parser.error("--wow64-mode requires --profile wow64-probe")
    if args.require_gpu_presents is None:
        if args.profile == "d3d11-minigame":
            args.require_gpu_presents = 2
        else:
            is_wow64_draw_cli = args.profile == "wow64-probe" and args.wow64_mode in ("d3d9-draw", "d3d11-draw")
            args.require_gpu_presents = 1 if (args.profile not in PROBE_PROFILES or is_wow64_draw_cli) else 0
    if args.require_markers:
        required_markers = args.require_markers
    elif args.profile == "wow64-probe" and args.wow64_mode:
        required_markers = [WOW64_MODE_MARKERS[args.wow64_mode]]
    else:
        required_markers = list(PROFILE_REQUIRED_MARKERS[args.profile])
        if args.interactive and "DX11_SCENE_INTERACTIVE_INPUT_OK" not in required_markers:
            required_markers.append("DX11_SCENE_INTERACTIVE_INPUT_OK")

    if args.self_test_eval is not None:
        try:
            validate_output_paths(args)
            raw = args.self_test_eval.read_text(encoding="utf-8")
            payload = json.loads(raw)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"run-chrome-dxvk-acceptance: {exc}", file=sys.stderr)
            return 2
        if not isinstance(payload, dict):
            print("run-chrome-dxvk-acceptance: self-test-eval JSON must be an object", file=sys.stderr)
            return 2
        ok, failures, summary = evaluate_acceptance(
            payload,
            required_markers=required_markers,
            require_gpu_presents=args.require_gpu_presents,
            mode=args.mode,
            profile=args.profile,
            expect_negative=args.expect_negative,
            expected_rounds=args.rounds if rounds_explicit else None,
            gpu_trace=args.gpu_trace,
            wow64_mode=args.wow64_mode,
            wineserver_mode=args.wineserver_mode,
            bcn=args.bcn,
            dynamic_vb=args.dynamic_vb,
            bc3=args.bc3,
            chrome_low_mem=args.chrome_low_mem,
            input_probe_external=args.input_probe_external,
            interactive=args.interactive,
            diagnostic_stop_after_presents=args.diag_stop_after_presents,
        )
        try:
            if args.log_path is not None:
                _atomic_write_text(args.log_path, json.dumps(summary, indent=2) + "\n")
            write_json_summary(args.json_out, summary)
        except (OSError, ValueError) as exc:
            print(f"run-chrome-dxvk-acceptance: {exc}", file=sys.stderr)
            return 2
        print(json.dumps(summary))
        if not ok:
            print("FAIL: " + "; ".join(failures), file=sys.stderr)
            return 1
        return 0

    if args.initramfs is None:
        print("run-chrome-dxvk-acceptance: --initramfs must point to an existing file", file=sys.stderr)
        return 2
    try:
        args.initramfs, args.disk_img = resolve_live_paths(args.initramfs, args.disk_img)
        validate_output_paths(args)
        check_temp_disk_headroom(path=resolve_chrome_tmp_dir(args.chrome_tmp_dir))
        disk_profile_err = preflight_disk_img_profile(args.disk_img, args.profile)
        if disk_profile_err:
            raise ValueError(disk_profile_err)
    except ValueError as exc:
        print(f"run-chrome-dxvk-acceptance: {exc}", file=sys.stderr)
        return 2
    max_runtime = max_runtime_seconds_for_profile(args.profile)
    if args.runtime_seconds < 1 or args.runtime_seconds > max_runtime:
        print(f"run-chrome-dxvk-acceptance: --runtime-seconds must be in 1..{max_runtime} for profile {args.profile}", file=sys.stderr)
        return 2

    return run_chrome_live(args, required_markers)


if __name__ == "__main__":
    raise SystemExit(main())
