#!/usr/bin/env python3
"""Analyze Chrome DXVK / FEX cold-boot logs for stage timings and syscall hotspots."""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys
import tempfile
from collections import defaultdict
from pathlib import Path
from typing import Any, Callable, TypeVar

RE_PREFIX_TS = re.compile(r"\[\+\s*([0-9]+(?:\.[0-9]+)?)s\]")
RE_ROUND_PREFIX = re.compile(r"^(?:\[\+\s*[0-9.]+s\]\s*)?Round\s+\d+:\s*")
RE_XWAYLAND = re.compile(r"\bDXVK_XWAYLAND_READY=\d+\b.*?\belapsed=([0-9]+(?:\.[0-9]+)?)s")
RE_EXPLORER = re.compile(r"\bDXVK_EXPLORER_READY=\d+\b(.*?)\belapsed=([0-9]+(?:\.[0-9]+)?)s")
RE_EXPLORER_RPCSS = re.compile(r"\bstart_rpcss\b")
RE_EXPLORER_DISPLAY_SETTINGS = re.compile(r"\binitialize_display_settings\b")
RE_EXPLORER_DESKTOP_LOOP = re.compile(r"\bdesktop message loop starting\b")
RE_EXPLORER_STAGE = re.compile(r"\bEXPLORER_STAGE=([^\s]+)\s+dt_ms=(\d+)\b")
EXPLORER_STAGE_ORDER = (
    "launch",
    "first_trace",
    "rpcss",
    "desktop_create",
    "x11drv_init",
    "display_settings",
    "work_area",
    "systray_init",
    "desktop_loop",
    "ready",
)
RE_DXVK_EXPLORER_PID = re.compile(r"\bDXVK_EXPLORER_PID=(\d+)\b")
RE_WINE_READY = re.compile(r"\bWINE_READY_OK=\d+")
RE_WINESERVER_READY = re.compile(r"\bDXVK_WINESERVER_READY=(\d+)\b(.*)")
RE_WINESERVER_STAGE = re.compile(r"\bDXVK_WINESERVER_STAGE=([^\s]+)\s+dt_ms=(\d+)\b")
RE_WINESERVER_SOCK = re.compile(r"\bDXVK_WINESERVER_SOCK=(\S+)")
RE_WINESERVER_PID = re.compile(r"\bDXVK_WINESERVER_PID=(-?\d+)\b")
RE_WINESERVER_EXITED = re.compile(r"\bDXVK_WINESERVER_EXITED\b(.*)$")
RE_WINESERVER_DIR_MISMATCH = re.compile(r"\bDXVK_WINESERVER_DIR_MISMATCH\b(.*)$")
RE_WINESERVER_WASM64 = re.compile(r"\bwineserver-wasm64\b")
RE_WINEPREFIX_STAT = re.compile(r"\bDXVK_WINEPREFIX_STAT\s+(.*)")
RE_CODE_CACHE_STATS = re.compile(r"\bCODE_CACHE_STATS:\s*(\{.*\}|\[.*\])")
RE_CODE_CACHE_SUMMARY = re.compile(r"\bCODE_CACHE_SUMMARY:\s*(\{.*\})")
RE_ACCEPTANCE_SUMMARY = re.compile(r"\bACCEPTANCE_SUMMARY:\s*(\{.*\})")
RE_WINESERVER_MODE = re.compile(r"\bwineserver_mode=([A-Za-z0-9_-]+)")
RE_CHROME_LOW_MEM = re.compile(r"\bchrome_low_mem=(true|false)\b", re.IGNORECASE)
RE_HOST_MEM = re.compile(r"\bHOST_MEM:?\s+(.*)")
RE_APP_EXIT = re.compile(r"\bDXVK_APP_EXIT=(-?\d+)\b.*?\belapsed=([0-9]+(?:\.[0-9]+)?)s")
RE_RUNNER_TIMEOUT = re.compile(r"\bDXVK_RUNNER_TIMEOUT\b")
RE_GUEST_OOM = re.compile(r"\bOut of memory(?::.*)?$", re.IGNORECASE)
RE_GUEST_KILLED_PROC = re.compile(r"\bKilled process\s+(\d+)\s*\(([^)]+)\)(.*)$", re.IGNORECASE)
RE_GUEST_MEMINFO_AVAIL = re.compile(r"\bMemAvailable(?::\s*|\s*=\s*)(\d+)\s*(kB|MB|MiB|B)?\b", re.IGNORECASE)
RE_GUEST_MEMINFO_TOTAL = re.compile(r"\bMemTotal(?::\s*|\s*=\s*)(\d+)\s*(kB|MB|MiB|B)?\b", re.IGNORECASE)
RE_DXVK_MEMINFO_BASELINE = re.compile(r"\bDXVK_MEMINFO_BASELINE\b(.*)$")
RE_DXVK_KMSG_OOM = re.compile(r"\bDXVK_KMSG_OOM\s+(.+)$")
RE_DXVK_TIMING = re.compile(
    r"\bDXVK_TIMING\b.*?\bxwayland_s=([0-9]+(?:\.[0-9]+)?)\b.*?\bexplorer_s=([0-9]+(?:\.[0-9]+)?)\b.*?\bapp_s=([0-9]+(?:\.[0-9]+)?)"
)
RE_MILESTONE = re.compile(
    r"(?<!marker=)\b((?:DX11|DX9|AUDIO_PROBE|INPUT_PROBE|INPUT_KEY|INPUT_MOUSE|WOW64|MINIGAME)_(?:[A-Z0-9_]+_)?(?:OK|FAIL|STAGE))(?:=([^\s]+))?"
)
RE_MINIGAME_FRAME_STATE = re.compile(r"\bMINIGAME_FRAME_STATE=([^\s]+)")
RE_MINIGAME_INPUT_DELTA = re.compile(r"\bMINIGAME_INPUT_DELTA=([^\s]+)")
RE_MINIGAME_PIXEL_CHANGE = re.compile(r"\bMINIGAME_PIXEL_CHANGE=([01])\b")
RE_MINIGAME_PIXEL_READBACK = re.compile(r"\bMINIGAME_PIXEL_READBACK=([^\s]+)")
RE_MINIGAME_STAGE = re.compile(r"\bMINIGAME_STAGE=([^\s]+)(?:\s+dt_ms=(\d+))?")
RE_MINIGAME_FRAME_DIFF = re.compile(r"\b(?:MINIGAME_FRAME_DIFF|minigame_frame_diff):\s*(\{.*\})")
RE_ACCEPTANCE_TABLE_MINIGAME_DIFF = re.compile(r"\bACCEPTANCE_TABLE\b.*\bminigame_diff=(\d+)\b")
RE_GPU_BACKEND = re.compile(r"\bGPU_STATUS:.*\bgpu=(webgpu:.+?)(?=\s+(?:shader=|presents=|\(\d+x\d+\))|$)")
RE_GPU_BACKEND_LIVE = re.compile(r"\bGPU_BACKEND_LIVE:\s*(.+?)\s*$")
RE_GPU_PRESENT_BACKEND = re.compile(r"\bpresent#\d+\b.*\bbackend=(\S+)")
RE_DXVK_CANVAS_LIVE = re.compile(r"\bDXVK_CANVAS_LIVE\s+phase=([^\s]+)\s+round=(\d+):\s*(\{.*\})")
RE_WOW64_STAGE_TIMING = re.compile(r"\b(WOW64_(D3D9|D3D11)_STAGE)=([^\s]+)(?:\s+dt_ms=(\d+))?")
RE_WOW64_SEH_FAIL = re.compile(r"\b(WOW64_[A-Z0-9_]*_FAIL)=seh\b(.*)$")
RE_WOW64_VEH = re.compile(r"\b(WOW64_[A-Z0-9_]*_VEH)=(.+)$")
RE_WOW64_PRECALL_STAGE = re.compile(r"\bWOW64_D3D11_STAGE=(load_dxgi|load_winevulkan|dxgi_factory)\b(.*)$")
RE_AUDIO_WHDR_DONE = re.compile(r"\b(?:AUDIO_PROBE_)?WHDR_DONE=([01])\b")
RE_AUDIO_STATUS = re.compile(r"\bAUDIO_STATUS:\s*(.*)")
RE_INPUT_PROBE_READY = re.compile(r"\bINPUT_PROBE_READY\b")
RE_INPUT_PROBE_CDP = re.compile(r"\bINPUT_PROBE_CDP_DISPATCHED\b(.*)$")
RE_DXVK_RUNNER_START_PROFILE = re.compile(r"\bDXVK_RUNNER_START\b.*\bprofile=([^\s]+)")
RE_INPUT_STATUS = re.compile(r"\bINPUT_STATUS:\s*(.*)")
RE_SPLIT_NOOP_LAUNCH = re.compile(r"\bSPLIT_NOOP_LAUNCH\b(.*)$")
RE_SPLIT_NOOP_ENTRY = re.compile(r"\bSPLIT_NOOP_ENTRY\b")
RE_SPLIT_NOOP_EXIT = re.compile(r"\bSPLIT_NOOP_EXIT\b(.*)$")
RE_SPLIT_WIN_LAUNCH = re.compile(r"\bSPLIT_WIN_LAUNCH\b(.*)$")
RE_SPLIT_WIN_ENTRY = re.compile(r"\bSPLIT_WIN_ENTRY\b")
RE_SPLIT_WIN_USER32_LOADED_OK = re.compile(r"\bSPLIT_WIN_USER32_LOADED_OK\b")
RE_SPLIT_WIN_CREATEWIN_OK = re.compile(r"\bSPLIT_WIN_CREATEWIN_OK\b")
RE_SPLIT_WIN_FIRST_MSG_OK = re.compile(r"\bSPLIT_WIN_FIRST_MSG_OK\b")
RE_SPLIT_WIN_EXIT = re.compile(r"\bSPLIT_WIN_EXIT\b(.*)$")
RE_SPLIT_WIN_TEARDOWN_MS = re.compile(r"\bSPLIT_WIN_TEARDOWN_MS=(\d+)\b")
RE_SPLIT_WIN_STAGE = re.compile(r"\bSPLIT_WIN_STAGE=([^\s]+)(.*)$")
RE_STARTUP_SPLIT_OK = re.compile(r"\bSTARTUP_SPLIT_OK(?:=([01]))?\b(.*)$")
RE_SPLIT_WIN_FAIL = re.compile(r"\bSPLIT_WIN_FAIL\b(.*)$")

RE_SLOW_SYS = re.compile(r"\[fex-slow-sys\]\s+(.*)")
RE_SPIN_SYS = re.compile(r"\[fex-spin-sys\]\s+(.*)")
RE_SAMPLE = re.compile(r"\[fex-sample\]\s+(.*)")
RE_THR = re.compile(r"\[fex-thr\]\s+(.*)")
RE_MMAP = re.compile(r"\[fex-mmap\]\s+(.*)")
RE_FEX_WL = re.compile(r"\[fex-wl(?:-guest)?\]\s+(.*)")
RE_X_ERROR = re.compile(r"\bX Error of failed request:\s*(.+?)\s*$")
RE_X_ERROR_OPCODE = re.compile(r"\bMajor opcode of failed request:\s*(.+?)\s*$")
RE_X_ERROR_RESOURCE = re.compile(r"\bResource id in failed request:\s*(.+?)\s*$")
RE_XWAYLAND_FATAL = re.compile(r"(?:Segmentation fault|Fatal server error|X connection to :\d+ broken)")
RE_FEX_JIT_TRAP = re.compile(r"\[fex-jit-trap\]\s+(.*)")
RE_GPU_PRESENTS = re.compile(r"\bpresents=(\d+)\b")
RE_UNCAPTURED_ERROR = re.compile(r"uncapturederror", re.IGNORECASE)
RE_GPU_ERROR_LINE = re.compile(r"(\[fex-gpu-error\]|\[fex-gpu-service\]\s+uncapturederror:|GPU_ERROR_LIVE:)\s*(.+)")
RE_GPU_TRACE_LINE = re.compile(r"(\[fex-gpu-trace\]|GPU_TRACE_LIVE:)\s*(.+)")


_T = TypeVar("_T")


def _dedup_paired_items(
    primary_items: list[_T],
    secondary_items: list[_T],
    key_fn: Callable[[_T], Any],
) -> list[_T]:
    """Merge primary and secondary streams while deduplicating 1-for-1 paired items."""
    if not primary_items:
        return list(secondary_items)
    if not secondary_items:
        return list(primary_items)
    remaining: dict[Any, int] = defaultdict(int)
    for item in primary_items:
        remaining[key_fn(item)] += 1
    merged = list(primary_items)
    for item in secondary_items:
        k = key_fn(item)
        if remaining[k] > 0:
            remaining[k] -= 1
        else:
            merged.append(item)
    return merged


def _dedup_paired_raw_and_live(raw_items: list[str], live_items: list[str]) -> list[str]:
    return _dedup_paired_items(raw_items, live_items, lambda x: x)


def _compute_stage_deltas(stages: list[dict[str, Any]], group_by_api: bool = False) -> list[dict[str, Any]]:
    """Populate delta_ms on deduplicated stage timing entries."""
    prev_dt_by_key: dict[str, int] = {}
    prev_ts_by_key: dict[str, float] = {}
    for entry in stages:
        gkey = entry.get("api", "") if group_by_api else ""
        dt = entry.get("dt_ms")
        ts_s = entry.get("ts_s")
        if dt is not None:
            delta = dt - prev_dt_by_key[gkey] if gkey in prev_dt_by_key else dt
            prev_dt_by_key[gkey] = dt
        elif ts_s is not None and gkey in prev_ts_by_key:
            delta = round((ts_s - prev_ts_by_key[gkey]) * 1000)
        else:
            delta = None
        if ts_s is not None:
            prev_ts_by_key[gkey] = ts_s
        entry["delta_ms"] = delta
    return stages


def summarize_gpu_trace_lines(trace_lines: list[str]) -> dict[str, Any] | None:
    if not trace_lines:
        return None
    presents = 0
    src_zero_presents = 0
    dirty_false_presents = 0
    begin_render_pass = 0
    draws = 0
    copy_image_to_buffer = 0
    clear_color = 0
    buffer_readback = 0
    present_paths: dict[str, int] = defaultdict(int)
    present_modes: dict[str, int] = defaultdict(int)
    src_formats: dict[str, int] = defaultdict(int)
    canvas_formats: dict[str, int] = defaultdict(int)
    bitmap_valid_presents = 0
    bitmap_invalid_presents = 0
    for entry in trace_lines:
        if "present" in entry or "VK_QUEUE_PRESENT" in entry:
            presents += 1
            kv = parse_kv_fields(entry)
            if kv.get("src") == "0":
                src_zero_presents += 1
            if kv.get("dirty", "").lower() in ("false", "0"):
                dirty_false_presents += 1
            if kv.get("presentPath"):
                present_paths[kv["presentPath"]] += 1
            if kv.get("presentMode"):
                present_modes[kv["presentMode"]] += 1
            if kv.get("srcFmt"):
                src_formats[kv["srcFmt"]] += 1
            if kv.get("canvasFmt"):
                canvas_formats[kv["canvasFmt"]] += 1
            if "bitmapValid" in kv:
                if kv["bitmapValid"].lower() in ("true", "1"):
                    bitmap_valid_presents += 1
                elif kv["bitmapValid"].lower() in ("false", "0"):
                    bitmap_invalid_presents += 1
        if "beginRenderPass" in entry or "beginRendering" in entry or "VK_CMD_BEGIN_RENDER_PASS" in entry:
            begin_render_pass += 1
        if re.search(r"\bdraw\b", entry) or "VK_CMD_DRAW" in entry:
            draws += 1
        if "copyImageToBuffer" in entry or "VK_CMD_COPY_IMAGE_TO_BUFFER" in entry:
            copy_image_to_buffer += 1
        if "clearColor" in entry or "VK_CMD_CLEAR_COLOR_IMAGE" in entry or re.search(r"\bclear\s+img=", entry):
            clear_color += 1
        if "buffer_readback" in entry:
            buffer_readback += 1
    return {
        "total_entries": len(trace_lines),
        "presents": presents,
        "src_zero_presents": src_zero_presents,
        "dirty_false_presents": dirty_false_presents,
        "begin_render_pass": begin_render_pass,
        "draws": draws,
        "copy_image_to_buffer": copy_image_to_buffer,
        "clear_color": clear_color,
        "buffer_readback": buffer_readback,
        "present_paths": dict(present_paths),
        "present_modes": dict(present_modes),
        "src_formats": dict(src_formats),
        "canvas_formats": dict(canvas_formats),
        "bitmap_valid_presents": bitmap_valid_presents,
        "bitmap_invalid_presents": bitmap_invalid_presents,
        "warning": (
            f"WARNING: VK_QUEUE_PRESENT with src=0 (count={src_zero_presents})"
            if src_zero_presents > 0
            else None
        ),
    }


def build_black_frame_diagnosis(
    gpu_backend: str | None,
    gpu_errors: dict[str, Any] | None,
    gpu_trace_summary: dict[str, Any] | None,
    gpu_present_pixel_samples: list[dict[str, Any]] | None,
    canvas_non_zero: int | None,
) -> dict[str, Any] | None:
    if (
        gpu_backend is None
        and gpu_errors is None
        and gpu_trace_summary is None
        and not gpu_present_pixel_samples
        and canvas_non_zero is None
    ):
        return None
    px_vals = [
        int(s["nonZero"])
        for s in (gpu_present_pixel_samples or [])
        if isinstance(s, dict) and s.get("nonZero") is not None
    ]
    px_non_zero_max = max(px_vals) if px_vals else None
    eff_non_zero = canvas_non_zero if canvas_non_zero is not None else px_non_zero_max
    is_black_frame = bool(eff_non_zero == 0) if eff_non_zero is not None else False
    err_cnt = int(gpu_errors.get("total_count") or 0) if isinstance(gpu_errors, dict) else 0
    causes: list[str] = []
    if err_cnt > 0:
        first_err = ((gpu_errors.get("errors") or [{}])[0]).get("message", "")
        causes.append(f"gpu_errors={err_cnt} ({first_err})" if first_err else f"gpu_errors={err_cnt}")
    if isinstance(gpu_trace_summary, dict):
        if (gpu_trace_summary.get("src_zero_presents") or 0) > 0:
            causes.append(f"vk_queue_present_src_zero={gpu_trace_summary['src_zero_presents']}")
        if (gpu_trace_summary.get("presents") or 0) > 0 and (gpu_trace_summary.get("draws") or 0) == 0 and (gpu_trace_summary.get("clear_color") or 0) == 0:
            causes.append("presents_without_draws_or_clear")
        if (gpu_trace_summary.get("presents") or 0) == 0:
            causes.append("zero_vk_queue_presents")
        if (gpu_trace_summary.get("bitmap_invalid_presents") or 0) > 0:
            causes.append(f"bitmap_invalid_presents={gpu_trace_summary['bitmap_invalid_presents']}")
    if is_black_frame and not causes:
        causes.append("canvas_non_zero_is_0_no_gpu_errors")
    status = "BLACK_FRAME" if is_black_frame else ("NON_ZERO" if eff_non_zero is not None else "UNKNOWN")
    summary = (
        f"status={status}, backend={gpu_backend or 'unknown'}, canvas_non_zero={eff_non_zero}, "
        f"gpu_errors={err_cnt}, causes={'; '.join(causes) if causes else 'none'}"
    )
    return {
        "is_black_frame": is_black_frame,
        "canvas_non_zero": eff_non_zero,
        "gpu_backend": gpu_backend,
        "gpu_error_count": err_cnt,
        "presents": gpu_trace_summary.get("presents", 0) if isinstance(gpu_trace_summary, dict) else None,
        "src_zero_presents": gpu_trace_summary.get("src_zero_presents", 0) if isinstance(gpu_trace_summary, dict) else None,
        "draws": gpu_trace_summary.get("draws", 0) if isinstance(gpu_trace_summary, dict) else None,
        "present_paths": gpu_trace_summary.get("present_paths", {}) if isinstance(gpu_trace_summary, dict) else {},
        "present_modes": gpu_trace_summary.get("present_modes", {}) if isinstance(gpu_trace_summary, dict) else {},
        "src_formats": gpu_trace_summary.get("src_formats", {}) if isinstance(gpu_trace_summary, dict) else {},
        "canvas_formats": gpu_trace_summary.get("canvas_formats", {}) if isinstance(gpu_trace_summary, dict) else {},
        "bitmap_valid_presents": gpu_trace_summary.get("bitmap_valid_presents", 0) if isinstance(gpu_trace_summary, dict) else 0,
        "bitmap_invalid_presents": gpu_trace_summary.get("bitmap_invalid_presents", 0) if isinstance(gpu_trace_summary, dict) else 0,
        "present_pixel_samples_count": len(gpu_present_pixel_samples or []),
        "causes": causes,
        "summary": summary,
    }
RE_WGSL_GPU_WARN = re.compile(
    r"(?:\[(?:vulkan-webgpu|fex-webgpu|fex-gpu-worker)\].*\b(?:warn|warning|error|fail)\b|\bWGSL\b.*\b(?:warn|warning|error|fail)\b|validation error)",
    re.IGNORECASE,
)
RE_WASM_TRAP_HEADER = re.compile(r"(?:\berror running user module:\s*|\bRuntimeError:\s*)")
RE_WASM_TRAP_FRAME = re.compile(r"\bat\s+(?:(.+?)\s+\((wasm://wasm/[^\s)]+)\)|(wasm://wasm/[^\s)]+))")

RE_KV = re.compile(r"([a-zA-Z0-9_]+)=([^\s]+)")
RE_FEX_SIGMASK = re.compile(
    r"\[fex-sigmask\]\s+lazy_skipped=(\d+)\s+strict_applied=(\d+)\s+lazy_applied=(\d+)\s+flushes=(\d+)\s+uncovered_bits=(0x[0-9a-fA-F]+|\d+)"
)
RE_WATCHDOG_PROC = re.compile(
    r"\[WATCHDOG-PROC\s+t=(\d+)s\]\s+pid=(\d+)\s+ppid=(\d+)\s+comm=(.+?)\s+state=([^\s]+)\s+stime=(\d+)"
)
RE_WOW64_CHILD = re.compile(r"\[WOW64-CHILD\s+t=(\d+)s\]\s*(.*)")
RE_VK_READBACK_OK = re.compile(r"\bVK_READBACK_COHERENT_OK\b")
RE_VK_READBACK_MISMATCH = re.compile(r"\bVK_READBACK_MISMATCH\b")
RE_SPLIT_PROC = re.compile(r"\[SPLIT-PROC(?:\s+t=(\d+)s)?\]\s*(.*)")
RE_GPU_PRESENT_PX = re.compile(r"(GPU_PRESENT_PX_LIVE:|\[fex-gpu-present-px\])\s*(?:\[fex-gpu-present-px\]\s*)?(\{.*\})")
RE_TID_LAUNCHER = re.compile(r"\[TID\b[^\]]*\]\s*(.*)")
RE_WINE_LOADDLL = re.compile(r"\b[0-9a-fA-F]{4}:trace:loaddll:[^\s:]+\s+(.*)")
RE_WINE_LOADDLL_PATH = re.compile(r'(?:L)?"([^"]+)"')
RE_WINE_ERR = re.compile(r"\b[0-9a-fA-F]{4}:err:([^\s:]+):([^\s]+)\s*(.*)")
RE_WINE_SEH = re.compile(r"\b[0-9a-fA-F]{4}:trace:seh:([^\s]+)\s*(.*)")
RE_WINE_SYSCALL_FAULT_HEAD = re.compile(
    r"\b([0-9a-fA-F]{4}):trace:seh:handle_syscall_fault\s+code=([^\s]+)\s+flags=([^\s]+)\s+addr=([^\s]+)\s+ip=([^\s]+)\s+tid=([^\s]+)"
)
RE_WINE_SYSCALL_FAULT_INFO = re.compile(
    r"\b([0-9a-fA-F]{4}):trace:seh:handle_syscall_fault\s+info\[([01])\]=([^\s]+)"
)
RE_WINE_SYSCALL_FAULT_RET = re.compile(
    r"\b([0-9a-fA-F]{4}):trace:seh:handle_syscall_fault\s+returning to user mode\s+ip=([^\s]+)\s+ret=([^\s]+)"
)
RE_WINE_VULKAN = re.compile(r"\b[0-9a-fA-F]{4}:(?:trace|fixme|err):vulkan:([^\s]+)\s*(.*)")
RE_WINE_PROCESS_TRACE = re.compile(r"\b[0-9a-fA-F]{4}:(?:trace|warn|err):process:([^\s]+)\s*(.*)")
RE_DXVK_LOG_LINE = re.compile(r"(?:\[APP\]\s*)?((info|warn|err):\s{2,}(.+))$")
RE_VK_CREATE_DEVICE = re.compile(r"\bvkCreateDevice\b")
RE_NT_TERMINATE_PROCESS = re.compile(r"\bNtTerminateProcess\b")
RE_DXVK_MAP_FAIL = re.compile(r"\bDxvkMemoryAllocator:\s*Mapping memory failed.*$", re.IGNORECASE)
RE_32BIT_PTR_OVERFLOW = re.compile(r"\bdoes not fit 32-bit pointer\b.*$", re.IGNORECASE)
RE_FEX_VK_MAP_MEMORY = re.compile(r"\[fex-vk\]\s*vkMapMemory\b(.*)$")
RE_WINE_FONT_TRACE = re.compile(r"\b[0-9a-fA-F]{4}:trace:font:([^\s]+)\s*(.*)")
RE_WINE_FONT_UNIX_PATH = re.compile(r'((?:/[^\s"\',;)]+)+)')
RE_WINE_TRACE_LINE = re.compile(r"\b[0-9a-fA-F]{4}:(?:trace|err|fixme|warn):[^\s:]+:[^\s]+\s*.*")
RE_APP_WINE_CHAN = re.compile(r"\b[0-9a-fA-F]{4}:(?:trace|fixme|err|warn):(font|x11drv):([^\s]+)")
RE_APP_SPLIT_TOK = re.compile(r"\b(SPLIT_[A-Z0-9_]+)\b")
RE_APP_PHASE_FALLBACK = re.compile(r"\b(loaddll|font|x11drv)\b")


def _classify_app_phase_event(app_payload: str) -> tuple[str, str] | None:
    if m := RE_WINE_LOADDLL.search(app_payload):
        detail = m.group(1).strip()
        pm = RE_WINE_LOADDLL_PATH.search(detail)
        dll_tok = pm.group(1) if pm else detail
        dll_name = dll_tok.replace("\\", "/").rsplit("/", 1)[-1]
        return ("loaddll", f"loaddll:{dll_name or detail[:48]}")
    if m := RE_APP_WINE_CHAN.search(app_payload):
        return (m.group(1), f"{m.group(1)}:{m.group(2)}")
    if m := RE_APP_SPLIT_TOK.search(app_payload):
        return ("SPLIT", m.group(1))
    if m := RE_APP_PHASE_FALLBACK.search(app_payload):
        return (m.group(1), app_payload[:64])
    return None

X64_SYSCALL_NAMES: dict[str, str] = {
    "0": "read",
    "1": "write",
    "2": "open",
    "3": "close",
    "4": "stat",
    "5": "fstat",
    "6": "lstat",
    "7": "poll",
    "8": "lseek",
    "9": "mmap",
    "10": "mprotect",
    "11": "munmap",
    "12": "brk",
    "13": "rt_sigaction",
    "14": "rt_sigprocmask",
    "16": "ioctl",
    "17": "pread64",
    "18": "pwrite64",
    "19": "readv",
    "20": "writev",
    "21": "access",
    "22": "pipe",
    "23": "select",
    "24": "sched_yield",
    "30": "shmat",
    "35": "nanosleep",
    "39": "getpid",
    "44": "sendto",
    "45": "recvfrom",
    "46": "sendmsg",
    "47": "recvmsg",
    "56": "clone",
    "57": "fork",
    "59": "execve",
    "61": "wait4",
    "72": "fcntl",
    "78": "getdents",
    "89": "readlink",
    "186": "gettid",
    "202": "futex",
    "217": "getdents64",
    "228": "clock_gettime",
    "230": "clock_nanosleep",
    "232": "epoll_wait",
    "257": "openat",
    "262": "newfstatat",
    "270": "pselect6",
    "271": "ppoll",
    "290": "eventfd2",
    "293": "pipe2",
    "302": "prlimit64",
    "332": "statx",
    "435": "clone3",
    "437": "openat2",
}


def syscall_name(sys_nr: str) -> str | None:
    return X64_SYSCALL_NAMES.get(str(sys_nr))


def normalize_module(raw_mod: str | None) -> str:
    if not raw_mod:
        return "unknown"
    mod = raw_mod.split("+", 1)[0]
    if mod.startswith("["):
        return mod
    return os.path.basename(mod) or mod


def parse_kv_fields(rest: str) -> dict[str, str]:
    return {m.group(1): m.group(2) for m in RE_KV.finditer(rest)}


def _safe_int(val: Any, default: int = 0) -> int:
    if isinstance(val, bool) or val is None:
        return default
    if isinstance(val, int):
        return val
    if isinstance(val, float):
        return int(val) if math.isfinite(val) else default
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return default
        try:
            return int(s)
        except ValueError:
            try:
                f = float(s)
                return int(f) if math.isfinite(f) else default
            except ValueError:
                return default
    return default


def _safe_float(val: Any, default: float = 0.0) -> float:
    if isinstance(val, bool) or val is None:
        return default
    if isinstance(val, (int, float)):
        f = float(val)
        return f if math.isfinite(f) else default
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return default
        try:
            f = float(s)
            return f if math.isfinite(f) else default
        except ValueError:
            return default
    return default


def detect_warm_cache_hydration_timeout(code_cache_stats: Any) -> dict[str, Any] | None:
    """Detect when hostHydrateStats/entries indicate warm cache exists while live workers have hydratedEntries == 0."""
    if isinstance(code_cache_stats, dict):
        hh = code_cache_stats.get("hostHydrateStats")
        hh_req = _safe_int(hh.get("requests"), 0) if isinstance(hh, dict) else 0
        hh_rows = _safe_int(hh.get("lastRowCount"), 0) if isinstance(hh, dict) else 0
        hyd = _safe_int(code_cache_stats.get("hydratedEntries"), 0)
        if hyd == 0 and (hh_req > 0 or hh_rows > 0):
            return {
                "hydration_timeout": True,
                "live_workers_zero_hydrated": 1,
                "post_round_hydrated_entries": hh_rows,
                "post_round_hydrated_ms": round(_safe_float(hh.get("lastHydrateMs"), 0.0), 1) if isinstance(hh, dict) else 0.0,
                "host_hydrate_requests": hh_req,
                "message": (
                    f"warm-cache hydration regression: hostHydrateStats.requests={hh_req} "
                    f"(lastRowCount={hh_rows}) while codeCacheStats.hydratedEntries=0"
                ),
            }
        return None
    if not isinstance(code_cache_stats, list) or not code_cache_stats:
        return None
    entries = [e for e in code_cache_stats if isinstance(e, dict)]
    if not entries:
        return None
    r2_start = None
    for idx, e in enumerate(entries):
        if e.get("round") == 2:
            r2_start = idx
            break
    scoped = entries[r2_start:] if r2_start is not None else entries
    live_entries = [e for e in scoped if e.get("phase") == "live"]
    post_entries = [e for e in scoped if e.get("phase") == "post-round"]
    max_post_hydrated = max((int(e.get("hydratedEntries") or 0) for e in post_entries), default=0)
    if live_entries and post_entries and max_post_hydrated > 0 and all(int(e.get("hydratedEntries") or 0) == 0 for e in live_entries):
        max_post_ms = max((float(e.get("hydratedMs") or 0.0) for e in post_entries), default=0.0)
        return {
            "hydration_timeout": True,
            "live_workers_zero_hydrated": len(live_entries),
            "post_round_hydrated_entries": max_post_hydrated,
            "post_round_hydrated_ms": round(max_post_ms, 1),
            "message": (
                f"warm-cache hydration timeout: {len(live_entries)} live worker(s) had hydratedEntries=0 "
                f"while post-round hydrated {max_post_hydrated} entries in {round(max_post_ms, 1)}ms"
            ),
        }
    hh_list = [e.get("hostHydrateStats") for e in scoped if isinstance(e.get("hostHydrateStats"), dict)]
    if not hh_list:
        hh_list = [e.get("hostHydrateStats") for e in entries if isinstance(e.get("hostHydrateStats"), dict)]
    max_hh_req = max((int(h.get("requests") or 0) for h in hh_list), default=0)
    max_hh_rows = max((int(h.get("lastRowCount") or 0) for h in hh_list), default=0)
    max_hh_ms = max((float(h.get("lastHydrateMs") or 0.0) for h in hh_list), default=0.0)
    max_entries = max((int(e.get("entries") or 0) for e in scoped), default=0)
    target_entries = live_entries if live_entries else scoped
    if target_entries and all(int(e.get("hydratedEntries") or 0) == 0 for e in target_entries) and (
        max_hh_req > 0 or max_hh_rows > 0 or (r2_start is not None and max_entries > 0)
    ):
        return {
            "hydration_timeout": True,
            "live_workers_zero_hydrated": len(target_entries),
            "post_round_hydrated_entries": max_hh_rows or max_entries,
            "post_round_hydrated_ms": round(max_hh_ms, 1),
            "host_hydrate_requests": max_hh_req,
            "message": (
                f"warm-cache hydration regression: {len(target_entries)} worker snapshot(s) had hydratedEntries=0 "
                f"while hostHydrateStats.requests={max_hh_req}, lastRowCount={max_hh_rows}, entries={max_entries}"
            ),
        }
    return None


def _compute_code_cache_saturation(cc_stats: Any, cc_summary: Any = None) -> dict[str, Any] | None:
    """Compute code cache saturation (entries, maxEntries, evictions, utilization_pct)."""
    entries: int | None = None
    max_entries: int | None = None
    evictions: int | None = None

    for src in (cc_summary, cc_stats):
        if isinstance(src, dict):
            if entries is None and src.get("entries") is not None:
                entries = _safe_int(src.get("entries"), 0)
            if max_entries is None and src.get("maxEntries") is not None:
                max_entries = _safe_int(src.get("maxEntries"), 0)
            if evictions is None and src.get("evictions") is not None:
                evictions = _safe_int(src.get("evictions"), 0)

    if isinstance(cc_stats, list):
        latest_by_worker: dict[str, dict[str, Any]] = {}
        unnamed_items: list[dict[str, Any]] = []
        for item in cc_stats:
            if not isinstance(item, dict):
                continue
            wid = item.get("workerId") or item.get("worker")
            if isinstance(wid, str) and wid:
                latest_by_worker[wid] = item
            else:
                unnamed_items.append(item)
        scoped = list(latest_by_worker.values()) if latest_by_worker else unnamed_items
        ent_vals = [_safe_int(it.get("entries"), 0) for it in scoped if it.get("entries") is not None]
        max_vals = [_safe_int(it.get("maxEntries"), 0) for it in scoped if it.get("maxEntries") is not None]
        ev_vals = [_safe_int(it.get("evictions"), 0) for it in scoped if it.get("evictions") is not None]
        if entries is None and ent_vals:
            entries = max(ent_vals)
        if max_entries is None and max_vals:
            max_entries = max(max_vals)
        if evictions is None and ev_vals:
            evictions = sum(ev_vals) if latest_by_worker else max(ev_vals)

    if entries is None and max_entries is None and evictions is None:
        return None
    util_pct = (
        round(100.0 * entries / max_entries, 1)
        if (entries is not None and max_entries is not None and max_entries > 0)
        else None
    )
    return {
        "entries": entries,
        "maxEntries": max_entries,
        "evictions": evictions,
        "utilization_pct": util_pct,
    }


def _build_round1_to_round2_speedup(
    stages: dict[str, Any],
    startup_split_rounds: list[dict[str, Any]],
    code_cache_by_round: dict[str, Any] | None,
) -> dict[str, Any] | None:
    """Build Round 1 -> Round 2 warm-cache speedup breakdown across boot & cache metrics."""
    def _pair(r1_v: Any, r2_v: Any, with_speedup: bool = True) -> dict[str, Any]:
        n1 = _safe_num(r1_v)
        n2 = _safe_num(r2_v)
        if n1 is not None and not math.isfinite(float(n1)):
            n1 = None
        if n2 is not None and not math.isfinite(float(n2)):
            n2 = None
        delta = (
            round(n2 - n1, 4)
            if (isinstance(n1, float) or isinstance(n2, float)) and n1 is not None and n2 is not None
            else ((n2 - n1) if (n1 is not None and n2 is not None) else None)
        )
        sp = (
            round(n1 / n2, 2)
            if (with_speedup and n1 is not None and n2 is not None and n2 > 0)
            else None
        )
        out: dict[str, Any] = {"r1": n1, "r2": n2, "delta": delta}
        if with_speedup:
            out["speedup"] = sp
        return out

    r1_r2 = stages.get("round1_vs_round2") if isinstance(stages.get("round1_vs_round2"), dict) else None
    has_split_r2 = len(startup_split_rounds) >= 2
    cc_r1 = code_cache_by_round.get("round1") if isinstance(code_cache_by_round, dict) else None
    cc_r2 = code_cache_by_round.get("round2") if isinstance(code_cache_by_round, dict) else None
    has_cc_r2 = isinstance(cc_r1, dict) and isinstance(cc_r2, dict)

    if r1_r2 is None and not has_split_r2 and not has_cc_r2:
        return None

    res: dict[str, Any] = {}
    if r1_r2 is not None:
        res["explorer_s"] = _pair(r1_r2.get("r1_explorer_s"), r1_r2.get("r2_explorer_s"))
        res["app_s"] = _pair(r1_r2.get("r1_app_s"), r1_r2.get("r2_app_s"))
    if has_split_r2:
        sr1, sr2 = startup_split_rounds[0], startup_split_rounds[-1]
        if sr1.get("noop_ms") is not None or sr2.get("noop_ms") is not None:
            res["noop_ms"] = _pair(sr1.get("noop_ms"), sr2.get("noop_ms"))
        if sr1.get("win_ms") is not None or sr2.get("win_ms") is not None:
            res["win_ms"] = _pair(sr1.get("win_ms"), sr2.get("win_ms"))
        if sr1.get("pe_win_ms") is not None or sr2.get("pe_win_ms") is not None:
            res["pe_win_ms"] = _pair(sr1.get("pe_win_ms"), sr2.get("pe_win_ms"))
    if has_cc_r2:
        def _cc_hit_rate(b: dict[str, Any]) -> float | None:
            hr = _safe_num(b.get("hitRate"))
            if hr is not None and math.isfinite(float(hr)):
                return round(float(hr), 4)
            h, m = _safe_num(b.get("hits")), _safe_num(b.get("misses"))
            if h is not None and m is not None and (h + m) > 0:
                return round(float(h) / float(h + m), 4)
            return None

        res["hit_rate"] = _pair(_cc_hit_rate(cc_r1), _cc_hit_rate(cc_r2), with_speedup=False)
        res["hydrated_entries"] = _pair(cc_r1.get("hydratedEntries"), cc_r2.get("hydratedEntries"), with_speedup=False)
        res["misses"] = _pair(cc_r1.get("misses"), cc_r2.get("misses"))
        res["code_cache_evictions"] = _pair(cc_r1.get("evictions"), cc_r2.get("evictions"))
        res["lazy_materialize_ms"] = _pair(cc_r1.get("lazyMaterializeMs"), cc_r2.get("lazyMaterializeMs"))
    return res or None


def summarize_code_cache_by_round(code_cache_stats: Any) -> dict[str, Any] | None:
    """Aggregate per-round and per-worker code cache metrics without cross-round double-counting."""
    if not isinstance(code_cache_stats, list) or not code_cache_stats:
        return None
    rounds_map: dict[int, dict[str, Any]] = {}
    inferred_round = 1
    for item in code_cache_stats:
        if not isinstance(item, dict):
            continue
        r_val = item.get("round")
        if isinstance(r_val, int) and not isinstance(r_val, bool) and r_val > 0:
            r_num = r_val
            inferred_round = r_val
        else:
            r_num = inferred_round
        bucket = rounds_map.setdefault(
            r_num,
            {
                "round": r_num,
                "workers": [],
                "prewarm": None,
                "post_round": None,
                "hits": 0,
                "misses": 0,
                "sharedModuleHits": 0,
                "totalCompileMs": 0.0,
                "lazyMaterializations": 0,
                "lazyMaterializeMs": 0.0,
                "hydratedEntries": 0,
                "hydratedMs": 0.0,
                "bytesSaved": 0,
                "evictions": 0,
                "hostHydrateStats": None,
            },
        )
        phase = str(item.get("phase") or "")
        if item.get("hostHydrateStats") and isinstance(item["hostHydrateStats"], dict):
            bucket["hostHydrateStats"] = dict(item["hostHydrateStats"])
        if phase == "prewarm":
            bucket["prewarm"] = {
                k: item[k]
                for k in ("entries", "hydratedEntries", "hydratedMs", "hostHydrateStats")
                if k in item
            }
        elif phase == "post-round":
            bucket["post_round"] = {
                k: item[k]
                for k in ("entries", "hydratedEntries", "hydratedMs", "hostHydrateStats")
                if k in item
            }
            if "hydratedEntries" in item and bucket["hydratedEntries"] == 0:
                bucket["hydratedEntries"] = int(item.get("hydratedEntries") or 0)
            if "hydratedMs" in item and bucket["hydratedMs"] == 0.0:
                bucket["hydratedMs"] = round(float(item.get("hydratedMs") or 0.0), 2)
            if "evictions" in item and bucket["evictions"] == 0:
                bucket["evictions"] = int(item.get("evictions") or 0)
        elif phase == "live":
            worker_rec = {
                k: item[k]
                for k in (
                    "phase",
                    "hits",
                    "misses",
                    "sharedModuleHits",
                    "hydratedEntries",
                    "hydratedMs",
                    "totalCompileMs",
                    "lazyMaterializations",
                    "lazyMaterializeMs",
                    "bytesSaved",
                    "evictions",
                )
                if k in item
            }
            bucket["workers"].append(worker_rec)
            bucket["hits"] += int(item.get("hits") or 0)
            bucket["misses"] += int(item.get("misses") or 0)
            bucket["sharedModuleHits"] += int(item.get("sharedModuleHits") or 0)
            bucket["totalCompileMs"] = round(bucket["totalCompileMs"] + float(item.get("totalCompileMs") or 0.0), 2)
            bucket["lazyMaterializations"] += int(item.get("lazyMaterializations") or 0)
            bucket["lazyMaterializeMs"] = round(bucket["lazyMaterializeMs"] + float(item.get("lazyMaterializeMs") or 0.0), 2)
            bucket["bytesSaved"] += int(item.get("bytesSaved") or 0)
            bucket["evictions"] += int(item.get("evictions") or 0)
            bucket["hydratedEntries"] = max(bucket["hydratedEntries"], int(item.get("hydratedEntries") or 0))
            bucket["hydratedMs"] = round(max(bucket["hydratedMs"], float(item.get("hydratedMs") or 0.0)), 2)
        if phase == "post-round" and isinstance(r_val, int):
            inferred_round = r_val + 1
    if not rounds_map:
        return None
    return {f"round{r}": rounds_map[r] for r in sorted(rounds_map)}


def summarize_code_cache_rehydration(code_cache_stats: Any) -> dict[str, Any] | None:
    items: list[dict[str, Any]] = []
    if isinstance(code_cache_stats, dict):
        items = [code_cache_stats]
    elif isinstance(code_cache_stats, list):
        items = [x for x in code_cache_stats if isinstance(x, dict)]
    if not items:
        return None

    dedup: dict[Any, dict[str, Any]] = {}
    for idx, item in enumerate(items):
        worker_key = item.get("workerId") or item.get("label") or (f"pid:{item['pid']}" if "pid" in item else f"idx_{idx}")
        dedup[(item.get("round"), worker_key)] = item

    processes: list[dict[str, Any]] = []
    for (rnd, w_key), item in dedup.items():
        hits = int(item.get("hits") or 0)
        misses = int(item.get("misses") or 0)
        total = hits + misses
        if total > 0:
            hit_rate = round(hits / total, 4)
        elif isinstance(item.get("hitRate"), (int, float)) and not isinstance(item.get("hitRate"), bool):
            hit_rate = round(float(item["hitRate"]), 4)
        else:
            hit_rate = 0.0
        reh_att = int(item.get("rehydrateAttempts") or 0)
        reh_hits = int(item.get("rehydrateHits") or 0)
        lazy_mat = int(item.get("lazyMaterializations") or 0)
        lazy_ms = round(float(item.get("lazyMaterializeMs") or 0.0), 2)
        shared_hits = int(item.get("sharedModuleHits") or 0)
        hd = item.get("hydrateDebug") if isinstance(item.get("hydrateDebug"), dict) else {}
        skip_reason = hd.get("skipReason") if "skipReason" in hd else item.get("skipReason")
        low_flag = bool(misses >= 1000 and hit_rate < 0.25)
        anomaly_flag = bool(skip_reason == "all_early_keys" and hit_rate < 0.1)
        processes.append(
            {
                "worker": str(w_key),
                "round": rnd,
                "hits": hits,
                "misses": misses,
                "hitRate": hit_rate,
                "rehydrateAttempts": reh_att,
                "rehydrateHits": reh_hits,
                "lazyMaterializations": lazy_mat,
                "lazyMaterializeMs": lazy_ms,
                "sharedModuleHits": shared_hits,
                "skipReason": skip_reason,
                "low_hit_rate_flag": low_flag,
                "rehydration_anomaly": anomaly_flag,
            }
        )

    flagged = [p for p in processes if p["low_hit_rate_flag"]]
    anomalies = [p for p in processes if p["rehydration_anomaly"]]
    return {
        "process_count": len(processes),
        "rehydrateAttempts": sum(p["rehydrateAttempts"] for p in processes),
        "rehydrateHits": sum(p["rehydrateHits"] for p in processes),
        "lazyMaterializations": sum(p["lazyMaterializations"] for p in processes),
        "lazyMaterializeMs": round(sum(p["lazyMaterializeMs"] for p in processes), 2),
        "sharedModuleHits": sum(p["sharedModuleHits"] for p in processes),
        "low_hit_rate_count": len(flagged),
        "flagged_processes": flagged,
        "anomaly_count": len(anomalies),
        "anomaly_processes": anomalies,
        "processes": processes,
    }


def _build_explorer_stage_intervals(stage_dt_ms: dict[str, Any] | None) -> list[dict[str, Any]] | None:
    """Build consecutive EXPLORER_STAGE interval deltas in ms and % of ready."""
    if not isinstance(stage_dt_ms, dict):
        return None
    numeric_stages: dict[str, int] = {}
    for st in EXPLORER_STAGE_ORDER:
        raw_v = _safe_num(stage_dt_ms.get(st))
        if raw_v is not None and math.isfinite(float(raw_v)):
            numeric_stages[st] = int(raw_v)
    present = [st for st in EXPLORER_STAGE_ORDER if st in numeric_stages]
    if len(present) < 2:
        return None
    ready_ms = numeric_stages.get("ready")
    ready_denom = ready_ms if (ready_ms is not None and ready_ms > 0) else None
    if ready_denom is not None and "ready" in present:
        ready_idx = present.index("ready")
        filtered = [
            st
            for idx, st in enumerate(present)
            if idx >= ready_idx or numeric_stages[st] <= ready_denom
        ]
        present = filtered
        if len(present) < 2:
            return None
    out: list[dict[str, Any]] = []
    for i in range(len(present) - 1):
        prev_st = present[i]
        next_st = present[i + 1]
        delta_ms = numeric_stages[next_st] - numeric_stages[prev_st]
        if delta_ms < 0:
            continue
        pct = round(100.0 * delta_ms / ready_denom, 1) if ready_denom is not None else None
        out.append(
            {
                "interval": f"{prev_st}->{next_st}",
                "from_stage": prev_st,
                "to_stage": next_st,
                "delta_ms": delta_ms,
                "pct_of_ready": pct,
            }
        )
    return out or None


def _build_explorer_stage_intervals_by_round(
    by_round: dict[Any, dict[str, int]] | None,
) -> dict[str, list[dict[str, Any]]] | None:
    """Build per-round consecutive EXPLORER_STAGE interval deltas in ms and % of ready."""
    if not isinstance(by_round, dict) or not by_round:
        return None
    out: dict[str, list[dict[str, Any]]] = {}
    for rk, rv in sorted(
        by_round.items(),
        key=lambda kv: (0, int(str(kv[0]).lstrip("round")))
        if str(kv[0]).lstrip("round").isdigit()
        else (1, str(kv[0])),
    ):
        norm_rk = str(rk)
        if norm_rk.startswith("round") and norm_rk[5:].isdigit():
            norm_rk = norm_rk[5:]
        ivs = _build_explorer_stage_intervals(rv)
        if ivs:
            out[norm_rk] = ivs
    return out or None


def _extract_r2_chrome_rss_mib(hm: Any) -> float | None:
    if not isinstance(hm, dict):
        return None
    hm_after = hm.get("after") if isinstance(hm.get("after"), dict) else {}
    r2_rss = hm_after.get("chrome_rss_mib")
    if r2_rss is None:
        hm_samples = hm.get("samples") if isinstance(hm.get("samples"), list) else []
        if hm_samples and isinstance(hm_samples[-1], dict):
            r2_rss = hm_samples[-1].get("chrome_rss_mib")
    if isinstance(r2_rss, (int, float)) and not isinstance(r2_rss, bool):
        return float(r2_rss)
    return None


def _compute_memory_efficiency(report: dict[str, Any]) -> dict[str, Any] | None:
    """Compute rss_mib_per_1k_entries and precompiled_modules vs peak_chrome_rss_mib."""
    hm = report.get("host_mem") if isinstance(report.get("host_mem"), dict) else {}
    peak_rss = hm.get("peak_chrome_rss_mib")
    if not isinstance(peak_rss, (int, float)) or isinstance(peak_rss, bool) or peak_rss <= 0:
        return None
    cc_sat = report.get("code_cache_saturation") if isinstance(report.get("code_cache_saturation"), dict) else {}
    cc_sum = report.get("code_cache_summary") if isinstance(report.get("code_cache_summary"), dict) else {}
    ccs = report.get("codeCacheSummary") if isinstance(report.get("codeCacheSummary"), dict) else {}
    hh = report.get("host_hydrate_stats") if isinstance(report.get("host_hydrate_stats"), dict) else {}

    def _pick_num(*vals: Any) -> int | None:
        for v in vals:
            if isinstance(v, (int, float)) and not isinstance(v, bool):
                return int(v)
        return None

    entries = _pick_num(cc_sat.get("entries"), cc_sum.get("entries"), ccs.get("entries"), hh.get("lastRowCount"))
    precompiled = _pick_num(hh.get("precompiledModules"), cc_sum.get("precompiledModules"), ccs.get("precompiledModules"))
    if entries is None and precompiled is None:
        return None
    rss_per_1k = round(float(peak_rss) / (float(entries) / 1000.0), 1) if (entries is not None and entries > 0) else None
    return {
        "peak_chrome_rss_mib": round(float(peak_rss), 1),
        "entries": entries,
        "rss_mib_per_1k_entries": rss_per_1k,
        "precompiled_modules": precompiled,
    }


def _build_stage_r1_vs_r2(
    by_round: dict[Any, dict[str, Any]] | None,
    canonical: tuple[str, ...],
    extra_order: list[str] | None = None,
) -> list[dict[str, Any]]:
    """Build Round 1 -> Round 2 per-stage delta/speedup list from a by-round stage map."""
    if not isinstance(by_round, dict) or len(by_round) < 2:
        return []
    str_by_round = {str(k): v for k, v in by_round.items() if isinstance(v, dict)}
    if len(str_by_round) < 2:
        return []
    r_keys = sorted(
        str_by_round.keys(),
        key=lambda k: (0, int(k)) if k.isdigit() else (1, k),
    )
    r1_k, r2_k = ("1", "2") if ("1" in str_by_round and "2" in str_by_round) else (r_keys[0], r_keys[1])
    r1_map = str_by_round[r1_k]
    r2_map = str_by_round[r2_k]
    candidates = list(extra_order or []) + list(r1_map.keys()) + list(r2_map.keys())
    ordered = [st for st in canonical if st in r1_map or st in r2_map] + [
        st for st in candidates if st not in canonical and (st in r1_map or st in r2_map)
    ]
    seen: set[str] = set()
    out: list[dict[str, Any]] = []
    for st in ordered:
        if st in seen:
            continue
        seen.add(st)
        v1 = r1_map.get(st)
        v2 = r2_map.get(st)
        r1_ms = v1.get("dt_ms") if isinstance(v1, dict) else v1
        r2_ms = v2.get("dt_ms") if isinstance(v2, dict) else v2
        delta_ms = (r2_ms - r1_ms) if (r1_ms is not None and r2_ms is not None) else None
        speedup = round(r1_ms / r2_ms, 2) if (r1_ms is not None and r2_ms is not None and r2_ms > 0) else None
        out.append(
            {
                "stage": st,
                "r1_ms": r1_ms,
                "r2_ms": r2_ms,
                "delta_ms": delta_ms,
                "speedup": speedup,
            }
        )
    return out


def _build_profile_bottlenecks(
    sample_by_module: list[dict[str, Any]],
    sample_total_hits: int,
    slow_total_ms: int | float,
    slow_sys_by_nr: list[dict[str, Any]],
    explorer_stages: dict[str, Any] | None,
    syscall_dense_windows: list[dict[str, Any]] | None = None,
    eexist_retries_total: int = 0,
) -> dict[str, Any]:
    """Build compact top-3 sample/slow-sys bottlenecks, syscall-dense window, eexist retries, and explorer_stages deltas."""
    top_sample = [
        {
            "module": row["module"],
            "hits": row["hits"],
            "dt_ms": row["dt_ms"],
            "pct": round(100.0 * row["hits"] / sample_total_hits, 1) if sample_total_hits > 0 else 0.0,
        }
        for row in sample_by_module[:3]
    ]
    top_slow = [
        {
            "sys": row["sys"],
            "name": syscall_name(str(row["sys"])),
            "ms": row["ms"],
            "count": row["count"],
            "max_ms": row["max_ms"],
            "pct": round(100.0 * row["ms"] / slow_total_ms, 1) if slow_total_ms > 0 else 0.0,
        }
        for row in slow_sys_by_nr[:3]
    ]
    es_deltas: dict[str, Any] = {}
    if isinstance(explorer_stages, dict) and isinstance(explorer_stages.get("deltas_s"), dict):
        es_deltas = {
            k: v
            for k, v in explorer_stages["deltas_s"].items()
            if v is not None
        }
    top_dense: dict[str, Any] | None = None
    if syscall_dense_windows:
        sorted_dense = sorted(
            syscall_dense_windows,
            key=lambda w: (-w["dt_ms"], -w["sys_delta"], w["tid"]),
        )
        w0 = sorted_dense[0]
        top_dense = {
            "tid": w0["tid"],
            "sys": w0.get("sys"),
            "name": w0.get("name"),
            "module": w0.get("module"),
            "dt_ms": w0["dt_ms"],
            "sys_delta": w0["sys_delta"],
            "steps_delta": w0["steps_delta"],
            "ms_per_sys": w0["ms_per_sys"],
        }
    eexist_val = int(eexist_retries_total) if eexist_retries_total and int(eexist_retries_total) > 0 else 0
    return {
        "top_sample_hotspots": top_sample,
        "top_slow_syscalls": top_slow,
        "explorer_stages_deltas_s": es_deltas or None,
        "top_syscall_dense": top_dense,
        "eexist_retries_total": eexist_val,
    }


def parse_boot_log_text(text: str) -> dict[str, Any]:
    stages: dict[str, Any] = {
        "xwayland_s": None,
        "explorer_s": None,
        "wine_ready_ts_s": None,
        "app_s": None,
        "app_exit_code": None,
    }
    milestones: list[dict[str, Any]] = []
    seen_milestones: set[str] = set()

    slow_by_sys_mod: dict[tuple[str, str], dict[str, Any]] = {}
    slow_by_tid_sys_mod_stage: dict[tuple[str, str, str, str], dict[str, Any]] = {}
    slow_by_nr: dict[str, dict[str, Any]] = {}
    slow_by_sys: dict[str, int] = defaultdict(int)
    slow_by_mod: dict[str, int] = defaultdict(int)
    total_slow_sys_ms = 0

    spin_by_mod: dict[str, dict[str, int]] = defaultdict(lambda: {"hits": 0, "syscalls": 0})
    sample_by_mod: dict[str, dict[str, int]] = defaultdict(lambda: {"hits": 0, "dt_ms": 0})
    sample_sys_hits: dict[str, int] = defaultdict(int)
    last_sample_by_tid: dict[str, tuple[int, int]] = {}
    sample_syscall_dense_windows: list[dict[str, Any]] = []
    per_tid_stats: dict[str, dict[str, Any]] = defaultdict(
        lambda: {
            "sample_hits": 0,
            "sample_dt_ms": 0,
            "sample_by_mod": defaultdict(int),
            "sample_hits_by_mod": defaultdict(int),
            "slow_sys_hits": 0,
            "slow_sys_ms": 0,
            "slow_sys_by_nr": defaultdict(int),
            "slow_sys_by_mod": defaultdict(int),
        }
    )
    explorer_pid: str | None = None
    mmap_eexist_by_tid: dict[str, int] = defaultdict(int)
    mmap_eexist_by_mod: dict[str, int] = defaultdict(int)
    total_mmap_events = 0
    total_mmap_eexist = 0
    uncaptured_errors = 0
    wgsl_gpu_warnings = 0
    gpu_presents: int | None = None
    gpu_backend: str | None = None
    acc_canvas_non_zero: int | None = None
    wineserver_info: dict[str, Any] = {
        "ready": None,
        "elapsed_s": None,
        "reason": None,
        "sock": None,
        "wineprefix_stat": None,
    }
    code_cache_stats: Any = None
    chrome_low_mem: bool | None = None
    host_mem_samples: list[dict[str, Any]] = []
    audio_open_ok = False
    audio_write_ok = False
    audio_probe_ok = False
    audio_whdr_done: bool | None = None
    audio_status_str: str | None = None
    audio_status_kv: dict[str, str] | None = None
    audio_fail_markers: list[str] = []
    seen_audio_telemetry = False
    runner_profile: str | None = None
    input_ready_seen = False
    input_ready_ts_s: float | None = None
    input_cdp_ts_s: float | None = None
    input_mouse_move_ts_s: float | None = None
    input_mouse_click_ts_s: float | None = None
    input_key_ts_s: float | None = None
    input_probe_ok_ts_s: float | None = None
    input_createwin_ok = False
    input_cdp_dispatched = False
    input_cdp_kv: dict[str, str] = {}
    input_key_ok = False
    input_mouse_move_ok = False
    input_mouse_click_ok = False
    input_probe_ok = False
    input_status_str: str | None = None
    input_status_kv: dict[str, str] | None = None
    input_fail_markers: list[str] = []
    seen_input_telemetry = False
    wow64_probe_ok = False
    wow64_markers: list[str] = []
    wow64_fail_markers: list[str] = []
    wow64_stages: list[str] = []
    wow64_stage_timings: list[dict[str, Any]] = []
    wow64_stage_timings_round: list[dict[str, Any]] = []
    wow64_seh_failures: list[dict[str, Any]] = []
    wow64_seh_failures_round: list[dict[str, Any]] = []
    wow64_veh_events: list[dict[str, Any]] = []
    wow64_veh_events_round: list[dict[str, Any]] = []
    wow64_d3d11_pre_call_stages: dict[str, dict[str, Any]] = {}
    seen_wow64_telemetry = False
    minigame_ok = False
    minigame_ready_ok = False
    minigame_ready_ts_s: float | None = None
    minigame_input_changed_frame_ok = False
    minigame_input_changed_frame_ts_s: float | None = None
    minigame_exit_ok = False
    minigame_exit_ts_s: float | None = None
    minigame_fail_markers: list[str] = []
    minigame_frame_states: list[str] = []
    minigame_frame_states_round: list[str] = []
    minigame_input_deltas: list[str] = []
    minigame_input_deltas_round: list[str] = []
    minigame_pixel_changes: list[int] = []
    minigame_pixel_changes_round: list[int] = []
    minigame_pixel_readbacks: list[dict[str, Any]] = []
    minigame_pixel_readbacks_round: list[dict[str, Any]] = []
    minigame_stages: list[dict[str, Any]] = []
    minigame_stages_round: list[dict[str, Any]] = []
    minigame_frame_diff: dict[str, Any] | None = None
    canvas_live_samples: list[dict[str, Any]] = []
    gpu_errors_raw_lines: list[str] = []
    gpu_errors_live_lines: list[str] = []
    gpu_trace_raw_lines: list[str] = []
    gpu_trace_live_lines: list[str] = []
    wow64_child_liveness: list[dict[str, Any]] = []
    vk_readback_ok = False
    vk_readback_mismatch = False
    vk_readback_ts_s: float | None = None
    vk_readback_lines: list[str] = []
    split_proc_samples: list[dict[str, Any]] = []
    split_proc_samples_round: list[dict[str, Any]] = []
    gpu_present_px_raw_lines: list[str] = []
    gpu_present_px_live_lines: list[str] = []
    seen_minigame_telemetry = False
    sigmask_processes = 0
    sigmask_lazy_skipped = 0
    sigmask_strict_applied = 0
    sigmask_lazy_applied = 0
    sigmask_flushes = 0
    sigmask_uncovered_mask = 0
    watchdog_procs: list[dict[str, Any]] = []
    launcher_raw: dict[str, dict[str, Any]] = {}
    split_noop_launch_ts_ms: int | None = None
    split_noop_launch_ts_s: float | None = None
    split_noop_entry = False
    split_noop_entry_ts_s: float | None = None
    split_noop_exit_ts_ms: int | None = None
    split_noop_exit_status: int | None = None
    split_noop_dt_ms: int | None = None
    split_win_launch_ts_ms: int | None = None
    split_win_launch_ts_s: float | None = None
    split_win_entry = False
    split_win_entry_ts_s: float | None = None
    split_win_user32_loaded = False
    split_win_user32_loaded_ts_s: float | None = None
    split_win_createwin_ok = False
    split_win_createwin_ts_s: float | None = None
    split_win_first_msg_ok = False
    split_win_first_msg_ts_s: float | None = None
    split_win_exit_ts_ms: int | None = None
    split_win_exit_status: int | None = None
    split_win_dt_ms: int | None = None
    split_win_teardown_ms: int | None = None
    split_win_stages: list[dict[str, Any]] = []
    split_win_stages_round: list[dict[str, Any]] = []
    live_split_win_round = 1
    guest_oom_lines: list[str] = []
    guest_kmsg_oom_lines: list[str] = []
    guest_killed_procs: list[dict[str, Any]] = []
    guest_mem_available_kb: list[int] = []
    guest_mem_total_kb: int | None = None
    baseline_mem_available_kb: int | None = None
    baseline_mem_total_kb: int | None = None
    seen_runner_timeout = False
    startup_split_ok: bool | None = None
    startup_split_ts_ms: int | None = None
    startup_split_noop_ms: int | None = None
    startup_split_win_ms: int | None = None
    startup_split_rounds: list[dict[str, Any]] = []
    startup_split_rounds_round: list[dict[str, Any]] = []
    split_fail_markers: list[str] = []
    seen_startup_split = False
    STARTUP_SPLIT_PHASES = (
        "explorer",
        "pe_noop",
        "pe_win_pre_createwin",
        "pe_win_user32_load",
        "pe_win_window_create",
        "pe_win_post_createwin",
    )
    app_sample_hits = 0
    explorer_sample_hits = 0
    app_slow_sys_hits = 0
    explorer_slow_sys_hits = 0
    current_split_phase = "explorer"
    split_phase_stats: dict[str, dict[str, Any]] = {
        phase: {
            "sample_hits": 0,
            "sample_dt_ms": 0,
            "sample_by_mod": defaultdict(lambda: {"hits": 0, "dt_ms": 0}),
            "slow_sys_count": 0,
            "slow_sys_ms": 0,
            "slow_sys_by_nr": defaultdict(int),
            "slow_sys_by_mod": defaultdict(int),
            "thr_events": 0,
            "thr_tids": set(),
        }
        for phase in STARTUP_SPLIT_PHASES
    }
    wasm_trap_frames: list[dict[str, str | None]] = []
    seen_wasm_traps: set[str] = set()
    wasm_trap_count = 0
    in_wasm_trap = False
    wine_loaded_dlls: list[str] = []
    wine_loaded_dlls_seen: set[str] = set()
    wine_first_error: str | None = None
    wine_diag_error_count = 0
    wine_seh_count = 0
    wine_vulkan_count = 0
    wine_process_count = 0
    wine_seh_lines: list[str] = []
    wine_syscall_faults: list[dict[str, Any]] = []
    wine_syscall_faults_round: list[dict[str, Any]] = []
    wine_syscall_fault_cur: dict[tuple[bool, str], dict[str, Any]] = {}
    wine_vulkan_lines: list[str] = []
    wine_process_lines: list[str] = []
    dxvk_info_lines: list[str] = []
    dxvk_err_lines: list[str] = []
    dxvk_d3d11_lines: list[str] = []
    vk_create_device_lines: list[str] = []
    nt_terminate_process_lines: list[str] = []
    dxvk_map_fail_lines: list[str] = []
    dxvk_map_fail_lines_round: list[str] = []
    ptr32_overflow_lines: list[str] = []
    ptr32_overflow_lines_round: list[str] = []
    fex_vk_map_lines: list[str] = []
    fex_vk_map_lines_round: list[str] = []
    wine_last_trace: str | None = None
    trace_font_lines = 0
    unix_face_create_total = 0
    unix_face_create_unique_set: set[str] = set()
    add_unix_face_count = 0
    glyph_metrics_count = 0
    font_dir_counts: dict[str, int] = defaultdict(int)
    app_phase_all_events: list[dict[str, Any]] = []
    app_phase_user32_events: list[dict[str, Any]] = []
    in_user32_load_scope = False
    seen_user32_load_scope = False
    wl_seen = False
    wl_poll_calls = 0
    wl_poll_nonzero_calls = 0
    wl_poll_events = 0
    wl_poll_events_returned = 0
    wl_forward_key = 0
    wl_forward_motion = 0
    wl_forward_button = 0
    wl_add_listener_seat = 0
    wl_add_listener_keyboard = 0
    wl_add_listener_pointer = 0
    wl_sids: set[int] = set()
    x_errors: list[dict[str, Any]] = []
    current_x_error: dict[str, Any] | None = None
    wine_errors: list[str] = []
    seen_wine_errors: set[str] = set()
    wasm_errors: list[str] = []
    seen_wasm_errors: set[str] = set()
    xwayland_errors: list[str] = []
    seen_xwayland_errors: set[str] = set()
    jit_traps: list[dict[str, Any]] = []
    jit_trap_count = 0
    xwayland_ready_ts_s: float | None = None
    wineserver_ready_ts_s: float | None = None
    explorer_launch_ts_s: float | None = None
    explorer_first_trace_ts_s: float | None = None
    explorer_rpcss_ts_s: float | None = None
    explorer_desktop_create_ts_s: float | None = None
    explorer_x11drv_init_ts_s: float | None = None
    explorer_display_settings_ts_s: float | None = None
    explorer_work_area_ts_s: float | None = None
    explorer_desktop_loop_ts_s: float | None = None
    explorer_ready_ts_s: float | None = None
    explorer_ready_reason: str | None = None
    explorer_stage_dt_ms: dict[str, int] = {}
    explorer_stage_dt_ms_by_round: dict[str, dict[str, int]] = {}
    first_explorer_s: float | None = None

    for line in text.splitlines():
        ts_match = RE_PREFIX_TS.search(line)
        ts_s = float(ts_match.group(1)) if ts_match else None

        if m := RE_XWAYLAND.search(line):
            stages["xwayland_s"] = float(m.group(1))
            if xwayland_ready_ts_s is None and ts_s is not None:
                xwayland_ready_ts_s = ts_s
        if m := RE_EXPLORER.search(line):
            stages["explorer_s"] = float(m.group(2))
            if first_explorer_s is None:
                first_explorer_s = float(m.group(2))
            if explorer_ready_ts_s is None and ts_s is not None:
                explorer_ready_ts_s = ts_s
            exp_kv = parse_kv_fields(m.group(1))
            if explorer_ready_reason is None and "reason" in exp_kv:
                explorer_ready_reason = exp_kv["reason"]
        if RE_EXPLORER_RPCSS.search(line) and explorer_rpcss_ts_s is None and ts_s is not None:
            explorer_rpcss_ts_s = ts_s
        if RE_EXPLORER_DISPLAY_SETTINGS.search(line) and explorer_display_settings_ts_s is None and ts_s is not None:
            explorer_display_settings_ts_s = ts_s
        if RE_EXPLORER_DESKTOP_LOOP.search(line) and explorer_desktop_loop_ts_s is None and ts_s is not None:
            explorer_desktop_loop_ts_s = ts_s
        if m := RE_EXPLORER_STAGE.search(line):
            es_name = m.group(1)
            es_dt_ms = int(m.group(2))
            explorer_stage_dt_ms.setdefault(es_name, es_dt_ms)
            if rm_es := re.match(r"^(?:\[\+\s*[0-9.]+s\]\s*)?Round\s+(\d+):\s*", line.lstrip()):
                explorer_stage_dt_ms_by_round.setdefault(rm_es.group(1), {}).setdefault(es_name, es_dt_ms)
            if ts_s is not None:
                if es_name == "launch" and explorer_launch_ts_s is None:
                    explorer_launch_ts_s = ts_s
                elif es_name == "first_trace" and explorer_first_trace_ts_s is None:
                    explorer_first_trace_ts_s = ts_s
                elif es_name == "rpcss" and explorer_rpcss_ts_s is None:
                    explorer_rpcss_ts_s = ts_s
                elif es_name == "desktop_create" and explorer_desktop_create_ts_s is None:
                    explorer_desktop_create_ts_s = ts_s
                elif es_name == "x11drv_init" and explorer_x11drv_init_ts_s is None:
                    explorer_x11drv_init_ts_s = ts_s
                elif es_name == "display_settings" and explorer_display_settings_ts_s is None:
                    explorer_display_settings_ts_s = ts_s
                elif es_name == "work_area" and explorer_work_area_ts_s is None:
                    explorer_work_area_ts_s = ts_s
                elif es_name == "desktop_loop" and explorer_desktop_loop_ts_s is None:
                    explorer_desktop_loop_ts_s = ts_s
                elif es_name == "ready" and explorer_ready_ts_s is None:
                    explorer_ready_ts_s = ts_s
        if RE_WINE_READY.search(line) and stages["wine_ready_ts_s"] is None and ts_s is not None:
            stages["wine_ready_ts_s"] = ts_s
        if m := RE_WINESERVER_READY.search(line):
            wineserver_info["ready"] = m.group(1) == "1"
            if wineserver_ready_ts_s is None and ts_s is not None:
                wineserver_ready_ts_s = ts_s
            kv = parse_kv_fields(m.group(2))
            if "elapsed" in kv:
                try:
                    wineserver_info["elapsed_s"] = float(kv["elapsed"].rstrip("s"))
                except ValueError:
                    pass
            if "reason" in kv:
                wineserver_info["reason"] = kv["reason"]
        if m := RE_WINESERVER_STAGE.search(line):
            ws_stage = m.group(1)
            ws_dt_ms = int(m.group(2))
            wineserver_info.setdefault("stages_dt_ms", {})[ws_stage] = ws_dt_ms
            if ws_stage == "ready" and "ready_ms" not in wineserver_info:
                wineserver_info["ready_ms"] = ws_dt_ms
        if m := RE_WINESERVER_SOCK.search(line):
            wineserver_info["sock"] = m.group(1)
        if m := RE_WINESERVER_PID.search(line):
            wineserver_info["pid"] = int(m.group(1))
        if m := RE_WINESERVER_EXITED.search(line):
            kv = parse_kv_fields(m.group(1))
            exited_info: dict[str, Any] = {}
            if "status" in kv:
                try:
                    exited_info["status"] = int(kv["status"])
                except ValueError:
                    exited_info["status"] = kv["status"]
            if "phase" in kv:
                exited_info["phase"] = kv["phase"]
            wineserver_info["exited"] = exited_info or {"raw": m.group(1).strip()}
        if m := RE_WINESERVER_DIR_MISMATCH.search(line):
            kv = parse_kv_fields(m.group(1))
            wineserver_info["dir_mismatch"] = kv or {"raw": m.group(1).strip()}
        if RE_WINESERVER_WASM64.search(line):
            wineserver_info["wasm64"] = True
        if m := RE_WINEPREFIX_STAT.search(line):
            wineserver_info["wineprefix_stat"] = parse_kv_fields(m.group(1))
        if m := RE_CODE_CACHE_STATS.search(line):
            try:
                code_cache_stats = json.loads(m.group(1))
            except json.JSONDecodeError:
                pass
        if m := RE_CODE_CACHE_SUMMARY.search(line):
            try:
                parsed_cc_summary = json.loads(m.group(1))
                if isinstance(parsed_cc_summary, dict):
                    if not isinstance(code_cache_stats, dict):
                        code_cache_stats = parsed_cc_summary
                    else:
                        code_cache_stats = {**code_cache_stats, **parsed_cc_summary}
                    if isinstance(parsed_cc_summary.get("wineserver_mode"), str) and parsed_cc_summary["wineserver_mode"]:
                        wineserver_info["mode"] = parsed_cc_summary["wineserver_mode"]
                    if isinstance(parsed_cc_summary.get("chrome_low_mem"), bool):
                        chrome_low_mem = parsed_cc_summary["chrome_low_mem"]
            except json.JSONDecodeError:
                pass
        if m := RE_ACCEPTANCE_SUMMARY.search(line):
            try:
                parsed_acc = json.loads(m.group(1))
                if isinstance(parsed_acc, dict):
                    if isinstance(parsed_acc.get("wineserver_mode"), str) and parsed_acc["wineserver_mode"]:
                        wineserver_info["mode"] = parsed_acc["wineserver_mode"]
                    if isinstance(parsed_acc.get("chrome_low_mem"), bool):
                        chrome_low_mem = parsed_acc["chrome_low_mem"]
                    acc_hm = parsed_acc.get("host_mem")
                    if isinstance(acc_hm, dict) and not host_mem_samples:
                        hm_fallback = {
                            k: float(acc_hm[k])
                            for k in ("min_mem_available_mib", "peak_swap_used_mib", "peak_chrome_rss_mib")
                            if isinstance(acc_hm.get(k), (int, float)) and not isinstance(acc_hm.get(k), bool)
                        }
                        if hm_fallback:
                            host_mem_samples.append(
                                {
                                    **({"mem_available_mib": hm_fallback["min_mem_available_mib"]} if "min_mem_available_mib" in hm_fallback else {}),
                                    **({"swap_used_mib": hm_fallback["peak_swap_used_mib"]} if "peak_swap_used_mib" in hm_fallback else {}),
                                    **({"chrome_rss_mib": hm_fallback["peak_chrome_rss_mib"]} if "peak_chrome_rss_mib" in hm_fallback else {}),
                                }
                            )
                    if isinstance(parsed_acc.get("audio_status"), str) and parsed_acc["audio_status"].strip() and audio_status_str is None:
                        audio_status_str = parsed_acc["audio_status"].strip()
                        audio_status_kv = parse_kv_fields(audio_status_str) or None
                        seen_audio_telemetry = True
                    if isinstance(parsed_acc.get("input_status"), str) and parsed_acc["input_status"].strip() and input_status_str is None:
                        input_status_str = parsed_acc["input_status"].strip()
                        input_status_kv = parse_kv_fields(input_status_str) or None
                        seen_input_telemetry = True
                    if isinstance(parsed_acc.get("minigame_frame_diff"), dict):
                        minigame_frame_diff = dict(parsed_acc["minigame_frame_diff"])
                        seen_minigame_telemetry = True
                    if isinstance(parsed_acc.get("gpu_trace"), list) and not gpu_trace_raw_lines and not gpu_trace_live_lines:
                        gpu_trace_raw_lines.extend(str(x) for x in parsed_acc["gpu_trace"])
                    if isinstance(parsed_acc.get("canvas_non_zero"), int) and not isinstance(parsed_acc.get("canvas_non_zero"), bool):
                        acc_canvas_non_zero = parsed_acc["canvas_non_zero"]
            except json.JSONDecodeError:
                pass
        if m := RE_WINESERVER_MODE.search(line):
            wineserver_info["mode"] = m.group(1)
        if m := RE_CHROME_LOW_MEM.search(line):
            chrome_low_mem = m.group(1).lower() == "true"
        if m := RE_HOST_MEM.search(line):
            kv = parse_kv_fields(m.group(1))
            hm_entry: dict[str, Any] = {}
            for int_k in ("round", "chrome_procs"):
                if int_k in kv and kv[int_k].isdigit():
                    hm_entry[int_k] = int(kv[int_k])
            for flt_k in ("mem_available_mib", "swap_free_mib", "swap_used_mib", "chrome_rss_mib"):
                if flt_k in kv:
                    try:
                        hm_entry[flt_k] = float(kv[flt_k])
                    except ValueError:
                        pass
            if any(k in hm_entry for k in ("mem_available_mib", "swap_used_mib", "chrome_rss_mib")):
                host_mem_samples.append(hm_entry)
        if m := RE_APP_EXIT.search(line):
            stages["app_exit_code"] = int(m.group(1))
            stages["app_s"] = float(m.group(2))
        if RE_RUNNER_TIMEOUT.search(line):
            seen_runner_timeout = True
        if m := RE_GUEST_OOM.search(line):
            oom_s = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if oom_s and oom_s not in guest_oom_lines:
                guest_oom_lines.append(oom_s)
        if m := RE_GUEST_KILLED_PROC.search(line):
            kp_entry = {
                "pid": int(m.group(1)),
                "comm": m.group(2).strip(),
                "detail": m.group(3).strip(),
                "ts_s": ts_s,
            }
            if not any(x["pid"] == kp_entry["pid"] and x["comm"] == kp_entry["comm"] for x in guest_killed_procs):
                guest_killed_procs.append(kp_entry)
        if m := RE_DXVK_KMSG_OOM.search(line):
            kmsg_s = m.group(1).strip()
            if kmsg_s and kmsg_s not in guest_kmsg_oom_lines:
                guest_kmsg_oom_lines.append(kmsg_s)
        if m := RE_DXVK_MEMINFO_BASELINE.search(line):
            bm_rest = m.group(1)
            if mt := RE_GUEST_MEMINFO_TOTAL.search(bm_rest):
                bval = int(mt.group(1))
                bunit = (mt.group(2) or "kB").lower()
                if bunit in ("mb", "mib"):
                    bval *= 1024
                elif bunit == "b":
                    bval //= 1024
                baseline_mem_total_kb = bval
            if ma := RE_GUEST_MEMINFO_AVAIL.search(bm_rest):
                bval = int(ma.group(1))
                bunit = (ma.group(2) or "kB").lower()
                if bunit in ("mb", "mib"):
                    bval *= 1024
                elif bunit == "b":
                    bval //= 1024
                baseline_mem_available_kb = bval
        else:
            if m := RE_GUEST_MEMINFO_TOTAL.search(line):
                val = int(m.group(1))
                unit = (m.group(2) or "kB").lower()
                if unit in ("mb", "mib"):
                    val *= 1024
                elif unit == "b":
                    val //= 1024
                guest_mem_total_kb = val
            if m := RE_GUEST_MEMINFO_AVAIL.search(line):
                val = int(m.group(1))
                unit = (m.group(2) or "kB").lower()
                if unit in ("mb", "mib"):
                    val *= 1024
                elif unit == "b":
                    val //= 1024
                guest_mem_available_kb.append(val)
        if m := RE_DXVK_TIMING.search(line):
            xw_t = float(m.group(1))
            exp_t = float(m.group(2))
            app_t = float(m.group(3))
            stages["xwayland_s"] = xw_t
            stages["explorer_s"] = exp_t
            stages["app_s"] = app_t
            stages.setdefault("rounds_timing", []).append(
                {"xwayland_s": xw_t, "explorer_s": exp_t, "app_s": app_t}
            )

        if "DXVK_RUNNER_START" in line and (pm_prof := RE_DXVK_RUNNER_START_PROFILE.search(line)):
            runner_profile = pm_prof.group(1)
        if "DXVK_RUNNER_START" not in line and (m := RE_MILESTONE.search(line)):
            name = m.group(1)
            val = m.group(2)
            if name not in seen_milestones:
                seen_milestones.add(name)
                milestones.append({"name": name, "value": val, "ts_s": ts_s})
            if name == "AUDIO_PROBE_OPEN_OK":
                audio_open_ok = True
                seen_audio_telemetry = True
            elif name == "AUDIO_PROBE_WRITE_OK":
                audio_write_ok = True
                seen_audio_telemetry = True
            elif name == "AUDIO_PROBE_OK":
                audio_probe_ok = True
                seen_audio_telemetry = True
            elif name.startswith("AUDIO_PROBE_") and name.endswith("_FAIL"):
                tok = f"{name}={val}" if val is not None else name
                if tok not in audio_fail_markers:
                    audio_fail_markers.append(tok)
                seen_audio_telemetry = True
            elif name == "INPUT_PROBE_CREATEWIN_OK":
                input_createwin_ok = True
                seen_input_telemetry = True
            elif name == "INPUT_KEY_OK":
                input_key_ok = True
                if input_key_ts_s is None and ts_s is not None:
                    input_key_ts_s = ts_s
                seen_input_telemetry = True
            elif name == "INPUT_MOUSE_MOVE_OK":
                input_mouse_move_ok = True
                if input_mouse_move_ts_s is None and ts_s is not None:
                    input_mouse_move_ts_s = ts_s
                seen_input_telemetry = True
            elif name == "INPUT_MOUSE_CLICK_OK":
                input_mouse_click_ok = True
                if input_mouse_click_ts_s is None and ts_s is not None:
                    input_mouse_click_ts_s = ts_s
                seen_input_telemetry = True
            elif name == "INPUT_PROBE_OK":
                input_probe_ok = True
                if input_probe_ok_ts_s is None and ts_s is not None:
                    input_probe_ok_ts_s = ts_s
                seen_input_telemetry = True
            elif (name.startswith("INPUT_PROBE_") or name.startswith("INPUT_KEY_") or name.startswith("INPUT_MOUSE_")) and name.endswith("_FAIL"):
                tok = f"{name}={val}" if val is not None else name
                if tok not in input_fail_markers:
                    input_fail_markers.append(tok)
                seen_input_telemetry = True
            elif name.startswith("WOW64_") and name.endswith("_OK"):
                wow64_probe_ok = True
                if name not in wow64_markers:
                    wow64_markers.append(name)
                seen_wow64_telemetry = True
            elif name.startswith("WOW64_") and name.endswith("_FAIL"):
                tok = f"{name}={val}" if val is not None else name
                if tok not in wow64_fail_markers:
                    wow64_fail_markers.append(tok)
                seen_wow64_telemetry = True
            elif name.startswith("WOW64_") and name.endswith("_STAGE"):
                tok = f"{name}={val}" if val is not None else name
                if tok not in wow64_stages:
                    wow64_stages.append(tok)
                seen_wow64_telemetry = True
            elif name == "MINIGAME_OK":
                minigame_ok = True
                seen_minigame_telemetry = True
            elif name == "MINIGAME_READY_OK":
                minigame_ready_ok = True
                if minigame_ready_ts_s is None and ts_s is not None:
                    minigame_ready_ts_s = ts_s
                seen_minigame_telemetry = True
            elif name == "MINIGAME_INPUT_CHANGED_FRAME_OK":
                minigame_input_changed_frame_ok = True
                if minigame_input_changed_frame_ts_s is None and ts_s is not None:
                    minigame_input_changed_frame_ts_s = ts_s
                seen_minigame_telemetry = True
            elif name == "MINIGAME_EXIT_OK":
                minigame_exit_ok = True
                if minigame_exit_ts_s is None and ts_s is not None:
                    minigame_exit_ts_s = ts_s
                seen_minigame_telemetry = True
            elif name.startswith("MINIGAME_") and name.endswith("_FAIL"):
                tok = f"{name}={val}" if val is not None else name
                if tok not in minigame_fail_markers:
                    minigame_fail_markers.append(tok)
                seen_minigame_telemetry = True
        if "DXVK_RUNNER_START" not in line:
            is_round_prefixed = bool(RE_ROUND_PREFIX.match(line.lstrip()))
            for m in RE_MINIGAME_FRAME_STATE.finditer(line):
                target_fs = minigame_frame_states_round if is_round_prefixed else minigame_frame_states
                target_fs.append(m.group(1))
                seen_minigame_telemetry = True
            for m in RE_MINIGAME_INPUT_DELTA.finditer(line):
                target_id = minigame_input_deltas_round if is_round_prefixed else minigame_input_deltas
                target_id.append(m.group(1))
                seen_minigame_telemetry = True
            for m in RE_MINIGAME_PIXEL_CHANGE.finditer(line):
                target_pc = minigame_pixel_changes_round if is_round_prefixed else minigame_pixel_changes
                target_pc.append(int(m.group(1)))
                seen_minigame_telemetry = True
            for m in RE_MINIGAME_PIXEL_READBACK.finditer(line):
                raw_rb = m.group(1)
                rb_entry: dict[str, Any] = {"raw": raw_rb}
                for part in raw_rb.split(","):
                    if ":" in part:
                        k, v = part.split(":", 1)
                        rb_entry[k] = _safe_int(v, 0) if k == "changed" else v
                target_rb = minigame_pixel_readbacks_round if is_round_prefixed else minigame_pixel_readbacks
                target_rb.append(rb_entry)
                seen_minigame_telemetry = True
            for m in RE_WOW64_STAGE_TIMING.finditer(line):
                ws_api = m.group(2).lower()
                ws_dt = int(m.group(4)) if m.group(4) is not None else None
                target_ws = wow64_stage_timings_round if is_round_prefixed else wow64_stage_timings
                target_ws.append(
                    {
                        "api": ws_api,
                        "marker": m.group(1),
                        "stage": m.group(3),
                        "dt_ms": ws_dt,
                        "delta_ms": None,
                        "ts_s": ts_s,
                    }
                )
                seen_wow64_telemetry = True
            if m := RE_WOW64_SEH_FAIL.search(line):
                seh_kv = parse_kv_fields(m.group(2))
                target_seh = wow64_seh_failures_round if is_round_prefixed else wow64_seh_failures
                target_seh.append(
                    {
                        "marker": m.group(1),
                        "code": seh_kv.get("code"),
                        "addr": seh_kv.get("addr"),
                        "ts_s": ts_s,
                    }
                )
                seen_wow64_telemetry = True
            if m := RE_WOW64_VEH.search(line):
                veh_kv = parse_kv_fields(m.group(2))
                target_veh = wow64_veh_events_round if is_round_prefixed else wow64_veh_events
                target_veh.append(
                    {
                        "marker": m.group(1),
                        "code": veh_kv.get("code"),
                        "addr": veh_kv.get("addr"),
                        "ts_s": ts_s,
                    }
                )
                seen_wow64_telemetry = True
            if m := RE_WOW64_PRECALL_STAGE.search(line):
                pc_stage = m.group(1)
                pc_kv = parse_kv_fields(m.group(2))
                pc_entry: dict[str, Any] = {
                    "ok": (pc_kv["ok"] == "1") if "ok" in pc_kv else None,
                    "ts_s": ts_s,
                }
                if "err" in pc_kv:
                    pc_entry["err"] = pc_kv["err"]
                if "hr" in pc_kv:
                    pc_entry["hr"] = pc_kv["hr"]
                if "adapters" in pc_kv:
                    pc_entry["adapters"] = _safe_int(pc_kv["adapters"], 0)
                wow64_d3d11_pre_call_stages[pc_stage] = pc_entry
                seen_wow64_telemetry = True
            for m in RE_MINIGAME_STAGE.finditer(line):
                mg_dt = int(m.group(2)) if m.group(2) is not None else None
                target_mg = minigame_stages_round if is_round_prefixed else minigame_stages
                target_mg.append(
                    {
                        "stage": m.group(1),
                        "dt_ms": mg_dt,
                        "delta_ms": None,
                        "ts_s": ts_s,
                    }
                )
                seen_minigame_telemetry = True
            if m := RE_MINIGAME_FRAME_DIFF.search(line):
                try:
                    parsed_fd = json.loads(m.group(1))
                    if isinstance(parsed_fd, dict):
                        minigame_frame_diff = parsed_fd
                        seen_minigame_telemetry = True
                except json.JSONDecodeError:
                    pass
        if m := RE_DXVK_CANVAS_LIVE.search(line):
            try:
                cl_stats = json.loads(m.group(3))
            except json.JSONDecodeError:
                cl_stats = None
            if isinstance(cl_stats, dict):
                canvas_live_samples.append(
                    {
                        "phase": m.group(1),
                        "round": int(m.group(2)),
                        "ts_s": ts_s,
                        **cl_stats,
                    }
                )
        if m := RE_FEX_SIGMASK.search(line):
            sigmask_processes += 1
            sigmask_lazy_skipped += _safe_int(m.group(1))
            sigmask_strict_applied += _safe_int(m.group(2))
            sigmask_lazy_applied += _safe_int(m.group(3))
            sigmask_flushes += _safe_int(m.group(4))
            raw_bits = m.group(5)
            try:
                sigmask_uncovered_mask |= int(raw_bits, 16) if raw_bits.startswith("0x") else int(raw_bits)
            except ValueError:
                pass
        if m := RE_WATCHDOG_PROC.search(line):
            wd_comm = m.group(4).strip()
            wd_pid = int(m.group(2))
            wd_t_s = int(m.group(1))
            wd_stime = int(m.group(6))
            watchdog_procs.append(
                {
                    "t_s": wd_t_s,
                    "pid": wd_pid,
                    "ppid": int(m.group(3)),
                    "comm": wd_comm,
                    "state": m.group(5),
                    "stime": wd_stime,
                }
            )
            if wd_comm in ("start.exe", "conhost.exe"):
                lr = launcher_raw.setdefault(
                    wd_comm,
                    {"pids": set(), "samples": 0, "stimes": [], "timestamps": [], "explicit_elapsed": []},
                )
                lr["pids"].add(wd_pid)
                lr["samples"] += 1
                lr["stimes"].append(wd_stime)
                lr["timestamps"].append(float(wd_t_s))
        if m := RE_TID_LAUNCHER.search(line):
            tkv = parse_kv_fields(m.group(1))
            t_comm = (tkv.get("comm") or "").strip()
            if t_comm in ("start.exe", "conhost.exe"):
                lr = launcher_raw.setdefault(
                    t_comm,
                    {"pids": set(), "samples": 0, "stimes": [], "timestamps": [], "explicit_elapsed": []},
                )
                lr["samples"] += 1
                if "pid" in tkv:
                    lr["pids"].add(_safe_int(tkv["pid"], 0))
                if "stime" in tkv:
                    lr["stimes"].append(_safe_int(tkv["stime"], 0))
                t_val = _safe_num(tkv.get("t_s"))
                if t_val is not None:
                    lr["timestamps"].append(float(t_val))
                elif ts_s is not None:
                    lr["timestamps"].append(float(ts_s))
                el_val = _safe_num(tkv.get("elapsed_s"))
                if el_val is not None:
                    lr["explicit_elapsed"].append(float(el_val))
                elif "dt_ms" in tkv:
                    dt_val = _safe_num(tkv.get("dt_ms"))
                    if dt_val is not None:
                        lr["explicit_elapsed"].append(round(float(dt_val) / 1000.0, 3))
        if m := RE_INPUT_PROBE_READY.search(line):
            input_ready_seen = True
            if input_ready_ts_s is None and ts_s is not None:
                input_ready_ts_s = ts_s
            seen_input_telemetry = True
        if m := RE_INPUT_PROBE_CDP.search(line):
            input_cdp_dispatched = True
            if input_cdp_ts_s is None and ts_s is not None:
                input_cdp_ts_s = ts_s
            input_cdp_kv = parse_kv_fields(m.group(1))
            seen_input_telemetry = True
        if m := RE_INPUT_STATUS.search(line):
            raw_ins = m.group(1).strip()
            if raw_ins:
                input_status_str = raw_ins
                parsed_ins = parse_kv_fields(raw_ins)
                input_status_kv = parsed_ins or None
            else:
                input_status_str = ""
                input_status_kv = None
            seen_input_telemetry = True
        if m := RE_AUDIO_WHDR_DONE.search(line):
            audio_whdr_done = m.group(1) == "1"
            seen_audio_telemetry = True
        if m := RE_AUDIO_STATUS.search(line):
            raw_as = m.group(1).strip()
            if raw_as:
                audio_status_str = raw_as
                parsed_as = parse_kv_fields(raw_as)
                audio_status_kv = parsed_as or None
            else:
                audio_status_str = ""
                audio_status_kv = None
            seen_audio_telemetry = True
        if m := RE_SPLIT_NOOP_LAUNCH.search(line):
            kv = parse_kv_fields(m.group(1))
            if "ts_ms" in kv:
                split_noop_launch_ts_ms = _safe_int(kv["ts_ms"], 0)
            if split_noop_launch_ts_s is None:
                if ts_s is not None:
                    split_noop_launch_ts_s = ts_s
                elif split_noop_launch_ts_ms is not None:
                    split_noop_launch_ts_s = split_noop_launch_ts_ms / 1000.0
            current_split_phase = "pe_noop"
            seen_startup_split = True
        if RE_SPLIT_NOOP_ENTRY.search(line):
            split_noop_entry = True
            if split_noop_entry_ts_s is None and ts_s is not None:
                split_noop_entry_ts_s = ts_s
            if current_split_phase == "explorer":
                current_split_phase = "pe_noop"
            seen_startup_split = True
        if m := RE_SPLIT_NOOP_EXIT.search(line):
            kv = parse_kv_fields(m.group(1))
            if "status" in kv:
                split_noop_exit_status = _safe_int(kv["status"], -1)
            if "ts_ms" in kv:
                split_noop_exit_ts_ms = _safe_int(kv["ts_ms"], 0)
            if "dt_ms" in kv:
                split_noop_dt_ms = _safe_int(kv["dt_ms"], 0)
            seen_startup_split = True
        if m := RE_SPLIT_WIN_LAUNCH.search(line):
            kv = parse_kv_fields(m.group(1))
            if "ts_ms" in kv:
                split_win_launch_ts_ms = _safe_int(kv["ts_ms"], 0)
            if split_win_launch_ts_s is None:
                if ts_s is not None:
                    split_win_launch_ts_s = ts_s
                elif split_win_launch_ts_ms is not None:
                    split_win_launch_ts_s = split_win_launch_ts_ms / 1000.0
            current_split_phase = "pe_win_pre_createwin"
            seen_startup_split = True
        if RE_SPLIT_WIN_ENTRY.search(line):
            split_win_entry = True
            if split_win_entry_ts_s is None and ts_s is not None:
                split_win_entry_ts_s = ts_s
            if current_split_phase in ("explorer", "pe_noop", "pe_win_pre_createwin"):
                current_split_phase = "pe_win_user32_load"
            seen_startup_split = True
        if RE_SPLIT_WIN_USER32_LOADED_OK.search(line):
            split_win_user32_loaded = True
            if split_win_user32_loaded_ts_s is None and ts_s is not None:
                split_win_user32_loaded_ts_s = ts_s
            if current_split_phase in ("explorer", "pe_noop", "pe_win_pre_createwin", "pe_win_user32_load"):
                current_split_phase = "pe_win_window_create"
            seen_startup_split = True
        if RE_SPLIT_WIN_CREATEWIN_OK.search(line):
            split_win_createwin_ok = True
            if split_win_createwin_ts_s is None and ts_s is not None:
                split_win_createwin_ts_s = ts_s
            current_split_phase = "pe_win_post_createwin"
            seen_startup_split = True
        if RE_SPLIT_WIN_FIRST_MSG_OK.search(line):
            split_win_first_msg_ok = True
            if split_win_first_msg_ts_s is None and ts_s is not None:
                split_win_first_msg_ts_s = ts_s
            seen_startup_split = True
        if m := RE_SPLIT_WIN_EXIT.search(line):
            kv = parse_kv_fields(m.group(1))
            if "status" in kv:
                split_win_exit_status = _safe_int(kv["status"], -1)
            if "ts_ms" in kv:
                split_win_exit_ts_ms = _safe_int(kv["ts_ms"], 0)
            if "dt_ms" in kv:
                split_win_dt_ms = _safe_int(kv["dt_ms"], 0)
            current_split_phase = "post_split"
            seen_startup_split = True
        if m := RE_SPLIT_WIN_TEARDOWN_MS.search(line):
            split_win_teardown_ms = int(m.group(1))
            seen_startup_split = True
        if m := RE_SPLIT_WIN_STAGE.search(line):
            st_name = m.group(1)
            st_kv = parse_kv_fields(m.group(2))
            rm = re.match(r"^(?:\[\+\s*[0-9.]+s\]\s*)?Round\s+(\d+):\s*", line.lstrip())
            if rm:
                st_round = int(rm.group(1))
                st_target = split_win_stages_round
            else:
                if any(x["stage"] == st_name and x.get("round") == live_split_win_round for x in split_win_stages):
                    live_split_win_round += 1
                st_round = live_split_win_round
                st_target = split_win_stages
            st_target.append(
                {
                    "round": st_round,
                    "stage": st_name,
                    "dt_ms": _safe_int(st_kv["dt_ms"], 0) if "dt_ms" in st_kv else None,
                    "total_ms": _safe_int(st_kv["total_ms"], 0) if "total_ms" in st_kv else None,
                    "ts_s": ts_s,
                }
            )
            seen_startup_split = True
        if m := RE_STARTUP_SPLIT_OK.search(line):
            startup_split_ok = (m.group(1) != "0") if m.group(1) is not None else True
            kv = parse_kv_fields(m.group(2))
            if "ts_ms" in kv:
                startup_split_ts_ms = _safe_int(kv["ts_ms"], 0)
            if "noop_ms" in kv:
                startup_split_noop_ms = _safe_int(kv["noop_ms"], 0)
            if "win_ms" in kv:
                startup_split_win_ms = _safe_int(kv["win_ms"], 0)
            sr_entry = {
                "ts_ms": _safe_int(kv["ts_ms"], 0) if "ts_ms" in kv else None,
                "noop_ms": _safe_int(kv["noop_ms"], 0) if "noop_ms" in kv else None,
                "win_ms": _safe_int(kv["win_ms"], 0) if "win_ms" in kv else None,
            }
            (startup_split_rounds_round if RE_ROUND_PREFIX.match(line.lstrip()) else startup_split_rounds).append(sr_entry)
            seen_startup_split = True
        if m := RE_SPLIT_WIN_FAIL.search(line):
            tok = m.group(0).strip()
            if tok not in split_fail_markers:
                split_fail_markers.append(tok)
            seen_startup_split = True

        if m := RE_WINE_LOADDLL.search(line):
            detail = m.group(1).strip()
            pm = RE_WINE_LOADDLL_PATH.search(detail)
            dll_tok = pm.group(1) if pm else detail
            dll_name = dll_tok.replace("\\", "/").rsplit("/", 1)[-1]
            if dll_name and dll_name not in wine_loaded_dlls_seen and len(wine_loaded_dlls) < 128:
                wine_loaded_dlls_seen.add(dll_name)
                wine_loaded_dlls.append(dll_name)
            wine_last_trace = line.strip()
        if RE_WINE_ERR.search(line):
            wine_diag_error_count += 1
            if wine_first_error is None:
                wine_first_error = line.strip()
            wine_last_trace = line.strip()
        if RE_WINE_SEH.search(line):
            wine_seh_count += 1
            if wine_first_error is None:
                wine_first_error = line.strip()
            wine_last_trace = line.strip()
            is_rp_seh = bool(RE_ROUND_PREFIX.match(line.lstrip()))
            if mf := RE_WINE_SYSCALL_FAULT_HEAD.search(line):
                f_tid = mf.group(6)
                f_entry: dict[str, Any] = {
                    "tid": f_tid,
                    "code": mf.group(2),
                    "flags": mf.group(3),
                    "addr": mf.group(4),
                    "ip": mf.group(5),
                    "info0": None,
                    "info1": None,
                    "ret_ip": None,
                    "ret": None,
                    "ts_s": ts_s,
                }
                (wine_syscall_faults_round if is_rp_seh else wine_syscall_faults).append(f_entry)
                wine_syscall_fault_cur[(is_rp_seh, mf.group(1))] = f_entry
            elif mi := RE_WINE_SYSCALL_FAULT_INFO.search(line):
                cur_f = wine_syscall_fault_cur.get((is_rp_seh, mi.group(1)))
                if cur_f is not None:
                    cur_f[f"info{mi.group(2)}"] = mi.group(3)
            elif mr := RE_WINE_SYSCALL_FAULT_RET.search(line):
                cur_f = wine_syscall_fault_cur.get((is_rp_seh, mr.group(1)))
                if cur_f is not None:
                    cur_f["ret_ip"] = mr.group(2)
                    cur_f["ret"] = mr.group(3)
            clean_s = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if clean_s not in wine_seh_lines and len(wine_seh_lines) < 32:
                wine_seh_lines.append(clean_s)
        if RE_WINE_VULKAN.search(line):
            wine_vulkan_count += 1
            wine_last_trace = line.strip()
            clean_v = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if clean_v not in wine_vulkan_lines and len(wine_vulkan_lines) < 32:
                wine_vulkan_lines.append(clean_v)
        elif RE_WINE_PROCESS_TRACE.search(line):
            wine_process_count += 1
            wine_last_trace = line.strip()
            clean_p = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if clean_p not in wine_process_lines and len(wine_process_lines) < 32:
                wine_process_lines.append(clean_p)
        elif RE_WINE_TRACE_LINE.search(line):
            wine_last_trace = line.strip()
        if m := RE_DXVK_LOG_LINE.search(line):
            dxvk_msg = m.group(1).strip()
            dxvk_lvl = m.group(2)
            dxvk_body = m.group(3).strip()
            if dxvk_lvl == "info":
                if dxvk_msg not in dxvk_info_lines and len(dxvk_info_lines) < 64:
                    dxvk_info_lines.append(dxvk_msg)
                if dxvk_body.startswith("D3D11") and dxvk_msg not in dxvk_d3d11_lines and len(dxvk_d3d11_lines) < 32:
                    dxvk_d3d11_lines.append(dxvk_msg)
            elif dxvk_lvl == "err":
                if dxvk_msg not in dxvk_err_lines and len(dxvk_err_lines) < 64:
                    dxvk_err_lines.append(dxvk_msg)
                if wine_first_error is None:
                    wine_first_error = dxvk_msg
        if RE_VK_CREATE_DEVICE.search(line):
            clean_vkcd = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if clean_vkcd not in vk_create_device_lines and len(vk_create_device_lines) < 16:
                vk_create_device_lines.append(clean_vkcd)
        if RE_NT_TERMINATE_PROCESS.search(line):
            clean_ntp = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            if clean_ntp not in nt_terminate_process_lines and len(nt_terminate_process_lines) < 16:
                nt_terminate_process_lines.append(clean_ntp)
        is_rp_vk = bool(RE_ROUND_PREFIX.match(line.lstrip()))
        if RE_DXVK_MAP_FAIL.search(line):
            clean_mf = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            (dxvk_map_fail_lines_round if is_rp_vk else dxvk_map_fail_lines).append(clean_mf)
        if RE_32BIT_PTR_OVERFLOW.search(line):
            clean_po = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            (ptr32_overflow_lines_round if is_rp_vk else ptr32_overflow_lines).append(clean_po)
        if RE_FEX_VK_MAP_MEMORY.search(line):
            clean_fvm = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
            (fex_vk_map_lines_round if is_rp_vk else fex_vk_map_lines).append(clean_fvm)

        if m := RE_WINE_FONT_TRACE.search(line):
            font_fn = m.group(1)
            font_detail = m.group(2).strip()
            trace_font_lines += 1
            font_fn_lower = font_fn.lower()
            font_detail_lower = font_detail.lower()
            if "unix_face_create" in font_fn_lower or "unix_face_create" in font_detail_lower:
                unix_face_create_total += 1
            if "add_unix_face" in font_fn_lower or "add_unix_face" in font_detail_lower:
                add_unix_face_count += 1
            if "glyph_metrics" in font_fn_lower or "glyph_metrics" in font_detail_lower:
                glyph_metrics_count += 1
            font_path: str | None = None
            if pm := RE_WINE_LOADDLL_PATH.search(font_detail):
                font_path = pm.group(1)
            elif um := RE_WINE_FONT_UNIX_PATH.search(font_detail):
                font_path = um.group(1)
            if "unix_face_create" in font_fn_lower or "unix_face_create" in font_detail_lower:
                unix_face_create_unique_set.add(font_path or font_detail)
            if font_path and "/" in font_path.replace("\\", "/"):
                norm_fp = font_path.replace("\\", "/")
                font_dir = norm_fp.rsplit("/", 1)[0] or "/"
                font_dir_counts[font_dir] += 1

        if ts_s is not None and "[APP]" in line:
            app_payload = line.split("[APP]", 1)[1].strip()
            if RE_SPLIT_WIN_ENTRY.search(app_payload):
                in_user32_load_scope = True
                seen_user32_load_scope = True
            classified = _classify_app_phase_event(app_payload)
            if classified is not None:
                ev = {"ts_s": ts_s, "category": classified[0], "label": classified[1]}
                app_phase_all_events.append(ev)
                if in_user32_load_scope:
                    app_phase_user32_events.append(ev)
            if in_user32_load_scope and RE_SPLIT_WIN_USER32_LOADED_OK.search(app_payload):
                in_user32_load_scope = False

        if m := RE_DXVK_EXPLORER_PID.search(line):
            explorer_pid = m.group(1)
        if m := RE_SLOW_SYS.search(line):
            kv = parse_kv_fields(m.group(1))
            ms = _safe_int(kv.get("ms"), 0)
            sys_num = kv.get("sys", "?")
            mod = normalize_module(kv.get("mod"))
            tid = kv.get("tid") or "?"
            total_slow_sys_ms += ms
            slow_by_sys[sys_num] += ms
            slow_by_mod[mod] += ms
            tid_entry = per_tid_stats[tid]
            tid_entry["slow_sys_hits"] += 1
            tid_entry["slow_sys_ms"] += ms
            tid_entry["slow_sys_by_nr"][sys_num] += ms
            tid_entry["slow_sys_by_mod"][mod] += ms
            key = (sys_num, mod)
            entry = slow_by_sys_mod.setdefault(key, {"sys": sys_num, "module": mod, "ms": 0, "count": 0})
            entry["ms"] += ms
            entry["count"] += 1
            nr_entry = slow_by_nr.setdefault(sys_num, {"sys": sys_num, "ms": 0, "count": 0, "max_ms": 0})
            nr_entry["ms"] += ms
            nr_entry["count"] += 1
            if ms > nr_entry["max_ms"]:
                nr_entry["max_ms"] = ms
            if "[EXPLORER]" in line and current_split_phase != "post_split":
                slow_stage = "explorer"
            elif seen_startup_split:
                if current_split_phase == "pe_win_post_createwin" and split_win_first_msg_ok:
                    slow_stage = "post_msg"
                else:
                    slow_stage = current_split_phase
            elif "[EXPLORER]" in line:
                slow_stage = "explorer"
            elif "[APP]" in line:
                slow_stage = "app"
            else:
                slow_stage = "boot"
            slow_sys_name = syscall_name(sys_num) or f"sys_{sys_num}"
            tsm_key = (tid, slow_sys_name, mod, slow_stage)
            tsm_entry = slow_by_tid_sys_mod_stage.setdefault(
                tsm_key,
                {
                    "tid": tid,
                    "sys": sys_num,
                    "sys_name": slow_sys_name,
                    "module": mod,
                    "stage": slow_stage,
                    "count": 0,
                    "total_ms": 0,
                    "max_ms": 0,
                },
            )
            tsm_entry["count"] += 1
            tsm_entry["total_ms"] += ms
            if ms > tsm_entry["max_ms"]:
                tsm_entry["max_ms"] = ms
            if "[EXPLORER]" in line:
                explorer_slow_sys_hits += 1
                if current_split_phase != "post_split":
                    ps = split_phase_stats["explorer"]
                    ps["slow_sys_count"] += 1
                    ps["slow_sys_ms"] += ms
                    ps["slow_sys_by_nr"][sys_num] += ms
                    ps["slow_sys_by_mod"][mod] += ms
            else:
                if "[APP]" in line:
                    app_slow_sys_hits += 1
                if current_split_phase in split_phase_stats:
                    ps = split_phase_stats[current_split_phase]
                    ps["slow_sys_count"] += 1
                    ps["slow_sys_ms"] += ms
                    ps["slow_sys_by_nr"][sys_num] += ms
                    ps["slow_sys_by_mod"][mod] += ms
            continue

        if m := RE_SPIN_SYS.search(line):
            kv = parse_kv_fields(m.group(1))
            mod = normalize_module(kv.get("mod"))
            syscalls = _safe_int(kv.get("syscalls"), 0)
            spin_by_mod[mod]["hits"] += 1
            spin_by_mod[mod]["syscalls"] += syscalls
            continue

        if m := RE_SAMPLE.search(line):
            kv = parse_kv_fields(m.group(1))
            mod = normalize_module(kv.get("mod"))
            dt_ms = _safe_int(kv.get("dt_ms"), 0)
            tid = kv.get("tid") or "?"
            sample_by_mod[mod]["hits"] += 1
            sample_by_mod[mod]["dt_ms"] += dt_ms
            tid_entry = per_tid_stats[tid]
            tid_entry["sample_hits"] += 1
            tid_entry["sample_dt_ms"] += dt_ms
            tid_entry["sample_by_mod"][mod] += dt_ms
            tid_entry["sample_hits_by_mod"][mod] += 1
            if kv.get("reason") == "1" and kv.get("sys"):
                sample_sys_hits[kv["sys"]] += 1
            if kv.get("steps") is not None and kv.get("sys_cnt") is not None:
                cur_steps = _safe_int(kv.get("steps"), -1)
                cur_sys_cnt = _safe_int(kv.get("sys_cnt"), -1)
                if cur_steps >= 0 and cur_sys_cnt >= 0:
                    prev_sample = last_sample_by_tid.get(tid)
                    if prev_sample is not None:
                        prev_steps, prev_sys_cnt = prev_sample
                        steps_delta = cur_steps - prev_steps
                        sys_delta = cur_sys_cnt - prev_sys_cnt
                        if steps_delta > 0 and sys_delta > 0 and (sys_delta / steps_delta) >= 0.5:
                            sys_nr = kv.get("sys")
                            sample_syscall_dense_windows.append(
                                {
                                    "tid": tid,
                                    "dt_ms": dt_ms,
                                    "steps_delta": steps_delta,
                                    "sys_delta": sys_delta,
                                    "sys_ratio": round(sys_delta / steps_delta, 4),
                                    "ms_per_sys": round(dt_ms / sys_delta, 2),
                                    "sys": sys_nr,
                                    "name": syscall_name(sys_nr) if sys_nr else None,
                                    "module": mod,
                                }
                            )
                    last_sample_by_tid[tid] = (cur_steps, cur_sys_cnt)
            if "[EXPLORER]" in line:
                explorer_sample_hits += 1
                if current_split_phase != "post_split":
                    ps = split_phase_stats["explorer"]
                    ps["sample_hits"] += 1
                    ps["sample_dt_ms"] += dt_ms
                    ps["sample_by_mod"][mod]["hits"] += 1
                    ps["sample_by_mod"][mod]["dt_ms"] += dt_ms
            else:
                if "[APP]" in line:
                    app_sample_hits += 1
                if current_split_phase in split_phase_stats:
                    ps = split_phase_stats[current_split_phase]
                    ps["sample_hits"] += 1
                    ps["sample_dt_ms"] += dt_ms
                    ps["sample_by_mod"][mod]["hits"] += 1
                    ps["sample_by_mod"][mod]["dt_ms"] += dt_ms
            continue

        if m := RE_THR.search(line):
            kv = parse_kv_fields(m.group(1))
            tid = kv.get("tid")
            if current_split_phase in split_phase_stats:
                ps = split_phase_stats[current_split_phase]
                ps["thr_events"] += 1
                if tid:
                    ps["thr_tids"].add(tid)
            continue

        if RE_UNCAPTURED_ERROR.search(line):
            uncaptured_errors += 1
        if m := RE_GPU_ERROR_LINE.search(line):
            ge_tag = m.group(1)
            ge_msg = m.group(2).strip() or line.strip()
            if ge_tag == "GPU_ERROR_LIVE:":
                gpu_errors_live_lines.append(ge_msg)
            else:
                gpu_errors_raw_lines.append(ge_msg)
        if m := RE_GPU_TRACE_LINE.search(line):
            gt_tag = m.group(1)
            gt_msg = m.group(2).strip()
            while gt_msg.startswith("[fex-gpu-trace]"):
                gt_msg = gt_msg[len("[fex-gpu-trace]"):].strip()
            if gt_tag == "GPU_TRACE_LIVE:":
                gpu_trace_live_lines.append(gt_msg)
            else:
                gpu_trace_raw_lines.append(gt_msg)
            if gpu_backend is None and (pbm := RE_GPU_PRESENT_BACKEND.search(gt_msg)):
                gpu_backend = pbm.group(1).strip()
        if m := RE_WOW64_CHILD.search(line):
            wkv = parse_kv_fields(m.group(2))
            wow64_child_liveness.append(
                {
                    "t_s": int(m.group(1)),
                    "pid": _safe_int(wkv.get("pid"), 0),
                    "tid": _safe_int(wkv.get("tid"), 0),
                    "st": wkv.get("st", "?"),
                    "comm": wkv.get("comm", "?"),
                    "stime": _safe_int(wkv.get("stime"), 0),
                    "d_stime": _safe_int(wkv.get("d_stime"), 0),
                }
            )
        if "DXVK_RUNNER_START" not in line:
            if RE_VK_READBACK_OK.search(line):
                vk_readback_ok = True
                if vk_readback_ts_s is None and ts_s is not None:
                    vk_readback_ts_s = ts_s
                s_ln = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
                if s_ln not in vk_readback_lines:
                    vk_readback_lines.append(s_ln)
            if RE_VK_READBACK_MISMATCH.search(line):
                vk_readback_mismatch = True
                if vk_readback_ts_s is None and ts_s is not None:
                    vk_readback_ts_s = ts_s
                s_ln = re.sub(r"^(?:\[\+\s*[0-9.]+s\]\s*|Round\s+\d+:\s*)+", "", line.strip())
                if s_ln not in vk_readback_lines:
                    vk_readback_lines.append(s_ln)
        if m := RE_SPLIT_PROC.search(line):
            spkv = parse_kv_fields(m.group(2))
            if current_split_phase == "pe_win_user32_load":
                sp_phase = "user32_load"
            elif (current_split_phase == "pe_win_post_createwin" and split_win_first_msg_ok) or current_split_phase == "post_split":
                sp_phase = "teardown"
            else:
                sp_phase = current_split_phase if seen_startup_split else None
            sp_target = split_proc_samples_round if RE_ROUND_PREFIX.match(line.lstrip()) else split_proc_samples
            sp_target.append(
                {
                    "ts_s": int(m.group(1)) if m.group(1) is not None else ts_s,
                    "pid": _safe_int(spkv.get("pid"), 0) if "pid" in spkv else None,
                    "comm": spkv.get("comm"),
                    "wchan": spkv.get("wchan"),
                    "fd0": spkv.get("fd0"),
                    "phase": sp_phase,
                    "raw": m.group(2).strip(),
                }
            )
        if m := RE_GPU_PRESENT_PX.search(line):
            px_tag = m.group(1)
            px_json = m.group(2).strip()
            if px_tag == "GPU_PRESENT_PX_LIVE:":
                gpu_present_px_live_lines.append(px_json)
            else:
                gpu_present_px_raw_lines.append(px_json)
        if m := RE_WGSL_GPU_WARN.search(line):
            wgsl_gpu_warnings += 1
        if RE_WASM_TRAP_HEADER.search(line):
            wasm_trap_count += 1
            in_wasm_trap = True
        elif m := RE_WASM_TRAP_FRAME.search(line):
            if not in_wasm_trap:
                wasm_trap_count += 1
                in_wasm_trap = True
            func_name = m.group(1).strip() if m.group(1) else None
            loc = m.group(2) or m.group(3)
            raw_frame = f"at {func_name} ({loc})" if func_name else f"at {loc}"
            if raw_frame not in seen_wasm_traps and len(wasm_trap_frames) < 20:
                seen_wasm_traps.add(raw_frame)
                wasm_trap_frames.append({"func": func_name, "location": loc, "raw": raw_frame, "ts_s": ts_s})
        elif not line.lstrip().startswith("at "):
            in_wasm_trap = False
        if ("GPU_STATUS:" in line or "#gpu-status" in line or "[fex-webgpu]" in line or "[fex-gpu-worker]" in line) and (
            pm := RE_GPU_PRESENTS.search(line)
        ):
            gpu_presents = int(pm.group(1))
        if bm := RE_GPU_BACKEND.search(line):
            gpu_backend = bm.group(1).strip()
        elif blm := RE_GPU_BACKEND_LIVE.search(line):
            if gpu_backend is None:
                gpu_backend = blm.group(1).strip()
        if minigame_frame_diff is None and (tdm := RE_ACCEPTANCE_TABLE_MINIGAME_DIFF.search(line)):
            diff_px = int(tdm.group(1))
            minigame_frame_diff = {"differingPixels": diff_px, "ok": diff_px > 10}
            seen_minigame_telemetry = True

        if m := RE_MMAP.search(line):
            total_mmap_events += 1
            kv = parse_kv_fields(m.group(1))
            if kv.get("err") == "-17":
                tid = kv.get("tid", "?")
                mod = normalize_module(kv.get("mod"))
                mmap_eexist_by_tid[tid] += 1
                mmap_eexist_by_mod[mod] += 1
                total_mmap_eexist += 1
        if m := RE_FEX_WL.search(line):
            wl_seen = True
            rest = m.group(1).strip()
            if rest.startswith("PollDisplayEvents call "):
                wl_poll_calls += 1
                kv = parse_kv_fields(rest)
                rc = _safe_num(kv.get("rc"))
                if isinstance(rc, int) and rc > 0:
                    wl_poll_nonzero_calls += 1
                    wl_poll_events_returned += rc
                sid = _safe_num(kv.get("sid"))
                if isinstance(sid, int) and sid > 0:
                    wl_sids.add(sid)
            elif rest.startswith("PollDisplayEvents #"):
                wl_poll_events += 1
                kv = parse_kv_fields(rest)
                sid = _safe_num(kv.get("sid"))
                if isinstance(sid, int) and sid > 0:
                    wl_sids.add(sid)
            elif rest.startswith("ForwardKeyboardKey "):
                wl_forward_key += 1
            elif rest.startswith("ForwardPointerMotion "):
                wl_forward_motion += 1
            elif rest.startswith("ForwardPointerButton "):
                wl_forward_button += 1
            elif rest.startswith("add_listener seat"):
                wl_add_listener_seat += 1
            elif rest.startswith("add_listener keyboard"):
                wl_add_listener_keyboard += 1
            elif rest.startswith("add_listener pointer"):
                wl_add_listener_pointer += 1
        if m := RE_X_ERROR.search(line):
            current_x_error = {
                "error": m.group(1).strip(),
                "major_opcode": None,
                "resource_id": None,
                "ts_s": ts_s,
            }
            if len(x_errors) < 20:
                x_errors.append(current_x_error)
        elif current_x_error is not None:
            if m := RE_X_ERROR_OPCODE.search(line):
                current_x_error["major_opcode"] = m.group(1).strip()
            elif m := RE_X_ERROR_RESOURCE.search(line):
                current_x_error["resource_id"] = m.group(1).strip()
                current_x_error = None
            elif not any(tok in line for tok in ("Minor opcode of failed request:", "Serial number of failed request:", "Current serial number in output stream:")):
                current_x_error = None
        stripped_line = line.strip()
        if stripped_line:
            if len(wine_errors) < 20 and any(
                tok in stripped_line
                for tok in ("ShellExecuteEx failed:", "err:", "winediag:", "Application could not be started")
            ):
                if stripped_line not in seen_wine_errors:
                    seen_wine_errors.add(stripped_line)
                    wine_errors.append(stripped_line)
            if len(wasm_errors) < 20 and any(
                tok in stripped_line
                for tok in ("[fex-code-arena] publish failed:", "RuntimeError:")
            ):
                if stripped_line not in seen_wasm_errors:
                    seen_wasm_errors.add(stripped_line)
                    wasm_errors.append(stripped_line)
            if len(xwayland_errors) < 20 and RE_XWAYLAND_FATAL.search(stripped_line):
                if stripped_line not in seen_xwayland_errors:
                    seen_xwayland_errors.add(stripped_line)
                    xwayland_errors.append(stripped_line)
        if m := RE_FEX_JIT_TRAP.search(line):
            jit_trap_count += 1
            raw_jt = m.group(1).strip()
            prefix, err_sep, err_val = raw_jt.partition(" err=")
            kv = parse_kv_fields(prefix if err_sep else raw_jt)
            if len(jit_traps) < 20:
                jit_traps.append(
                    {
                        "first_slot": _safe_int(kv["firstSlot"], 0) if "firstSlot" in kv else None,
                        "ord": _safe_int(kv["ord"], 0) if "ord" in kv else None,
                        "funcs": _safe_int(kv["funcs"], 0) if "funcs" in kv else None,
                        "frame": kv.get("frame"),
                        "err": err_val.strip() if err_sep else kv.get("err"),
                        "raw": raw_jt,
                        "ts_s": ts_s,
                    }
                )

    slow_sys_list = sorted(slow_by_sys_mod.values(), key=lambda x: (-x["ms"], x["sys"], x["module"]))
    slow_sys_by_tid_sys_mod = sorted(
        slow_by_tid_sys_mod_stage.values(),
        key=lambda x: (-x["total_ms"], -x["max_ms"], -x["count"], x["tid"], x["sys_name"], x["module"]),
    )
    slow_sys_by_nr_list = sorted(slow_by_nr.values(), key=lambda x: (-x["ms"], -x["count"], x["sys"]))
    spin_list = [
        {"module": mod, "hits": v["hits"], "syscalls": v["syscalls"]}
        for mod, v in sorted(spin_by_mod.items(), key=lambda kv: (-kv[1]["hits"], kv[0]))
    ]
    sample_list = [
        {"module": mod, "hits": v["hits"], "dt_ms": v["dt_ms"]}
        for mod, v in sorted(sample_by_mod.items(), key=lambda kv: (-kv[1]["hits"], kv[0]))
    ]
    sample_top5 = sorted(sample_list, key=lambda x: (-x["dt_ms"], -x["hits"], x["module"]))[:5]
    mmap_tid_list = [
        {"tid": tid, "eexist_retries": cnt}
        for tid, cnt in sorted(mmap_eexist_by_tid.items(), key=lambda kv: (-kv[1], kv[0]))
    ]
    mmap_mod_list = [
        {"module": mod, "eexist_retries": cnt}
        for mod, cnt in sorted(mmap_eexist_by_mod.items(), key=lambda kv: (-kv[1], kv[0]))
    ]
    per_tid_breakdown: list[dict[str, Any]] = []
    for tid, st in sorted(
        per_tid_stats.items(),
        key=lambda kv: (-(kv[1]["sample_dt_ms"] + kv[1]["slow_sys_ms"]), -kv[1]["sample_hits"], kv[0]),
    ):
        s_mods = [
            {"module": mod, "dt_ms": val}
            for mod, val in sorted(st["sample_by_mod"].items(), key=lambda kv: (-kv[1], kv[0]))
        ]
        ss_mods = [
            {"module": mod, "ms": val}
            for mod, val in sorted(st["slow_sys_by_mod"].items(), key=lambda kv: (-kv[1], kv[0]))
        ]
        per_tid_breakdown.append(
            {
                "tid": tid,
                "sample_hits": st["sample_hits"],
                "sample_dt_ms": st["sample_dt_ms"],
                "top_sample_module": s_mods[0]["module"] if s_mods else None,
                "sample_by_module": s_mods,
                "slow_sys_hits": st["slow_sys_hits"],
                "slow_sys_ms": st["slow_sys_ms"],
                "top_slow_sys_module": ss_mods[0]["module"] if ss_mods else None,
                "slow_sys_by_module": ss_mods,
            }
        )
    code_cache_summary: dict[str, Any] | None = None
    if isinstance(code_cache_stats, dict):
        code_cache_summary = {
            k: code_cache_stats.get(k)
            for k in (
                "hits",
                "misses",
                "stores",
                "entries",
                "maxEntries",
                "evictions",
                "hitRate",
                "idbTransactions",
                "idbCommittedTransactions",
                "idbDroppedPendingOps",
                "round1_idb_committed",
                "round2_hydrated",
                "hydratedEntries",
                "hydratedMs",
                "lazyMaterializations",
                "lazyMaterializeMs",
                "totalCompileMs",
                "sharedModuleHits",
                "bytesSaved",
                "retainedBytes",
                "gcStats",
                "hydrateDebug",
                "wineserver_mode",
                "chrome_low_mem",
            )
            if k in code_cache_stats
        }
    code_cache_saturation = _compute_code_cache_saturation(code_cache_stats, code_cache_summary)
    if isinstance(code_cache_summary, dict) and isinstance(code_cache_saturation, dict):
        if "utilization_pct" not in code_cache_summary and code_cache_saturation.get("utilization_pct") is not None:
            code_cache_summary["utilization_pct"] = code_cache_saturation["utilization_pct"]
    if not wineserver_info.get("mode") and wineserver_info.get("reason") in ("wasm64", "x86_64", "auto"):
        wineserver_info["mode"] = wineserver_info["reason"]
    if wineserver_info.get("mode") == "wasm64":
        wineserver_info["wasm64"] = True
    wineserver_mode = wineserver_info.get("mode")

    audio_probe_summary: dict[str, Any] | None = None
    if seen_audio_telemetry:
        audio_probe_summary = {
            "open_ok": audio_open_ok,
            "write_ok": audio_write_ok,
            "whdr_done": audio_whdr_done,
            "probe_ok": audio_probe_ok,
            "audio_status": audio_status_str,
            "audio_status_kv": audio_status_kv,
            "fail_markers": audio_fail_markers,
        }

    input_probe_summary: dict[str, Any] | None = None
    if seen_input_telemetry:
        ip_events = None
        if isinstance(input_status_kv, dict) and "events" in input_status_kv:
            ip_events = _safe_num(input_status_kv.get("events"))
        ip_warning: dict[str, Any] | None = None
        if (input_ready_seen and not input_cdp_dispatched) or (runner_profile == "input-probe" and ip_events == 0):
            ip_warning = {
                "input_probe_stall": True,
                "ready_seen": input_ready_seen,
                "cdp_dispatched": input_cdp_dispatched,
                "events": ip_events,
                "message": (
                    f"input-probe stall: ready_seen={input_ready_seen}, "
                    f"cdp_dispatched={input_cdp_dispatched}, events={ip_events}"
                ),
            }
        input_probe_summary = {
            "ready_seen": input_ready_seen,
            "createwin_ok": input_createwin_ok,
            "cdp_dispatched": input_cdp_dispatched,
            "cdp_kv": input_cdp_kv or None,
            "key_ok": input_key_ok,
            "mouse_move_ok": input_mouse_move_ok,
            "mouse_click_ok": input_mouse_click_ok,
            "probe_ok": input_probe_ok,
            "input_status": input_status_str,
            "input_status_kv": input_status_kv,
            "fail_markers": input_fail_markers,
        }
        if ip_warning is not None:
            input_probe_summary["warning"] = ip_warning
        ip_latencies: dict[str, float] = {}
        if input_ready_ts_s is not None:
            for lat_key, end_ts in (
                ("ready_to_cdp_s", input_cdp_ts_s),
                ("ready_to_mouse_move_s", input_mouse_move_ts_s),
                ("ready_to_mouse_click_s", input_mouse_click_ts_s),
                ("ready_to_key_s", input_key_ts_s),
                ("ready_to_probe_ok_s", input_probe_ok_ts_s),
            ):
                if end_ts is not None:
                    ip_latencies[lat_key] = round(end_ts - input_ready_ts_s, 3)
        if input_cdp_ts_s is not None and input_probe_ok_ts_s is not None:
            ip_latencies["cdp_to_probe_ok_s"] = round(input_probe_ok_ts_s - input_cdp_ts_s, 3)
        if ip_latencies:
            input_probe_summary["latencies"] = ip_latencies

    wow64_stage_timings = _compute_stage_deltas(
        _dedup_paired_items(
            wow64_stage_timings_round,
            wow64_stage_timings,
            lambda x: (x["marker"], x["stage"], x.get("dt_ms")),
        ),
        group_by_api=True,
    )
    wow64_d3d_stage: dict[str, dict[str, dict[str, Any]]] | None = None
    if wow64_stage_timings:
        wow64_d3d_stage = {}
        for ws_item in wow64_stage_timings:
            api_bucket = wow64_d3d_stage.setdefault(ws_item["api"], {})
            api_bucket[ws_item["stage"]] = {
                "dt_ms": ws_item.get("dt_ms"),
                "delta_ms": ws_item.get("delta_ms"),
                "ts_s": ws_item.get("ts_s"),
            }
        for api_bucket in wow64_d3d_stage.values():
            cs_dt = (api_bucket.get("create_swapchain") or {}).get("dt_ms")
            dr_dt = (api_bucket.get("draw") or {}).get("dt_ms")
            pr_dt = (api_bucket.get("present") or {}).get("dt_ms")
            if cs_dt is not None and dr_dt is not None and "draw" in api_bucket:
                api_bucket["draw"]["create_swapchain_to_draw_ms"] = dr_dt - cs_dt
            if dr_dt is not None and pr_dt is not None and "present" in api_bucket:
                api_bucket["present"]["draw_to_present_ms"] = pr_dt - dr_dt

    wow64_seh_failures = _dedup_paired_items(
        wow64_seh_failures_round,
        wow64_seh_failures,
        lambda x: (x["marker"], x.get("code"), x.get("addr")),
    )
    wow64_veh_events = _dedup_paired_items(
        wow64_veh_events_round,
        wow64_veh_events,
        lambda x: (x["marker"], x.get("code"), x.get("addr")),
    )

    wow64_probe_summary: dict[str, Any] | None = None
    if seen_wow64_telemetry:
        wow64_probe_summary = {
            "probe_ok": wow64_probe_ok,
            "markers": wow64_markers,
            "fail_markers": wow64_fail_markers,
            "seh_failures": wow64_seh_failures,
            "seh_fail": wow64_seh_failures[0] if wow64_seh_failures else None,
            "veh_events": wow64_veh_events,
            "veh_event": wow64_veh_events[0] if wow64_veh_events else None,
            "d3d11_pre_call_stages": wow64_d3d11_pre_call_stages or None,
            "stages": wow64_stages,
        }

    d3d11_minigame_summary: dict[str, Any] | None = None
    if seen_minigame_telemetry:
        minigame_frame_states = _dedup_paired_raw_and_live(minigame_frame_states_round, minigame_frame_states)
        minigame_input_deltas = _dedup_paired_raw_and_live(minigame_input_deltas_round, minigame_input_deltas)
        minigame_pixel_changes = _dedup_paired_items(
            minigame_pixel_changes_round, minigame_pixel_changes, lambda x: x
        )
        minigame_pixel_readbacks = _dedup_paired_items(
            minigame_pixel_readbacks_round, minigame_pixel_readbacks, lambda x: x["raw"]
        )
        minigame_stages = _compute_stage_deltas(
            _dedup_paired_items(
                minigame_stages_round,
                minigame_stages,
                lambda x: (x["stage"], x.get("dt_ms")),
            ),
            group_by_api=False,
        )
        distinct_frame_states = list(dict.fromkeys(minigame_frame_states))
        def _is_zero_hex(v: Any) -> bool:
            return isinstance(v, str) and bool(re.fullmatch(r"0x0+", v.strip().lower()))
        readback_all_zero = bool(
            minigame_pixel_readbacks
            and all(_is_zero_hex(rb.get("bg")) and _is_zero_hex(rb.get("player")) for rb in minigame_pixel_readbacks)
        )
        d3d11_minigame_summary = {
            "minigame_ok": minigame_ok,
            "ready_ok": minigame_ready_ok,
            "input_changed_frame_ok": minigame_input_changed_frame_ok,
            "exit_ok": minigame_exit_ok,
            "ok": bool(
                (minigame_ok or (minigame_ready_ok and minigame_input_changed_frame_ok and minigame_exit_ok))
                and not minigame_fail_markers
            ),
            "ready_ts_s": minigame_ready_ts_s,
            "input_changed_frame_ts_s": minigame_input_changed_frame_ts_s,
            "exit_ts_s": minigame_exit_ts_s,
            "ready_to_input_changed_s": (
                round(minigame_input_changed_frame_ts_s - minigame_ready_ts_s, 3)
                if (minigame_ready_ts_s is not None and minigame_input_changed_frame_ts_s is not None)
                else None
            ),
            "ready_to_exit_s": (
                round(minigame_exit_ts_s - minigame_ready_ts_s, 3)
                if (minigame_ready_ts_s is not None and minigame_exit_ts_s is not None)
                else None
            ),
            "frame_states": minigame_frame_states,
            "distinct_frame_states": len(distinct_frame_states),
            "input_deltas": minigame_input_deltas,
            "pixel_changes": minigame_pixel_changes,
            "pixel_change": any(v == 1 for v in minigame_pixel_changes),
            "pixel_readbacks": minigame_pixel_readbacks,
            "readback_all_zero": readback_all_zero,
            "stages": minigame_stages,
            "frame_diff": minigame_frame_diff,
            "fail_markers": minigame_fail_markers,
        }

    host_mem_summary: dict[str, Any] | None = None
    if host_mem_samples:
        host_mem_summary = {"samples": host_mem_samples}
        mem_avails = [s["mem_available_mib"] for s in host_mem_samples if "mem_available_mib" in s]
        swap_useds = [s["swap_used_mib"] for s in host_mem_samples if "swap_used_mib" in s]
        chrome_rsss = [s["chrome_rss_mib"] for s in host_mem_samples if "chrome_rss_mib" in s]
        if mem_avails:
            host_mem_summary["min_mem_available_mib"] = min(mem_avails)
            host_mem_summary["last_mem_available_mib"] = mem_avails[-1]
        if swap_useds:
            host_mem_summary["peak_swap_used_mib"] = max(swap_useds)
            host_mem_summary["last_swap_used_mib"] = swap_useds[-1]
            if len(swap_useds) >= 2:
                host_mem_summary["first_swap_used_mib"] = swap_useds[0]
                host_mem_summary["swap_used_mib_delta"] = round(swap_useds[-1] - swap_useds[0], 1)
        if chrome_rsss:
            host_mem_summary["peak_chrome_rss_mib"] = max(chrome_rsss)
            host_mem_summary["last_chrome_rss_mib"] = chrome_rsss[-1]
            if len(chrome_rsss) >= 2:
                host_mem_summary["first_chrome_rss_mib"] = chrome_rsss[0]
                host_mem_summary["chrome_rss_delta_mib"] = round(chrome_rsss[-1] - chrome_rsss[0], 1)

    rounds_timing = stages.get("rounds_timing")
    if isinstance(rounds_timing, list) and len(rounds_timing) >= 2:
        r1 = rounds_timing[0]
        r2 = rounds_timing[-1]
        exp_sp = round(r1["explorer_s"] / r2["explorer_s"], 2) if r2["explorer_s"] > 0 else None
        app_sp = round(r1["app_s"] / r2["app_s"], 2) if r2["app_s"] > 0 else None
        stages["round1_vs_round2"] = {
            "r1_explorer_s": r1["explorer_s"],
            "r2_explorer_s": r2["explorer_s"],
            "explorer_s_speedup": exp_sp,
            "r1_app_s": r1["app_s"],
            "r2_app_s": r2["app_s"],
            "app_s_speedup": app_sp,
        }

    code_cache_diag = detect_warm_cache_hydration_timeout(code_cache_stats)
    code_cache_by_round = summarize_code_cache_by_round(code_cache_stats)
    code_cache_rehydration = summarize_code_cache_rehydration(code_cache_stats)
    host_hydrate_stats: dict[str, Any] | None = None
    if isinstance(code_cache_by_round, dict):
        for r_val in code_cache_by_round.values():
            if isinstance(r_val, dict) and isinstance(r_val.get("hostHydrateStats"), dict):
                host_hydrate_stats = dict(r_val["hostHydrateStats"])
    if host_hydrate_stats is None and isinstance(code_cache_summary, dict) and isinstance(code_cache_summary.get("hostHydrateStats"), dict):
        host_hydrate_stats = dict(code_cache_summary["hostHydrateStats"])
    if host_hydrate_stats is None and isinstance(code_cache_stats, dict) and isinstance(code_cache_stats.get("hostHydrateStats"), dict):
        host_hydrate_stats = dict(code_cache_stats["hostHydrateStats"])

    startup_split_summary: dict[str, Any] | None = None
    if seen_startup_split:
        eff_noop_ms = startup_split_noop_ms
        if eff_noop_ms is None:
            eff_noop_ms = split_noop_dt_ms
        if eff_noop_ms is None and split_noop_launch_ts_ms is not None and split_noop_exit_ts_ms is not None:
            eff_noop_ms = split_noop_exit_ts_ms - split_noop_launch_ts_ms
        eff_win_ms = startup_split_win_ms
        if eff_win_ms is None:
            eff_win_ms = split_win_dt_ms
        if eff_win_ms is None and split_win_launch_ts_ms is not None and split_win_exit_ts_ms is not None:
            eff_win_ms = split_win_exit_ts_ms - split_win_launch_ts_ms
        win_overhead_ms = (
            (eff_win_ms - eff_noop_ms) if (eff_win_ms is not None and eff_noop_ms is not None) else None
        )
        noop_entry_from_launch_s = (
            round(split_noop_entry_ts_s - split_noop_launch_ts_s, 3)
            if (split_noop_entry_ts_s is not None and split_noop_launch_ts_s is not None)
            else None
        )
        win_entry_from_launch_s = (
            round(split_win_entry_ts_s - split_win_launch_ts_s, 3)
            if (split_win_entry_ts_s is not None and split_win_launch_ts_s is not None)
            else None
        )
        win_createwin_from_entry_s = (
            round(split_win_createwin_ts_s - split_win_entry_ts_s, 3)
            if (split_win_createwin_ts_s is not None and split_win_entry_ts_s is not None)
            else None
        )
        win_first_msg_from_createwin_s = (
            round(split_win_first_msg_ts_s - split_win_createwin_ts_s, 3)
            if (split_win_first_msg_ts_s is not None and split_win_createwin_ts_s is not None)
            else None
        )
        split_noop_entry_ms = (
            round((split_noop_entry_ts_s - split_noop_launch_ts_s) * 1000)
            if (split_noop_entry_ts_s is not None and split_noop_launch_ts_s is not None)
            else None
        )
        split_win_pre_entry_ms = (
            round((split_win_entry_ts_s - split_win_launch_ts_s) * 1000)
            if (split_win_entry_ts_s is not None and split_win_launch_ts_s is not None)
            else None
        )
        split_win_createwin_ms = (
            round((split_win_createwin_ts_s - split_win_entry_ts_s) * 1000)
            if (split_win_createwin_ts_s is not None and split_win_entry_ts_s is not None)
            else None
        )
        split_win_first_msg_ms = (
            round((split_win_first_msg_ts_s - split_win_createwin_ts_s) * 1000)
            if (split_win_first_msg_ts_s is not None and split_win_createwin_ts_s is not None)
            else None
        )
        win_user32_loaded_from_entry_s = (
            round(split_win_user32_loaded_ts_s - split_win_entry_ts_s, 3)
            if (split_win_user32_loaded_ts_s is not None and split_win_entry_ts_s is not None)
            else None
        )
        win_createwin_from_user32_s = (
            round(split_win_createwin_ts_s - split_win_user32_loaded_ts_s, 3)
            if (split_win_createwin_ts_s is not None and split_win_user32_loaded_ts_s is not None)
            else None
        )
        split_win_user32_loaded_ms = (
            round((split_win_user32_loaded_ts_s - split_win_entry_ts_s) * 1000)
            if (split_win_user32_loaded_ts_s is not None and split_win_entry_ts_s is not None)
            else None
        )
        pre_window_s = (
            round(split_win_createwin_ts_s - split_win_launch_ts_s, 3)
            if (split_win_createwin_ts_s is not None and split_win_launch_ts_s is not None)
            else None
        )
        if not split_win_user32_loaded:
            dst_ps = split_phase_stats["pe_win_pre_createwin"]
            src_ps = split_phase_stats["pe_win_user32_load"]
            dst_ps["sample_hits"] += src_ps["sample_hits"]
            dst_ps["sample_dt_ms"] += src_ps["sample_dt_ms"]
            for mod_k, mod_v in src_ps["sample_by_mod"].items():
                dst_ps["sample_by_mod"][mod_k]["hits"] += mod_v["hits"]
                dst_ps["sample_by_mod"][mod_k]["dt_ms"] += mod_v["dt_ms"]
            dst_ps["slow_sys_count"] += src_ps["slow_sys_count"]
            dst_ps["slow_sys_ms"] += src_ps["slow_sys_ms"]
            for nr_k, nr_v in src_ps["slow_sys_by_nr"].items():
                dst_ps["slow_sys_by_nr"][nr_k] += nr_v
            for smod_k, smod_v in src_ps["slow_sys_by_mod"].items():
                dst_ps["slow_sys_by_mod"][smod_k] += smod_v
            dst_ps["thr_events"] += src_ps["thr_events"]
            dst_ps["thr_tids"].update(src_ps["thr_tids"])
        active_split_phases = (
            STARTUP_SPLIT_PHASES
            if split_win_user32_loaded
            else ("explorer", "pe_noop", "pe_win_pre_createwin", "pe_win_post_createwin")
        )
        interleaved_has_data = any(
            split_phase_stats[p]["sample_hits"] > 0 or split_phase_stats[p]["slow_sys_count"] > 0
            for p in active_split_phases
        )
        phase_attribution_source = "interleaved" if interleaved_has_data else "none"
        if not interleaved_has_data and per_tid_stats:
            phase_attribution_source = "tid_fallback"
            for tid_k, st in per_tid_stats.items():
                target_phase = "explorer" if (explorer_pid is not None and tid_k == explorer_pid) else "pe_win_pre_createwin"
                ps = split_phase_stats[target_phase]
                ps["sample_hits"] += st["sample_hits"]
                ps["sample_dt_ms"] += st["sample_dt_ms"]
                for mod_k, mod_dt in st["sample_by_mod"].items():
                    ps["sample_by_mod"][mod_k]["dt_ms"] += mod_dt
                    ps["sample_by_mod"][mod_k]["hits"] += st["sample_hits_by_mod"].get(mod_k, 0)
                ps["slow_sys_count"] += st["slow_sys_hits"]
                ps["slow_sys_ms"] += st["slow_sys_ms"]
                for nr_k, nr_ms in st["slow_sys_by_nr"].items():
                    ps["slow_sys_by_nr"][nr_k] += nr_ms
                for smod_k, smod_ms in st["slow_sys_by_mod"].items():
                    ps["slow_sys_by_mod"][smod_k] += smod_ms

        explorer_tids: list[str] = []
        child_tids: list[str] = []
        explorer_tid_totals = {"sample_hits": 0, "sample_dt_ms": 0, "slow_sys_count": 0, "slow_sys_ms": 0}
        child_tid_totals = {"sample_hits": 0, "sample_dt_ms": 0, "slow_sys_count": 0, "slow_sys_ms": 0}
        for row in per_tid_breakdown:
            tid_s = str(row["tid"])
            is_exp = explorer_pid is not None and tid_s == explorer_pid
            bucket = explorer_tid_totals if is_exp else child_tid_totals
            (explorer_tids if is_exp else child_tids).append(tid_s)
            bucket["sample_hits"] += row["sample_hits"]
            bucket["sample_dt_ms"] += row["sample_dt_ms"]
            bucket["slow_sys_count"] += row["slow_sys_hits"]
            bucket["slow_sys_ms"] += row["slow_sys_ms"]
        split_tid_breakdown = {
            "explorer_pid": explorer_pid,
            "attribution_source": phase_attribution_source,
            "explorer": {"tids": explorer_tids, **explorer_tid_totals},
            "child": {"tids": child_tids, **child_tid_totals},
            "by_tid": [
                {**row, "role": "explorer" if (explorer_pid is not None and str(row["tid"]) == explorer_pid) else "child"}
                for row in per_tid_breakdown
            ],
        }
        phase_breakdown: dict[str, dict[str, Any]] = {}
        for phase in active_split_phases:
            ps = split_phase_stats[phase]
            top_sample_mods = [
                {"module": mod, "hits": v["hits"], "dt_ms": v["dt_ms"]}
                for mod, v in sorted(ps["sample_by_mod"].items(), key=lambda kv: (-kv[1]["dt_ms"], -kv[1]["hits"], kv[0]))[:5]
            ]
            top_slow_mods = [
                {"module": mod, "ms": ms}
                for mod, ms in sorted(ps["slow_sys_by_mod"].items(), key=lambda kv: (-kv[1], kv[0]))[:5]
            ]
            sorted_tids = sorted(ps["thr_tids"], key=lambda t: (0, int(t)) if t.isdigit() else (1, t))
            phase_breakdown[phase] = {
                "sample": {
                    "hits": ps["sample_hits"],
                    "dt_ms": ps["sample_dt_ms"],
                    "top_modules": top_sample_mods,
                },
                "slow_sys": {
                    "count": ps["slow_sys_count"],
                    "total_ms": ps["slow_sys_ms"],
                    "by_sys": dict(sorted(ps["slow_sys_by_nr"].items(), key=lambda kv: (-kv[1], kv[0]))),
                    "top_modules": top_slow_mods,
                },
                "thr": {
                    "events": ps["thr_events"],
                    "tid_count": len(sorted_tids),
                    "unique_tids": sorted_tids,
                },
            }
        if "pe_win_window_create" in phase_breakdown:
            phase_breakdown["pe_win_post_user32"] = phase_breakdown["pe_win_window_create"]
        def _build_split_interval_summary(p_data: dict[str, Any] | None) -> dict[str, Any]:
            p_data = p_data or {}
            sm = p_data.get("sample") or {}
            ss = p_data.get("slow_sys") or {}
            by_sys = ss.get("by_sys") or {}
            return {
                "sample_hits": int(sm.get("hits") or 0),
                "total_sample_dt_ms": int(sm.get("dt_ms") or 0),
                "top_modules": list(sm.get("top_modules") or []),
                "slow_sys_count": int(ss.get("count") or 0),
                "total_slow_sys_ms": int(ss.get("total_ms") or 0),
                "top_slow_syscalls": [
                    {
                        "sys": str(sys_nr),
                        "name": syscall_name(str(sys_nr)),
                        "ms": int(ms),
                    }
                    for sys_nr, ms in list(by_sys.items())[:5]
                ],
            }
        user32_vs_window_create = (
            {
                "pe_win_user32_load": _build_split_interval_summary(phase_breakdown.get("pe_win_user32_load")),
                "pe_win_window_create": _build_split_interval_summary(phase_breakdown.get("pe_win_window_create")),
            }
            if ("pe_win_user32_load" in phase_breakdown or "pe_win_window_create" in phase_breakdown)
            else None
        )
        app_sample_warning = (
            f"WARNING: 0 [APP] samples collected (explorer had {explorer_sample_hits} samples)"
            if (app_sample_hits == 0 and explorer_sample_hits > 0)
            else None
        )
        code_cache_xref: dict[str, Any] = {}
        if isinstance(code_cache_by_round, dict):
            for r_key, r_val in code_cache_by_round.items():
                if isinstance(r_val, dict):
                    code_cache_xref[r_key] = {
                        "hits": r_val.get("hits", 0),
                        "misses": r_val.get("misses", 0),
                        "totalCompileMs": r_val.get("totalCompileMs", 0.0),
                        "lazyMaterializations": r_val.get("lazyMaterializations", 0),
                        "lazyMaterializeMs": r_val.get("lazyMaterializeMs", 0.0),
                        "hydratedEntries": r_val.get("hydratedEntries", 0),
                        "hydratedMs": r_val.get("hydratedMs", 0.0),
                    }
        split_win_stages = _dedup_paired_items(
            split_win_stages_round,
            split_win_stages,
            lambda x: (x.get("round"), x["stage"], x.get("dt_ms"), x.get("total_ms")),
        )
        split_win_stages_dt_ms = {
            s["stage"]: s["dt_ms"]
            for s in split_win_stages
            if s.get("dt_ms") is not None
        }
        win_stages_by_round: dict[int, dict[str, dict[str, Any]]] = {}
        stage_order: list[str] = []
        for s in split_win_stages:
            r_no = int(s.get("round") or 1)
            st_n = s["stage"]
            if st_n not in stage_order:
                stage_order.append(st_n)
            win_stages_by_round.setdefault(r_no, {})[st_n] = {
                "dt_ms": s.get("dt_ms"),
                "total_ms": s.get("total_ms"),
            }
        win_stages_r1_vs_r2 = _build_stage_r1_vs_r2(
            win_stages_by_round,
            ("load_user32", "register_class", "create_window", "first_msg", "before_exit"),
            stage_order,
        )
        startup_split_summary = {
            "ok": startup_split_ok,
            "ts_ms": startup_split_ts_ms,
            "noop_ms": eff_noop_ms,
            "win_ms": eff_win_ms,
            "win_overhead_ms": win_overhead_ms,
            "noop_launch_ts_ms": split_noop_launch_ts_ms,
            "noop_entry": split_noop_entry,
            "noop_exit_status": split_noop_exit_status,
            "noop_exit_ts_ms": split_noop_exit_ts_ms,
            "noop_dt_ms": split_noop_dt_ms,
            "win_launch_ts_ms": split_win_launch_ts_ms,
            "win_entry": split_win_entry,
            "win_user32_loaded": split_win_user32_loaded,
            "win_createwin_ok": split_win_createwin_ok,
            "win_first_msg_ok": split_win_first_msg_ok,
            "win_exit_status": split_win_exit_status,
            "win_exit_ts_ms": split_win_exit_ts_ms,
            "win_dt_ms": split_win_dt_ms,
            "split_win_teardown_ms": split_win_teardown_ms,
            "teardown_ms": split_win_teardown_ms,
            "win_stages": split_win_stages or None,
            "win_stages_dt_ms": split_win_stages_dt_ms or None,
            "win_stages_by_round": {str(k): v for k, v in win_stages_by_round.items()} if win_stages_by_round else None,
            "win_stages_r1_vs_r2": win_stages_r1_vs_r2 or None,
            "noop_entry_from_launch_s": noop_entry_from_launch_s,
            "win_entry_from_launch_s": win_entry_from_launch_s,
            "win_user32_loaded_from_entry_s": win_user32_loaded_from_entry_s,
            "win_createwin_from_user32_s": win_createwin_from_user32_s,
            "win_createwin_from_entry_s": win_createwin_from_entry_s,
            "win_first_msg_from_createwin_s": win_first_msg_from_createwin_s,
            "split_noop_entry_ms": split_noop_entry_ms,
            "split_win_pre_entry_ms": split_win_pre_entry_ms,
            "split_win_user32_loaded_ms": split_win_user32_loaded_ms,
            "split_win_createwin_ms": split_win_createwin_ms,
            "split_win_first_msg_ms": split_win_first_msg_ms,
            "pre_window_s": pre_window_s,
            "fail_markers": split_fail_markers,
            "phase_breakdown": phase_breakdown,
            "user32_vs_window_create": user32_vs_window_create,
            "tid_breakdown": split_tid_breakdown,
            "app_sample_hits": app_sample_hits,
            "explorer_sample_hits": explorer_sample_hits,
            "app_sample_warning": app_sample_warning,
            "code_cache_by_round": code_cache_xref or None,
        }

    wine_syscall_faults = _dedup_paired_items(
        wine_syscall_faults_round,
        wine_syscall_faults,
        lambda x: (x["tid"], x["code"], x["addr"], x["ip"], x.get("info1")),
    )

    wine_diag_summary: dict[str, Any] | None = None
    if (
        wine_loaded_dlls
        or wine_first_error is not None
        or wine_last_trace is not None
        or wow64_fail_markers
        or trace_font_lines > 0
        or dxvk_info_lines
        or dxvk_err_lines
        or wine_process_count > 0
        or vk_create_device_lines
        or nt_terminate_process_lines
        or wine_syscall_faults
    ):
        if wine_first_error is None and wow64_fail_markers:
            wine_first_error = wow64_fail_markers[0]
        wine_diag_summary = {
            "loaded_dlls": wine_loaded_dlls,
            "loaded_dll_count": len(wine_loaded_dlls),
            "first_error": wine_first_error,
            "error_count": wine_diag_error_count,
            "seh_count": wine_seh_count,
            "vulkan_count": wine_vulkan_count,
            "process_count": wine_process_count,
            "dxvk_info_count": len(dxvk_info_lines),
            "dxvk_err_count": len(dxvk_err_lines),
            "dxvk_d3d11_lines": dxvk_d3d11_lines,
            "dxvk_err_lines": dxvk_err_lines,
            "seh_lines": wine_seh_lines,
            "handle_syscall_faults": wine_syscall_faults,
            "handle_syscall_fault": wine_syscall_faults[0] if wine_syscall_faults else None,
            "vulkan_lines": wine_vulkan_lines,
            "process_lines": wine_process_lines,
            "vk_create_device_lines": vk_create_device_lines,
            "nt_terminate_process_lines": nt_terminate_process_lines,
            "fail_markers": wow64_fail_markers,
            "last_trace": wine_last_trace,
            "font_stats": (
                {
                    "trace_font_lines": trace_font_lines,
                    "unix_face_create_total": unix_face_create_total,
                    "unix_face_create_unique": len(unix_face_create_unique_set),
                    "add_unix_face_count": add_unix_face_count,
                    "glyph_metrics_count": glyph_metrics_count,
                    "top_font_dirs": [
                        {"dir": d, "count": c}
                        for d, c in sorted(font_dir_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:10]
                    ],
                }
                if trace_font_lines > 0
                else None
            ),
        }

    app_phase_intervals_summary: dict[str, Any] | None = None
    scoped_app_events = app_phase_user32_events if seen_user32_load_scope else app_phase_all_events
    if len(scoped_app_events) >= 2:
        raw_intervals: list[dict[str, Any]] = []
        for prev_ev, curr_ev in zip(scoped_app_events, scoped_app_events[1:]):
            dt_s = round(curr_ev["ts_s"] - prev_ev["ts_s"], 3)
            dt_ms = round((curr_ev["ts_s"] - prev_ev["ts_s"]) * 1000)
            raw_intervals.append(
                {
                    "dt_ms": dt_ms,
                    "dt_s": dt_s,
                    "start_ts_s": prev_ev["ts_s"],
                    "end_ts_s": curr_ev["ts_s"],
                    "from_category": prev_ev["category"],
                    "to_category": curr_ev["category"],
                    "from_event": prev_ev["label"],
                    "to_event": curr_ev["label"],
                }
            )
        top10_intervals = sorted(raw_intervals, key=lambda iv: (-iv["dt_ms"], iv["start_ts_s"]))[:10]
        app_phase_intervals_summary = {
            "scope": "user32_load" if seen_user32_load_scope else "all_app",
            "event_count": len(scoped_app_events),
            "interval_count": len(raw_intervals),
            "total_dt_ms": round((scoped_app_events[-1]["ts_s"] - scoped_app_events[0]["ts_s"]) * 1000),
            "top10": top10_intervals,
        }

    launcher_overhead_summary: dict[str, Any] | None = None
    if launcher_raw:
        lo_procs: dict[str, dict[str, Any]] = {}
        for comm_k, lr in launcher_raw.items():
            ts_list = lr["timestamps"]
            first_t = min(ts_list) if ts_list else None
            last_t = max(ts_list) if ts_list else None
            span_s = round(last_t - first_t, 3) if (first_t is not None and last_t is not None and len(ts_list) >= 2) else None
            exp_el = max(lr["explicit_elapsed"]) if lr["explicit_elapsed"] else None
            eff_el = max(v for v in (span_s, exp_el) if v is not None) if (span_s is not None or exp_el is not None) else None
            lo_procs[comm_k] = {
                "pids": sorted(lr["pids"]),
                "samples": lr["samples"],
                "max_stime": max(lr["stimes"]) if lr["stimes"] else None,
                "first_t_s": first_t,
                "last_t_s": last_t,
                "elapsed_s": eff_el,
            }
        launcher_overhead_summary = {
            "processes": lo_procs,
            "total_max_stime": sum(v["max_stime"] or 0 for v in lo_procs.values()),
            "max_elapsed_s": max((v["elapsed_s"] for v in lo_procs.values() if v.get("elapsed_s") is not None), default=None),
            **lo_procs,
        }

    vulkan_readback_summary: dict[str, Any] | None = None
    if vk_readback_ok or vk_readback_mismatch:
        vulkan_readback_summary = {
            "ok": bool(vk_readback_ok and not vk_readback_mismatch),
            "coherent_ok": vk_readback_ok,
            "mismatch": vk_readback_mismatch,
            "ts_s": vk_readback_ts_s,
            "lines": vk_readback_lines,
        }
    wow64_child_summary: dict[str, Any] | None = None
    if wow64_child_liveness:
        total_d_stime = sum(r["d_stime"] for r in wow64_child_liveness)
        cpu_bound_cnt = sum(1 for r in wow64_child_liveness if r["st"] == "R" and r["d_stime"] > 0)
        blocked_cnt = sum(1 for r in wow64_child_liveness if r["st"] == "S" and r["d_stime"] == 0)
        overall_cls = "CPU_BOUND" if cpu_bound_cnt > blocked_cnt else ("BLOCKED" if blocked_cnt > 0 else "MIXED")
        wow64_child_summary = {
            "sample_count": len(wow64_child_liveness),
            "total_d_stime": total_d_stime,
            "cpu_bound_count": cpu_bound_cnt,
            "blocked_count": blocked_cnt,
            "classification": overall_cls,
        }

    split_proc_samples = _dedup_paired_items(
        split_proc_samples_round,
        split_proc_samples,
        lambda x: (x.get("ts_s"), x.get("pid"), x.get("comm"), x.get("wchan"), x.get("fd0")),
    )

    def _summarize_split_proc_scope(
        rows: list[dict[str, Any]],
        duration_ms: int | None = None,
    ) -> dict[str, Any]:
        total_cnt = len(rows)
        by_comm: dict[str, list[dict[str, Any]]] = defaultdict(list)
        for r in rows:
            pname = r.get("comm") or (f"pid:{r['pid']}" if r.get("pid") is not None else "unknown")
            by_comm[pname].append(r)
        proc_map: dict[str, dict[str, Any]] = {}
        sorted_comms = sorted(by_comm.items(), key=lambda kv: (-len(kv[1]), kv[0]))
        for pname, prows in sorted_comms:
            cnt = len(prows)
            ts_vals = [float(r["ts_s"]) for r in prows if r.get("ts_s") is not None]
            wchan_counts: dict[str, int] = defaultdict(int)
            for r in prows:
                if r.get("wchan"):
                    wchan_counts[str(r["wchan"])] += 1
            pids = sorted({int(r["pid"]) for r in prows if r.get("pid") is not None})
            proc_map[pname] = {
                "sample_count": cnt,
                "share_pct": round(100.0 * cnt / total_cnt, 1) if total_cnt > 0 else 0.0,
                "estimated_ms": round(duration_ms * cnt / total_cnt) if (duration_ms is not None and total_cnt > 0) else None,
                "pids": pids,
                "first_ts_s": min(ts_vals) if ts_vals else None,
                "last_ts_s": max(ts_vals) if ts_vals else None,
                "span_s": round(max(ts_vals) - min(ts_vals), 3) if len(ts_vals) >= 2 else 0.0,
                "top_wchans": [
                    {"wchan": w, "count": c}
                    for w, c in sorted(wchan_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:5]
                ],
            }
        return {
            "sample_count": total_cnt,
            "duration_ms": duration_ms,
            "dominant_process": sorted_comms[0][0] if sorted_comms else None,
            "by_process": proc_map,
        }

    split_proc_attribution: dict[str, Any] | None = None
    if split_proc_samples:
        user32_dur_ms = (
            round((split_win_user32_loaded_ts_s - split_win_entry_ts_s) * 1000)
            if (split_win_user32_loaded_ts_s is not None and split_win_entry_ts_s is not None)
            else None
        )
        teardown_end_s: float | None = None
        if split_win_exit_ts_ms is not None:
            teardown_end_s = split_win_exit_ts_ms / 1000.0
        else:
            td_ts = [float(r["ts_s"]) for r in split_proc_samples if r.get("phase") == "teardown" and r.get("ts_s") is not None]
            if td_ts:
                teardown_end_s = max(td_ts)
        teardown_dur_ms = (
            round((teardown_end_s - split_win_first_msg_ts_s) * 1000)
            if (teardown_end_s is not None and split_win_first_msg_ts_s is not None and teardown_end_s >= split_win_first_msg_ts_s)
            else None
        )
        overall_scope = _summarize_split_proc_scope(split_proc_samples)
        phase_groups: dict[str, list[dict[str, Any]]] = defaultdict(list)
        for r in split_proc_samples:
            ph = r.get("phase") or "unclassified"
            phase_groups[ph].append(r)
        by_phase: dict[str, Any] = {}
        for ph, ph_rows in phase_groups.items():
            ph_dur = user32_dur_ms if ph == "user32_load" else (teardown_dur_ms if ph == "teardown" else None)
            by_phase[ph] = _summarize_split_proc_scope(ph_rows, duration_ms=ph_dur)
        split_proc_attribution = {
            "total_samples": overall_scope["sample_count"],
            "dominant_process": overall_scope["dominant_process"],
            "user32_load_dominant": by_phase["user32_load"]["dominant_process"] if "user32_load" in by_phase else None,
            "teardown_dominant": by_phase["teardown"]["dominant_process"] if "teardown" in by_phase else None,
            "by_process": overall_scope["by_process"],
            "by_phase": by_phase,
        }

    app_rc = stages.get("app_exit_code")
    guest_sig: int | None = None
    if isinstance(app_rc, int) and app_rc < 0:
        guest_sig = -app_rc
    elif isinstance(app_rc, int) and app_rc > 128:
        guest_sig = app_rc - 128

    guest_oom_summary: dict[str, Any] | None = None
    if (
        guest_sig is not None
        or guest_oom_lines
        or guest_kmsg_oom_lines
        or guest_killed_procs
        or guest_mem_available_kb
        or guest_mem_total_kb is not None
        or baseline_mem_available_kb is not None
        or baseline_mem_total_kb is not None
    ):
        oom_detected = bool(guest_oom_lines or guest_kmsg_oom_lines or guest_killed_procs)
        if guest_sig == 9:
            if oom_detected:
                oom_cls = "OOM_SIGKILL"
            elif seen_runner_timeout:
                oom_cls = "TIMEOUT_SIGKILL"
            else:
                oom_cls = "SIGKILL_NO_TIMEOUT"
        elif guest_sig is not None:
            oom_cls = f"SIGNAL_{guest_sig}"
        elif oom_detected:
            oom_cls = "OOM_DETECTED"
        else:
            oom_cls = "MEMINFO_ONLY"
        exit_avail_kb = guest_mem_available_kb[-1] if guest_mem_available_kb else None
        avail_delta_kb = (
            exit_avail_kb - baseline_mem_available_kb
            if (exit_avail_kb is not None and baseline_mem_available_kb is not None)
            else None
        )
        guest_oom_summary = {
            "app_exit_code": app_rc,
            "signal": guest_sig,
            "classification": oom_cls,
            "runner_timeout": seen_runner_timeout,
            "oom_detected": oom_detected,
            "oom_lines": guest_oom_lines,
            "kmsg_oom_lines": guest_kmsg_oom_lines,
            "killed_processes": guest_killed_procs,
            "mem_total_kb": guest_mem_total_kb if guest_mem_total_kb is not None else baseline_mem_total_kb,
            "baseline_mem_total_kb": baseline_mem_total_kb,
            "baseline_mem_available_kb": baseline_mem_available_kb,
            "exit_mem_available_kb": exit_avail_kb,
            "mem_available_delta_kb": avail_delta_kb,
            "min_mem_available_kb": min(guest_mem_available_kb) if guest_mem_available_kb else None,
            "last_mem_available_kb": exit_avail_kb,
        }

    gpu_errors_counts: dict[str, int] = defaultdict(int)
    for ge_msg in _dedup_paired_raw_and_live(gpu_errors_raw_lines, gpu_errors_live_lines):
        gpu_errors_counts[ge_msg] += 1
    gpu_error_total = sum(gpu_errors_counts.values())
    gpu_errors_summary = (
        {
            "total_count": gpu_error_total,
            "unique_count": len(gpu_errors_counts),
            "errors": [
                {"message": msg, "count": cnt}
                for msg, cnt in sorted(gpu_errors_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:50]
            ],
        }
        if gpu_error_total > 0
        else None
    )
    gpu_trace_lines = _dedup_paired_raw_and_live(gpu_trace_raw_lines, gpu_trace_live_lines)
    gpu_trace_summary_obj = summarize_gpu_trace_lines(gpu_trace_lines)
    gpu_present_pixel_samples: list[dict[str, Any]] = []
    for px_raw in _dedup_paired_raw_and_live(gpu_present_px_raw_lines, gpu_present_px_live_lines):
        try:
            gpx = json.loads(px_raw)
            if isinstance(gpx, dict):
                gpu_present_pixel_samples.append(gpx)
        except json.JSONDecodeError:
            pass
    eff_canvas_non_zero = acc_canvas_non_zero
    if eff_canvas_non_zero is None and canvas_live_samples:
        nz_vals = [int(c["nonZero"]) for c in canvas_live_samples if isinstance(c, dict) and c.get("nonZero") is not None]
        if nz_vals:
            eff_canvas_non_zero = max(nz_vals)
    black_frame_diag = build_black_frame_diagnosis(
        gpu_backend,
        gpu_errors_summary,
        gpu_trace_summary_obj,
        gpu_present_pixel_samples or None,
        eff_canvas_non_zero,
    )

    explorer_stages_summary: dict[str, Any] | None = None
    if (
        stages["xwayland_s"] is not None
        or wineserver_info.get("elapsed_s") is not None
        or stages["explorer_s"] is not None
        or explorer_stage_dt_ms
        or any(
            x is not None
            for x in (
                xwayland_ready_ts_s,
                wineserver_ready_ts_s,
                explorer_rpcss_ts_s,
                explorer_display_settings_ts_s,
                explorer_work_area_ts_s,
                explorer_desktop_loop_ts_s,
                explorer_ready_ts_s,
            )
        )
    ):
        def _diff_s(a: float | None, b: float | None) -> float | None:
            return round(b - a, 3) if (a is not None and b is not None) else None

        def _stage_ts_or_rel(ts_val: float | None, st_key: str) -> float | None:
            if ts_val is not None:
                return ts_val
            if st_key in explorer_stage_dt_ms:
                base = wineserver_ready_ts_s if wineserver_ready_ts_s is not None else 0.0
                return round(base + explorer_stage_dt_ms[st_key] / 1000.0, 3)
            return None

        eff_rpcss_ts = _stage_ts_or_rel(explorer_rpcss_ts_s, "rpcss")
        eff_disp_ts = _stage_ts_or_rel(explorer_display_settings_ts_s, "display_settings")
        eff_wa_ts = _stage_ts_or_rel(explorer_work_area_ts_s, "work_area")
        eff_dl_ts = _stage_ts_or_rel(explorer_desktop_loop_ts_s, "desktop_loop")
        eff_ready_ts = _stage_ts_or_rel(explorer_ready_ts_s, "ready")

        xw_to_ws = _diff_s(xwayland_ready_ts_s, wineserver_ready_ts_s)
        if xw_to_ws is None:
            xw_to_ws = wineserver_info.get("elapsed_s")
        ws_to_exp = _diff_s(wineserver_ready_ts_s, explorer_ready_ts_s)
        if ws_to_exp is None and "ready" in explorer_stage_dt_ms:
            ws_to_exp = round(explorer_stage_dt_ms["ready"] / 1000.0, 3)
        if ws_to_exp is None:
            ws_to_exp = stages["explorer_s"]

        ws_to_rpcss = _diff_s(wineserver_ready_ts_s, explorer_rpcss_ts_s)
        if ws_to_rpcss is None and "rpcss" in explorer_stage_dt_ms:
            ws_to_rpcss = round(explorer_stage_dt_ms["rpcss"] / 1000.0, 3)
        rpcss_to_disp = _diff_s(explorer_rpcss_ts_s, explorer_display_settings_ts_s)
        if rpcss_to_disp is None and "rpcss" in explorer_stage_dt_ms and "display_settings" in explorer_stage_dt_ms:
            rpcss_to_disp = round((explorer_stage_dt_ms["display_settings"] - explorer_stage_dt_ms["rpcss"]) / 1000.0, 3)
        disp_to_wa = _diff_s(explorer_display_settings_ts_s, explorer_work_area_ts_s)
        if disp_to_wa is None and "display_settings" in explorer_stage_dt_ms and "work_area" in explorer_stage_dt_ms:
            disp_to_wa = round((explorer_stage_dt_ms["work_area"] - explorer_stage_dt_ms["display_settings"]) / 1000.0, 3)
        wa_to_dl = _diff_s(explorer_work_area_ts_s, explorer_desktop_loop_ts_s)
        if wa_to_dl is None and "work_area" in explorer_stage_dt_ms and "desktop_loop" in explorer_stage_dt_ms:
            wa_to_dl = round((explorer_stage_dt_ms["desktop_loop"] - explorer_stage_dt_ms["work_area"]) / 1000.0, 3)
        disp_to_dl = _diff_s(explorer_display_settings_ts_s, explorer_desktop_loop_ts_s)
        if disp_to_dl is None and "display_settings" in explorer_stage_dt_ms and "desktop_loop" in explorer_stage_dt_ms:
            disp_to_dl = round((explorer_stage_dt_ms["desktop_loop"] - explorer_stage_dt_ms["display_settings"]) / 1000.0, 3)
        dl_to_ready = _diff_s(explorer_desktop_loop_ts_s, explorer_ready_ts_s)
        if dl_to_ready is None and "desktop_loop" in explorer_stage_dt_ms and "ready" in explorer_stage_dt_ms:
            dl_to_ready = round((explorer_stage_dt_ms["ready"] - explorer_stage_dt_ms["desktop_loop"]) / 1000.0, 3)
        eff_exp_s = first_explorer_s if first_explorer_s is not None else stages["explorer_s"]
        if dl_to_ready is None and "desktop_loop" in explorer_stage_dt_ms and eff_exp_s is not None:
            dl_to_ready = round(eff_exp_s - explorer_stage_dt_ms["desktop_loop"] / 1000.0, 3)

        explorer_stages_r1_vs_r2 = _build_stage_r1_vs_r2(
            explorer_stage_dt_ms_by_round,
            EXPLORER_STAGE_ORDER,
        )

        explorer_stages_summary = {
            "xwayland_s": stages["xwayland_s"],
            "wineserver_s": wineserver_info.get("elapsed_s"),
            "explorer_s": stages["explorer_s"],
            "explorer_reason": explorer_ready_reason,
            "stage_dt_ms": explorer_stage_dt_ms or None,
            "stage_dt_ms_by_round": explorer_stage_dt_ms_by_round or None,
            "intervals_ms": _build_explorer_stage_intervals(explorer_stage_dt_ms),
            "intervals_ms_by_round": _build_explorer_stage_intervals_by_round(explorer_stage_dt_ms_by_round),
            "r1_vs_r2": explorer_stages_r1_vs_r2 or None,
            "timestamps_s": {
                "xwayland": xwayland_ready_ts_s,
                "wineserver": wineserver_ready_ts_s,
                "explorer_rpcss": eff_rpcss_ts,
                "display_settings": eff_disp_ts,
                "work_area": eff_wa_ts,
                "desktop_loop": eff_dl_ts,
                "explorer_ready": eff_ready_ts,
            },
            "deltas_s": {
                "xwayland_to_wineserver": xw_to_ws,
                "wineserver_to_rpcss": ws_to_rpcss,
                "rpcss_to_display_settings": rpcss_to_disp,
                "display_settings_to_work_area": disp_to_wa,
                "work_area_to_desktop_loop": wa_to_dl,
                "display_settings_to_desktop_loop": disp_to_dl,
                "desktop_loop_to_explorer_ready": dl_to_ready,
                "wineserver_to_explorer_ready": ws_to_exp,
            },
        }

    dxvk_map_fail_lines = _dedup_paired_raw_and_live(dxvk_map_fail_lines_round, dxvk_map_fail_lines)
    ptr32_overflow_lines = _dedup_paired_raw_and_live(ptr32_overflow_lines_round, ptr32_overflow_lines)
    fex_vk_map_lines = _dedup_paired_raw_and_live(fex_vk_map_lines_round, fex_vk_map_lines)
    vk_map_32bit_overflow = bool(ptr32_overflow_lines or dxvk_map_fail_lines)
    vk_map_diag_summary: dict[str, Any] | None = None
    if dxvk_map_fail_lines or ptr32_overflow_lines or fex_vk_map_lines:
        vk_map_diag_summary = {
            "vk_map_32bit_overflow": vk_map_32bit_overflow,
            "classification": "vk_map_32bit_overflow" if vk_map_32bit_overflow else "ok",
            "dxvk_map_fail_count": len(dxvk_map_fail_lines),
            "ptr32_overflow_count": len(ptr32_overflow_lines),
            "fex_vk_map_count": len(fex_vk_map_lines),
            "dxvk_map_fail_lines": dxvk_map_fail_lines[:20],
            "ptr32_overflow_lines": ptr32_overflow_lines[:20],
            "fex_vk_map_lines": fex_vk_map_lines[:20],
        }

    startup_split_rounds = _dedup_paired_items(
        startup_split_rounds_round,
        startup_split_rounds,
        lambda x: (x.get("ts_ms"), x.get("noop_ms"), x.get("win_ms")),
    )
    round1_to_round2_speedup = _build_round1_to_round2_speedup(
        stages,
        startup_split_rounds,
        code_cache_by_round,
    )

    return {
        "stages": stages,
        "round1_to_round2_speedup": round1_to_round2_speedup,
        "explorer_stages": explorer_stages_summary,
        "profile_bottlenecks": _build_profile_bottlenecks(
            sample_list,
            sum(v["hits"] for v in sample_list),
            total_slow_sys_ms,
            slow_sys_by_nr_list,
            explorer_stages_summary,
            sample_syscall_dense_windows,
            total_mmap_eexist,
        ),
        "milestones": milestones,
        "slow_sys": {
            "total_ms": total_slow_sys_ms,
            "by_sys_module": slow_sys_list,
            "by_tid_sys_mod": slow_sys_by_tid_sys_mod,
            "by_nr": slow_sys_by_nr_list,
            "by_sys": dict(sorted(slow_by_sys.items(), key=lambda kv: (-kv[1], kv[0]))),
            "by_module": dict(sorted(slow_by_mod.items(), key=lambda kv: (-kv[1], kv[0]))),
        },
        "slow_sys_by_nr": slow_sys_by_nr_list,
        "spin_sys": {
            "total_hits": sum(v["hits"] for v in spin_list),
            "by_module": spin_list,
        },
        "sample": {
            "total_hits": sum(v["hits"] for v in sample_list),
            "total_dt_ms": sum(v["dt_ms"] for v in sample_list),
            "by_module": sample_list,
            "top5": sample_top5,
            **(
                {
                    "by_sys": [
                        {"sys": s, "name": syscall_name(s), "hits": cnt}
                        for s, cnt in sorted(sample_sys_hits.items(), key=lambda kv: (-kv[1], kv[0]))
                    ]
                }
                if sample_sys_hits
                else {}
            ),
            **(
                {
                    "syscall_dense_windows": sorted(
                        sample_syscall_dense_windows,
                        key=lambda w: (-w["dt_ms"], -w["sys_delta"], w["tid"]),
                    ),
                    "syscall_dense_summary": {
                        "window_count": len(sample_syscall_dense_windows),
                        "total_dt_ms": sum(w["dt_ms"] for w in sample_syscall_dense_windows),
                        "total_steps_delta": sum(w["steps_delta"] for w in sample_syscall_dense_windows),
                        "total_sys_delta": sum(w["sys_delta"] for w in sample_syscall_dense_windows),
                        "avg_ms_per_sys": round(
                            sum(w["dt_ms"] for w in sample_syscall_dense_windows)
                            / sum(w["sys_delta"] for w in sample_syscall_dense_windows),
                            2,
                        ),
                    },
                }
                if sample_syscall_dense_windows
                else {}
            ),
        },
        "mmap": {
            "total_events": total_mmap_events,
            "total_eexist_retries": total_mmap_eexist,
            "eexist_by_tid": mmap_tid_list,
            "eexist_by_module": mmap_mod_list,
        },
        "per_tid_breakdown": per_tid_breakdown,
        "gpu": {
            "gpu_presents": gpu_presents,
            "uncapturederror_count": uncaptured_errors,
            "wgsl_gpu_warning_count": wgsl_gpu_warnings,
        },
        "wineserver": wineserver_info,
        "wineserver_ready_ms": wineserver_info.get("ready_ms"),
        "wineserver_mode": wineserver_mode,
        "chrome_low_mem": chrome_low_mem,
        "code_cache_stats": code_cache_stats,
        "code_cache_summary": code_cache_summary,
        "code_cache_saturation": code_cache_saturation,
        "code_cache_by_round": code_cache_by_round,
        "code_cache_rehydration": code_cache_rehydration,
        "code_cache_diagnostics": code_cache_diag,
        "host_hydrate_stats": host_hydrate_stats,
        "host_mem": host_mem_summary,
        "audio_probe": audio_probe_summary,
        "input_probe": input_probe_summary,
        "wow64_probe": wow64_probe_summary,
        "wow64_stages": wow64_stage_timings or None,
        "wow64_d3d_stage": wow64_d3d_stage,
        "d3d11_minigame": d3d11_minigame_summary,
        "minigame": d3d11_minigame_summary,
        "canvas_live_samples": canvas_live_samples or None,
        "gpu_backend": gpu_backend,
        "gpu_trace_summary": gpu_trace_summary_obj,
        "wow64_child_liveness": wow64_child_liveness or None,
        "wow64_child_summary": wow64_child_summary,
        "vulkan_readback": vulkan_readback_summary,
        "split_proc_samples": split_proc_samples or None,
        "split_proc_attribution": split_proc_attribution,
        "guest_oom": guest_oom_summary,
        "vk_map_32bit_overflow": vk_map_32bit_overflow,
        "vk_map_diag": vk_map_diag_summary,
        "gpu_present_pixel_samples": gpu_present_pixel_samples or None,
        "black_frame_diagnosis": black_frame_diag,
        "gpu_errors": gpu_errors_summary,
        "sigmask": (
            {
                "processes": sigmask_processes,
                "lazy_skipped": sigmask_lazy_skipped,
                "strict_applied": sigmask_strict_applied,
                "lazy_applied": sigmask_lazy_applied,
                "flushes": sigmask_flushes,
                "uncovered_bits": f"0x{sigmask_uncovered_mask:x}",
                "skip_rate_pct": round(
                    100.0 * sigmask_lazy_skipped / (sigmask_lazy_skipped + sigmask_strict_applied + sigmask_lazy_applied),
                    2,
                )
                if (sigmask_lazy_skipped + sigmask_strict_applied + sigmask_lazy_applied) > 0
                else 0.0,
            }
            if sigmask_processes > 0
            else None
        ),
        "startup_split": startup_split_summary,
        "watchdog_procs": watchdog_procs,
        "launcher_overhead": launcher_overhead_summary,
        "wine_diag": wine_diag_summary,
        "app_phase_intervals": app_phase_intervals_summary,
        "wasm_trap_count": wasm_trap_count,
        "wasm_traps": wasm_trap_frames,
        "jit_trap_count": jit_trap_count,
        "jit_traps": jit_traps,
        "x_error_count": len(x_errors),
        "x_errors": x_errors,
        "wine_errors": wine_errors,
        "wasm_errors": wasm_errors,
        "xwayland_errors": xwayland_errors,
        "x_error_warning": (
            {
                "x_error": True,
                "count": len(x_errors),
                "bad_window": any("BadWindow" in str(e.get("error") or "") for e in x_errors),
                "message": (
                    f"X Error detected: count={len(x_errors)}, "
                    f"first={x_errors[0].get('error')} "
                    f"(opcode={x_errors[0].get('major_opcode')}, resource={x_errors[0].get('resource_id')})"
                ),
            }
            if x_errors
            else None
        ),
        "wayland_input": (
            {
                "poll_calls": wl_poll_calls,
                "poll_nonzero_calls": wl_poll_nonzero_calls,
                "poll_events": wl_poll_events,
                "poll_events_returned": wl_poll_events_returned,
                "forward_key": wl_forward_key,
                "forward_motion": wl_forward_motion,
                "forward_button": wl_forward_button,
                "add_listener_seat": wl_add_listener_seat,
                "add_listener_keyboard": wl_add_listener_keyboard,
                "add_listener_pointer": wl_add_listener_pointer,
                "sids": sorted(wl_sids),
            }
            if wl_seen
            else None
        ),
    }


def _safe_num(val: Any) -> int | float | None:
    if isinstance(val, bool) or val is None:
        return None
    if isinstance(val, (int, float)):
        return val
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return None
        try:
            return int(s)
        except ValueError:
            try:
                return float(s)
            except ValueError:
                return None
    return None


def _extract_numeric_kv(kv: dict[str, Any] | None, summary: dict[str, Any] | None, keys: tuple[str, ...]) -> dict[str, int | float]:
    out: dict[str, int | float] = {}
    for k in keys:
        v = None
        if isinstance(summary, dict) and k in summary:
            v = _safe_num(summary.get(k))
        if v is None and isinstance(kv, dict) and k in kv:
            v = _safe_num(kv.get(k))
        if v is not None:
            out[k] = v
    return out


AUDIO_SUMMARY_NUM_KEYS = ("streams", "chunks", "frames", "rms", "wait_ms", "openCalls", "openFail")


def _merge_summary_probes(report: dict[str, Any], data: dict[str, Any]) -> None:
    rounds = data.get("rounds") if isinstance(data.get("rounds"), list) else []

    raw_audio_status = data.get("audio_status")
    if (not isinstance(raw_audio_status, str) or not raw_audio_status.strip()) and rounds:
        for r in reversed(rounds):
            if isinstance(r, dict) and isinstance(r.get("audio_status"), str) and r["audio_status"].strip():
                raw_audio_status = r["audio_status"]
                break
    raw_audio_summary = data.get("audio_summary") if isinstance(data.get("audio_summary"), dict) else None
    if raw_audio_summary is not None and "audio_frames" in raw_audio_summary and "frames" not in raw_audio_summary:
        raw_audio_summary = {**raw_audio_summary, "frames": raw_audio_summary["audio_frames"]}
    if raw_audio_status is not None or raw_audio_summary is not None:
        ap = report.get("audio_probe")
        if not isinstance(ap, dict):
            ap = {
                "open_ok": False,
                "write_ok": False,
                "whdr_done": None,
                "probe_ok": False,
                "audio_status": None,
                "audio_status_kv": None,
                "fail_markers": [],
            }
            report["audio_probe"] = ap
        if isinstance(raw_audio_status, str) and raw_audio_status.strip() and not ap.get("audio_status"):
            ap["audio_status"] = raw_audio_status.strip()
            ap["audio_status_kv"] = parse_kv_fields(ap["audio_status"]) or None
        merged_audio: dict[str, Any] = dict(
            _extract_numeric_kv(ap.get("audio_status_kv"), raw_audio_summary, AUDIO_SUMMARY_NUM_KEYS)
        )
        if raw_audio_summary is not None:
            if isinstance(raw_audio_summary.get("whdr_done"), bool):
                merged_audio["whdr_done"] = raw_audio_summary["whdr_done"]
                if ap.get("whdr_done") is None:
                    ap["whdr_done"] = raw_audio_summary["whdr_done"]
            for str_key in ("state", "lastOpenError"):
                val = raw_audio_summary.get(str_key)
                if isinstance(val, str) and val.strip():
                    merged_audio[str_key] = val.strip()
        if merged_audio:
            ap["audio_summary"] = merged_audio

    raw_input_status = data.get("input_status")
    if (not isinstance(raw_input_status, str) or not raw_input_status.strip()) and rounds:
        for r in reversed(rounds):
            if isinstance(r, dict) and isinstance(r.get("input_status"), str) and r["input_status"].strip():
                raw_input_status = r["input_status"]
                break
    raw_input_summary = data.get("input_summary") if isinstance(data.get("input_summary"), dict) else None
    if raw_input_status is not None or raw_input_summary is not None:
        ip = report.get("input_probe")
        if not isinstance(ip, dict):
            ip = {
                "createwin_ok": False,
                "cdp_dispatched": False,
                "cdp_kv": None,
                "key_ok": False,
                "mouse_move_ok": False,
                "mouse_click_ok": False,
                "probe_ok": False,
                "input_status": None,
                "input_status_kv": None,
                "fail_markers": [],
            }
            report["input_probe"] = ip
        if isinstance(raw_input_status, str) and raw_input_status.strip() and not ip.get("input_status"):
            ip["input_status"] = raw_input_status.strip()
            ip["input_status_kv"] = parse_kv_fields(ip["input_status"]) or None
        merged_input_nums = _extract_numeric_kv(ip.get("input_status_kv"), raw_input_summary, ("rings", "events", "keys", "mouse"))
        if merged_input_nums:
            ip["input_summary"] = merged_input_nums

    raw_wp = data.get("wow64_probe") if isinstance(data.get("wow64_probe"), dict) else None
    raw_wm = data.get("wow64_mode") or data.get("wow64Mode")
    if raw_wp is not None or (isinstance(raw_wm, str) and raw_wm.strip()):
        wp = report.get("wow64_probe")
        if not isinstance(wp, dict):
            wp = {
                "probe_ok": False,
                "markers": [],
                "fail_markers": [],
            }
            report["wow64_probe"] = wp
        if isinstance(raw_wp, dict):
            for k, v in raw_wp.items():
                if k not in wp or wp.get(k) in (None, False, [], ""):
                    wp[k] = v
        if isinstance(raw_wm, str) and raw_wm.strip() and not wp.get("mode"):
            wp["mode"] = raw_wm.strip()
    if isinstance(data.get("sigmask"), dict) and report.get("sigmask") is None:
        report["sigmask"] = dict(data["sigmask"])
    if isinstance(data.get("watchdog_procs"), list) and not report.get("watchdog_procs"):
        report["watchdog_procs"] = list(data["watchdog_procs"])


def _merge_companion_summary_json(report: dict[str, Any], log_path: Path) -> None:
    summary_path = log_path.with_suffix(".summary.json")
    if not summary_path.is_file():
        return
    try:
        data = json.loads(summary_path.read_text(encoding="utf-8", errors="replace"))
    except (OSError, json.JSONDecodeError):
        return
    if not isinstance(data, dict):
        return
    _merge_summary_probes(report, data)


def _collect_unique_round_errors(data: dict[str, Any], key: str, limit: int = 20) -> list[str]:
    found: list[str] = []
    seen: set[str] = set()
    sources: list[Any] = [data.get(key)]
    rounds = data.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict):
                sources.append(r.get(key))
    for src in sources:
        if not isinstance(src, list):
            continue
        for item in src:
            line = str(item).strip()
            if line and line not in seen:
                seen.add(line)
                found.append(line)
                if len(found) >= limit:
                    return found
    return found


def parse_summary_json_data(data: dict[str, Any]) -> dict[str, Any]:
    """Build an analyze-boot-profile report dict from a .summary.json payload."""
    marker_lines: list[str] = []
    if isinstance(data.get("markers"), list):
        marker_lines.extend(str(m) for m in data["markers"] if str(m).strip())
    rounds = data.get("rounds") if isinstance(data.get("rounds"), list) else []
    for r in rounds:
        if isinstance(r, dict) and isinstance(r.get("markers"), list):
            marker_lines.extend(str(m) for m in r["markers"] if str(m).strip())
    report = parse_boot_log_text("\n".join(marker_lines))
    rounds_timing: list[dict[str, Any]] = []
    for idx, r in enumerate(rounds):
        if not isinstance(r, dict):
            continue
        rt = r.get("timing")
        if isinstance(rt, dict):
            entry = {
                "round": r.get("round", idx + 1),
                "xwayland_s": _safe_num(rt.get("xwayland_s")),
                "explorer_s": _safe_num(rt.get("explorer_s")),
                "app_s": _safe_num(rt.get("app_s")),
            }
            rounds_timing.append(entry)
    top_timing = data.get("timing") if isinstance(data.get("timing"), dict) else None
    eff_timing = top_timing or (rounds_timing[-1] if rounds_timing else None)
    if isinstance(eff_timing, dict):
        report["stages"]["xwayland_s"] = _safe_num(eff_timing.get("xwayland_s"))
        report["stages"]["explorer_s"] = _safe_num(eff_timing.get("explorer_s"))
        report["stages"]["app_s"] = _safe_num(eff_timing.get("app_s"))
    if rounds_timing:
        report["stages"]["rounds_timing"] = rounds_timing
        if len(rounds_timing) >= 2:
            r1, r2 = rounds_timing[0], rounds_timing[-1]
            r1_exp, r2_exp = r1.get("explorer_s"), r2.get("explorer_s")
            r1_app, r2_app = r1.get("app_s"), r2.get("app_s")
            report["stages"]["round1_vs_round2"] = {
                "r1_explorer_s": r1_exp,
                "r2_explorer_s": r2_exp,
                "explorer_s_speedup": round(r1_exp / r2_exp, 2) if (r1_exp is not None and r2_exp is not None and r2_exp > 0) else None,
                "r1_app_s": r1_app,
                "r2_app_s": r2_app,
                "app_s_speedup": round(r1_app / r2_app, 2) if (r1_app is not None and r2_app is not None and r2_app > 0) else None,
            }

    host_mem = data.get("host_mem") if isinstance(data.get("host_mem"), dict) else data.get("hostMem")
    if isinstance(host_mem, dict) and host_mem:
        report["host_mem"] = dict(host_mem)

    cc_stats = data.get("codeCacheStats") if data.get("codeCacheStats") is not None else data.get("code_cache_stats")
    if cc_stats is not None:
        report["code_cache_stats"] = cc_stats
        report["code_cache_by_round"] = summarize_code_cache_by_round(cc_stats)
        report["code_cache_rehydration"] = summarize_code_cache_rehydration(cc_stats)
    if isinstance(data.get("minigame_frame_diff"), dict):
        mg_dst = report.get("minigame") if isinstance(report.get("minigame"), dict) else {}
        mg_dst["frame_diff"] = dict(data["minigame_frame_diff"])
        report["minigame"] = mg_dst
        if isinstance(report.get("d3d11_minigame"), dict):
            report["d3d11_minigame"]["frame_diff"] = dict(data["minigame_frame_diff"])
    if isinstance(data.get("gpu_trace"), list) and not report.get("gpu_trace_summary"):
        report["gpu_trace_summary"] = summarize_gpu_trace_lines([str(x) for x in data["gpu_trace"]])
    if isinstance(data.get("startup_split"), dict) and not report.get("startup_split"):
        sp_copy = dict(data["startup_split"])
        if isinstance(sp_copy.get("win_stages"), dict) and not sp_copy.get("win_stages_r1_vs_r2"):
            ws_dict = sp_copy["win_stages"]
            ws_by_round: dict[str, dict[str, Any]] = {}
            for rk, rv in ws_dict.items():
                if isinstance(rv, dict):
                    norm_rk = rk[5:] if (isinstance(rk, str) and rk.startswith("round") and rk[5:].isdigit()) else str(rk)
                    ws_by_round[norm_rk] = rv
            if len(ws_by_round) >= 2:
                sp_copy["win_stages_by_round"] = ws_by_round
                sp_copy["win_stages_r1_vs_r2"] = _build_stage_r1_vs_r2(
                    ws_by_round,
                    ("load_user32", "register_class", "create_window", "first_msg", "before_exit"),
                ) or None
        report["startup_split"] = sp_copy
    ws_ready_raw = data.get("wineserver_ready_ms")
    if ws_ready_raw is None and isinstance(data.get("timing"), dict):
        ws_ready_raw = data["timing"].get("wineserver_ready_ms")
    if ws_ready_raw is None and isinstance(data.get("wineserver"), dict):
        ws_ready_raw = data["wineserver"].get("ready_ms")
    if isinstance(ws_ready_raw, (int, float)) and not isinstance(ws_ready_raw, bool):
        report["wineserver_ready_ms"] = int(ws_ready_raw)
        if isinstance(report.get("wineserver"), dict):
            report["wineserver"]["ready_ms"] = int(ws_ready_raw)
    if isinstance(data.get("explorer_stages"), dict) and not report.get("explorer_stages"):
        raw_es = data["explorer_stages"]
        es_canonical = EXPLORER_STAGE_ORDER
        if "stage_dt_ms" in raw_es or "deltas_s" in raw_es:
            report["explorer_stages"] = dict(raw_es)
        elif any(isinstance(v, dict) for v in raw_es.values()):
            by_round: dict[str, dict[str, int]] = {}
            for rk, rv in raw_es.items():
                if not isinstance(rv, dict):
                    continue
                norm_rk = rk[5:] if (isinstance(rk, str) and rk.startswith("round") and rk[5:].isdigit()) else str(rk)
                st_map = {
                    sk: int(sv)
                    for sk, sv in rv.items()
                    if sk in es_canonical and isinstance(sv, (int, float)) and not isinstance(sv, bool)
                }
                if st_map:
                    by_round[norm_rk] = st_map
            if by_round:
                r_keys = sorted(by_round.keys(), key=lambda k: (0, int(k)) if k.isdigit() else (1, k))
                first_dt = by_round["1"] if "1" in by_round else by_round[r_keys[0]]
                report["explorer_stages"] = {
                    "stage_dt_ms": first_dt,
                    "stage_dt_ms_by_round": by_round,
                    "intervals_ms": _build_explorer_stage_intervals(first_dt),
                    "intervals_ms_by_round": _build_explorer_stage_intervals_by_round(by_round),
                    "r1_vs_r2": _build_stage_r1_vs_r2(by_round, es_canonical) or None,
                    "deltas_s": None,
                }
        else:
            stage_dt = {
                k: int(v)
                for k, v in raw_es.items()
                if k in es_canonical and isinstance(v, (int, float)) and not isinstance(v, bool)
            }
            if stage_dt:
                report["explorer_stages"] = {
                    "stage_dt_ms": stage_dt,
                    "intervals_ms": _build_explorer_stage_intervals(stage_dt),
                    "deltas_s": None,
                }
    json_split_rounds: list[dict[str, Any]] = []
    for r in rounds:
        if not isinstance(r, dict):
            continue
        if isinstance(r.get("startup_split"), dict):
            json_split_rounds.append(r["startup_split"])
        elif isinstance(r.get("console_text"), str) and r["console_text"]:
            r_noop = None
            r_win = None
            for ln in r["console_text"].splitlines():
                if m_noop := RE_SPLIT_NOOP_EXIT.search(ln):
                    kv_n = parse_kv_fields(m_noop.group(1))
                    if "dt_ms" in kv_n:
                        r_noop = _safe_int(kv_n["dt_ms"], 0)
                if m_win := RE_SPLIT_WIN_EXIT.search(ln):
                    kv_w = parse_kv_fields(m_win.group(1))
                    if "dt_ms" in kv_w:
                        r_win = _safe_int(kv_w["dt_ms"], 0)
            if r_noop is not None or r_win is not None:
                r_pe = (r_win - r_noop) if (r_win is not None and r_noop is not None) else None
                json_split_rounds.append({"noop_ms": r_noop, "win_ms": r_win, "pe_win_ms": r_pe})
    if isinstance(data.get("startup_split_r2"), dict):
        report["startup_split_r2"] = dict(data["startup_split_r2"])
        if len(json_split_rounds) == 0 and isinstance(report.get("startup_split"), dict):
            json_split_rounds.append(report["startup_split"])
        if len(json_split_rounds) == 1:
            json_split_rounds.append(report["startup_split_r2"])
    r1_r2_speedup = _build_round1_to_round2_speedup(
        report["stages"],
        json_split_rounds,
        report.get("code_cache_by_round"),
    )
    if r1_r2_speedup is not None:
        report["round1_to_round2_speedup"] = r1_r2_speedup
    if isinstance(data.get("split_proc_attribution"), dict) and not report.get("split_proc_attribution"):
        report["split_proc_attribution"] = dict(data["split_proc_attribution"])

    cc_sum = data.get("codeCacheSummary")
    if isinstance(cc_sum, dict):
        report["code_cache_summary"] = dict(cc_sum)
        if isinstance(cc_sum.get("hydrateDebug"), dict):
            report["hydrate_debug"] = dict(cc_sum["hydrateDebug"])
    cc_sat = _compute_code_cache_saturation(cc_stats, report.get("code_cache_summary"))
    if cc_sat is not None:
        report["code_cache_saturation"] = cc_sat
        if isinstance(report.get("code_cache_summary"), dict):
            for sk in ("entries", "maxEntries", "evictions", "utilization_pct"):
                if report["code_cache_summary"].get(sk) is None and cc_sat.get(sk) is not None:
                    report["code_cache_summary"][sk] = cc_sat[sk]
    if "hydrate_debug" not in report:
        if isinstance(cc_stats, dict) and isinstance(cc_stats.get("hydrateDebug"), dict):
            report["hydrate_debug"] = dict(cc_stats["hydrateDebug"])
        elif isinstance(cc_stats, list):
            for item in reversed(cc_stats):
                if isinstance(item, dict) and isinstance(item.get("hydrateDebug"), dict):
                    report["hydrate_debug"] = dict(item["hydrateDebug"])
                    break

    hh_stats = data.get("hostHydrateStats") if isinstance(data.get("hostHydrateStats"), dict) else None
    if hh_stats is None and isinstance(report.get("code_cache_by_round"), dict):
        for r_val in report["code_cache_by_round"].values():
            if isinstance(r_val, dict) and isinstance(r_val.get("hostHydrateStats"), dict):
                hh_stats = dict(r_val["hostHydrateStats"])
    if hh_stats is None and isinstance(cc_stats, list):
        for item in reversed(cc_stats):
            if isinstance(item, dict) and isinstance(item.get("hostHydrateStats"), dict):
                hh_stats = dict(item["hostHydrateStats"])
                break
    elif hh_stats is None and isinstance(cc_stats, dict) and isinstance(cc_stats.get("hostHydrateStats"), dict):
        hh_stats = dict(cc_stats["hostHydrateStats"])
    if hh_stats is not None:
        report["host_hydrate_stats"] = dict(hh_stats)

    report["wine_errors"] = _collect_unique_round_errors(data, "wine_errors")
    report["xwayland_errors"] = _collect_unique_round_errors(data, "xwayland_errors")
    report["wasm_errors"] = _collect_unique_round_errors(data, "wasm_errors")
    _merge_summary_probes(report, data)
    return report


def parse_boot_log_file(path: str | Path) -> dict[str, Any]:
    log_path = Path(path)
    text = log_path.read_text(encoding="utf-8", errors="replace")
    stripped = text.lstrip()
    if log_path.suffix.lower() == ".json" or stripped.startswith("{"):
        try:
            parsed = json.loads(stripped)
        except json.JSONDecodeError:
            parsed = None
        if isinstance(parsed, dict) and any(
            k in parsed
            for k in (
                "rounds",
                "timing",
                "codeCacheSummary",
                "host_mem",
                "hostHydrateStats",
                "audio_summary",
                "audio_status",
                "input_summary",
                "input_status",
            )
        ):
            report = parse_summary_json_data(parsed)
            _merge_companion_summary_json(report, log_path)
            report["path"] = str(path)
            return report
    report = parse_boot_log_text(text)
    _merge_companion_summary_json(report, log_path)
    report["path"] = str(path)
    return report


def compare_reports(baseline: dict[str, Any], optimized: dict[str, Any]) -> dict[str, Any]:
    def metric_row(name: str, base_val: float | int | None, opt_val: float | int | None, unit: str) -> dict[str, Any]:
        speedup = None
        delta = None
        if base_val is not None and opt_val is not None:
            delta = opt_val - base_val
            if opt_val > 0:
                speedup = round(base_val / opt_val, 3)
        return {
            "metric": name,
            "unit": unit,
            "baseline": base_val,
            "optimized": opt_val,
            "delta": delta,
            "speedup": speedup,
        }

    b_st = baseline.get("stages") or {}
    o_st = optimized.get("stages") or {}
    rows = [
        metric_row("xwayland_s", b_st.get("xwayland_s"), o_st.get("xwayland_s"), "s"),
        metric_row("explorer_s", b_st.get("explorer_s"), o_st.get("explorer_s"), "s"),
        metric_row("app_s", b_st.get("app_s"), o_st.get("app_s"), "s"),
        metric_row("slow_sys_ms", (baseline.get("slow_sys") or {}).get("total_ms", 0), (optimized.get("slow_sys") or {}).get("total_ms", 0), "ms"),
        metric_row("spin_sys_hits", (baseline.get("spin_sys") or {}).get("total_hits", 0), (optimized.get("spin_sys") or {}).get("total_hits", 0), "hits"),
        metric_row("sample_hits", (baseline.get("sample") or {}).get("total_hits", 0), (optimized.get("sample") or {}).get("total_hits", 0), "hits"),
        metric_row("mmap_eexist_retries", (baseline.get("mmap") or {}).get("total_eexist_retries", 0), (optimized.get("mmap") or {}).get("total_eexist_retries", 0), "retries"),
    ]
    b_gpu = baseline.get("gpu") or {}
    o_gpu = optimized.get("gpu") or {}
    if (
        b_gpu.get("gpu_presents") is not None
        or o_gpu.get("gpu_presents") is not None
        or (b_gpu.get("uncapturederror_count") or 0) > 0
        or (o_gpu.get("uncapturederror_count") or 0) > 0
    ):
        rows.append(
            metric_row(
                "uncapturederror_count",
                b_gpu.get("uncapturederror_count", 0),
                o_gpu.get("uncapturederror_count", 0),
                "errors",
            )
        )
        rows.append(
            metric_row(
                "gpu_presents",
                b_gpu.get("gpu_presents"),
                o_gpu.get("gpu_presents"),
                "presents",
            )
        )
    b_es = (baseline.get("explorer_stages") or {}).get("deltas_s") or {}
    o_es = (optimized.get("explorer_stages") or {}).get("deltas_s") or {}
    b_es_ms = (baseline.get("explorer_stages") or {}).get("stage_dt_ms") or {}
    o_es_ms = (optimized.get("explorer_stages") or {}).get("stage_dt_ms") or {}
    if b_es or o_es or b_es_ms or o_es_ms:
        for ek, metric_name in (
            ("wineserver_to_rpcss", "explorer_rpcss_s"),
            ("rpcss_to_display_settings", "explorer_display_settings_s"),
            ("display_settings_to_work_area", "explorer_work_area_s"),
            ("display_settings_to_desktop_loop", "explorer_desktop_loop_s"),
        ):
            if b_es.get(ek) is not None or o_es.get(ek) is not None:
                rows.append(metric_row(metric_name, b_es.get(ek), o_es.get(ek), "s"))
        for st_key in EXPLORER_STAGE_ORDER:
            if b_es_ms.get(st_key) is not None or o_es_ms.get(st_key) is not None:
                rows.append(metric_row(f"explorer_stage_{st_key}_ms", b_es_ms.get(st_key), o_es_ms.get(st_key), "ms"))

    b_es_r12 = {
        r["stage"]: r
        for r in ((baseline.get("explorer_stages") or {}).get("r1_vs_r2") or [])
        if isinstance(r, dict) and r.get("stage")
    }
    o_es_r12 = {
        r["stage"]: r
        for r in ((optimized.get("explorer_stages") or {}).get("r1_vs_r2") or [])
        if isinstance(r, dict) and r.get("stage")
    }
    es_r12_comp: list[dict[str, Any]] = []
    if b_es_r12 or o_es_r12:
        es_r12_order: list[str] = []
        for st_key in EXPLORER_STAGE_ORDER:
            if st_key in b_es_r12 or st_key in o_es_r12:
                es_r12_order.append(st_key)
        for st_key in list(b_es_r12.keys()) + list(o_es_r12.keys()):
            if st_key not in es_r12_order:
                es_r12_order.append(st_key)
        for st_key in es_r12_order:
            b_r = b_es_r12.get(st_key) or {}
            o_r = o_es_r12.get(st_key) or {}
            b_r2_ms = b_r.get("r2_ms")
            o_r2_ms = o_r.get("r2_ms")
            if b_r2_ms is not None or o_r2_ms is not None:
                rows.append(metric_row(f"explorer_stage_r2_{st_key}_ms", b_r2_ms, o_r2_ms, "ms"))
            es_r12_comp.append(
                {
                    "stage": st_key,
                    "baseline_r1_ms": b_r.get("r1_ms"),
                    "baseline_r2_ms": b_r2_ms,
                    "baseline_speedup": b_r.get("speedup"),
                    "optimized_r1_ms": o_r.get("r1_ms"),
                    "optimized_r2_ms": o_r.get("r2_ms"),
                    "optimized_speedup": o_r.get("speedup"),
                    "r2_delta_ms": (o_r2_ms - b_r2_ms) if (b_r2_ms is not None and o_r2_ms is not None) else None,
                }
            )
    b_es_ivs = ((baseline.get("explorer_stages") or {}).get("intervals_ms") or _build_explorer_stage_intervals(b_es_ms)) or []
    o_es_ivs = ((optimized.get("explorer_stages") or {}).get("intervals_ms") or _build_explorer_stage_intervals(o_es_ms)) or []
    es_iv_comp: list[dict[str, Any]] = []
    if b_es_ivs or o_es_ivs:
        b_iv_map = {iv["interval"]: iv for iv in b_es_ivs if isinstance(iv, dict) and iv.get("interval")}
        o_iv_map = {iv["interval"]: iv for iv in o_es_ivs if isinstance(iv, dict) and iv.get("interval")}
        iv_order = list(b_iv_map.keys()) + [k for k in o_iv_map.keys() if k not in b_iv_map]
        for iv_name in iv_order:
            b_iv = b_iv_map.get(iv_name) or {}
            o_iv = o_iv_map.get(iv_name) or {}
            b_ms = b_iv.get("delta_ms")
            o_ms = o_iv.get("delta_ms")
            iv_metric = f"explorer_interval_{iv_name.replace('->', '_to_')}_ms"
            if b_ms is not None or o_ms is not None:
                rows.append(metric_row(iv_metric, b_ms, o_ms, "ms"))
            es_iv_comp.append(
                {
                    "interval": iv_name,
                    "baseline_ms": b_ms,
                    "baseline_pct": b_iv.get("pct_of_ready"),
                    "optimized_ms": o_ms,
                    "optimized_pct": o_iv.get("pct_of_ready"),
                    "delta_ms": (o_ms - b_ms) if (b_ms is not None and o_ms is not None) else None,
                    "speedup": round(b_ms / o_ms, 2) if (b_ms is not None and o_ms is not None and o_ms > 0) else None,
                }
            )
    b_es_full = baseline.get("explorer_stages") or {}
    o_es_full = optimized.get("explorer_stages") or {}
    b_iv_br = b_es_full.get("intervals_ms_by_round") or _build_explorer_stage_intervals_by_round(b_es_full.get("stage_dt_ms_by_round")) or {}
    o_iv_br = o_es_full.get("intervals_ms_by_round") or _build_explorer_stage_intervals_by_round(o_es_full.get("stage_dt_ms_by_round")) or {}
    es_iv_r12_comp: list[dict[str, Any]] = []
    if (isinstance(b_iv_br, dict) and len(b_iv_br) >= 2) or (isinstance(o_iv_br, dict) and len(o_iv_br) >= 2):
        def _r12_iv_maps(iv_br: dict[str, Any]) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, Any]]]:
            if not isinstance(iv_br, dict) or len(iv_br) < 2:
                return {}, {}
            ks = sorted(iv_br.keys(), key=lambda k: (0, int(k)) if str(k).isdigit() else (1, str(k)))
            r1_k, r2_k = ("1", "2") if ("1" in iv_br and "2" in iv_br) else (ks[0], ks[1])
            m1 = {iv["interval"]: iv for iv in (iv_br.get(r1_k) or []) if isinstance(iv, dict) and iv.get("interval")}
            m2 = {iv["interval"]: iv for iv in (iv_br.get(r2_k) or []) if isinstance(iv, dict) and iv.get("interval")}
            return m1, m2

        b_iv_r1, b_iv_r2 = _r12_iv_maps(b_iv_br)
        o_iv_r1, o_iv_r2 = _r12_iv_maps(o_iv_br)
        iv_r12_order: list[str] = []
        for src_m in (b_iv_r1, b_iv_r2, o_iv_r1, o_iv_r2):
            for iv_n in src_m.keys():
                if iv_n not in iv_r12_order:
                    iv_r12_order.append(iv_n)
        for iv_n in iv_r12_order:
            b1 = b_iv_r1.get(iv_n) or {}
            b2 = b_iv_r2.get(iv_n) or {}
            o1 = o_iv_r1.get(iv_n) or {}
            o2 = o_iv_r2.get(iv_n) or {}
            b1_ms, b2_ms = b1.get("delta_ms"), b2.get("delta_ms")
            o1_ms, o2_ms = o1.get("delta_ms"), o2.get("delta_ms")
            if b2_ms is not None or o2_ms is not None:
                rows.append(metric_row(f"explorer_interval_r2_{iv_n.replace('->', '_to_')}_ms", b2_ms, o2_ms, "ms"))
            es_iv_r12_comp.append(
                {
                    "interval": iv_n,
                    "baseline_r1_ms": b1_ms,
                    "baseline_r1_pct": b1.get("pct_of_ready"),
                    "baseline_r2_ms": b2_ms,
                    "baseline_r2_pct": b2.get("pct_of_ready"),
                    "baseline_speedup": round(b1_ms / b2_ms, 2) if (b1_ms is not None and b2_ms is not None and b2_ms > 0) else None,
                    "optimized_r1_ms": o1_ms,
                    "optimized_r1_pct": o1.get("pct_of_ready"),
                    "optimized_r2_ms": o2_ms,
                    "optimized_r2_pct": o2.get("pct_of_ready"),
                    "optimized_speedup": round(o1_ms / o2_ms, 2) if (o1_ms is not None and o2_ms is not None and o2_ms > 0) else None,
                    "r2_delta_ms": (o2_ms - b2_ms) if (b2_ms is not None and o2_ms is not None) else None,
                }
            )
    b_ws = baseline.get("wineserver") or {}
    o_ws = optimized.get("wineserver") or {}
    if b_ws.get("elapsed_s") is not None or o_ws.get("elapsed_s") is not None:
        rows.append(metric_row("wineserver_s", b_ws.get("elapsed_s"), o_ws.get("elapsed_s"), "s"))
    b_ws_ready_ms = baseline.get("wineserver_ready_ms") if baseline.get("wineserver_ready_ms") is not None else b_ws.get("ready_ms")
    o_ws_ready_ms = optimized.get("wineserver_ready_ms") if optimized.get("wineserver_ready_ms") is not None else o_ws.get("ready_ms")
    ws_ready_comp: dict[str, Any] | None = None
    if b_ws_ready_ms is not None or o_ws_ready_ms is not None:
        rows.append(metric_row("wineserver_ready_ms", b_ws_ready_ms, o_ws_ready_ms, "ms"))
        ws_ready_comp = {
            "baseline": b_ws_ready_ms,
            "optimized": o_ws_ready_ms,
            "delta": (o_ws_ready_ms - b_ws_ready_ms) if (b_ws_ready_ms is not None and o_ws_ready_ms is not None) else None,
        }
    b_cc = baseline.get("code_cache_summary") or (
        baseline.get("code_cache_stats") if isinstance(baseline.get("code_cache_stats"), dict) else {}
    )
    o_cc = optimized.get("code_cache_summary") or (
        optimized.get("code_cache_stats") if isinstance(optimized.get("code_cache_stats"), dict) else {}
    )
    if any(k in b_cc or k in o_cc for k in ("hitRate", "bytesSaved", "idbCommittedTransactions")):
        rows.append(metric_row("code_cache_hit_rate", b_cc.get("hitRate"), o_cc.get("hitRate"), ""))
        rows.append(metric_row("code_cache_bytes_saved", b_cc.get("bytesSaved"), o_cc.get("bytesSaved"), "B"))
        rows.append(
            metric_row(
                "code_cache_idb_committed",
                b_cc.get("idbCommittedTransactions"),
                o_cc.get("idbCommittedTransactions"),
                "tx",
            )
        )
    if "idbDroppedPendingOps" in b_cc or "idbDroppedPendingOps" in o_cc:
        rows.append(
            metric_row(
                "idb_dropped_pending_ops",
                b_cc.get("idbDroppedPendingOps"),
                o_cc.get("idbDroppedPendingOps"),
                "ops",
            )
        )
    if "round1_idb_committed" in b_cc or "round1_idb_committed" in o_cc:
        rows.append(
            metric_row(
                "round1_idb_committed",
                b_cc.get("round1_idb_committed"),
                o_cc.get("round1_idb_committed"),
                "tx",
            )
        )
    if "round2_hydrated" in b_cc or "round2_hydrated" in o_cc:
        rows.append(
            metric_row(
                "round2_hydrated",
                b_cc.get("round2_hydrated"),
                o_cc.get("round2_hydrated"),
                "entries",
            )
        )
    if "hydratedEntries" in b_cc or "hydratedEntries" in o_cc:
        rows.append(
            metric_row(
                "code_cache_hydrated_entries",
                b_cc.get("hydratedEntries"),
                o_cc.get("hydratedEntries"),
                "entries",
            )
        )
    if "lazyMaterializations" in b_cc or "lazyMaterializations" in o_cc:
        rows.append(
            metric_row(
                "lazy_materializations",
                b_cc.get("lazyMaterializations"),
                o_cc.get("lazyMaterializations"),
                "blocks",
            )
        )
    if "lazyMaterializeMs" in b_cc or "lazyMaterializeMs" in o_cc:
        rows.append(
            metric_row(
                "lazy_materialize_ms",
                b_cc.get("lazyMaterializeMs"),
                o_cc.get("lazyMaterializeMs"),
                "ms",
            )
        )
    if "retainedBytes" in b_cc or "retainedBytes" in o_cc:
        rows.append(
            metric_row(
                "code_cache_retained_bytes",
                b_cc.get("retainedBytes"),
                o_cc.get("retainedBytes"),
                "B",
            )
        )
    if "totalCompileMs" in b_cc or "totalCompileMs" in o_cc:
        rows.append(
            metric_row(
                "code_cache_compile_ms",
                b_cc.get("totalCompileMs"),
                o_cc.get("totalCompileMs"),
                "ms",
            )
        )
    def _extract_shared_mod_hits(rep: dict[str, Any], cc_sum: dict[str, Any]) -> int | None:
        if isinstance(cc_sum.get("sharedModuleHits"), (int, float)) and not isinstance(cc_sum.get("sharedModuleHits"), bool):
            return int(cc_sum["sharedModuleHits"])
        cc_raw = rep.get("code_cache_stats")
        if isinstance(cc_raw, list):
            vals = [
                int(e["sharedModuleHits"])
                for e in cc_raw
                if isinstance(e, dict) and isinstance(e.get("sharedModuleHits"), (int, float)) and not isinstance(e.get("sharedModuleHits"), bool)
            ]
            if vals:
                return max(vals)
        return None

    b_smh = _extract_shared_mod_hits(baseline, b_cc)
    o_smh = _extract_shared_mod_hits(optimized, o_cc)
    if b_smh is not None or o_smh is not None:
        rows.append(metric_row("code_cache_shared_module_hits", b_smh, o_smh, "hits"))
    b_gc = b_cc.get("gcStats") if isinstance(b_cc.get("gcStats"), dict) else {}
    o_gc = o_cc.get("gcStats") if isinstance(o_cc.get("gcStats"), dict) else {}
    if b_gc or o_gc:
        rows.append(metric_row("gc_nudges", b_gc.get("nudges"), o_gc.get("nudges"), "nudges"))
        rows.append(metric_row("gc_uncollected", b_gc.get("uncollected"), o_gc.get("uncollected"), "refs"))
        rows.append(metric_row("gc_idle_module_drops", b_gc.get("idleModuleDrops"), o_gc.get("idleModuleDrops"), "drops"))
    b_hm = baseline.get("host_mem") or {}
    o_hm = optimized.get("host_mem") or {}
    b_r2_rss = _extract_r2_chrome_rss_mib(b_hm)
    o_r2_rss = _extract_r2_chrome_rss_mib(o_hm)
    if any(k in b_hm or k in o_hm for k in ("min_mem_available_mib", "peak_swap_used_mib", "peak_chrome_rss_mib", "swap_used_mib_delta")) or b_r2_rss is not None or o_r2_rss is not None:
        rows.append(metric_row("mem_available_min_mib", b_hm.get("min_mem_available_mib"), o_hm.get("min_mem_available_mib"), "MiB"))
        rows.append(metric_row("swap_used_peak_mib", b_hm.get("peak_swap_used_mib"), o_hm.get("peak_swap_used_mib"), "MiB"))
        rows.append(metric_row("swap_used_delta_mib", b_hm.get("swap_used_mib_delta"), o_hm.get("swap_used_mib_delta"), "MiB"))
        rows.append(metric_row("chrome_rss_peak_mib", b_hm.get("peak_chrome_rss_mib"), o_hm.get("peak_chrome_rss_mib"), "MiB"))
        if b_r2_rss is not None or o_r2_rss is not None:
            rows.append(metric_row("r2_chrome_rss_mib", b_r2_rss, o_r2_rss, "MiB"))
    b_hh = baseline.get("host_hydrate_stats") or {}
    o_hh = optimized.get("host_hydrate_stats") or {}
    if b_hh or o_hh:
        rows.append(metric_row("host_hydrate_requests", b_hh.get("requests"), o_hh.get("requests"), "req"))
        rows.append(metric_row("host_hydrate_idb_reads", b_hh.get("idbReads"), o_hh.get("idbReads"), "reads"))
        rows.append(metric_row("host_hydrate_shared_hits", b_hh.get("sharedHits"), o_hh.get("sharedHits"), "hits"))
        rows.append(metric_row("host_hydrate_last_rows", b_hh.get("lastRowCount"), o_hh.get("lastRowCount"), "rows"))
        rows.append(metric_row("host_hydrate_last_ms", b_hh.get("lastHydrateMs"), o_hh.get("lastHydrateMs"), "ms"))
        for hh_k, m_name, unit in (
            ("packedRebuilds", "host_hydrate_packed_rebuilds", "rebuilds"),
            ("compiledModuleShares", "host_hydrate_compiled_module_shares", "shares"),
            ("compiledModuleFallbacks", "host_hydrate_compiled_module_fallbacks", "fallbacks"),
            ("precompiledModules", "host_hydrate_precompiled_modules", "modules"),
            ("precompileMs", "host_hydrate_precompile_ms", "ms"),
        ):
            if hh_k in b_hh or hh_k in o_hh:
                rows.append(metric_row(m_name, b_hh.get(hh_k), o_hh.get(hh_k), unit))
    comp: dict[str, Any] = {
        "baseline": baseline.get("path", "baseline"),
        "optimized": optimized.get("path", "optimized"),
        "rows": rows,
    }
    if b_es or o_es or b_es_ms or o_es_ms:
        comp["explorer_stages"] = {"baseline": baseline.get("explorer_stages"), "optimized": optimized.get("explorer_stages")}
    if es_r12_comp:
        comp["explorer_stages_r1_vs_r2"] = es_r12_comp
    if es_iv_comp:
        comp["explorer_stage_intervals"] = es_iv_comp
    if es_iv_r12_comp:
        comp["explorer_stage_intervals_r1_vs_r2"] = es_iv_r12_comp
    if any(k in b_hm or k in o_hm for k in ("peak_chrome_rss_mib", "swap_used_mib_delta", "min_mem_available_mib", "peak_swap_used_mib")):
        b_rss = b_hm.get("peak_chrome_rss_mib")
        o_rss = o_hm.get("peak_chrome_rss_mib")
        b_swd = b_hm.get("swap_used_mib_delta")
        o_swd = o_hm.get("swap_used_mib_delta")
        rss_ok = isinstance(b_rss, (int, float)) and not isinstance(b_rss, bool) and isinstance(o_rss, (int, float)) and not isinstance(o_rss, bool)
        swd_ok = isinstance(b_swd, (int, float)) and not isinstance(b_swd, bool) and isinstance(o_swd, (int, float)) and not isinstance(o_swd, bool)
        comp["host_mem"] = {
            "baseline": dict(b_hm),
            "optimized": dict(o_hm),
            "peak_chrome_rss_mib_delta": round(float(o_rss) - float(b_rss), 1) if rss_ok else None,
            "r2_chrome_rss_mib_delta": round(float(o_r2_rss) - float(b_r2_rss), 1) if (b_r2_rss is not None and o_r2_rss is not None) else None,
            "swap_used_mib_delta_change": round(float(o_swd) - float(b_swd), 1) if swd_ok else None,
        }
    b_me = _compute_memory_efficiency(baseline)
    o_me = _compute_memory_efficiency(optimized)
    if b_me is not None or o_me is not None:
        b_rpk = (b_me or {}).get("rss_mib_per_1k_entries")
        o_rpk = (o_me or {}).get("rss_mib_per_1k_entries")
        if b_rpk is not None or o_rpk is not None:
            rows.append(metric_row("rss_mib_per_1k_entries", b_rpk, o_rpk, "MiB/1k"))
        comp["memory_efficiency"] = {"baseline": b_me, "optimized": o_me}
    b_ws_mode = baseline.get("wineserver_mode") or (baseline.get("wineserver") or {}).get("mode")
    o_ws_mode = optimized.get("wineserver_mode") or (optimized.get("wineserver") or {}).get("mode")
    if b_ws_mode is None and (baseline.get("wineserver") or {}).get("wasm64") is not None:
        b_ws_mode = "wasm64" if (baseline.get("wineserver") or {}).get("wasm64") else "x86_64"
    if o_ws_mode is None and (optimized.get("wineserver") or {}).get("wasm64") is not None:
        o_ws_mode = "wasm64" if (optimized.get("wineserver") or {}).get("wasm64") else "x86_64"
    if b_ws_mode is not None or o_ws_mode is not None:
        comp["wineserver_mode"] = {"baseline": b_ws_mode, "optimized": o_ws_mode}
    if ws_ready_comp is not None:
        comp["wineserver_ready_ms"] = ws_ready_comp
    b_lm = baseline.get("chrome_low_mem") if baseline.get("chrome_low_mem") is not None else b_cc.get("chrome_low_mem")
    o_lm = optimized.get("chrome_low_mem") if optimized.get("chrome_low_mem") is not None else o_cc.get("chrome_low_mem")
    if b_lm is not None or o_lm is not None:
        comp["chrome_low_mem"] = {"baseline": b_lm, "optimized": o_lm}
    if baseline.get("audio_probe") is not None or optimized.get("audio_probe") is not None:
        b_ap = baseline.get("audio_probe") or {}
        o_ap = optimized.get("audio_probe") or {}
        b_ap_nums = _extract_numeric_kv(b_ap.get("audio_status_kv"), b_ap.get("audio_summary"), ("chunks", "frames", "rms", "wait_ms"))
        o_ap_nums = _extract_numeric_kv(o_ap.get("audio_status_kv"), o_ap.get("audio_summary"), ("chunks", "frames", "rms", "wait_ms"))
        for k in ("chunks", "frames", "rms", "wait_ms"):
            if k in b_ap_nums or k in o_ap_nums:
                rows.append(metric_row(f"audio_{k}", b_ap_nums.get(k), o_ap_nums.get(k), "ms" if k == "wait_ms" else ""))
        comp["audio_probe"] = {"baseline": baseline.get("audio_probe"), "optimized": optimized.get("audio_probe")}
    if baseline.get("input_probe") is not None or optimized.get("input_probe") is not None:
        b_ip = baseline.get("input_probe") or {}
        o_ip = optimized.get("input_probe") or {}
        b_ip_nums = _extract_numeric_kv(b_ip.get("input_status_kv"), b_ip.get("input_summary"), ("rings", "events", "keys", "mouse"))
        o_ip_nums = _extract_numeric_kv(o_ip.get("input_status_kv"), o_ip.get("input_summary"), ("rings", "events", "keys", "mouse"))
        for k in ("rings", "events", "keys", "mouse"):
            if k in b_ip_nums or k in o_ip_nums:
                rows.append(metric_row(f"input_{k}", b_ip_nums.get(k), o_ip_nums.get(k), ""))
        b_lat = b_ip.get("latencies") if isinstance(b_ip.get("latencies"), dict) else {}
        o_lat = o_ip.get("latencies") if isinstance(o_ip.get("latencies"), dict) else {}
        for lk in ("ready_to_mouse_move_s", "ready_to_probe_ok_s"):
            if lk in b_lat or lk in o_lat:
                rows.append(metric_row(f"input_{lk}", b_lat.get(lk), o_lat.get(lk), "s"))
        comp["input_probe"] = {"baseline": baseline.get("input_probe"), "optimized": optimized.get("input_probe")}
    if baseline.get("wayland_input") is not None or optimized.get("wayland_input") is not None:
        b_wl = baseline.get("wayland_input") or {}
        o_wl = optimized.get("wayland_input") or {}
        rows.append(metric_row("wl_poll_calls", b_wl.get("poll_calls"), o_wl.get("poll_calls"), "calls"))
        rows.append(metric_row("wl_poll_events", b_wl.get("poll_events"), o_wl.get("poll_events"), "events"))
        comp["wayland_input"] = {"baseline": baseline.get("wayland_input"), "optimized": optimized.get("wayland_input")}
    if baseline.get("wow64_probe") is not None or optimized.get("wow64_probe") is not None:
        b_wp = baseline.get("wow64_probe") or {}
        o_wp = optimized.get("wow64_probe") or {}
        rows.append(
            metric_row(
                "wow64_probe_ok",
                (1 if b_wp.get("probe_ok") else 0) if b_wp else None,
                (1 if o_wp.get("probe_ok") else 0) if o_wp else None,
                "",
            )
        )
        comp["wow64_probe"] = {"baseline": baseline.get("wow64_probe"), "optimized": optimized.get("wow64_probe")}

    b_ws_list = baseline.get("wow64_stages") or []
    o_ws_list = optimized.get("wow64_stages") or []
    b_wds = baseline.get("wow64_d3d_stage") or {}
    o_wds = optimized.get("wow64_d3d_stage") or {}

    def _ws_dt_map(ws_list: list[Any], wds_map: dict[str, Any]) -> dict[str, int]:
        out = {str(s["stage"]): s["dt_ms"] for s in ws_list if isinstance(s, dict) and s.get("stage") and s.get("dt_ms") is not None}
        if not out and isinstance(wds_map, dict):
            for api_map in wds_map.values():
                if isinstance(api_map, dict):
                    for st_name, st_info in api_map.items():
                        if isinstance(st_info, dict) and st_info.get("dt_ms") is not None:
                            out[str(st_name)] = int(st_info["dt_ms"])
        return out

    if b_ws_list or o_ws_list or b_wds or o_wds:
        b_ws_dt = _ws_dt_map(b_ws_list, b_wds)
        o_ws_dt = _ws_dt_map(o_ws_list, o_wds)
        ordered_stages: list[str] = []
        for st_name in ("create_window", "loadlib", "calling_create_device", "draw", "present"):
            if st_name in b_ws_dt or st_name in o_ws_dt:
                ordered_stages.append(st_name)
        for st_name in list(b_ws_dt.keys()) + list(o_ws_dt.keys()):
            if st_name not in ordered_stages:
                ordered_stages.append(st_name)
        for st_name in ordered_stages:
            rows.append(metric_row(f"wow64_{st_name}_ms", b_ws_dt.get(st_name), o_ws_dt.get(st_name), "ms"))
        if ordered_stages:
            comp["wow64_stages"] = {"baseline": b_ws_dt, "optimized": o_ws_dt}
        if isinstance(b_wds, dict) or isinstance(o_wds, dict):
            for api_name in ("d3d9", "d3d11"):
                b_api = b_wds.get(api_name) if isinstance(b_wds.get(api_name), dict) else {}
                o_api = o_wds.get(api_name) if isinstance(o_wds.get(api_name), dict) else {}
                for st_name in ("draw", "present"):
                    b_v = (b_api.get(st_name) or {}).get("dt_ms")
                    o_v = (o_api.get(st_name) or {}).get("dt_ms")
                    if b_v is not None or o_v is not None:
                        rows.append(metric_row(f"wow64_{api_name}_{st_name}_ms", b_v, o_v, "ms"))
                b_c2d = (b_api.get("draw") or {}).get("create_swapchain_to_draw_ms")
                o_c2d = (o_api.get("draw") or {}).get("create_swapchain_to_draw_ms")
                if b_c2d is not None or o_c2d is not None:
                    rows.append(metric_row(f"wow64_{api_name}_create_swapchain_to_draw_ms", b_c2d, o_c2d, "ms"))
                b_d2p = (b_api.get("present") or {}).get("draw_to_present_ms")
                o_d2p = (o_api.get("present") or {}).get("draw_to_present_ms")
                if b_d2p is not None or o_d2p is not None:
                    rows.append(metric_row(f"wow64_{api_name}_draw_to_present_ms", b_d2p, o_d2p, "ms"))
            if b_wds or o_wds:
                comp["wow64_d3d_stage"] = {"baseline": b_wds or None, "optimized": o_wds or None}
                wds_deltas: dict[str, dict[str, Any]] = {}
                for api_name in ("d3d9", "d3d11"):
                    b_api = b_wds.get(api_name) if isinstance(b_wds.get(api_name), dict) else {}
                    o_api = o_wds.get(api_name) if isinstance(o_wds.get(api_name), dict) else {}
                    b_c2d = (b_api.get("draw") or {}).get("create_swapchain_to_draw_ms")
                    o_c2d = (o_api.get("draw") or {}).get("create_swapchain_to_draw_ms")
                    b_d2p = (b_api.get("present") or {}).get("draw_to_present_ms")
                    o_d2p = (o_api.get("present") or {}).get("draw_to_present_ms")
                    if any(v is not None for v in (b_c2d, o_c2d, b_d2p, o_d2p)):
                        wds_deltas[api_name] = {
                            "create_swapchain_to_draw_ms": {
                                "baseline": b_c2d,
                                "optimized": o_c2d,
                                "delta": (o_c2d - b_c2d) if (b_c2d is not None and o_c2d is not None) else None,
                            },
                            "draw_to_present_ms": {
                                "baseline": b_d2p,
                                "optimized": o_d2p,
                                "delta": (o_d2p - b_d2p) if (b_d2p is not None and o_d2p is not None) else None,
                            },
                        }
                if wds_deltas:
                    comp["wow64_d3d_stage_deltas"] = wds_deltas

    b_pc = ((baseline.get("wow64_probe") or {}).get("d3d11_pre_call_stages")) or {}
    o_pc = ((optimized.get("wow64_probe") or {}).get("d3d11_pre_call_stages")) or {}
    if isinstance(b_pc, dict) and isinstance(o_pc, dict) and (b_pc or o_pc):
        pc_order: list[str] = []
        for st_name in ("load_dxgi", "load_winevulkan", "dxgi_factory"):
            if st_name in b_pc or st_name in o_pc:
                pc_order.append(st_name)
        for st_name in list(b_pc.keys()) + list(o_pc.keys()):
            if st_name not in pc_order:
                pc_order.append(st_name)
        pc_stages: dict[str, dict[str, Any]] = {}
        for st_name in pc_order:
            b_st_i = b_pc.get(st_name) if isinstance(b_pc.get(st_name), dict) else {}
            o_st_i = o_pc.get(st_name) if isinstance(o_pc.get(st_name), dict) else {}
            pc_stages[st_name] = {
                "baseline_ok": b_st_i.get("ok"),
                "optimized_ok": o_st_i.get("ok"),
                "baseline_err": b_st_i.get("err"),
                "optimized_err": o_st_i.get("err"),
                "baseline_hr": b_st_i.get("hr"),
                "optimized_hr": o_st_i.get("hr"),
                "baseline_adapters": b_st_i.get("adapters"),
                "optimized_adapters": o_st_i.get("adapters"),
            }
        comp["wow64_d3d11_pre_call"] = {
            "baseline": b_pc or None,
            "optimized": o_pc or None,
            "stages": pc_stages,
        }

    b_mg = baseline.get("minigame") or baseline.get("d3d11_minigame") or {}
    o_mg = optimized.get("minigame") or optimized.get("d3d11_minigame") or {}
    if b_mg or o_mg:
        if "ok" in b_mg or "ok" in o_mg:
            rows.append(
                metric_row(
                    "minigame_ok",
                    (1 if b_mg.get("ok") else 0) if b_mg else None,
                    (1 if o_mg.get("ok") else 0) if o_mg else None,
                    "",
                )
            )
        if b_mg.get("ready_to_input_changed_s") is not None or o_mg.get("ready_to_input_changed_s") is not None:
            rows.append(metric_row("minigame_ready_to_input_changed_s", b_mg.get("ready_to_input_changed_s"), o_mg.get("ready_to_input_changed_s"), "s"))
        if b_mg.get("ready_to_exit_s") is not None or o_mg.get("ready_to_exit_s") is not None:
            rows.append(metric_row("minigame_ready_to_exit_s", b_mg.get("ready_to_exit_s"), o_mg.get("ready_to_exit_s"), "s"))
        b_fd = b_mg.get("frame_diff") if isinstance(b_mg.get("frame_diff"), dict) else {}
        o_fd = o_mg.get("frame_diff") if isinstance(o_mg.get("frame_diff"), dict) else {}
        if b_fd.get("differingPixels") is not None or o_fd.get("differingPixels") is not None:
            rows.append(metric_row("minigame_differing_pixels", b_fd.get("differingPixels"), o_fd.get("differingPixels"), "px"))
        if b_mg.get("distinct_frame_states") is not None or o_mg.get("distinct_frame_states") is not None:
            rows.append(metric_row("minigame_distinct_frame_states", b_mg.get("distinct_frame_states"), o_mg.get("distinct_frame_states"), ""))
        b_id_cnt = len(b_mg.get("input_deltas") or []) if ("input_deltas" in b_mg) else None
        o_id_cnt = len(o_mg.get("input_deltas") or []) if ("input_deltas" in o_mg) else None
        if (b_id_cnt is not None and b_id_cnt > 0) or (o_id_cnt is not None and o_id_cnt > 0):
            rows.append(metric_row("minigame_input_deltas", b_id_cnt, o_id_cnt, ""))
        if b_mg.get("pixel_changes") or o_mg.get("pixel_changes") or ("pixel_change" in b_mg) or ("pixel_change" in o_mg):
            rows.append(
                metric_row(
                    "minigame_pixel_change",
                    (1 if b_mg.get("pixel_change") else 0) if ("pixel_change" in b_mg or b_mg.get("pixel_changes")) else None,
                    (1 if o_mg.get("pixel_change") else 0) if ("pixel_change" in o_mg or o_mg.get("pixel_changes")) else None,
                    "",
                )
            )
        if "readback_all_zero" in b_mg or "readback_all_zero" in o_mg:
            rows.append(
                metric_row(
                    "minigame_readback_all_zero",
                    (1 if b_mg.get("readback_all_zero") else 0) if b_mg else None,
                    (1 if o_mg.get("readback_all_zero") else 0) if o_mg else None,
                    "",
                )
            )
        comp["minigame"] = {"baseline": b_mg or None, "optimized": o_mg or None}
    if baseline.get("sigmask") is not None or optimized.get("sigmask") is not None:
        b_sm = baseline.get("sigmask") or {}
        o_sm = optimized.get("sigmask") or {}
        for sk, unit in (
            ("lazy_skipped", ""),
            ("strict_applied", ""),
            ("lazy_applied", ""),
            ("flushes", ""),
            ("skip_rate_pct", "%"),
        ):
            rows.append(metric_row(f"sigmask_{sk}", b_sm.get(sk), o_sm.get(sk), unit))
        comp["sigmask"] = {"baseline": baseline.get("sigmask"), "optimized": optimized.get("sigmask")}
    b_diag = baseline.get("code_cache_diagnostics")
    o_diag = optimized.get("code_cache_diagnostics")
    b_hh_reg = bool(isinstance(b_diag, dict) and b_diag.get("hydration_timeout"))
    o_hh_reg = bool(isinstance(o_diag, dict) and o_diag.get("hydration_timeout"))
    if b_hh or o_hh or b_hh_reg or o_hh_reg:
        if b_hh_reg or o_hh_reg:
            rows.append(metric_row("host_hydrate_regression", 1 if b_hh_reg else 0, 1 if o_hh_reg else 0, ""))
        comp["host_hydrate_stats"] = {
            "baseline": baseline.get("host_hydrate_stats"),
            "optimized": optimized.get("host_hydrate_stats"),
            "baseline_regression": b_hh_reg,
            "optimized_regression": o_hh_reg,
        }
    b_sp = baseline.get("startup_split") or {}
    o_sp = optimized.get("startup_split") or {}
    if any(
        d.get(k) is not None
        for d in (b_sp, o_sp)
        for k in ("ok", "explorer_s", "noop_ms", "win_ms", "pe_win_ms", "win_overhead_ms")
    ):
        def _sp_pe_win_ms(sp: dict[str, Any]) -> int | float | None:
            if sp.get("pe_win_ms") is not None:
                return sp["pe_win_ms"]
            if sp.get("win_overhead_ms") is not None:
                return sp["win_overhead_ms"]
            if sp.get("win_ms") is not None and sp.get("noop_ms") is not None:
                return sp["win_ms"] - sp["noop_ms"]
            return None

        b_sp_exp = b_sp.get("explorer_s") if b_sp.get("explorer_s") is not None else b_st.get("explorer_s")
        o_sp_exp = o_sp.get("explorer_s") if o_sp.get("explorer_s") is not None else o_st.get("explorer_s")
        b_pe_win = _sp_pe_win_ms(b_sp)
        o_pe_win = _sp_pe_win_ms(o_sp)
        if b_sp_exp is not None or o_sp_exp is not None:
            rows.append(metric_row("startup_split_explorer_s", b_sp_exp, o_sp_exp, "s"))
        rows.append(metric_row("startup_split_noop_ms", b_sp.get("noop_ms"), o_sp.get("noop_ms"), "ms"))
        rows.append(metric_row("startup_split_win_ms", b_sp.get("win_ms"), o_sp.get("win_ms"), "ms"))
        if b_pe_win is not None or o_pe_win is not None:
            rows.append(metric_row("startup_split_pe_win_ms", b_pe_win, o_pe_win, "ms"))
        rows.append(metric_row("startup_split_win_overhead_ms", b_sp.get("win_overhead_ms"), o_sp.get("win_overhead_ms"), "ms"))
        comp["startup_split"] = {
            "baseline": baseline.get("startup_split"),
            "optimized": optimized.get("startup_split"),
            "explorer_s": {
                "baseline": b_sp_exp,
                "optimized": o_sp_exp,
                "delta": round(o_sp_exp - b_sp_exp, 3) if (b_sp_exp is not None and o_sp_exp is not None) else None,
            },
            "pe_win_ms": {
                "baseline": b_pe_win,
                "optimized": o_pe_win,
                "delta": (o_pe_win - b_pe_win) if (b_pe_win is not None and o_pe_win is not None) else None,
            },
        }
    for sp_key in (
        "split_noop_entry_ms",
        "split_win_pre_entry_ms",
        "split_win_createwin_ms",
        "split_win_first_msg_ms",
    ):
        if b_sp.get(sp_key) is not None or o_sp.get(sp_key) is not None:
            rows.append(metric_row(sp_key, b_sp.get(sp_key), o_sp.get(sp_key), "ms"))

    def _extract_split_win_stage_map(sp: dict[str, Any]) -> dict[str, int]:
        out: dict[str, int] = {}
        if isinstance(sp.get("win_stages"), list):
            for s in sp["win_stages"]:
                if isinstance(s, dict) and s.get("stage") and s.get("dt_ms") is not None:
                    out[str(s["stage"])] = int(s["dt_ms"])
        elif isinstance(sp.get("win_stages"), dict):
            ws_d = sp["win_stages"]
            if "round1" in ws_d and isinstance(ws_d["round1"], dict):
                src = ws_d["round1"]
            elif any(isinstance(v, dict) and "dt_ms" not in v for v in ws_d.values()):
                first_k = next((k for k, v in ws_d.items() if isinstance(v, dict)), None)
                src = ws_d[first_k] if first_k is not None else {}
            else:
                src = ws_d
            for k, v in src.items():
                if isinstance(v, dict) and v.get("dt_ms") is not None:
                    out[str(k)] = int(v["dt_ms"])
                elif isinstance(v, (int, float)) and not isinstance(v, bool):
                    out[str(k)] = int(v)
        elif isinstance(sp.get("win_stages_dt_ms"), dict):
            for k, v in sp["win_stages_dt_ms"].items():
                if v is not None:
                    out[str(k)] = int(v)
        return out

    b_sw_stages = _extract_split_win_stage_map(b_sp)
    o_sw_stages = _extract_split_win_stage_map(o_sp)
    if b_sw_stages or o_sw_stages:
        sw_order: list[str] = []
        for st_name in ("load_user32", "register_class", "create_window", "first_msg", "before_exit"):
            if st_name in b_sw_stages or st_name in o_sw_stages:
                sw_order.append(st_name)
        for st_name in list(b_sw_stages.keys()) + list(o_sw_stages.keys()):
            if st_name not in sw_order:
                sw_order.append(st_name)
        for st_name in sw_order:
            rows.append(metric_row(f"split_win_stage_{st_name}_ms", b_sw_stages.get(st_name), o_sw_stages.get(st_name), "ms"))
        comp["split_win_stages"] = {"baseline": b_sw_stages, "optimized": o_sw_stages}

    b_ws_r12 = {
        r["stage"]: r
        for r in (b_sp.get("win_stages_r1_vs_r2") or [])
        if isinstance(r, dict) and r.get("stage")
    }
    o_ws_r12 = {
        r["stage"]: r
        for r in (o_sp.get("win_stages_r1_vs_r2") or [])
        if isinstance(r, dict) and r.get("stage")
    }
    if b_ws_r12 or o_ws_r12:
        ws_r12_order: list[str] = []
        for st_name in ("load_user32", "register_class", "create_window", "first_msg", "before_exit"):
            if st_name in b_ws_r12 or st_name in o_ws_r12:
                ws_r12_order.append(st_name)
        for st_name in list(b_ws_r12.keys()) + list(o_ws_r12.keys()):
            if st_name not in ws_r12_order:
                ws_r12_order.append(st_name)
        ws_r12_comp: list[dict[str, Any]] = []
        for st_name in ws_r12_order:
            b_r = b_ws_r12.get(st_name) or {}
            o_r = o_ws_r12.get(st_name) or {}
            b_r2_ms = b_r.get("r2_ms")
            o_r2_ms = o_r.get("r2_ms")
            if b_r2_ms is not None or o_r2_ms is not None:
                rows.append(metric_row(f"win_stage_r2_{st_name}_ms", b_r2_ms, o_r2_ms, "ms"))
            ws_r12_comp.append(
                {
                    "stage": st_name,
                    "baseline_r1_ms": b_r.get("r1_ms"),
                    "baseline_r2_ms": b_r2_ms,
                    "baseline_speedup": b_r.get("speedup"),
                    "optimized_r1_ms": o_r.get("r1_ms"),
                    "optimized_r2_ms": o_r2_ms,
                    "optimized_speedup": o_r.get("speedup"),
                    "r2_delta_ms": (o_r2_ms - b_r2_ms) if (b_r2_ms is not None and o_r2_ms is not None) else None,
                }
            )
        comp["win_stages_r1_vs_r2"] = ws_r12_comp

    b_r12 = baseline.get("round1_to_round2_speedup") or {}
    o_r12 = optimized.get("round1_to_round2_speedup") or {}
    if isinstance(b_r12, dict) and isinstance(o_r12, dict) and (b_r12 or o_r12):
        r12_keys: list[str] = []
        for k in ("explorer_s", "app_s", "noop_ms", "win_ms", "hit_rate", "hydrated_entries", "misses", "code_cache_evictions", "lazy_materialize_ms"):
            if k in b_r12 or k in o_r12:
                r12_keys.append(k)
        for k in list(b_r12.keys()) + list(o_r12.keys()):
            if k not in r12_keys:
                r12_keys.append(k)
        r12_comp: dict[str, dict[str, Any]] = {}
        for k in r12_keys:
            b_item = b_r12.get(k) if isinstance(b_r12.get(k), dict) else {}
            o_item = o_r12.get(k) if isinstance(o_r12.get(k), dict) else {}
            r12_comp[k] = {
                "baseline_r1": b_item.get("r1"),
                "baseline_r2": b_item.get("r2"),
                "baseline_speedup": b_item.get("speedup"),
                "optimized_r1": o_item.get("r1"),
                "optimized_r2": o_item.get("r2"),
                "optimized_speedup": o_item.get("speedup"),
            }
        if r12_comp:
            comp["r1_to_r2"] = r12_comp

    def _extract_user32_load_ms(rep: dict[str, Any]) -> int | None:
        sp = rep.get("startup_split") or {}
        if sp.get("user32_load_ms") is not None:
            return int(sp["user32_load_ms"])
        if sp.get("split_win_user32_loaded_ms") is not None:
            return int(sp["split_win_user32_loaded_ms"])
        if sp.get("win_user32_loaded_from_entry_s") is not None:
            return round(float(sp["win_user32_loaded_from_entry_s"]) * 1000)
        spa_u32 = ((rep.get("split_proc_attribution") or {}).get("by_phase") or {}).get("user32_load") or {}
        if spa_u32.get("duration_ms") is not None:
            return int(spa_u32["duration_ms"])
        pb_u32 = (sp.get("phase_breakdown") or {}).get("pe_win_user32_load") or {}
        if pb_u32.get("duration_s") is not None:
            return round(float(pb_u32["duration_s"]) * 1000)
        return None

    def _extract_teardown_ms(rep: dict[str, Any]) -> int | None:
        sp = rep.get("startup_split") or {}
        if sp.get("teardown_ms") is not None:
            return int(sp["teardown_ms"])
        if sp.get("split_win_teardown_ms") is not None:
            return int(sp["split_win_teardown_ms"])
        spa_td = ((rep.get("split_proc_attribution") or {}).get("by_phase") or {}).get("teardown") or {}
        if spa_td.get("duration_ms") is not None:
            return int(spa_td["duration_ms"])
        return None

    b_u32_ms = _extract_user32_load_ms(baseline)
    o_u32_ms = _extract_user32_load_ms(optimized)
    if b_u32_ms is not None or o_u32_ms is not None:
        rows.append(metric_row("user32_load_ms", b_u32_ms, o_u32_ms, "ms"))

    b_td_ms = _extract_teardown_ms(baseline)
    o_td_ms = _extract_teardown_ms(optimized)
    if b_td_ms is not None or o_td_ms is not None:
        rows.append(metric_row("teardown_ms", b_td_ms, o_td_ms, "ms"))

    def _extract_code_cache_summary(rep: dict[str, Any]) -> dict[str, Any] | None:
        ccs = rep.get("codeCacheSummary")
        if not isinstance(ccs, dict):
            ccs = rep.get("code_cache_summary")
        if not isinstance(ccs, dict) and isinstance(rep.get("code_cache_stats"), dict):
            ccs = rep.get("code_cache_stats")
        reh = rep.get("code_cache_rehydration")
        hd_top = rep.get("hydrate_debug") if isinstance(rep.get("hydrate_debug"), dict) else {}
        if not isinstance(ccs, dict) and not isinstance(reh, dict):
            return None
        hits: int | None = None
        misses: int | None = None
        hydrated_entries: int | None = None
        hit_rate: float | None = None
        skip_reason: str | None = hd_top.get("skipReason")
        if isinstance(ccs, dict):
            hd = ccs.get("hydrateDebug") if isinstance(ccs.get("hydrateDebug"), dict) else {}
            if skip_reason is None:
                skip_reason = ccs.get("skipReason") if ccs.get("skipReason") is not None else hd.get("skipReason")
            if ccs.get("hits") is not None:
                hits = int(ccs["hits"])
            if ccs.get("misses") is not None:
                misses = int(ccs["misses"])
            if ccs.get("hydratedEntries") is not None:
                hydrated_entries = int(ccs["hydratedEntries"])
            if ccs.get("hitRate") is not None:
                hit_rate = round(float(ccs["hitRate"]), 4)
        if isinstance(reh, dict):
            if hydrated_entries is None and reh.get("hydrated_entries") is not None:
                hydrated_entries = int(reh["hydrated_entries"])
            if hit_rate is None and reh.get("hit_rate") is not None:
                hit_rate = round(float(reh["hit_rate"]), 4)
            if skip_reason is None:
                for p in reh.get("processes") or []:
                    if isinstance(p, dict) and p.get("skipReason"):
                        skip_reason = str(p["skipReason"])
                        break
        if hit_rate is None and hits is not None and misses is not None and (hits + misses) > 0:
            hit_rate = round(hits / (hits + misses), 4)
        return {
            "hitRate": hit_rate,
            "hydratedEntries": hydrated_entries,
            "skipReason": skip_reason,
            "misses": misses,
            "hits": hits,
        }

    b_cc_sum = _extract_code_cache_summary(baseline)
    o_cc_sum = _extract_code_cache_summary(optimized)
    if b_cc_sum is not None or o_cc_sum is not None:
        b_cc_d = b_cc_sum or {}
        o_cc_d = o_cc_sum or {}
        existing_metrics = {r["metric"] for r in rows}
        if "code_cache_hit_rate" not in existing_metrics and (b_cc_d.get("hitRate") is not None or o_cc_d.get("hitRate") is not None):
            rows.append(metric_row("code_cache_hit_rate", b_cc_d.get("hitRate"), o_cc_d.get("hitRate"), ""))
        if "code_cache_hydrated_entries" not in existing_metrics and (b_cc_d.get("hydratedEntries") is not None or o_cc_d.get("hydratedEntries") is not None):
            rows.append(metric_row("code_cache_hydrated_entries", b_cc_d.get("hydratedEntries"), o_cc_d.get("hydratedEntries"), ""))
        if "code_cache_misses" not in existing_metrics and (b_cc_d.get("misses") is not None or o_cc_d.get("misses") is not None):
            rows.append(metric_row("code_cache_misses", b_cc_d.get("misses"), o_cc_d.get("misses"), ""))
        comp["codeCacheSummary"] = {"baseline": b_cc_sum, "optimized": o_cc_sum}

    b_sat = baseline.get("code_cache_saturation") or _compute_code_cache_saturation(
        baseline.get("code_cache_stats"), baseline.get("code_cache_summary") or baseline.get("codeCacheSummary")
    )
    o_sat = optimized.get("code_cache_saturation") or _compute_code_cache_saturation(
        optimized.get("code_cache_stats"), optimized.get("code_cache_summary") or optimized.get("codeCacheSummary")
    )
    if b_sat is not None or o_sat is not None:
        b_sd = b_sat or {}
        o_sd = o_sat or {}
        existing_sat_metrics = {r["metric"] for r in rows}
        for sk, m_name, unit in (
            ("entries", "code_cache_entries", ""),
            ("maxEntries", "code_cache_max_entries", ""),
            ("evictions", "code_cache_evictions", ""),
            ("utilization_pct", "code_cache_utilization_pct", "%"),
        ):
            if m_name not in existing_sat_metrics and (b_sd.get(sk) is not None or o_sd.get(sk) is not None):
                rows.append(metric_row(m_name, b_sd.get(sk), o_sd.get(sk), unit))
        comp["code_cache_saturation"] = {"baseline": b_sat, "optimized": o_sat}

    def _extract_code_cache_comp_side(rep: dict[str, Any], sat: dict[str, Any] | None) -> dict[str, Any]:
        ccs = rep.get("codeCacheSummary") if isinstance(rep.get("codeCacheSummary"), dict) else {}
        cc_sum = rep.get("code_cache_summary") if isinstance(rep.get("code_cache_summary"), dict) else {}
        cc_raw = rep.get("code_cache_stats") if isinstance(rep.get("code_cache_stats"), dict) else {}
        hh = rep.get("host_hydrate_stats") if isinstance(rep.get("host_hydrate_stats"), dict) else {}
        sat_d = sat if isinstance(sat, dict) else {}

        def _pick(*vals: Any) -> Any:
            for v in vals:
                if v is not None:
                    return v
            return None

        return {
            "hit_rate": _pick(ccs.get("hitRate"), cc_sum.get("hitRate"), cc_raw.get("hitRate")),
            "misses": _pick(ccs.get("misses"), cc_sum.get("misses"), cc_raw.get("misses")),
            "evictions": _pick(ccs.get("evictions"), cc_sum.get("evictions"), sat_d.get("evictions"), cc_raw.get("evictions")),
            "packed_rebuilds": _pick(
                hh.get("packedRebuilds"),
                ccs.get("packedRebuilds"),
                cc_sum.get("packedRebuilds"),
                cc_raw.get("packedRebuilds"),
            ),
        }

    b_cc_comp = _extract_code_cache_comp_side(baseline, b_sat)
    o_cc_comp = _extract_code_cache_comp_side(optimized, o_sat)
    if any(v is not None for v in list(b_cc_comp.values()) + list(o_cc_comp.values())):
        existing_cc_metrics = {r["metric"] for r in rows}
        for ck, m_name, unit in (
            ("hit_rate", "code_cache_hit_rate", ""),
            ("misses", "code_cache_misses", ""),
            ("evictions", "code_cache_evictions", ""),
            ("packed_rebuilds", "code_cache_packed_rebuilds", "rebuilds"),
        ):
            if m_name not in existing_cc_metrics and (b_cc_comp[ck] is not None or o_cc_comp[ck] is not None):
                rows.append(metric_row(m_name, b_cc_comp[ck], o_cc_comp[ck], unit))
        comp["code_cache"] = {
            "baseline": b_cc_comp,
            "optimized": o_cc_comp,
        }
    def _trap_count(rep: dict[str, Any]) -> int:
        cnt = rep.get("wasm_trap_count")
        if isinstance(cnt, int):
            return cnt
        return len(rep.get("wasm_traps") or [])

    b_traps = _trap_count(baseline)
    o_traps = _trap_count(optimized)
    if b_traps > 0 or o_traps > 0:
        comp["wasm_traps"] = {"baseline": b_traps, "optimized": o_traps, "delta": o_traps - b_traps}
    b_we = [str(x) for x in (baseline.get("wasm_errors") or [])]
    o_we = [str(x) for x in (optimized.get("wasm_errors") or [])]
    if b_we or o_we:
        rows.append(metric_row("wasm_errors", len(b_we), len(o_we), ""))
        comp["wasm_errors"] = {
            "baseline": b_we,
            "optimized": o_we,
            "baseline_count": len(b_we),
            "optimized_count": len(o_we),
            "delta": len(o_we) - len(b_we),
        }
    b_goom = baseline.get("guest_oom") or {}
    o_goom = optimized.get("guest_oom") or {}
    if b_goom or o_goom:
        for gk, unit in (
            ("baseline_mem_available_kb", "kB"),
            ("exit_mem_available_kb", "kB"),
            ("mem_available_delta_kb", "kB"),
        ):
            if b_goom.get(gk) is not None or o_goom.get(gk) is not None:
                rows.append(metric_row(f"guest_{gk}", b_goom.get(gk), o_goom.get(gk), unit))
        comp["guest_oom"] = {"baseline": b_goom or None, "optimized": o_goom or None}
    b_vmd = baseline.get("vk_map_diag") or {}
    o_vmd = optimized.get("vk_map_diag") or {}
    b_vk_ov = bool(baseline.get("vk_map_32bit_overflow") or b_vmd.get("vk_map_32bit_overflow"))
    o_vk_ov = bool(optimized.get("vk_map_32bit_overflow") or o_vmd.get("vk_map_32bit_overflow"))
    if b_vmd or o_vmd or b_vk_ov or o_vk_ov:
        rows.append(metric_row("vk_map_32bit_overflow", 1 if b_vk_ov else 0, 1 if o_vk_ov else 0, ""))
        rows.append(metric_row("dxvk_map_fail_count", int(b_vmd.get("dxvk_map_fail_count") or 0), int(o_vmd.get("dxvk_map_fail_count") or 0), ""))
        comp["vk_map_diag"] = {
            "baseline": b_vmd or None,
            "optimized": o_vmd or None,
            "baseline_overflow": b_vk_ov,
            "optimized_overflow": o_vk_ov,
        }
    b_xe = int(baseline.get("x_error_count") or len(baseline.get("x_errors") or []))
    o_xe = int(optimized.get("x_error_count") or len(optimized.get("x_errors") or []))
    if b_xe > 0 or o_xe > 0:
        comp["x_errors"] = {"baseline": b_xe, "optimized": o_xe, "delta": o_xe - b_xe}
    b_jt = int(baseline.get("jit_trap_count") or len(baseline.get("jit_traps") or []))
    o_jt = int(optimized.get("jit_trap_count") or len(optimized.get("jit_traps") or []))
    if b_jt > 0 or o_jt > 0:
        comp["jit_traps"] = {"baseline": b_jt, "optimized": o_jt, "delta": o_jt - b_jt}
    b_by_sys = (baseline.get("slow_sys") or {}).get("by_sys") or {}
    o_by_sys = (optimized.get("slow_sys") or {}).get("by_sys") or {}
    if b_by_sys or o_by_sys:
        b_cnt = {r["sys"]: r["count"] for r in (baseline.get("slow_sys_by_nr") or []) if isinstance(r, dict)}
        o_cnt = {r["sys"]: r["count"] for r in (optimized.get("slow_sys_by_nr") or []) if isinstance(r, dict)}
        top3_sys = sorted(
            set(b_by_sys) | set(o_by_sys),
            key=lambda s: (-max(int(b_by_sys.get(s, 0)), int(o_by_sys.get(s, 0))), s),
        )[:3]
        slow_sys_top3: list[dict[str, Any]] = []
        for s in top3_sys:
            b_ms = int(b_by_sys.get(s, 0))
            o_ms = int(o_by_sys.get(s, 0))
            rows.append(metric_row(f"slow_sys_{s}_ms", b_ms, o_ms, "ms"))
            slow_sys_top3.append(
                {
                    "sys": s,
                    "baseline_ms": b_ms,
                    "optimized_ms": o_ms,
                    "delta_ms": o_ms - b_ms,
                    "baseline_count": int(b_cnt.get(s, 0)),
                    "optimized_count": int(o_cnt.get(s, 0)),
                }
            )
        comp["slow_sys_top3"] = slow_sys_top3

    def _get_pb(rep: dict[str, Any]) -> dict[str, Any]:
        pb = rep.get("profile_bottlenecks")
        if isinstance(pb, dict):
            return pb
        samp = rep.get("sample") or {}
        return _build_profile_bottlenecks(
            samp.get("by_module") or [],
            samp.get("total_hits") or 0,
            (rep.get("slow_sys") or {}).get("total_ms") or 0,
            rep.get("slow_sys_by_nr") or [],
            rep.get("explorer_stages"),
            samp.get("syscall_dense_windows"),
            (rep.get("mmap") or {}).get("total_eexist_retries") or 0,
        )

    b_pb = _get_pb(baseline)
    o_pb = _get_pb(optimized)
    b_top1 = (b_pb.get("top_sample_hotspots") or [None])[0]
    o_top1 = (o_pb.get("top_sample_hotspots") or [None])[0]
    b_slow_total = int((baseline.get("slow_sys") or {}).get("total_ms") or 0)
    o_slow_total = int((optimized.get("slow_sys") or {}).get("total_ms") or 0)
    if b_top1 is not None or o_top1 is not None or b_slow_total > 0 or o_slow_total > 0:
        comp["profile_bottlenecks"] = {
            "baseline": {
                "top_sample_hotspot": b_top1,
                "slow_sys_total_ms": b_slow_total,
            },
            "optimized": {
                "top_sample_hotspot": o_top1,
                "slow_sys_total_ms": o_slow_total,
            },
            "slow_sys_total_ms_delta": o_slow_total - b_slow_total,
        }
    b_eexist = int((baseline.get("mmap") or {}).get("total_eexist_retries") or 0)
    o_eexist = int((optimized.get("mmap") or {}).get("total_eexist_retries") or 0)
    if b_eexist > 0 or o_eexist > 0:
        comp["mmap_eexist_retries"] = {
            "baseline": b_eexist,
            "optimized": o_eexist,
            "delta": o_eexist - b_eexist,
        }
    if baseline.get("milestones") or optimized.get("milestones"):
        comp["milestones"] = {
            "baseline": [m["name"] for m in (baseline.get("milestones") or []) if isinstance(m, dict) and "name" in m],
            "optimized": [m["name"] for m in (optimized.get("milestones") or []) if isinstance(m, dict) and "name" in m],
        }
    b_tids = {str(r["tid"]): r for r in (baseline.get("per_tid_breakdown") or []) if isinstance(r, dict) and "tid" in r}
    o_tids = {str(r["tid"]): r for r in (optimized.get("per_tid_breakdown") or []) if isinstance(r, dict) and "tid" in r}
    if b_tids or o_tids:
        tid_comp: list[dict[str, Any]] = []
        for tid in sorted(
            set(b_tids) | set(o_tids),
            key=lambda t: (
                -max(
                    int((b_tids.get(t) or {}).get("sample_dt_ms") or 0)
                    + int((b_tids.get(t) or {}).get("slow_sys_ms") or 0),
                    int((o_tids.get(t) or {}).get("sample_dt_ms") or 0)
                    + int((o_tids.get(t) or {}).get("slow_sys_ms") or 0),
                ),
                t,
            ),
        ):
            b_r = b_tids.get(tid) or {}
            o_r = o_tids.get(tid) or {}
            b_sh = int(b_r.get("sample_hits") or 0)
            o_sh = int(o_r.get("sample_hits") or 0)
            b_sdt = int(b_r.get("sample_dt_ms") or 0)
            o_sdt = int(o_r.get("sample_dt_ms") or 0)
            b_ssh = int(b_r.get("slow_sys_hits") or 0)
            o_ssh = int(o_r.get("slow_sys_hits") or 0)
            b_sms = int(b_r.get("slow_sys_ms") or 0)
            o_sms = int(o_r.get("slow_sys_ms") or 0)
            tid_comp.append(
                {
                    "tid": tid,
                    "baseline_sample_hits": b_sh,
                    "optimized_sample_hits": o_sh,
                    "sample_hits_delta": o_sh - b_sh,
                    "baseline_sample_dt_ms": b_sdt,
                    "optimized_sample_dt_ms": o_sdt,
                    "sample_dt_ms_delta": o_sdt - b_sdt,
                    "baseline_slow_sys_hits": b_ssh,
                    "optimized_slow_sys_hits": o_ssh,
                    "slow_sys_hits_delta": o_ssh - b_ssh,
                    "baseline_slow_sys_ms": b_sms,
                    "optimized_slow_sys_ms": o_sms,
                    "slow_sys_ms_delta": o_sms - b_sms,
                    "baseline_top_sample_module": b_r.get("top_sample_module"),
                    "optimized_top_sample_module": o_r.get("top_sample_module"),
                    "baseline_top_slow_sys_module": b_r.get("top_slow_sys_module"),
                    "optimized_top_slow_sys_module": o_r.get("top_slow_sys_module"),
                }
            )
        comp["per_tid_breakdown"] = tid_comp
    return comp


def format_markdown_report(report: dict[str, Any]) -> str:
    st = report["stages"]
    lines = [
        f"## Boot Profile: `{report.get('path', '<text>')}`",
        "",
        "### Stage Timings",
        "| Stage | Value |",
        "| --- | ---: |",
        f"| Xwayland Ready | {st['xwayland_s']}s |" if st["xwayland_s"] is not None else "| Xwayland Ready | - |",
        f"| Explorer Ready | {st['explorer_s']}s |" if st["explorer_s"] is not None else "| Explorer Ready | - |",
        f"| Wine Ready TS | {st['wine_ready_ts_s']}s |" if st["wine_ready_ts_s"] is not None else "| Wine Ready TS | - |",
        f"| App Exit (rc={st['app_exit_code']}) | {st['app_s']}s |" if st["app_s"] is not None else "| App Exit | - |",
    ]
    ws_ready_ms = report.get("wineserver_ready_ms")
    if ws_ready_ms is None and isinstance(report.get("wineserver"), dict):
        ws_ready_ms = report["wineserver"].get("ready_ms")
    if ws_ready_ms is not None:
        lines.append(f"| Wineserver Ready | {ws_ready_ms}ms |")
    r1_r2 = st.get("round1_vs_round2")
    if isinstance(r1_r2, dict):
        exp_sp_s = f" ({r1_r2['explorer_s_speedup']}x)" if r1_r2.get("explorer_s_speedup") is not None else ""
        app_sp_s = f" ({r1_r2['app_s_speedup']}x)" if r1_r2.get("app_s_speedup") is not None else ""
        lines.append(
            f"\n- Round 1 -> Round 2: explorer `{r1_r2['r1_explorer_s']}s -> {r1_r2['r2_explorer_s']}s`{exp_sp_s}, "
            f"app `{r1_r2['r1_app_s']}s -> {r1_r2['r2_app_s']}s`{app_sp_s}"
        )
    r12_sp = report.get("round1_to_round2_speedup")
    if isinstance(r12_sp, dict) and r12_sp:
        lines += [
            "",
            "### Round 1 -> Round 2 Warm-Cache Speedup",
            "| Metric | Round 1 | Round 2 | Delta | Speedup |",
            "| --- | ---: | ---: | ---: | ---: |",
        ]
        for m_key, unit in (
            ("explorer_s", "s"),
            ("app_s", "s"),
            ("noop_ms", "ms"),
            ("win_ms", "ms"),
            ("hit_rate", ""),
            ("hydrated_entries", ""),
            ("misses", ""),
            ("code_cache_evictions", ""),
            ("lazy_materialize_ms", "ms"),
        ):
            item = r12_sp.get(m_key)
            if not isinstance(item, dict):
                continue
            r1_v = "-" if item.get("r1") is None else f"{item['r1']}{unit}"
            r2_v = "-" if item.get("r2") is None else f"{item['r2']}{unit}"
            d_v = item.get("delta")
            d_str = "-" if d_v is None else (f"{d_v:+.4f}" if isinstance(d_v, float) else f"{d_v:+d}")
            sp_str = f"{item['speedup']}x" if item.get("speedup") is not None else "-"
            lines.append(f"| `{m_key}` | {r1_v} | {r2_v} | {d_str} | {sp_str} |")
    pb = report.get("profile_bottlenecks")
    if not isinstance(pb, dict):
        samp = report.get("sample") or {}
        pb = _build_profile_bottlenecks(
            samp.get("by_module") or [],
            samp.get("total_hits") or 0,
            (report.get("slow_sys") or {}).get("total_ms") or 0,
            report.get("slow_sys_by_nr") or [],
            report.get("explorer_stages"),
            samp.get("syscall_dense_windows"),
            (report.get("mmap") or {}).get("total_eexist_retries") or 0,
        )
    pb_sample = pb.get("top_sample_hotspots") or []
    pb_slow = pb.get("top_slow_syscalls") or []
    pb_deltas = pb.get("explorer_stages_deltas_s") or {}
    pb_dense = pb.get("top_syscall_dense")
    pb_eexist = int(pb.get("eexist_retries_total") or 0)
    if pb_sample or pb_slow or pb_deltas or pb_dense or pb_eexist > 0:
        lines += [
            "",
            "### Profile Bottlenecks",
        ]
        if pb_sample:
            samp_items = [
                f"`{h['module']}` ({h['hits']} hits, {h['dt_ms']}ms, {h['pct']}%)"
                for h in pb_sample
            ]
            lines.append(f"- top_sample_hotspots: {', '.join(samp_items)}")
        if pb_slow:
            slow_items = [
                f"`{s['sys']}({s['name']})`" if s.get("name") else f"`{s['sys']}`"
                for s in pb_slow
            ]
            slow_fmt = [
                f"{lbl} ({s['ms']}ms, {s['count']}x, {s['pct']}%)"
                for lbl, s in zip(slow_items, pb_slow)
            ]
            lines.append(f"- top_slow_syscalls: {', '.join(slow_fmt)}")
        if isinstance(pb_dense, dict):
            sys_lbl = (
                f"{pb_dense['sys']}({pb_dense['name']})"
                if pb_dense.get("name")
                else (str(pb_dense["sys"]) if pb_dense.get("sys") is not None else "-")
            )
            lines.append(
                f"- top_syscall_dense: tid={pb_dense['tid']} `{sys_lbl}` mod=`{pb_dense.get('module')}` "
                f"(dt_ms={pb_dense['dt_ms']}ms, sys_delta={pb_dense['sys_delta']}, ms_per_sys={pb_dense['ms_per_sys']})"
            )
        if pb_eexist > 0:
            lines.append(f"- eexist_retries_total: `{pb_eexist}`")
        if pb_deltas:
            delta_items = [f"{k}=`{v}s`" for k, v in pb_deltas.items()]
            lines.append(f"- explorer_stages_deltas_s: {', '.join(delta_items)}")
    lines += [
        "",
        "### Explorer Startup Stage Breakdown",
    ] if report.get("explorer_stages") else []
    if report.get("explorer_stages"):
        es = report["explorer_stages"]
        ts_m = es.get("timestamps_s") or {}
        dl_m = es.get("deltas_s") or {}
        lines += [
            f"- xwayland=`{es.get('xwayland_s')}s`, wineserver=`{es.get('wineserver_s')}s`, "
            f"explorer=`{es.get('explorer_s')}s` (reason=`{es.get('explorer_reason')}`)",
            f"- deltas_s: xwayland->wineserver=`{dl_m.get('xwayland_to_wineserver')}`, "
            f"wineserver->rpcss=`{dl_m.get('wineserver_to_rpcss')}`, "
            f"rpcss->display_settings=`{dl_m.get('rpcss_to_display_settings')}`, "
            f"display_settings->desktop_loop=`{dl_m.get('display_settings_to_desktop_loop')}`, "
            f"desktop_loop->ready=`{dl_m.get('desktop_loop_to_explorer_ready')}`",
        ]
        if isinstance(es.get("stage_dt_ms"), dict):
            sd_parts = [f"{k}={v}ms" for k, v in es["stage_dt_ms"].items()]
            lines.append(f"- stage_dt_ms: `{', '.join(sd_parts)}`")
        if es.get("intervals_ms"):
            iv_parts = [
                f"{iv['interval']}={iv['delta_ms']}ms ({iv['pct_of_ready']}%)"
                if iv.get("pct_of_ready") is not None
                else f"{iv['interval']}={iv['delta_ms']}ms"
                for iv in es["intervals_ms"]
            ]
            lines.append(f"- intervals_ms: `{', '.join(iv_parts)}`")
        if isinstance(es.get("stage_dt_ms_by_round"), dict) and len(es["stage_dt_ms_by_round"]) >= 2:
            r_parts = [
                f"Round {rk}({', '.join(f'{sk}={sv}ms' for sk, sv in rv.items())})"
                for rk, rv in sorted(es["stage_dt_ms_by_round"].items(), key=lambda kv: int(kv[0]) if kv[0].isdigit() else 999)
            ]
            lines.append(f"- stage_dt_ms_by_round: `{'; '.join(r_parts)}`")
        if isinstance(es.get("intervals_ms_by_round"), dict) and len(es["intervals_ms_by_round"]) >= 2:
            ir_parts = []
            for rk, rivs in sorted(es["intervals_ms_by_round"].items(), key=lambda kv: (0, int(kv[0])) if str(kv[0]).isdigit() else (1, str(kv[0]))):
                iv_s = ", ".join(
                    f"{iv['interval']}={iv['delta_ms']}ms ({iv['pct_of_ready']}%)"
                    if iv.get("pct_of_ready") is not None
                    else f"{iv['interval']}={iv['delta_ms']}ms"
                    for iv in rivs
                )
                ir_parts.append(f"Round {rk}({iv_s})")
            lines.append(f"- intervals_ms_by_round: `{'; '.join(ir_parts)}`")
        if es.get("r1_vs_r2"):
            lines += [
                "",
                "#### Explorer Stages (Round 1 -> Round 2)",
                "| Stage | Round 1 | Round 2 | Delta | Speedup |",
                "| --- | ---: | ---: | ---: | ---: |",
            ]
            for es_row in es["r1_vs_r2"]:
                r1_s = f"{es_row['r1_ms']}ms" if es_row.get("r1_ms") is not None else "-"
                r2_s = f"{es_row['r2_ms']}ms" if es_row.get("r2_ms") is not None else "-"
                d_s = f"{es_row['delta_ms']:+d}ms" if es_row.get("delta_ms") is not None else "-"
                sp_s = f"{es_row['speedup']}x" if es_row.get("speedup") is not None else "-"
                lines.append(f"| `{es_row['stage']}` | {r1_s} | {r2_s} | {d_s} | {sp_s} |")
        if any(ts_m.get(k) is not None for k in ("explorer_rpcss", "display_settings", "work_area", "desktop_loop")):
            lines.append(
                f"- timestamps_s: xwayland=`{ts_m.get('xwayland')}`, wineserver=`{ts_m.get('wineserver')}`, "
                f"rpcss=`{ts_m.get('explorer_rpcss')}`, display_settings=`{ts_m.get('display_settings')}`, "
                f"work_area=`{ts_m.get('work_area')}`, desktop_loop=`{ts_m.get('desktop_loop')}`, "
                f"explorer_ready=`{ts_m.get('explorer_ready')}`"
            )
    lines += [
        "",
        f"### Milestones ({len(report['milestones'])})",
    ]
    if report["milestones"]:
        ms_items = [
            f"`{m['name']}`" + (f" ({m['ts_s']}s)" if m["ts_s"] is not None else "")
            for m in report["milestones"]
        ]
        lines.append(", ".join(ms_items))
    else:
        lines.append("(none)")

    lines += [
        "",
        f"### `[fex-slow-sys]` (total {report['slow_sys']['total_ms']} ms)",
        "| sys | module | ms | count |",
        "| ---: | --- | ---: | ---: |",
    ]
    for row in report["slow_sys"]["by_sys_module"][:15]:
        lines.append(f"| {row['sys']} | `{row['module']}` | {row['ms']} | {row['count']} |")
    if not report["slow_sys"]["by_sys_module"]:
        lines.append("| - | (none) | 0 | 0 |")
    by_tsm = report["slow_sys"].get("by_tid_sys_mod") or []
    if by_tsm:
        lines += [
            "",
            "### `[fex-slow-sys]` By `(tid, sys_name, mod)`",
            "| tid | sys_name | module | stage | count | total_ms | max_ms |",
            "| ---: | --- | --- | --- | ---: | ---: | ---: |",
        ]
        for row in by_tsm[:15]:
            lines.append(
                f"| {row['tid']} | `{row['sys_name']}` | `{row['module']}` | `{row['stage']}` | "
                f"{row['count']} | {row['total_ms']} | {row['max_ms']} |"
            )

    slow_total_ms = report["slow_sys"]["total_ms"] or 0
    lines += [
        "",
        "### `[fex-slow-sys]` Top-5 Syscalls",
        "| sys | ms | count | max_ms | pct% |",
        "| ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in report.get("slow_sys_by_nr", [])[:5]:
        pct_s = f"{round(100.0 * row['ms'] / slow_total_ms, 1)}%" if slow_total_ms > 0 else "0.0%"
        lines.append(f"| {row['sys']} | {row['ms']} | {row['count']} | {row['max_ms']} | {pct_s} |")
    if not report.get("slow_sys_by_nr"):
        lines.append("| - | 0 | 0 | 0 | 0.0% |")
    slow_names = [f"{r['sys']}={syscall_name(r['sys'])}" for r in report.get("slow_sys_by_nr", [])[:5] if syscall_name(r["sys"])]
    if slow_names:
        lines.append(f"- syscall_names: `{', '.join(slow_names)}`")

    sample_total_hits = report["sample"]["total_hits"] or 0
    lines += [
        "",
        f"### `[fex-sample]` Hotspots (total {report['sample']['total_hits']} hits)",
        "| module | hits | dt_ms | pct% |",
        "| --- | ---: | ---: | ---: |",
    ]
    for row in report["sample"]["by_module"][:15]:
        pct_s = f"{round(100.0 * row['hits'] / sample_total_hits, 1)}%" if sample_total_hits > 0 else "0.0%"
        lines.append(f"| `{row['module']}` | {row['hits']} | {row['dt_ms']} | {pct_s} |")
    if not report["sample"]["by_module"]:
        lines.append("| (none) | 0 | 0 | 0.0% |")
    per_tid = report.get("per_tid_breakdown") or []
    if per_tid:
        lines += [
            "",
            "### Per-TID Breakdown",
            "| tid | sample_hits | sample_dt_ms | top_sample_mod | slow_sys_hits | slow_sys_ms | top_slow_sys_mod |",
            "| ---: | ---: | ---: | --- | ---: | ---: | --- |",
        ]
        for trow in per_tid[:15]:
            lines.append(
                f"| {trow['tid']} | {trow['sample_hits']} | {trow['sample_dt_ms']} | "
                f"`{trow.get('top_sample_module') or '-'}` | {trow['slow_sys_hits']} | {trow['slow_sys_ms']} | "
                f"`{trow.get('top_slow_sys_module') or '-'}` |"
            )
    if report["sample"].get("by_sys"):
        lines += [
            "",
            "### `[fex-sample]` Top-5 Syscalls (reason=1)",
            "| sys | name | hits |",
            "| ---: | --- | ---: |",
        ]
        for srow in report["sample"]["by_sys"][:5]:
            lines.append(f"| {srow['sys']} | {srow.get('name') or '-'} | {srow['hits']} |")
    if report["sample"].get("syscall_dense_windows"):
        sds = report["sample"].get("syscall_dense_summary") or {}
        lines += [
            "",
            f"### `[fex-sample]` Syscall-Dense Windows (windows={sds.get('window_count')}, avg={sds.get('avg_ms_per_sys')} ms/sys)",
            "| tid | sys | name | module | dt_ms | sys_delta/steps_delta | ms_per_sys |",
            "| ---: | ---: | --- | --- | ---: | ---: | ---: |",
        ]
        for wrow in report["sample"]["syscall_dense_windows"][:10]:
            lines.append(
                f"| {wrow['tid']} | {wrow.get('sys') or '-'} | {wrow.get('name') or '-'} | "
                f"`{wrow['module']}` | {wrow['dt_ms']} | {wrow['sys_delta']}/{wrow['steps_delta']} | {wrow['ms_per_sys']} |"
            )

    lines += [
        "",
        f"### `[fex-spin-sys]` (total {report['spin_sys']['total_hits']} hits)",
        "| module | hits | syscalls |",
        "| --- | ---: | ---: |",
    ]
    for row in report["spin_sys"]["by_module"][:15]:
        lines.append(f"| `{row['module']}` | {row['hits']} | {row['syscalls']} |")
    if not report["spin_sys"]["by_module"]:
        lines.append("| (none) | 0 | 0 |")

    lines += [
        "",
        f"### `[fex-mmap]` `err=-17` (EEXIST) Retries (total {report['mmap']['total_eexist_retries']} / {report['mmap']['total_events']} events)",
        "| tid | EEXIST retries |",
        "| ---: | ---: |",
    ]
    for row in report["mmap"]["eexist_by_tid"]:
        lines.append(f"| {row['tid']} | {row['eexist_retries']} |")
    if not report["mmap"]["eexist_by_tid"]:
        lines.append("| - | 0 |")
    if report["mmap"].get("eexist_by_module"):
        lines += [
            "",
            "| module | EEXIST retries |",
            "| --- | ---: |",
        ]
        for row in report["mmap"]["eexist_by_module"][:10]:
            lines.append(f"| `{row['module']}` | {row['eexist_retries']} |")

    gpu = report.get("gpu") or {}
    if (
        gpu.get("gpu_presents") is not None
        or (gpu.get("uncapturederror_count") or 0) > 0
        or (gpu.get("wgsl_gpu_warning_count") or 0) > 0
        or report.get("gpu_backend")
    ):
        lines += [
            "",
            "### GPU / WGSL Diagnostics",
        ]
        if report.get("gpu_backend"):
            lines.append(f"- GPU Backend: `{report['gpu_backend']}`")
        lines.append(
            f"- gpu_presents=`{gpu.get('gpu_presents')}`, uncapturederror=`{gpu.get('uncapturederror_count')}`, wgsl_gpu_warnings=`{gpu.get('wgsl_gpu_warning_count')}`"
        )

    ws = report.get("wineserver") or {}
    if any(ws.get(k) is not None for k in ("ready", "sock", "wineprefix_stat", "mode", "pid", "exited", "wasm64", "dir_mismatch")):
        lines += [
            "",
            "### Wineserver Diagnostics",
            f"- ready: `{ws.get('ready')}` (elapsed_s=`{ws.get('elapsed_s')}`, reason=`{ws.get('reason')}`, mode=`{ws.get('mode')}`)",
            f"- sock: `{ws.get('sock')}`",
            f"- wineprefix_stat: `{json.dumps(ws.get('wineprefix_stat'), sort_keys=True)}`",
        ]
        if ws.get("pid") is not None or ws.get("wasm64") is not None:
            lines.append(f"- pid: `{ws.get('pid')}`, wasm64: `{ws.get('wasm64')}`")
        if ws.get("exited") is not None:
            lines.append(f"- exited: `{json.dumps(ws.get('exited'), sort_keys=True)}`")
        if ws.get("dir_mismatch") is not None:
            lines.append(f"- dir_mismatch: `{json.dumps(ws.get('dir_mismatch'), sort_keys=True)}`")
    if report.get("audio_probe"):
        ap = report["audio_probe"]
        lines += [
            "",
            "### Audio Probe Telemetry",
            f"- open_ok: `{ap.get('open_ok')}`, write_ok: `{ap.get('write_ok')}`, whdr_done: `{ap.get('whdr_done')}`, probe_ok: `{ap.get('probe_ok')}`",
        ]
        if ap.get("audio_status") is not None:
            lines.append(f"- audio_status: `{ap.get('audio_status')}`")
        if ap.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(ap['fail_markers'])}`")
    if report.get("input_probe"):
        ip = report["input_probe"]
        lines += [
            "",
            "### Input Probe Telemetry",
            f"- createwin_ok: `{ip.get('createwin_ok')}`, cdp_dispatched: `{ip.get('cdp_dispatched')}`, key_ok: `{ip.get('key_ok')}`, mouse_move_ok: `{ip.get('mouse_move_ok')}`, mouse_click_ok: `{ip.get('mouse_click_ok')}`, probe_ok: `{ip.get('probe_ok')}`",
        ]
        if ip.get("cdp_kv"):
            lines.append(f"- cdp_kv: `{json.dumps(ip['cdp_kv'], sort_keys=True)}`")
        if ip.get("input_status") is not None:
            lines.append(f"- input_status: `{ip.get('input_status')}`")
        if ip.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(ip['fail_markers'])}`")
        if isinstance(ip.get("latencies"), dict) and ip["latencies"]:
            lat_parts = [f"{k}={v:.3f}s" for k, v in ip["latencies"].items()]
            lines.append(f"- latencies: `{', '.join(lat_parts)}`")
        if ip.get("warning") and isinstance(ip["warning"], dict) and ip["warning"].get("message"):
            lines.append(f"- WARNING: `{ip['warning']['message']}`")
    if report.get("wayland_input"):
        wl = report["wayland_input"]
        lines += [
            "",
            "### Wayland Input Diagnostics",
            (
                f"- PollDisplayEvents: calls=`{wl.get('poll_calls')}`, "
                f"nonzero_calls=`{wl.get('poll_nonzero_calls')}`, "
                f"events=`{wl.get('poll_events')}`, "
                f"events_returned=`{wl.get('poll_events_returned')}`"
            ),
            (
                f"- Forwarded: key=`{wl.get('forward_key')}`, "
                f"motion=`{wl.get('forward_motion')}`, "
                f"button=`{wl.get('forward_button')}`, "
                f"sids=`{wl.get('sids')}`"
            ),
            (
                f"- Listeners: seat=`{wl.get('add_listener_seat', 0)}`, "
                f"keyboard=`{wl.get('add_listener_keyboard', 0)}`, "
                f"pointer=`{wl.get('add_listener_pointer', 0)}`"
            ),
        ]
    if report.get("wow64_probe"):
        wp = report["wow64_probe"]
        mode_part = f"mode: `{wp['mode']}`, " if wp.get("mode") else ""
        lines += [
            "",
            "### WoW64 Probe Telemetry",
            f"- {mode_part}probe_ok: `{wp.get('probe_ok')}`, markers: `{', '.join(wp.get('markers') or []) or 'none'}`",
        ]
        if wp.get("stages"):
            lines.append(f"- stages: `{', '.join(wp['stages'])}`")
        if wp.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(wp['fail_markers'])}`")
        if wp.get("seh_failures"):
            seh_str = ", ".join(
                f"{s['marker']} code={s.get('code') or '?'} addr={s.get('addr') or '?'}"
                for s in wp["seh_failures"]
            )
            lines.append(f"- seh_failures: `{seh_str}`")
        if wp.get("veh_events"):
            veh_str = ", ".join(
                f"{v['marker']} code={v.get('code') or '?'} addr={v.get('addr') or '?'}"
                for v in wp["veh_events"]
            )
            lines.append(f"- veh_events: `{veh_str}`")
        if isinstance(wp.get("d3d11_pre_call_stages"), dict):
            pc_parts = []
            for st_name, st_info in wp["d3d11_pre_call_stages"].items():
                details = [f"ok={st_info.get('ok')}"]
                if "err" in st_info:
                    details.append(f"err={st_info['err']}")
                if "hr" in st_info:
                    details.append(f"hr={st_info['hr']}")
                if "adapters" in st_info:
                    details.append(f"adapters={st_info['adapters']}")
                pc_parts.append(f"{st_name}({', '.join(details)})")
            lines.append(f"- d3d11_pre_call: `{', '.join(pc_parts)}`")
    if report.get("wow64_stages") or report.get("wow64_d3d_stage"):
        wstages = report.get("wow64_stages") or []
        wds = report.get("wow64_d3d_stage") or {}
        if not wstages and isinstance(wds, dict):
            wstages = [
                {
                    "api": api_name,
                    "stage": st_name,
                    "dt_ms": st_info.get("dt_ms"),
                    "delta_ms": st_info.get("delta_ms"),
                    "ts_s": st_info.get("ts_s"),
                }
                for api_name, api_map in wds.items()
                if isinstance(api_map, dict)
                for st_name, st_info in api_map.items()
                if isinstance(st_info, dict)
            ]
        lines += [
            "",
            "### WoW64 D3D Stage Timings",
            "| api | stage | dt_ms | delta_ms | ts_s |",
            "| --- | --- | ---: | ---: | ---: |",
        ]
        for ws in wstages:
            dt_str = str(ws["dt_ms"]) if ws.get("dt_ms") is not None else "-"
            dlt_str = str(ws["delta_ms"]) if ws.get("delta_ms") is not None else "-"
            ts_str = str(ws["ts_s"]) if ws.get("ts_s") is not None else "-"
            lines.append(f"| `{ws['api']}` | `{ws['stage']}` | {dt_str} | {dlt_str} | {ts_str} |")
        if isinstance(wds, dict):
            for api_name in ("d3d9", "d3d11"):
                api_map = wds.get(api_name)
                if not isinstance(api_map, dict) or not api_map:
                    continue
                cs_dt = (api_map.get("create_swapchain") or {}).get("dt_ms")
                dr_dt = (api_map.get("draw") or {}).get("dt_ms")
                pr_dt = (api_map.get("present") or {}).get("dt_ms")
                cs_to_dr = (api_map.get("draw") or {}).get("create_swapchain_to_draw_ms")
                if cs_to_dr is None and cs_dt is not None and dr_dt is not None:
                    cs_to_dr = dr_dt - cs_dt
                dr_to_pr = (api_map.get("present") or {}).get("draw_to_present_ms")
                if dr_to_pr is None and dr_dt is not None and pr_dt is not None:
                    dr_to_pr = pr_dt - dr_dt
                lines += [
                    "",
                    f"#### WoW64 {api_name} Stage Timings",
                ]
                if cs_to_dr is not None or dr_to_pr is not None:
                    lines.append(
                        f"- {api_name}_draw_deltas_ms: create_swapchain->draw=`{cs_to_dr}`, draw->present=`{dr_to_pr}`"
                    )
                lines += [
                    "| stage | dt_ms | delta_ms | ts_s |",
                    "| --- | ---: | ---: | ---: |",
                ]
                for st_name, st_info in api_map.items():
                    if not isinstance(st_info, dict):
                        continue
                    dt_str = str(st_info["dt_ms"]) if st_info.get("dt_ms") is not None else "-"
                    dlt_str = str(st_info["delta_ms"]) if st_info.get("delta_ms") is not None else "-"
                    ts_str = str(st_info["ts_s"]) if st_info.get("ts_s") is not None else "-"
                    lines.append(f"| `{st_name}` | {dt_str} | {dlt_str} | {ts_str} |")
    if report.get("minigame") or report.get("d3d11_minigame"):
        mg = report.get("minigame") or report["d3d11_minigame"]
        lines += [
            "",
            "### D3D11 Minigame Telemetry",
            f"- ok: `{mg.get('ok')}`, minigame_ok: `{mg.get('minigame_ok')}`, ready_ok: `{mg.get('ready_ok')}`, "
            f"input_changed_frame_ok: `{mg.get('input_changed_frame_ok')}`, exit_ok: `{mg.get('exit_ok')}`",
        ]
        if mg.get("ready_to_input_changed_s") is not None or mg.get("ready_to_exit_s") is not None:
            lines.append(
                f"- latencies_s: ready->input_changed=`{mg.get('ready_to_input_changed_s')}`, "
                f"ready->exit=`{mg.get('ready_to_exit_s')}`"
            )
        if mg.get("frame_states"):
            lines.append(
                f"- frame_states ({mg.get('distinct_frame_states')} distinct): `{', '.join(mg['frame_states'])}`"
            )
        if mg.get("input_deltas"):
            lines.append(f"- input_deltas: `{', '.join(mg['input_deltas'])}`")
        if mg.get("pixel_changes"):
            lines.append(
                f"- pixel_change: `{mg.get('pixel_change')}` (samples: `{', '.join(str(x) for x in mg['pixel_changes'])}`)"
            )
        if mg.get("pixel_readbacks"):
            lines.append(
                f"- pixel_readbacks: `{', '.join(r['raw'] for r in mg['pixel_readbacks'])}`"
            )
        if mg.get("readback_all_zero"):
            lines.append("- WARNING: `MINIGAME_PIXEL_READBACK all-zero (bg=0x00000000, player=0x00000000)`")
        if isinstance(mg.get("frame_diff"), dict):
            fd = mg["frame_diff"]
            lines.append(
                f"- frame_diff: ok=`{fd.get('ok')}`, differingPixels=`{fd.get('differingPixels')}`, "
                f"readyNonZero=`{fd.get('readyNonZero')}`, inputChangedNonZero=`{fd.get('inputChangedNonZero')}`"
            )
        if mg.get("stages"):
            lines += [
                "",
                "#### D3D11 Minigame Stage Timings",
                "| stage | dt_ms | delta_ms | ts_s |",
                "| --- | ---: | ---: | ---: |",
            ]
            for ms_item in mg["stages"]:
                dt_str = str(ms_item["dt_ms"]) if ms_item.get("dt_ms") is not None else "-"
                dlt_str = str(ms_item["delta_ms"]) if ms_item.get("delta_ms") is not None else "-"
                ts_str = str(ms_item["ts_s"]) if ms_item.get("ts_s") is not None else "-"
                lines.append(f"| `{ms_item['stage']}` | {dt_str} | {dlt_str} | {ts_str} |")
        if mg.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(mg['fail_markers'])}`")
    if report.get("gpu_errors"):
        ge = report["gpu_errors"]
        lines += [
            "",
            f"### GPU Errors (total={ge.get('total_count', 0)}, unique={ge.get('unique_count', 0)})",
            "| count | message |",
            "| ---: | --- |",
        ]
        for item in ge.get("errors") or []:
            lines.append(f"| {item['count']} | `{item['message']}` |")
    if report.get("gpu_trace_summary"):
        gts = report["gpu_trace_summary"]
        lines += [
            "",
            "### GPU Trace Summary",
            f"- entries=`{gts.get('total_entries', 0)}`, presents=`{gts.get('presents', 0)}`, "
            f"src_zero_presents=`{gts.get('src_zero_presents', 0)}`, dirty_false_presents=`{gts.get('dirty_false_presents', 0)}`, "
            f"beginRenderPass=`{gts.get('begin_render_pass', 0)}`, draws=`{gts.get('draws', 0)}`, "
            f"copyImageToBuffer=`{gts.get('copy_image_to_buffer', 0)}`, clearColor=`{gts.get('clear_color', 0)}`, "
            f"buffer_readback=`{gts.get('buffer_readback', 0)}`",
        ]
        if gts.get("warning"):
            lines.append(f"- {gts['warning']}")
    if report.get("split_proc_samples"):
        sps = report["split_proc_samples"]
        lines += [
            "",
            f"### `[SPLIT-PROC]` Samples ({len(sps)})",
            "| ts_s | pid | comm | wchan | fd0 |",
            "| ---: | ---: | --- | --- | --- |",
        ]
        for row in sps:
            lines.append(
                f"| {row.get('ts_s', '-')} | {row.get('pid', '-')} | `{row.get('comm') or '-'}` | `{row.get('wchan') or '-'}` | `{row.get('fd0') or '-'}` |"
            )
        spa = report.get("split_proc_attribution")
        if isinstance(spa, dict) and spa.get("by_process"):
            lines += [
                "",
                "#### `[SPLIT-PROC]` Per-Process Latency Attribution",
                f"- dominant: overall=`{spa.get('dominant_process')}`, user32_load=`{spa.get('user32_load_dominant')}`, teardown=`{spa.get('teardown_dominant')}`",
                "| scope | process | samples | share_pct | estimated_ms | span_s | top_wchan |",
                "| --- | --- | ---: | ---: | ---: | ---: | --- |",
            ]
            for pname, pinfo in spa["by_process"].items():
                top_w = pinfo["top_wchans"][0]["wchan"] if pinfo.get("top_wchans") else "-"
                est_s = str(pinfo["estimated_ms"]) if pinfo.get("estimated_ms") is not None else "-"
                lines.append(
                    f"| `overall` | `{pname}` | {pinfo['sample_count']} | {pinfo['share_pct']}% | {est_s} | {pinfo['span_s']} | `{top_w}` |"
                )
            for ph_name in ("user32_load", "teardown"):
                ph_info = (spa.get("by_phase") or {}).get(ph_name)
                if isinstance(ph_info, dict) and ph_info.get("by_process"):
                    for pname, pinfo in ph_info["by_process"].items():
                        top_w = pinfo["top_wchans"][0]["wchan"] if pinfo.get("top_wchans") else "-"
                        est_s = str(pinfo["estimated_ms"]) if pinfo.get("estimated_ms") is not None else "-"
                        lines.append(
                            f"| `{ph_name}` | `{pname}` | {pinfo['sample_count']} | {pinfo['share_pct']}% | {est_s} | {pinfo['span_s']} | `{top_w}` |"
                        )
    if report.get("wow64_child_liveness"):
        wcl = report["wow64_child_liveness"]
        wcs = report.get("wow64_child_summary")
        lines += [
            "",
            f"### `[WOW64-CHILD]` Liveness ({len(wcl)})",
        ]
        if isinstance(wcs, dict):
            lines.append(
                f"- summary: classification=`{wcs.get('classification')}`, total_d_stime=`{wcs.get('total_d_stime')}`, "
                f"CPU_BOUND=`{wcs.get('cpu_bound_count')}`, BLOCKED=`{wcs.get('blocked_count')}`"
            )
        lines += [
            "| t_s | pid | tid | st | comm | stime | d_stime | classification |",
            "| ---: | ---: | ---: | --- | --- | ---: | ---: | --- |",
        ]
        for row in wcl:
            cls_label = "CPU_BOUND" if (row["st"] == "R" and row["d_stime"] > 0) else ("BLOCKED" if (row["st"] == "S" and row["d_stime"] == 0) else "OTHER")
            lines.append(
                f"| {row['t_s']} | {row['pid']} | {row['tid']} | `{row['st']}` | `{row['comm']}` | {row['stime']} | {row['d_stime']} | `{cls_label}` |"
            )
    if report.get("vulkan_readback"):
        vr = report["vulkan_readback"]
        lines += [
            "",
            "### Vulkan Readback",
            f"- ok: `{vr.get('ok')}`, coherent_ok: `{vr.get('coherent_ok')}`, mismatch: `{vr.get('mismatch')}`, ts_s: `{vr.get('ts_s')}`",
        ]
        for ln in vr.get("lines") or []:
            lines.append(f"- `{ln}`")
    if report.get("gpu_present_pixel_samples"):
        gpx = report["gpu_present_pixel_samples"]
        lines += [
            "",
            f"### GPU Present Pixel Samples ({len(gpx)})",
            "| present | size | nonZero | centerRgba |",
            "| ---: | --- | ---: | --- |",
        ]
        for row in gpx:
            sz = f"{row.get('w')}x{row.get('h')}" if (row.get("w") is not None and row.get("h") is not None) else "-"
            lines.append(
                f"| {row.get('present', '-')} | {sz} | {row.get('nonZero', '-')} | `{row.get('centerRgba', '-')}` |"
            )
    if report.get("black_frame_diagnosis"):
        bfd = report["black_frame_diagnosis"]
        lines += [
            "",
            "### Black Frame Diagnosis",
            f"- {bfd.get('summary')}",
        ]
    if report.get("canvas_live_samples"):
        cls_list = report["canvas_live_samples"]
        lines += [
            "",
            "### Live Canvas Samples",
            "| round | phase | size | nonZero | uniq | presents | gs |",
            "| ---: | --- | --- | ---: | ---: | ---: | --- |",
        ]
        for cs in cls_list:
            w = cs.get("w")
            h = cs.get("h")
            sz = f"{w}x{h}" if (w is not None and h is not None) else "-"
            lines.append(
                f"| {cs.get('round')} | `{cs.get('phase')}` | {sz} | {cs.get('nonZero', '-')} | "
                f"{cs.get('uniq', '-')} | {cs.get('presents', '-')} | `{cs.get('gs', '-')}` |"
            )
    if report.get("sigmask"):
        sm = report["sigmask"]
        lines += [
            "",
            "### `[fex-sigmask]` Signal Mask Cache",
            f"- processes=`{sm.get('processes')}`, lazy_skipped=`{sm.get('lazy_skipped')}`, "
            f"strict_applied=`{sm.get('strict_applied')}`, lazy_applied=`{sm.get('lazy_applied')}`, "
            f"flushes=`{sm.get('flushes')}`, uncovered_bits=`{sm.get('uncovered_bits')}`, "
            f"skip_rate_pct=`{sm.get('skip_rate_pct')}%`",
        ]
    if report.get("watchdog_procs"):
        wprocs = report["watchdog_procs"]
        lines += [
            "",
            f"### `[WATCHDOG-PROC]` Stall Live Processes ({len(wprocs)})",
            "| t_s | pid | ppid | comm | state | stime |",
            "| ---: | ---: | ---: | --- | --- | ---: |",
        ]
        for wp_proc in wprocs:
            lines.append(
                f"| {wp_proc['t_s']} | {wp_proc['pid']} | {wp_proc['ppid']} | `{wp_proc['comm']}` | `{wp_proc['state']}` | {wp_proc['stime']} |"
            )
    if report.get("launcher_overhead"):
        lo = report["launcher_overhead"]
        lo_procs = lo.get("processes") or {}
        lines += [
            "",
            "### Launcher Overhead (start.exe / conhost.exe)",
            "| comm | pids | samples | max_stime | elapsed_s | first_t_s | last_t_s |",
            "| --- | --- | ---: | ---: | ---: | ---: | ---: |",
        ]
        for comm_name in ("start.exe", "conhost.exe"):
            if comm_name not in lo_procs:
                continue
            p = lo_procs[comm_name]
            pids_str = ", ".join(str(pid) for pid in (p.get("pids") or [])) or "-"
            max_st = str(p["max_stime"]) if p.get("max_stime") is not None else "-"
            el_s = str(p["elapsed_s"]) if p.get("elapsed_s") is not None else "-"
            ft_s = str(p["first_t_s"]) if p.get("first_t_s") is not None else "-"
            lt_s = str(p["last_t_s"]) if p.get("last_t_s") is not None else "-"
            lines.append(
                f"| `{comm_name}` | `{pids_str}` | {p.get('samples', 0)} | {max_st} | {el_s} | {ft_s} | {lt_s} |"
            )
    if report.get("guest_oom"):
        goom = report["guest_oom"]
        lines += [
            "",
            "### Guest OOM / Signal-Kill Diagnostics",
            f"- classification: `{goom.get('classification')}`, app_exit_code: `{goom.get('app_exit_code')}`, "
            f"signal: `{goom.get('signal')}`, oom_detected: `{goom.get('oom_detected')}`, runner_timeout: `{goom.get('runner_timeout')}`",
        ]
        if (
            goom.get("min_mem_available_kb") is not None
            or goom.get("mem_total_kb") is not None
            or goom.get("baseline_mem_available_kb") is not None
        ):
            lines.append(
                f"- guest_meminfo_kb: MemTotal=`{goom.get('mem_total_kb')}`, "
                f"baseline_MemAvailable=`{goom.get('baseline_mem_available_kb')}`, "
                f"exit_MemAvailable=`{goom.get('exit_mem_available_kb')}`, "
                f"delta=`{goom.get('mem_available_delta_kb')}`, "
                f"min_MemAvailable=`{goom.get('min_mem_available_kb')}`, last_MemAvailable=`{goom.get('last_mem_available_kb')}`"
            )
        if goom.get("killed_processes"):
            kp_str = ", ".join(f"pid={k['pid']}({k['comm']})" for k in goom["killed_processes"])
            lines.append(f"- killed_processes: `{kp_str}`")
        if goom.get("kmsg_oom_lines"):
            lines.append(f"- kmsg_oom_lines: `{' | '.join(goom['kmsg_oom_lines'][:5])}`")
        if goom.get("oom_lines"):
            lines.append(f"- oom_lines: `{' | '.join(goom['oom_lines'][:5])}`")
    if report.get("startup_split"):
        sp = report["startup_split"]
        lines += [
            "",
            "### Startup Split",
            f"- ok: `{sp.get('ok')}`, noop_ms: `{sp.get('noop_ms')}`, win_ms: `{sp.get('win_ms')}`, win_overhead_ms: `{sp.get('win_overhead_ms')}`",
            f"- noop: launch_ts_ms=`{sp.get('noop_launch_ts_ms')}`, entry=`{sp.get('noop_entry')}`, exit_status=`{sp.get('noop_exit_status')}`, exit_ts_ms=`{sp.get('noop_exit_ts_ms')}`, dt_ms=`{sp.get('noop_dt_ms')}`",
            f"- win: launch_ts_ms=`{sp.get('win_launch_ts_ms')}`, entry=`{sp.get('win_entry')}`, createwin_ok=`{sp.get('win_createwin_ok')}`, first_msg_ok=`{sp.get('win_first_msg_ok')}`, exit_status=`{sp.get('win_exit_status')}`, exit_ts_ms=`{sp.get('win_exit_ts_ms')}`, dt_ms=`{sp.get('win_dt_ms')}`, teardown_ms=`{sp.get('split_win_teardown_ms')}`",
        ]
        if sp.get("win_stages"):
            ws_raw = sp["win_stages"]
            if isinstance(ws_raw, list):
                ws_parts = [
                    f"{s['stage']}={s.get('dt_ms')}ms(total={s.get('total_ms')}ms)"
                    for s in ws_raw
                    if isinstance(s, dict) and "stage" in s
                ]
                if ws_parts:
                    lines.append(f"- win_stages_ms: `{', '.join(ws_parts)}`")
            elif isinstance(ws_raw, dict):
                r_ws_parts = []
                for rk, rv in ws_raw.items():
                    if isinstance(rv, dict) and "dt_ms" not in rv:
                        st_s = ", ".join(
                            f"{sk}={sv.get('dt_ms')}ms(total={sv.get('total_ms')}ms)" if isinstance(sv, dict) else f"{sk}={sv}ms"
                            for sk, sv in rv.items()
                        )
                        r_ws_parts.append(f"{rk}({st_s})")
                    elif isinstance(rv, dict):
                        r_ws_parts.append(f"{rk}={rv.get('dt_ms')}ms(total={rv.get('total_ms')}ms)")
                if r_ws_parts:
                    lines.append(f"- win_stages_ms: `{'; '.join(r_ws_parts)}`")
        if sp.get("win_stages_r1_vs_r2"):
            lines += [
                "",
                "#### Startup Split `win_stages` (Round 1 -> Round 2)",
                "| Stage | Round 1 | Round 2 | Delta | Speedup |",
                "| --- | ---: | ---: | ---: | ---: |",
            ]
            for ws_row in sp["win_stages_r1_vs_r2"]:
                r1_s = f"{ws_row['r1_ms']}ms" if ws_row.get("r1_ms") is not None else "-"
                r2_s = f"{ws_row['r2_ms']}ms" if ws_row.get("r2_ms") is not None else "-"
                d_s = f"{ws_row['delta_ms']:+d}ms" if ws_row.get("delta_ms") is not None else "-"
                sp_s = f"{ws_row['speedup']}x" if ws_row.get("speedup") is not None else "-"
                lines.append(f"| `{ws_row['stage']}` | {r1_s} | {r2_s} | {d_s} | {sp_s} |")
        if sp.get("win_user32_loaded_from_entry_s") is not None or sp.get("win_createwin_from_entry_s") is not None or sp.get("win_first_msg_from_createwin_s") is not None:
            lines.append(
                f"- win_deltas_s: entry->user32=`{sp.get('win_user32_loaded_from_entry_s')}`, entry->createwin=`{sp.get('win_createwin_from_entry_s')}`, createwin->first_msg=`{sp.get('win_first_msg_from_createwin_s')}`"
            )
        if sp.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(sp['fail_markers'])}`")
        pb = sp.get("phase_breakdown")
        if isinstance(pb, dict) and pb:
            lines += [
                "",
                "#### Startup Split Phase Breakdown",
                "| phase | sample (hits / dt_ms) | slow_sys (cnt / ms) | thr (events / tids) | top_sample_mods | top_slow_sys |",
                "| --- | ---: | ---: | ---: | --- | --- |",
            ]
            for phase in (
                "explorer",
                "pe_noop",
                "pe_win_pre_createwin",
                "pe_win_user32_load",
                "pe_win_window_create",
                "pe_win_post_createwin",
            ):
                if phase not in pb:
                    continue
                p_data = pb.get(phase) or {}
                sm = p_data.get("sample") or {}
                ss = p_data.get("slow_sys") or {}
                th = p_data.get("thr") or {}
                top_mods = ", ".join(f"{m['module']}({m['dt_ms']}ms)" for m in (sm.get("top_modules") or [])[:3]) or "-"
                top_sys = ", ".join(f"sys={s}({ms}ms)" for s, ms in list((ss.get("by_sys") or {}).items())[:3]) or "-"
                lines.append(
                    f"| `{phase}` | {sm.get('hits', 0)} / {sm.get('dt_ms', 0)}ms | "
                    f"{ss.get('count', 0)} / {ss.get('total_ms', 0)}ms | "
                    f"{th.get('events', 0)} / {th.get('tid_count', 0)} | {top_mods} | {top_sys} |"
                )
        tb = sp.get("tid_breakdown")
        if isinstance(tb, dict) and (tb.get("attribution_source") == "tid_fallback" or tb.get("explorer_pid") is not None):
            ex_tb = tb.get("explorer") or {}
            ch_tb = tb.get("child") or {}
            lines.append(
                f"- tid_breakdown (source=`{tb.get('attribution_source')}`, explorer_pid=`{tb.get('explorer_pid')}`): "
                f"explorer=`{ex_tb.get('sample_hits', 0)} hits/{ex_tb.get('sample_dt_ms', 0)}ms sample, {ex_tb.get('slow_sys_count', 0)} cnt/{ex_tb.get('slow_sys_ms', 0)}ms slow_sys`, "
                f"child=`{ch_tb.get('sample_hits', 0)} hits/{ch_tb.get('sample_dt_ms', 0)}ms sample, {ch_tb.get('slow_sys_count', 0)} cnt/{ch_tb.get('slow_sys_ms', 0)}ms slow_sys`"
            )
        if sp.get("app_sample_warning"):
            lines.append(f"- {sp['app_sample_warning']}")
        uvc = sp.get("user32_vs_window_create")
        if isinstance(uvc, dict) and uvc:
            u_d = uvc.get("pe_win_user32_load") or {}
            w_d = uvc.get("pe_win_window_create") or {}
            def _fmt_uvc_mods(d: dict[str, Any]) -> str:
                return ", ".join(f"{m['module']}({m['dt_ms']}ms)" for m in (d.get("top_modules") or [])[:3]) or "-"
            def _fmt_uvc_syscalls(d: dict[str, Any]) -> str:
                parts = []
                for s in (d.get("top_slow_syscalls") or [])[:3]:
                    nm = f"({s['name']})" if s.get("name") else ""
                    parts.append(f"sys={s['sys']}{nm}:{s['ms']}ms")
                return ", ".join(parts) or "-"
            lines += [
                "",
                "#### `pe_win_user32_load` vs `pe_win_window_create`",
                "| metric | `pe_win_user32_load` | `pe_win_window_create` |",
                "| --- | --- | --- |",
                f"| total_sample_dt_ms | {u_d.get('total_sample_dt_ms', 0)}ms ({u_d.get('sample_hits', 0)} hits) | {w_d.get('total_sample_dt_ms', 0)}ms ({w_d.get('sample_hits', 0)} hits) |",
                f"| total_slow_sys_ms | {u_d.get('total_slow_sys_ms', 0)}ms ({u_d.get('slow_sys_count', 0)} cnt) | {w_d.get('total_slow_sys_ms', 0)}ms ({w_d.get('slow_sys_count', 0)} cnt) |",
                f"| top_modules | {_fmt_uvc_mods(u_d)} | {_fmt_uvc_mods(w_d)} |",
                f"| top_slow_syscalls | {_fmt_uvc_syscalls(u_d)} | {_fmt_uvc_syscalls(w_d)} |",
            ]
        cc_xref = sp.get("code_cache_by_round")
        if isinstance(cc_xref, dict) and cc_xref:
            parts = [
                f"{rk}(hits={rv.get('hits', 0)},misses={rv.get('misses', 0)},compileMs={rv.get('totalCompileMs', 0)},lazyMatMs={rv.get('lazyMaterializeMs', 0)},hydrated={rv.get('hydratedEntries', 0)},hydratedMs={rv.get('hydratedMs', 0)})"
                for rk, rv in cc_xref.items()
            ]
            lines.append(f"- code_cache_xref: `{', '.join(parts)}`")
    if report.get("wine_diag"):
        wd = report["wine_diag"]
        lines += [
            "",
            "### Wine / `[APP]` Diagnostics",
            f"- loaded_dlls ({wd.get('loaded_dll_count', 0)}): `{', '.join(wd.get('loaded_dlls') or []) or 'none'}`",
            f"- errors=`{wd.get('error_count', 0)}`, seh=`{wd.get('seh_count', 0)}`, vulkan=`{wd.get('vulkan_count', 0)}`, "
            f"process=`{wd.get('process_count', 0)}`, dxvk_info=`{wd.get('dxvk_info_count', 0)}`, dxvk_err=`{wd.get('dxvk_err_count', 0)}`",
        ]
        if wd.get("first_error"):
            lines.append(f"- first_error: `{wd['first_error']}`")
        if wd.get("dxvk_d3d11_lines"):
            lines.append(f"- dxvk_d3d11 ({len(wd['dxvk_d3d11_lines'])}): `{' | '.join(wd['dxvk_d3d11_lines'][:5])}`")
        if wd.get("dxvk_err_lines"):
            lines.append(f"- dxvk_errors ({len(wd['dxvk_err_lines'])}): `{' | '.join(wd['dxvk_err_lines'][:5])}`")
        if wd.get("vk_create_device_lines"):
            lines.append(f"- vkCreateDevice ({len(wd['vk_create_device_lines'])}): `{' | '.join(wd['vk_create_device_lines'][:5])}`")
        if wd.get("nt_terminate_process_lines"):
            lines.append(f"- NtTerminateProcess ({len(wd['nt_terminate_process_lines'])}): `{' | '.join(wd['nt_terminate_process_lines'][:5])}`")
        if wd.get("seh_lines"):
            lines.append(f"- wine_seh_traces ({len(wd['seh_lines'])}): `{' | '.join(wd['seh_lines'][:5])}`")
        if wd.get("handle_syscall_faults"):
            hsf_str = ", ".join(
                f"tid={f['tid']} code={f['code']} ip={f['ip']} addr={f['addr']} info1={f.get('info1')} ret={f.get('ret')}"
                for f in wd["handle_syscall_faults"][:5]
            )
            lines.append(f"- handle_syscall_faults ({len(wd['handle_syscall_faults'])}): `{hsf_str}`")
        if wd.get("vulkan_lines"):
            lines.append(f"- wine_vulkan_traces ({len(wd['vulkan_lines'])}): `{' | '.join(wd['vulkan_lines'][:5])}`")
        if wd.get("fail_markers"):
            lines.append(f"- fail_markers: `{', '.join(wd['fail_markers'])}`")
        if wd.get("last_trace"):
            lines.append(f"- last_trace: `{wd['last_trace']}`")
        fs = wd.get("font_stats")
        if isinstance(fs, dict) and (fs.get("trace_font_lines") or 0) > 0:
            lines += [
                "",
                "#### Wine Font Init Stats",
                f"- trace_font_lines=`{fs.get('trace_font_lines', 0)}`, "
                f"unix_face_create_total=`{fs.get('unix_face_create_total', 0)}`, "
                f"unix_face_create_unique=`{fs.get('unix_face_create_unique', 0)}`, "
                f"add_unix_face_count=`{fs.get('add_unix_face_count', 0)}`, "
                f"glyph_metrics_count=`{fs.get('glyph_metrics_count', 0)}`",
            ]
            top_dirs = fs.get("top_font_dirs") or []
            if top_dirs:
                lines += [
                    "| font_dir | count |",
                    "| --- | ---: |",
                ]
                for fd in top_dirs:
                    lines.append(f"| `{fd['dir']}` | {fd['count']} |")
    if report.get("vk_map_diag"):
        vmd = report["vk_map_diag"]
        lines += [
            "",
            "### Vulkan `vkMapMemory` / 32-bit Pointer Diagnostics",
            f"- classification: `{vmd.get('classification')}`, vk_map_32bit_overflow: `{vmd.get('vk_map_32bit_overflow')}`, "
            f"dxvk_map_fail=`{vmd.get('dxvk_map_fail_count', 0)}`, ptr32_overflow=`{vmd.get('ptr32_overflow_count', 0)}`, "
            f"fex_vk_map=`{vmd.get('fex_vk_map_count', 0)}`",
        ]
        if vmd.get("ptr32_overflow_lines"):
            lines.append(f"- ptr32_overflow_lines: `{' | '.join(vmd['ptr32_overflow_lines'][:3])}`")
        if vmd.get("fex_vk_map_lines"):
            lines.append(f"- fex_vk_map_lines: `{' | '.join(vmd['fex_vk_map_lines'][:3])}`")
    if report.get("app_phase_intervals"):
        api = report["app_phase_intervals"]
        lines += [
            "",
            f"### `[APP]` Phase Intervals ({api.get('scope')}, top {len(api.get('top10') or [])} of {api.get('interval_count')}, total `{api.get('total_dt_ms')}ms`)",
            "| # | dt_ms | dt_s | start_s | end_s | from -> to |",
            "| ---: | ---: | ---: | ---: | ---: | --- |",
        ]
        for idx, iv in enumerate(api.get("top10") or [], 1):
            lines.append(
                f"| {idx} | {iv['dt_ms']} | {iv['dt_s']} | {iv['start_ts_s']} | {iv['end_ts_s']} | `{iv['from_event']}` -> `{iv['to_event']}` |"
            )
    if report.get("wasm_traps"):
        traps = report["wasm_traps"]
        lines += [
            "",
            f"### WASM Trap Stack ({len(traps)})",
        ]
        for tf in traps:
            lines.append(f"- `{tf['raw']}`")
    if report.get("jit_traps"):
        jts = report["jit_traps"]
        lines += [
            "",
            f"### JIT Traps ({report.get('jit_trap_count', len(jts))})",
        ]
        for jt in jts:
            lines.append(f"- `{jt['raw']}`")
    if report.get("x_errors"):
        xes = report["x_errors"]
        lines += [
            "",
            f"### X11 Errors ({len(xes)})",
        ]
        xw = report.get("x_error_warning")
        if isinstance(xw, dict) and xw.get("message"):
            lines.append(f"- WARNING: `{xw['message']}`")
        for xe in xes:
            lines.append(
                f"- `{xe.get('error')}` (opcode=`{xe.get('major_opcode')}`, resource=`{xe.get('resource_id')}`)"
            )
    if report.get("wine_errors"):
        wes = report["wine_errors"]
        lines += [
            "",
            f"### Wine Errors ({len(wes)})",
            f"- summary: count=`{len(wes)}`, first=`{wes[0]}`",
        ]
        for we in wes:
            lines.append(f"- `{we}`")
    if report.get("wasm_errors"):
        wasms = report["wasm_errors"]
        lines += [
            "",
            f"### Wasm Errors ({len(wasms)})",
            f"- summary: count=`{len(wasms)}`, first=`{wasms[0]}`",
        ]
        for we in wasms:
            lines.append(f"- `{we}`")
    if report.get("xwayland_errors"):
        xwes = report["xwayland_errors"]
        lines += [
            "",
            f"### Xwayland Fatal Errors ({len(xwes)})",
            f"- summary: count=`{len(xwes)}`, first=`{xwes[0]}`",
        ]
        for xwe in xwes:
            lines.append(f"- `{xwe}`")
    if report.get("code_cache_stats") is not None:
        cc = report["code_cache_stats"]
        lines += [
            "",
            "### Code Cache Stats",
            f"`{json.dumps(cc, sort_keys=True)}`",
        ]
        if isinstance(cc, dict) and any(
            k in cc for k in ("idbTransactions", "idbCommittedTransactions", "idbDroppedPendingOps", "lazyMaterializations", "lazyMaterializeMs", "bytesSaved")
        ):
            cc_line = (
                f"- idbTransactions=`{cc.get('idbTransactions')}`, "
                f"idbCommittedTransactions=`{cc.get('idbCommittedTransactions')}`, "
                f"bytesSaved=`{cc.get('bytesSaved')}`"
            )
            if "idbDroppedPendingOps" in cc:
                cc_line += f", idbDroppedPendingOps=`{cc.get('idbDroppedPendingOps')}`"
            if "lazyMaterializations" in cc:
                cc_line += f", lazyMaterializations=`{cc.get('lazyMaterializations')}`"
            if "lazyMaterializeMs" in cc:
                cc_line += f", lazyMaterializeMs=`{cc.get('lazyMaterializeMs')}`"
            if "hydratedEntries" in cc:
                cc_line += f", hydratedEntries=`{cc.get('hydratedEntries')}`"
            if "hydratedMs" in cc:
                cc_line += f", hydratedMs=`{cc.get('hydratedMs')}`"
            if "retainedBytes" in cc:
                cc_line += f", retainedBytes=`{cc.get('retainedBytes')}`"
            if "totalCompileMs" in cc:
                cc_line += f", totalCompileMs=`{cc.get('totalCompileMs')}`"
            if "sharedModuleHits" in cc:
                cc_line += f", sharedModuleHits=`{cc.get('sharedModuleHits')}`"
            lines.append(cc_line)
            if isinstance(cc.get("gcStats"), dict):
                gs = cc["gcStats"]
                lines.append(
                    f"- gcStats: nudges=`{gs.get('nudges')}`, "
                    f"uncollected=`{gs.get('uncollected')}`, "
                    f"idleModuleDrops=`{gs.get('idleModuleDrops')}`, "
                    f"released=`{gs.get('released')}`, "
                    f"collected=`{gs.get('collected')}`"
                )
        cc_diag = report.get("code_cache_diagnostics")
        if isinstance(cc_diag, dict) and cc_diag.get("hydration_timeout"):
            lines.append(f"- WARNING: `{cc_diag['message']}`")
        hd = report.get("hydrate_debug")
        if not isinstance(hd, dict) and isinstance(cc, dict) and isinstance(cc.get("hydrateDebug"), dict):
            hd = cc["hydrateDebug"]
        if isinstance(hd, dict) and hd:
            lines.append(
                f"- hydrateDebug: sharedBufferBytes=`{hd.get('sharedBufferBytes')}`, "
                f"rowCount=`{hd.get('rowCount')}`, deltaCount=`{hd.get('deltaCount')}`, "
                f"modCount=`{hd.get('modCount')}`, skipReason=`{hd.get('skipReason')}`"
            )
    elif isinstance(report.get("hydrate_debug"), dict) and report["hydrate_debug"]:
        hd = report["hydrate_debug"]
        lines += [
            "",
            "### Code Cache Stats",
            (
                f"- hydrateDebug: sharedBufferBytes=`{hd.get('sharedBufferBytes')}`, "
                f"rowCount=`{hd.get('rowCount')}`, deltaCount=`{hd.get('deltaCount')}`, "
                f"modCount=`{hd.get('modCount')}`, skipReason=`{hd.get('skipReason')}`"
            ),
        ]
    cc_sat = report.get("code_cache_saturation")
    if isinstance(cc_sat, dict):
        if "### Code Cache Stats" not in lines:
            lines += ["", "### Code Cache Stats"]
        lines.append(
            f"- saturation: entries=`{cc_sat.get('entries')}`, maxEntries=`{cc_sat.get('maxEntries')}`, "
            f"evictions=`{cc_sat.get('evictions')}`, utilization_pct=`{cc_sat.get('utilization_pct')}`"
        )
    cc_sum = report.get("code_cache_summary") or (
        report.get("codeCacheSummary") if isinstance(report.get("codeCacheSummary"), dict) else None
    )
    if isinstance(cc_sum, dict) and cc_sum:
        if "### Code Cache Stats" not in lines:
            lines += ["", "### Code Cache Stats"]
        sum_parts = [
            f"{k}=`{cc_sum.get(k)}`"
            for k in ("hitRate", "misses", "hydratedEntries", "bytesSaved", "evictions", "entries", "maxEntries", "utilization_pct")
            if cc_sum.get(k) is not None
        ]
        if sum_parts:
            lines.append(f"- codeCacheSummary: {', '.join(sum_parts)}")
    cc_reh = report.get("code_cache_rehydration")
    if isinstance(cc_reh, dict) and cc_reh.get("processes"):
        lines += [
            "",
            "### Code Cache Rehydration",
            f"- aggregate: processes=`{cc_reh.get('process_count', 0)}`, "
            f"rehydrateAttempts=`{cc_reh.get('rehydrateAttempts', 0)}`, "
            f"rehydrateHits=`{cc_reh.get('rehydrateHits', 0)}`, "
            f"lazyMaterializations=`{cc_reh.get('lazyMaterializations', 0)}`, "
            f"lazyMaterializeMs=`{cc_reh.get('lazyMaterializeMs', 0)}`, "
            f"sharedModuleHits=`{cc_reh.get('sharedModuleHits', 0)}`, "
            f"low_hit_rate_flagged=`{cc_reh.get('low_hit_rate_count', 0)}`, "
            f"anomalies=`{cc_reh.get('anomaly_count', 0)}`",
            "| worker | hits | misses | hitRate | rehydrateAttempts | rehydrateHits | lazyMat | lazyMatMs | sharedModHits | flag |",
            "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |",
        ]
        for p in cc_reh["processes"]:
            flags = []
            if p.get("rehydration_anomaly"):
                flags.append("ALL_EARLY_KEYS_ANOMALY")
            if p.get("low_hit_rate_flag"):
                flags.append("LOW_HIT_RATE")
            flag_str = ",".join(flags) if flags else "-"
            lines.append(
                f"| `{p.get('worker')}` | {p.get('hits', 0)} | {p.get('misses', 0)} | {p.get('hitRate', 0.0)} | "
                f"{p.get('rehydrateAttempts', 0)} | {p.get('rehydrateHits', 0)} | {p.get('lazyMaterializations', 0)} | "
                f"{p.get('lazyMaterializeMs', 0)} | {p.get('sharedModuleHits', 0)} | {flag_str} |"
            )
        if (cc_reh.get("anomaly_count") or 0) > 0:
            lines.append(
                f"- WARNING: `code_cache_rehydration anomaly: {cc_reh['anomaly_count']} worker(s) stuck on skipReason=all_early_keys with hitRate < 0.1`"
            )
    cc_by_round = report.get("code_cache_by_round")
    if isinstance(cc_by_round, dict) and cc_by_round:
        lines += ["", "### Code Cache By Round"]
        for r_key, r_data in cc_by_round.items():
            lines.append(
                f"- {r_key}: live_workers=`{len(r_data.get('workers') or [])}`, "
                f"hits=`{r_data.get('hits')}`, misses=`{r_data.get('misses')}`, "
                f"totalCompileMs=`{r_data.get('totalCompileMs')}`, "
                f"lazyMaterializations=`{r_data.get('lazyMaterializations')}`, "
                f"lazyMaterializeMs=`{r_data.get('lazyMaterializeMs')}`, "
                f"hydratedEntries=`{r_data.get('hydratedEntries')}`, "
                f"hydratedMs=`{r_data.get('hydratedMs')}`"
            )
            if isinstance(r_data.get("hostHydrateStats"), dict):
                hs = r_data["hostHydrateStats"]
                hs_line = (
                    f"  - hostHydrateStats: requests=`{hs.get('requests')}`, "
                    f"idbReads=`{hs.get('idbReads')}`, sharedHits=`{hs.get('sharedHits')}`, "
                    f"lastRowCount=`{hs.get('lastRowCount')}`, lastHydrateMs=`{hs.get('lastHydrateMs')}`, "
                    f"errors=`{hs.get('errors')}`, ttlEvictions=`{hs.get('ttlEvictions')}`"
                )
                for extra_k in ("packedRebuilds", "compiledModuleShares", "compiledModuleFallbacks", "precompiledModules", "precompileMs"):
                    if extra_k in hs:
                        hs_line += f", {extra_k}=`{hs.get(extra_k)}`"
                lines.append(hs_line)
            for idx, w in enumerate(r_data.get("workers") or [], start=1):
                lines.append(
                    f"  - worker#{idx} (live): hits=`{w.get('hits')}`, misses=`{w.get('misses')}`, "
                    f"hydratedEntries=`{w.get('hydratedEntries')}`, hydratedMs=`{w.get('hydratedMs')}`, "
                    f"totalCompileMs=`{w.get('totalCompileMs')}`, lazyMaterializeMs=`{w.get('lazyMaterializeMs')}`"
                )
    if report.get("host_mem"):
        hm = report["host_mem"]
        lines += [
            "",
            "### Host Memory / Swap",
            f"- min_mem_available_mib=`{hm.get('min_mem_available_mib')}`, "
            f"peak_swap_used_mib=`{hm.get('peak_swap_used_mib')}`, "
            f"peak_chrome_rss_mib=`{hm.get('peak_chrome_rss_mib')}`",
        ]
        if hm.get("first_chrome_rss_mib") is not None and hm.get("chrome_rss_delta_mib") is not None:
            lines.append(
                f"- chrome_rss_trend: `{hm['first_chrome_rss_mib']} -> {hm['last_chrome_rss_mib']} MiB ({hm['chrome_rss_delta_mib']:+.1f} MiB)`"
            )
        if hm.get("first_swap_used_mib") is not None and hm.get("swap_used_mib_delta") is not None:
            lines.append(
                f"- swap_used_trend: `{hm['first_swap_used_mib']} -> {hm['last_swap_used_mib']} MiB ({hm['swap_used_mib_delta']:+.1f} MiB)`"
            )
    mem_eff = _compute_memory_efficiency(report)
    if isinstance(mem_eff, dict):
        if not report.get("host_mem"):
            lines += ["", "### Host Memory / Swap"]
        lines.append(
            f"- memory_efficiency: peak_chrome_rss_mib=`{mem_eff.get('peak_chrome_rss_mib')} MiB`, "
            f"precompiled_modules=`{mem_eff.get('precompiled_modules')}`, "
            f"entries=`{mem_eff.get('entries')}`, "
            f"rss_mib_per_1k_entries=`{mem_eff.get('rss_mib_per_1k_entries')}`"
        )
    if report["sample"].get("top5"):
        lines += [
            "",
            "### `[fex-sample]` Top-5 Modules (by dt_ms)",
            "| module | dt_ms | hits |",
            "| --- | ---: | ---: |",
        ]
        for row in report["sample"]["top5"]:
            lines.append(f"| `{row['module']}` | {row['dt_ms']} | {row['hits']} |")

    return "\n".join(lines)


def format_compare_markdown(comp: dict[str, Any]) -> str:
    lines = [
        f"## Boot Profile Comparison: `{comp['baseline']}` vs `{comp['optimized']}`",
        "",
        "| Metric | Baseline | Optimized | Delta | Speedup |",
        "| --- | ---: | ---: | ---: | ---: |",
    ]
    for r in comp["rows"]:
        b = "-" if r["baseline"] is None else f"{r['baseline']}{r['unit']}"
        o = "-" if r["optimized"] is None else f"{r['optimized']}{r['unit']}"
        d = "-" if r["delta"] is None else f"{r['delta']:+.2f}" if isinstance(r["delta"], float) else f"{r['delta']:+d}"
        s = "-" if r["speedup"] is None else f"{r['speedup']:.2f}x"
        lines.append(f"| `{r['metric']}` | {b} | {o} | {d} | {s} |")
    ws_mode = comp.get("wineserver_mode")
    if isinstance(comp.get("startup_split"), dict) and isinstance(ws_mode, dict):
        lines.append(
            f"| `wineserver_mode` | `{ws_mode.get('baseline') or '-'}` | `{ws_mode.get('optimized') or '-'}` | - | - |"
        )
    if isinstance(ws_mode, dict):
        lines.append(f"\n- wineserver_mode: `{ws_mode.get('baseline')}` -> `{ws_mode.get('optimized')}`")
    ws_ready_c = comp.get("wineserver_ready_ms")
    if isinstance(ws_ready_c, dict):
        b_wsr = f"{ws_ready_c['baseline']}ms" if ws_ready_c.get("baseline") is not None else "-"
        o_wsr = f"{ws_ready_c['optimized']}ms" if ws_ready_c.get("optimized") is not None else "-"
        d_wsr = f" (delta `{ws_ready_c['delta']:+d}ms`)" if ws_ready_c.get("delta") is not None else ""
        lines.append(f"- wineserver_ready_ms: `{b_wsr}` -> `{o_wsr}`{d_wsr}")
    lm = comp.get("chrome_low_mem")
    if isinstance(lm, dict):
        lines.append(f"- chrome_low_mem: `{lm.get('baseline')}` -> `{lm.get('optimized')}`")
    ap_comp = comp.get("audio_probe")
    if isinstance(ap_comp, dict):
        b_ap = ap_comp.get("baseline") or {}
        o_ap = ap_comp.get("optimized") or {}
        b_ap_nums = _extract_numeric_kv(b_ap.get("audio_status_kv"), b_ap.get("audio_summary"), ("chunks", "frames", "rms", "wait_ms"))
        o_ap_nums = _extract_numeric_kv(o_ap.get("audio_status_kv"), o_ap.get("audio_summary"), ("chunks", "frames", "rms", "wait_ms"))
        b_extra = "".join(f", {k}={b_ap_nums[k]}" for k in ("chunks", "frames", "rms", "wait_ms") if k in b_ap_nums)
        o_extra = "".join(f", {k}={o_ap_nums[k]}" for k in ("chunks", "frames", "rms", "wait_ms") if k in o_ap_nums)
        b_st = f", status={b_ap['audio_status']}" if b_ap.get("audio_status") and not b_extra else ""
        o_st = f", status={o_ap['audio_status']}" if o_ap.get("audio_status") and not o_extra else ""
        lines.append(
            f"- audio_probe: `probe_ok={b_ap.get('probe_ok')}, whdr_done={b_ap.get('whdr_done')}{b_extra}{b_st}` -> "
            f"`probe_ok={o_ap.get('probe_ok')}, whdr_done={o_ap.get('whdr_done')}{o_extra}{o_st}`"
        )
    ip_comp = comp.get("input_probe")
    if isinstance(ip_comp, dict):
        b_ip = ip_comp.get("baseline") or {}
        o_ip = ip_comp.get("optimized") or {}
        b_ip_nums = _extract_numeric_kv(b_ip.get("input_status_kv"), b_ip.get("input_summary"), ("rings", "events", "keys", "mouse"))
        o_ip_nums = _extract_numeric_kv(o_ip.get("input_status_kv"), o_ip.get("input_summary"), ("rings", "events", "keys", "mouse"))
        b_extra = "".join(f", {k}={b_ip_nums[k]}" for k in ("rings", "events", "keys", "mouse") if k in b_ip_nums)
        o_extra = "".join(f", {k}={o_ip_nums[k]}" for k in ("rings", "events", "keys", "mouse") if k in o_ip_nums)
        b_st = f", status={b_ip['input_status']}" if b_ip.get("input_status") and not b_extra else ""
        o_st = f", status={o_ip['input_status']}" if o_ip.get("input_status") and not o_extra else ""
        lines.append(
            f"- input_probe: `probe_ok={b_ip.get('probe_ok')}, cdp_dispatched={b_ip.get('cdp_dispatched')}{b_extra}{b_st}` -> "
            f"`probe_ok={o_ip.get('probe_ok')}, cdp_dispatched={o_ip.get('cdp_dispatched')}{o_extra}{o_st}`"
        )
    wl_comp = comp.get("wayland_input")
    if isinstance(wl_comp, dict):
        b_wl = wl_comp.get("baseline") or {}
        o_wl = wl_comp.get("optimized") or {}
        lines.append(
            f"- wayland_input: `poll_calls={b_wl.get('poll_calls')}, poll_events={b_wl.get('poll_events')}, fwd_key={b_wl.get('forward_key')}, fwd_btn={b_wl.get('forward_button')}, listeners={b_wl.get('add_listener_seat', 0)}/{b_wl.get('add_listener_keyboard', 0)}/{b_wl.get('add_listener_pointer', 0)}` -> "
            f"`poll_calls={o_wl.get('poll_calls')}, poll_events={o_wl.get('poll_events')}, fwd_key={o_wl.get('forward_key')}, fwd_btn={o_wl.get('forward_button')}, listeners={o_wl.get('add_listener_seat', 0)}/{o_wl.get('add_listener_keyboard', 0)}/{o_wl.get('add_listener_pointer', 0)}`"
        )
    wp_comp = comp.get("wow64_probe")
    if isinstance(wp_comp, dict):
        b_wp = wp_comp.get("baseline") or {}
        o_wp = wp_comp.get("optimized") or {}
        b_mode = f"mode={b_wp['mode']}, " if b_wp.get("mode") else ""
        o_mode = f"mode={o_wp['mode']}, " if o_wp.get("mode") else ""
        b_fail = f", fail={','.join(b_wp['fail_markers'])}" if b_wp.get("fail_markers") else ""
        o_fail = f", fail={','.join(o_wp['fail_markers'])}" if o_wp.get("fail_markers") else ""
        lines.append(
            f"- wow64_probe: `{b_mode}probe_ok={b_wp.get('probe_ok')}, markers={','.join(b_wp.get('markers') or []) or 'none'}{b_fail}` -> "
            f"`{o_mode}probe_ok={o_wp.get('probe_ok')}, markers={','.join(o_wp.get('markers') or []) or 'none'}{o_fail}`"
        )
    ws_comp = comp.get("wow64_stages")
    if isinstance(ws_comp, dict):
        b_ws_m = ws_comp.get("baseline") or {}
        o_ws_m = ws_comp.get("optimized") or {}
        b_ws_s = ", ".join(f"{k}={v}ms" for k, v in b_ws_m.items()) or "none"
        o_ws_s = ", ".join(f"{k}={v}ms" for k, v in o_ws_m.items()) or "none"
        lines.append(f"- wow64_stages: `{b_ws_s}` -> `{o_ws_s}`")
    wds_comp = comp.get("wow64_d3d_stage")
    if isinstance(wds_comp, dict):
        def _fmt_wds(wmap: Any) -> str:
            if not isinstance(wmap, dict) or not wmap:
                return "none"
            parts = []
            for api_n in ("d3d9", "d3d11"):
                amap = wmap.get(api_n)
                if isinstance(amap, dict) and amap:
                    st_parts = [f"{st}={(amap[st] or {}).get('dt_ms')}ms" for st in ("create_swapchain", "draw", "present") if st in amap]
                    if st_parts:
                        parts.append(f"{api_n}({', '.join(st_parts)})")
            return "; ".join(parts) or "none"

        lines.append(f"- wow64_d3d_stage: `{_fmt_wds(wds_comp.get('baseline'))}` -> `{_fmt_wds(wds_comp.get('optimized'))}`")
    wds_deltas_comp = comp.get("wow64_d3d_stage_deltas")
    if isinstance(wds_deltas_comp, dict) and wds_deltas_comp:
        def _fmt_wds_delta_side(side: str) -> str:
            parts = []
            for api_n in ("d3d9", "d3d11"):
                amap = wds_deltas_comp.get(api_n)
                if isinstance(amap, dict):
                    c2d = (amap.get("create_swapchain_to_draw_ms") or {}).get(side)
                    d2p = (amap.get("draw_to_present_ms") or {}).get(side)
                    sub = []
                    if c2d is not None:
                        sub.append(f"create_swapchain->draw={c2d}ms")
                    if d2p is not None:
                        sub.append(f"draw->present={d2p}ms")
                    if sub:
                        parts.append(f"{api_n}({', '.join(sub)})")
            return "; ".join(parts) or "none"

        lines.append(f"- wow64_d3d_stage_deltas: `{_fmt_wds_delta_side('baseline')}` -> `{_fmt_wds_delta_side('optimized')}`")
    pc_comp = comp.get("wow64_d3d11_pre_call")
    if isinstance(pc_comp, dict) and isinstance(pc_comp.get("stages"), dict):
        def _fmt_pc_side(pmap: Any) -> str:
            if not isinstance(pmap, dict) or not pmap:
                return "none"
            parts = []
            for st_n in pc_comp["stages"]:
                info = pmap.get(st_n)
                if not isinstance(info, dict):
                    continue
                status = "ok" if info.get("ok") else ("FAIL" if info.get("ok") is False else "?")
                extras = []
                if info.get("err") is not None:
                    extras.append(f"err={info['err']}")
                if info.get("hr") is not None:
                    extras.append(f"hr={info['hr']}")
                if info.get("adapters") is not None:
                    extras.append(f"adapters={info['adapters']}")
                ext_s = f"({','.join(extras)})" if extras else ""
                parts.append(f"{st_n}={status}{ext_s}")
            return ", ".join(parts) or "none"

        lines.append(f"- wow64_d3d11_pre_call: `{_fmt_pc_side(pc_comp.get('baseline'))}` -> `{_fmt_pc_side(pc_comp.get('optimized'))}`")
    mg_comp = comp.get("minigame")
    if isinstance(mg_comp, dict):
        b_mg = mg_comp.get("baseline") or {}
        o_mg = mg_comp.get("optimized") or {}
        b_diff = (b_mg.get("frame_diff") or {}).get("differingPixels") if isinstance(b_mg.get("frame_diff"), dict) else None
        o_diff = (o_mg.get("frame_diff") or {}).get("differingPixels") if isinstance(o_mg.get("frame_diff"), dict) else None
        lines.append(
            f"- minigame: `ok={b_mg.get('ok')}, ready_to_input_s={b_mg.get('ready_to_input_changed_s')}, diff_px={b_diff}, readback_all_zero={b_mg.get('readback_all_zero')}` -> "
            f"`ok={o_mg.get('ok')}, ready_to_input_s={o_mg.get('ready_to_input_changed_s')}, diff_px={o_diff}, readback_all_zero={o_mg.get('readback_all_zero')}`"
        )
        if any(
            d.get(k)
            for d in (b_mg, o_mg)
            for k in ("frame_states", "input_deltas", "pixel_changes", "pixel_change")
        ):
            def _fmt_mg_tel(d: dict[str, Any]) -> str:
                fs = d.get("frame_states") or []
                dfs = d.get("distinct_frame_states", len(dict.fromkeys(fs)))
                ids = d.get("input_deltas") or []
                pc = d.get("pixel_change")
                pcs = d.get("pixel_changes") or []
                return (
                    f"frame_states={dfs}({','.join(fs) or 'none'}), "
                    f"input_deltas={len(ids)}({','.join(ids) or 'none'}), "
                    f"pixel_change={pc}({','.join(str(x) for x in pcs) or 'none'})"
                )

            lines.append(f"- minigame_telemetry: `{_fmt_mg_tel(b_mg)}` -> `{_fmt_mg_tel(o_mg)}`")
    we_comp = comp.get("wasm_errors")
    if isinstance(we_comp, dict):
        lines.append(
            f"- wasm_errors: `{we_comp.get('baseline_count', 0)}` -> `{we_comp.get('optimized_count', 0)}` "
            f"(delta `{we_comp.get('delta', 0):+d}`)"
        )
    goom_comp = comp.get("guest_oom")
    if isinstance(goom_comp, dict):
        b_g = goom_comp.get("baseline") or {}
        o_g = goom_comp.get("optimized") or {}
        lines.append(
            f"- guest_oom: `cls={b_g.get('classification')}, base_avail={b_g.get('baseline_mem_available_kb')}kB, "
            f"exit_avail={b_g.get('exit_mem_available_kb')}kB, delta={b_g.get('mem_available_delta_kb')}kB, "
            f"kmsg_oom={len(b_g.get('kmsg_oom_lines') or [])}` -> "
            f"`cls={o_g.get('classification')}, base_avail={o_g.get('baseline_mem_available_kb')}kB, "
            f"exit_avail={o_g.get('exit_mem_available_kb')}kB, delta={o_g.get('mem_available_delta_kb')}kB, "
            f"kmsg_oom={len(o_g.get('kmsg_oom_lines') or [])}`"
        )
    vmd_comp = comp.get("vk_map_diag")
    if isinstance(vmd_comp, dict):
        b_v = vmd_comp.get("baseline") or {}
        o_v = vmd_comp.get("optimized") or {}
        lines.append(
            f"- vk_map_diag: `overflow={vmd_comp.get('baseline_overflow')}, map_fail={b_v.get('dxvk_map_fail_count', 0)}, "
            f"ptr32_overflow={b_v.get('ptr32_overflow_count', 0)}` -> "
            f"`overflow={vmd_comp.get('optimized_overflow')}, map_fail={o_v.get('dxvk_map_fail_count', 0)}, "
            f"ptr32_overflow={o_v.get('ptr32_overflow_count', 0)}`"
        )
    sm_comp = comp.get("sigmask")
    if isinstance(sm_comp, dict):
        b_sm = sm_comp.get("baseline") or {}
        o_sm = sm_comp.get("optimized") or {}
        lines.append(
            f"- sigmask: `lazy_skipped={b_sm.get('lazy_skipped')}, strict_applied={b_sm.get('strict_applied')}, "
            f"lazy_applied={b_sm.get('lazy_applied')}, flushes={b_sm.get('flushes')}, skip_rate={b_sm.get('skip_rate_pct')}%` -> "
            f"`lazy_skipped={o_sm.get('lazy_skipped')}, strict_applied={o_sm.get('strict_applied')}, "
            f"lazy_applied={o_sm.get('lazy_applied')}, flushes={o_sm.get('flushes')}, skip_rate={o_sm.get('skip_rate_pct')}%`"
        )
    sp_comp = comp.get("startup_split")
    if isinstance(sp_comp, dict):
        b_sp = sp_comp.get("baseline") or {}
        o_sp = sp_comp.get("optimized") or {}
        b_sp_exp = (sp_comp.get("explorer_s") or {}).get("baseline", b_sp.get("explorer_s"))
        o_sp_exp = (sp_comp.get("explorer_s") or {}).get("optimized", o_sp.get("explorer_s"))
        b_pe_win = (sp_comp.get("pe_win_ms") or {}).get("baseline", b_sp.get("pe_win_ms") if b_sp.get("pe_win_ms") is not None else b_sp.get("win_overhead_ms"))
        o_pe_win = (sp_comp.get("pe_win_ms") or {}).get("optimized", o_sp.get("pe_win_ms") if o_sp.get("pe_win_ms") is not None else o_sp.get("win_overhead_ms"))
        lines.append(
            f"- startup_split: `ok={b_sp.get('ok')}, explorer_s={b_sp_exp}, noop_ms={b_sp.get('noop_ms')}, win_ms={b_sp.get('win_ms')}, pe_win_ms={b_pe_win}, win_overhead_ms={b_sp.get('win_overhead_ms')}` -> "
            f"`ok={o_sp.get('ok')}, explorer_s={o_sp_exp}, noop_ms={o_sp.get('noop_ms')}, win_ms={o_sp.get('win_ms')}, pe_win_ms={o_pe_win}, win_overhead_ms={o_sp.get('win_overhead_ms')}`"
        )
        if any(
            d.get(k) is not None
            for d in (b_sp, o_sp)
            for k in (
                "win_entry_from_launch_s",
                "win_user32_loaded_from_entry_s",
                "win_createwin_from_user32_s",
                "win_first_msg_from_createwin_s",
            )
        ):
            def _fmt_sp_phases(d: dict[str, Any]) -> str:
                return (
                    f"launch->entry={d.get('win_entry_from_launch_s')}, "
                    f"entry->user32={d.get('win_user32_loaded_from_entry_s')}, "
                    f"user32->createwin={d.get('win_createwin_from_user32_s')}, "
                    f"createwin->first_msg={d.get('win_first_msg_from_createwin_s')}"
                )
            lines.append(
                f"- startup_split_phases_s: `{_fmt_sp_phases(b_sp)}` -> `{_fmt_sp_phases(o_sp)}`"
            )
    sws_comp = comp.get("split_win_stages")
    if isinstance(sws_comp, dict):
        b_sws = sws_comp.get("baseline") or {}
        o_sws = sws_comp.get("optimized") or {}
        b_sws_s = ", ".join(f"{k}={v}ms" for k, v in b_sws.items()) or "none"
        o_sws_s = ", ".join(f"{k}={v}ms" for k, v in o_sws.items()) or "none"
        lines.append(f"- split_win_stages: `{b_sws_s}` -> `{o_sws_s}`")
    ws_r12_comp = comp.get("win_stages_r1_vs_r2")
    if isinstance(ws_r12_comp, list) and ws_r12_comp:
        def _fmt_ws_pair(r1_ms: Any, r2_ms: Any, sp_v: Any) -> str:
            if r1_ms is None and r2_ms is None:
                return "-"
            r1_s = f"{r1_ms}ms" if r1_ms is not None else "-"
            r2_s = f"{r2_ms}ms" if r2_ms is not None else "-"
            sp_s = f" ({sp_v}x)" if sp_v is not None else ""
            return f"{r1_s} -> {r2_s}{sp_s}"

        lines += [
            "",
            "### `win_stages` Round 1 -> Round 2 Comparison",
            "| Stage | Baseline (R1 -> R2, speedup) | Optimized (R1 -> R2, speedup) | R2 Delta |",
            "| --- | --- | --- | ---: |",
        ]
        for row in ws_r12_comp:
            b_cell = _fmt_ws_pair(row.get("baseline_r1_ms"), row.get("baseline_r2_ms"), row.get("baseline_speedup"))
            o_cell = _fmt_ws_pair(row.get("optimized_r1_ms"), row.get("optimized_r2_ms"), row.get("optimized_speedup"))
            d_cell = f"{row['r2_delta_ms']:+d}ms" if row.get("r2_delta_ms") is not None else "-"
            lines.append(f"| `{row['stage']}` | {b_cell} | {o_cell} | {d_cell} |")
    r12_comp = comp.get("r1_to_r2")
    if isinstance(r12_comp, dict) and r12_comp:
        unit_map = {
            "explorer_s": "s",
            "app_s": "s",
            "noop_ms": "ms",
            "win_ms": "ms",
            "lazy_materialize_ms": "ms",
        }
        def _fmt_r12_cell(r1_v: Any, r2_v: Any, sp_v: Any, unit: str) -> str:
            if r1_v is None and r2_v is None:
                return "-"
            r1_s = f"{r1_v}{unit}" if r1_v is not None else "-"
            r2_s = f"{r2_v}{unit}" if r2_v is not None else "-"
            sp_s = f" ({sp_v}x)" if sp_v is not None else ""
            return f"{r1_s} -> {r2_s}{sp_s}"

        lines += [
            "",
            "### Round 1 -> Round 2 Speedup Comparison",
            "| Metric | Baseline (R1 -> R2, speedup) | Optimized (R1 -> R2, speedup) |",
            "| --- | --- | --- |",
        ]
        for k, entry in r12_comp.items():
            u = unit_map.get(k, "")
            b_cell = _fmt_r12_cell(entry.get("baseline_r1"), entry.get("baseline_r2"), entry.get("baseline_speedup"), u)
            o_cell = _fmt_r12_cell(entry.get("optimized_r1"), entry.get("optimized_r2"), entry.get("optimized_speedup"), u)
            lines.append(f"| `{k}` | {b_cell} | {o_cell} |")
    es_comp = comp.get("explorer_stages")
    es_r12_comp = comp.get("explorer_stages_r1_vs_r2")
    if isinstance(es_comp, dict):
        b_es_dt = (es_comp.get("baseline") or {}).get("stage_dt_ms") or {}
        o_es_dt = (es_comp.get("optimized") or {}).get("stage_dt_ms") or {}
        if b_es_dt or o_es_dt:
            b_es_s = ", ".join(f"{k}={v}ms" for k, v in b_es_dt.items()) or "none"
            o_es_s = ", ".join(f"{k}={v}ms" for k, v in o_es_dt.items()) or "none"
            lines.append(f"- explorer_stage_dt_ms: `{b_es_s}` -> `{o_es_s}`")
            if not (isinstance(es_r12_comp, list) and es_r12_comp):
                es_single_order = [
                    st for st in EXPLORER_STAGE_ORDER
                    if st in b_es_dt or st in o_es_dt
                ] + [
                    st for st in list(b_es_dt.keys()) + list(o_es_dt.keys())
                    if st not in EXPLORER_STAGE_ORDER
                ]
                seen_single_es: set[str] = set()
                lines += [
                    "",
                    "### Explorer Stages Comparison",
                    "| Stage | Baseline | Optimized | Delta | Speedup |",
                    "| --- | ---: | ---: | ---: | ---: |",
                ]
                for st in es_single_order:
                    if st in seen_single_es:
                        continue
                    seen_single_es.add(st)
                    b_v = b_es_dt.get(st)
                    o_v = o_es_dt.get(st)
                    b_s = f"{b_v}ms" if b_v is not None else "-"
                    o_s = f"{o_v}ms" if o_v is not None else "-"
                    d_s = f"{o_v - b_v:+d}ms" if (b_v is not None and o_v is not None) else "-"
                    sp_s = f"{round(b_v / o_v, 2)}x" if (b_v is not None and o_v is not None and o_v > 0) else "-"
                    lines.append(f"| `{st}` | {b_s} | {o_s} | {d_s} | {sp_s} |")
    if isinstance(es_r12_comp, list) and es_r12_comp:
        def _fmt_es_pair(r1_ms: Any, r2_ms: Any, sp_v: Any) -> str:
            if r1_ms is None and r2_ms is None:
                return "-"
            r1_s = f"{r1_ms}ms" if r1_ms is not None else "-"
            r2_s = f"{r2_ms}ms" if r2_ms is not None else "-"
            sp_s = f" ({sp_v}x)" if sp_v is not None else ""
            return f"{r1_s} -> {r2_s}{sp_s}"

        lines += [
            "",
            "### Explorer Stages Round 1 -> Round 2 Comparison",
            "| Stage | Baseline (R1 -> R2, speedup) | Optimized (R1 -> R2, speedup) | R2 Delta |",
            "| --- | --- | --- | ---: |",
        ]
        for row in es_r12_comp:
            b_cell = _fmt_es_pair(row.get("baseline_r1_ms"), row.get("baseline_r2_ms"), row.get("baseline_speedup"))
            o_cell = _fmt_es_pair(row.get("optimized_r1_ms"), row.get("optimized_r2_ms"), row.get("optimized_speedup"))
            d_cell = f"{row['r2_delta_ms']:+d}ms" if row.get("r2_delta_ms") is not None else "-"
            lines.append(f"| `{row['stage']}` | {b_cell} | {o_cell} | {d_cell} |")
    es_iv_comp = comp.get("explorer_stage_intervals")
    if isinstance(es_iv_comp, list) and es_iv_comp:
        def _fmt_iv_cell(ms_v: Any, pct_v: Any) -> str:
            if ms_v is None:
                return "-"
            return f"{ms_v}ms ({pct_v}%)" if pct_v is not None else f"{ms_v}ms"

        lines += [
            "",
            "### Explorer Stage Intervals Comparison",
            "| Interval | Baseline (ms / %ready) | Optimized (ms / %ready) | Delta | Speedup |",
            "| --- | ---: | ---: | ---: | ---: |",
        ]
        for iv_row in es_iv_comp:
            b_cell = _fmt_iv_cell(iv_row.get("baseline_ms"), iv_row.get("baseline_pct"))
            o_cell = _fmt_iv_cell(iv_row.get("optimized_ms"), iv_row.get("optimized_pct"))
            d_cell = f"{iv_row['delta_ms']:+d}ms" if iv_row.get("delta_ms") is not None else "-"
            sp_cell = f"{iv_row['speedup']}x" if iv_row.get("speedup") is not None else "-"
            lines.append(f"| `{iv_row['interval']}` | {b_cell} | {o_cell} | {d_cell} | {sp_cell} |")
    es_iv_r12_comp = comp.get("explorer_stage_intervals_r1_vs_r2")
    if isinstance(es_iv_r12_comp, list) and es_iv_r12_comp:
        def _fmt_iv_r12_side(r1_ms: Any, r1_pct: Any, r2_ms: Any, r2_pct: Any, sp_v: Any) -> str:
            if r1_ms is None and r2_ms is None:
                return "-"
            r1_s = f"{r1_ms}ms ({r1_pct}%)" if (r1_ms is not None and r1_pct is not None) else (f"{r1_ms}ms" if r1_ms is not None else "-")
            r2_s = f"{r2_ms}ms ({r2_pct}%)" if (r2_ms is not None and r2_pct is not None) else (f"{r2_ms}ms" if r2_ms is not None else "-")
            sp_s = f" ({sp_v}x)" if sp_v is not None else ""
            return f"{r1_s} -> {r2_s}{sp_s}"

        lines += [
            "",
            "### Explorer Stage Intervals Round 1 -> Round 2 Comparison",
            "| Interval | Baseline (R1 -> R2, speedup) | Optimized (R1 -> R2, speedup) | R2 Delta |",
            "| --- | --- | --- | ---: |",
        ]
        for iv_r12 in es_iv_r12_comp:
            b_cell = _fmt_iv_r12_side(
                iv_r12.get("baseline_r1_ms"), iv_r12.get("baseline_r1_pct"),
                iv_r12.get("baseline_r2_ms"), iv_r12.get("baseline_r2_pct"),
                iv_r12.get("baseline_speedup"),
            )
            o_cell = _fmt_iv_r12_side(
                iv_r12.get("optimized_r1_ms"), iv_r12.get("optimized_r1_pct"),
                iv_r12.get("optimized_r2_ms"), iv_r12.get("optimized_r2_pct"),
                iv_r12.get("optimized_speedup"),
            )
            d_cell = f"{iv_r12['r2_delta_ms']:+d}ms" if iv_r12.get("r2_delta_ms") is not None else "-"
            lines.append(f"| `{iv_r12['interval']}` | {b_cell} | {o_cell} | {d_cell} |")
    hh_comp = comp.get("host_hydrate_stats")
    if isinstance(hh_comp, dict):
        b_hh = hh_comp.get("baseline") or {}
        o_hh = hh_comp.get("optimized") or {}
        b_reg = ", REGRESSION(live_hyd=0)" if hh_comp.get("baseline_regression") else ""
        o_reg = ", REGRESSION(live_hyd=0)" if hh_comp.get("optimized_regression") else ""
        b_extra = "".join(
            f", {lbl}={b_hh.get(k)}"
            for k, lbl in (
                ("packedRebuilds", "rebuilds"),
                ("compiledModuleShares", "modShares"),
                ("compiledModuleFallbacks", "modFallbacks"),
                ("precompiledModules", "precomp"),
                ("precompileMs", "precompMs"),
            )
            if k in b_hh
        )
        o_extra = "".join(
            f", {lbl}={o_hh.get(k)}"
            for k, lbl in (
                ("packedRebuilds", "rebuilds"),
                ("compiledModuleShares", "modShares"),
                ("compiledModuleFallbacks", "modFallbacks"),
                ("precompiledModules", "precomp"),
                ("precompileMs", "precompMs"),
            )
            if k in o_hh
        )
        lines.append(
            f"- host_hydrate_stats: `req={b_hh.get('requests')}, idbReads={b_hh.get('idbReads')}, sharedHits={b_hh.get('sharedHits')}, rows={b_hh.get('lastRowCount')}, ms={b_hh.get('lastHydrateMs')}{b_extra}{b_reg}` -> "
            f"`req={o_hh.get('requests')}, idbReads={o_hh.get('idbReads')}, sharedHits={o_hh.get('sharedHits')}, rows={o_hh.get('lastRowCount')}, ms={o_hh.get('lastHydrateMs')}{o_extra}{o_reg}`"
        )
    cc_comp = comp.get("codeCacheSummary")
    if isinstance(cc_comp, dict):
        b_cc = cc_comp.get("baseline") or {}
        o_cc = cc_comp.get("optimized") or {}
        lines.append(
            f"- codeCacheSummary: `hitRate={b_cc.get('hitRate')}, hydratedEntries={b_cc.get('hydratedEntries')}, "
            f"misses={b_cc.get('misses')}, skipReason={b_cc.get('skipReason')}` -> "
            f"`hitRate={o_cc.get('hitRate')}, hydratedEntries={o_cc.get('hydratedEntries')}, "
            f"misses={o_cc.get('misses')}, skipReason={o_cc.get('skipReason')}`"
        )
    sat_comp = comp.get("code_cache_saturation")
    if isinstance(sat_comp, dict):
        b_s = sat_comp.get("baseline") or {}
        o_s = sat_comp.get("optimized") or {}
        lines.append(
            f"- code_cache_saturation: `entries={b_s.get('entries')}/{b_s.get('maxEntries')}, "
            f"evictions={b_s.get('evictions')}, util={b_s.get('utilization_pct')}%` -> "
            f"`entries={o_s.get('entries')}/{o_s.get('maxEntries')}, "
            f"evictions={o_s.get('evictions')}, util={o_s.get('utilization_pct')}%`"
        )
    cc_unified = comp.get("code_cache")
    if isinstance(cc_unified, dict):
        b_cu = cc_unified.get("baseline") or {}
        o_cu = cc_unified.get("optimized") or {}
        lines.append(
            f"- code_cache: `hit_rate={b_cu.get('hit_rate')}, misses={b_cu.get('misses')}, "
            f"evictions={b_cu.get('evictions')}, packed_rebuilds={b_cu.get('packed_rebuilds')}` -> "
            f"`hit_rate={o_cu.get('hit_rate')}, misses={o_cu.get('misses')}, "
            f"evictions={o_cu.get('evictions')}, packed_rebuilds={o_cu.get('packed_rebuilds')}`"
        )
    wt_comp = comp.get("wasm_traps")
    if isinstance(wt_comp, dict):
        lines.append(f"- wasm_traps: `{wt_comp.get('baseline')}` -> `{wt_comp.get('optimized')}` (delta `{wt_comp.get('delta'):+d}`)")
    xe_comp = comp.get("x_errors")
    if isinstance(xe_comp, dict):
        lines.append(f"- x_errors: `{xe_comp.get('baseline')}` -> `{xe_comp.get('optimized')}` (delta `{xe_comp.get('delta'):+d}`)")
    jt_comp = comp.get("jit_traps")
    if isinstance(jt_comp, dict):
        lines.append(f"- jit_traps: `{jt_comp.get('baseline')}` -> `{jt_comp.get('optimized')}` (delta `{jt_comp.get('delta'):+d}`)")
    hm_comp = comp.get("host_mem")
    if isinstance(hm_comp, dict):
        b_hm_c = hm_comp.get("baseline") or {}
        o_hm_c = hm_comp.get("optimized") or {}
        hm_deltas: list[str] = []
        if hm_comp.get("peak_chrome_rss_mib_delta") is not None:
            hm_deltas.append(f"rss_delta={hm_comp['peak_chrome_rss_mib_delta']:+.1f} MiB")
        if hm_comp.get("r2_chrome_rss_mib_delta") is not None:
            hm_deltas.append(f"r2_rss_delta={hm_comp['r2_chrome_rss_mib_delta']:+.1f} MiB")
        if hm_comp.get("swap_used_mib_delta_change") is not None:
            hm_deltas.append(f"swap_delta_change={hm_comp['swap_used_mib_delta_change']:+.1f} MiB")
        hm_delta_str = f" ({', '.join(hm_deltas)})" if hm_deltas else ""
        lines.append(
            f"- host_mem: `peak_chrome_rss_mib={b_hm_c.get('peak_chrome_rss_mib')}, swap_used_mib_delta={b_hm_c.get('swap_used_mib_delta')}` -> "
            f"`peak_chrome_rss_mib={o_hm_c.get('peak_chrome_rss_mib')}, swap_used_mib_delta={o_hm_c.get('swap_used_mib_delta')}`{hm_delta_str}"
        )
    me_comp = comp.get("memory_efficiency")
    if isinstance(me_comp, dict):
        b_me_c = me_comp.get("baseline") or {}
        o_me_c = me_comp.get("optimized") or {}
        lines.append(
            f"- memory_efficiency: `peak_chrome_rss_mib={b_me_c.get('peak_chrome_rss_mib')}, precompiled_modules={b_me_c.get('precompiled_modules')}, rss_mib_per_1k_entries={b_me_c.get('rss_mib_per_1k_entries')}` -> "
            f"`peak_chrome_rss_mib={o_me_c.get('peak_chrome_rss_mib')}, precompiled_modules={o_me_c.get('precompiled_modules')}, rss_mib_per_1k_entries={o_me_c.get('rss_mib_per_1k_entries')}`"
        )
    top3 = comp.get("slow_sys_top3")
    if isinstance(top3, list) and top3:
        lines += [
            "",
            "### Top-3 `[fex-slow-sys]` Syscalls",
            "| sys | Baseline | Optimized | Delta |",
            "| ---: | ---: | ---: | ---: |",
        ]
        for entry in top3:
            lines.append(
                f"| `{entry['sys']}` | {entry['baseline_ms']}ms ({entry['baseline_count']}x) | "
                f"{entry['optimized_ms']}ms ({entry['optimized_count']}x) | {entry['delta_ms']:+d}ms |"
            )
        top3_names = [f"{e['sys']}={syscall_name(e['sys'])}" for e in top3 if syscall_name(e["sys"])]
        if top3_names:
            lines.append(f"- syscall_names: `{', '.join(top3_names)}`")
    pb_comp = comp.get("profile_bottlenecks")
    if isinstance(pb_comp, dict):
        def _fmt_top1(item: dict[str, Any] | None) -> str:
            if not isinstance(item, dict):
                return "(none)"
            return f"`{item['module']}` ({item['hits']} hits, {item['dt_ms']}ms, {item['pct']}%)"

        b_pb_c = pb_comp.get("baseline") or {}
        o_pb_c = pb_comp.get("optimized") or {}
        b_slow_tot = b_pb_c.get("slow_sys_total_ms", 0)
        o_slow_tot = o_pb_c.get("slow_sys_total_ms", 0)
        slow_tot_delta = pb_comp.get("slow_sys_total_ms_delta", o_slow_tot - b_slow_tot)
        lines += [
            "",
            "### Profile Bottlenecks",
            f"- top_sample_hotspot: {_fmt_top1(b_pb_c.get('top_sample_hotspot'))} -> {_fmt_top1(o_pb_c.get('top_sample_hotspot'))}",
            f"- slow_sys_total_ms: `{b_slow_tot}ms` -> `{o_slow_tot}ms` (delta `{slow_tot_delta:+d}ms`)",
        ]
    tid_comp = comp.get("per_tid_breakdown")
    if isinstance(tid_comp, list) and tid_comp:
        lines += [
            "",
            "### Per-TID Breakdown",
            "| tid | sample_dt_ms (B -> O, delta) | slow_sys_ms (B -> O, delta) | top_sample_mod | top_slow_sys_mod |",
            "| ---: | --- | --- | --- | --- |",
        ]
        for trow in tid_comp[:15]:
            s_mod = trow.get("optimized_top_sample_module") or trow.get("baseline_top_sample_module") or "-"
            ss_mod = trow.get("optimized_top_slow_sys_module") or trow.get("baseline_top_slow_sys_module") or "-"
            lines.append(
                f"| {trow['tid']} | {trow['baseline_sample_dt_ms']}ms -> {trow['optimized_sample_dt_ms']}ms ({trow['sample_dt_ms_delta']:+d}ms) | "
                f"{trow['baseline_slow_sys_ms']}ms -> {trow['optimized_slow_sys_ms']}ms ({trow['slow_sys_ms_delta']:+d}ms) | "
                f"`{s_mod}` | `{ss_mod}` |"
            )
    return "\n".join(lines)


def _validate_and_write_json_out(json_out: Path | None, input_paths: list[Path], payload: dict[str, Any]) -> None:
    if json_out is None:
        return
    if json_out.exists() and json_out.is_dir():
        raise ValueError(f"--json-out points to a directory: {json_out}")
    resolved_out = json_out.resolve()
    for inp in input_paths:
        if resolved_out == inp.resolve():
            raise ValueError(f"--json-out must not point to input file: {inp}")
    json_out.parent.mkdir(parents=True, exist_ok=True)
    payload_text = json.dumps(payload, indent=2) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=f".{json_out.name}.tmp.", dir=str(json_out.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(payload_text)
        os.replace(tmp_path, json_out)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def _load_report_or_json(path: str | Path) -> dict[str, Any]:
    """Load an analyze-boot-profile JSON report, acceptance summary JSON, or raw boot log."""
    p = Path(path)
    if p.suffix.lower() == ".json":
        try:
            raw = json.loads(p.read_text(encoding="utf-8", errors="replace"))
        except json.JSONDecodeError:
            raw = None
        if isinstance(raw, dict) and "stages" in raw and "slow_sys" in raw:
            raw.setdefault("log_file", str(p))
            return raw
    return parse_boot_log_file(path)


def extract_trend_row(label: str, report: dict[str, Any]) -> dict[str, Any]:
    """Extract key progression metrics from a parsed boot report for trend tables."""
    stages = report.get("stages") if isinstance(report.get("stages"), dict) else {}
    r1_r2 = stages.get("round1_vs_round2") if isinstance(stages.get("round1_vs_round2"), dict) else {}
    r1_r2_sp = report.get("round1_to_round2_speedup") if isinstance(report.get("round1_to_round2_speedup"), dict) else {}
    ss = report.get("startup_split") if isinstance(report.get("startup_split"), dict) else {}
    cc = (
        report.get("code_cache_summary")
        if isinstance(report.get("code_cache_summary"), dict)
        else (report.get("code_cache_stats") if isinstance(report.get("code_cache_stats"), dict) else {})
    )
    cc_sat = report.get("code_cache_saturation") if isinstance(report.get("code_cache_saturation"), dict) else {}
    hm = report.get("host_mem") if isinstance(report.get("host_mem"), dict) else {}
    es = report.get("explorer_stages") if isinstance(report.get("explorer_stages"), dict) else {}
    es_dt = es.get("stage_dt_ms") if isinstance(es.get("stage_dt_ms"), dict) else {}
    es_ivs = es.get("intervals_ms") or _build_explorer_stage_intervals(es_dt) or []
    iv_map = {iv["interval"]: iv.get("delta_ms") for iv in es_ivs if isinstance(iv, dict) and iv.get("interval")}

    def _interval_ms(from_st: str, to_st: str) -> int | None:
        direct = iv_map.get(f"{from_st}->{to_st}")
        if direct is not None:
            return int(direct)
        if from_st in es_dt and to_st in es_dt:
            delta = int(es_dt[to_st]) - int(es_dt[from_st])
            return delta if delta >= 0 else None
        return None

    evictions = cc.get("evictions") if cc.get("evictions") is not None else cc_sat.get("evictions")
    rounds_timing = stages.get("rounds_timing") if isinstance(stages.get("rounds_timing"), list) else []
    r1_explorer_s = r1_r2.get("r1_explorer_s")
    if r1_explorer_s is None and isinstance(r1_r2_sp.get("explorer_s"), dict):
        r1_explorer_s = r1_r2_sp["explorer_s"].get("r1")
    if r1_explorer_s is None and rounds_timing and isinstance(rounds_timing[0], dict):
        r1_explorer_s = rounds_timing[0].get("explorer_s")
    if r1_explorer_s is None:
        r1_explorer_s = stages.get("explorer_s")
    r2_explorer_s = r1_r2.get("r2_explorer_s")
    if r2_explorer_s is None and isinstance(r1_r2_sp.get("explorer_s"), dict):
        r2_explorer_s = r1_r2_sp["explorer_s"].get("r2")
    win_ms = ss.get("win_ms")
    if win_ms is None and isinstance(r1_r2_sp.get("win_ms"), dict):
        win_ms = r1_r2_sp["win_ms"].get("r1")
    pe_win_ms = ss.get("pe_win_ms")
    if pe_win_ms is None and isinstance(r1_r2_sp.get("pe_win_ms"), dict):
        pe_win_ms = r1_r2_sp["pe_win_ms"].get("r1")
    ss_by_round = ss.get("by_round") if isinstance(ss.get("by_round"), dict) else {}
    ss_r1 = ss_by_round.get("round1") or ss_by_round.get("1") or {}
    if not isinstance(ss_r1, dict):
        ss_r1 = {}
    r1_noop_ms = ss_r1.get("noop_ms")
    if r1_noop_ms is None and isinstance(r1_r2_sp.get("noop_ms"), dict):
        r1_noop_ms = r1_r2_sp["noop_ms"].get("r1")
    if r1_noop_ms is None:
        r1_noop_ms = ss.get("noop_ms")
    ss_r2 = (
        ss_by_round.get("round2")
        or ss_by_round.get("2")
        or (report.get("startup_split_r2") if isinstance(report.get("startup_split_r2"), dict) else {})
    )
    if not isinstance(ss_r2, dict):
        ss_r2 = {}
    r2_win_ms = (r1_r2_sp.get("win_ms") or {}).get("r2") if isinstance(r1_r2_sp.get("win_ms"), dict) else None
    if r2_win_ms is None:
        r2_win_ms = ss_r2.get("win_ms") if ss_r2.get("win_ms") is not None else ss.get("r2_win_ms")
    r2_pe_win_ms = (r1_r2_sp.get("pe_win_ms") or {}).get("r2") if isinstance(r1_r2_sp.get("pe_win_ms"), dict) else None
    if r2_pe_win_ms is None:
        r2_pe_win_ms = ss_r2.get("pe_win_ms") if ss_r2.get("pe_win_ms") is not None else ss.get("r2_pe_win_ms")
    r2_noop_ms = (r1_r2_sp.get("noop_ms") or {}).get("r2") if isinstance(r1_r2_sp.get("noop_ms"), dict) else None
    if r2_noop_ms is None:
        r2_noop_ms = ss_r2.get("noop_ms") if ss_r2.get("noop_ms") is not None else ss.get("r2_noop_ms")
    ws = report.get("wineserver") if isinstance(report.get("wineserver"), dict) else {}
    ws_ready_ms = report.get("wineserver_ready_ms") if report.get("wineserver_ready_ms") is not None else ws.get("ready_ms")
    hh = report.get("host_hydrate_stats") if isinstance(report.get("host_hydrate_stats"), dict) else {}
    precomp_ms = hh.get("precompileMs") if hh.get("precompileMs") is not None else cc.get("precompileMs")
    last_hydrate_ms = hh.get("lastHydrateMs") if hh.get("lastHydrateMs") is not None else cc.get("lastHydrateMs")
    packed_rebuilds = hh.get("packedRebuilds") if hh.get("packedRebuilds") is not None else cc.get("packedRebuilds")
    r2_chrome_rss_mib = _extract_r2_chrome_rss_mib(hm)
    return {
        "label": label,
        "explorer_s": stages.get("explorer_s"),
        "r1_explorer_s": r1_explorer_s,
        "r2_explorer_s": r2_explorer_s,
        "win_ms": win_ms,
        "r2_win_ms": r2_win_ms,
        "pe_win_ms": pe_win_ms,
        "r2_pe_win_ms": r2_pe_win_ms,
        "r1_noop_ms": r1_noop_ms,
        "r2_noop_ms": r2_noop_ms,
        "hit_rate": cc.get("hitRate"),
        "evictions": evictions,
        "packed_rebuilds": packed_rebuilds,
        "peak_chrome_rss_mib": hm.get("peak_chrome_rss_mib"),
        "r2_chrome_rss_mib": r2_chrome_rss_mib,
        "wineserver_ready_ms": ws_ready_ms,
        "precomp_ms": precomp_ms,
        "last_hydrate_ms": last_hydrate_ms,
        "launch->first_trace": _interval_ms("launch", "first_trace"),
        "launch_to_first_trace_ms": _interval_ms("launch", "first_trace"),
        "x11drv_init": es_dt.get("x11drv_init"),
        "systray_init": es_dt.get("systray_init"),
        "desktop_create->display_settings": _interval_ms("desktop_create", "display_settings"),
        "desktop_to_display_ms": _interval_ms("desktop_create", "display_settings"),
        "desktop_create->ready": _interval_ms("desktop_create", "ready"),
    }


def format_trend_markdown(labeled_reports: Any) -> str:
    """Format a compact Markdown progression table across multiple labeled runs."""
    pairs = list(labeled_reports.items()) if isinstance(labeled_reports, dict) else list(labeled_reports)
    rows = [extract_trend_row(str(label), report if isinstance(report, dict) else {}) for label, report in pairs]
    has_x11drv_init = any(r.get("x11drv_init") is not None for r in rows)
    has_systray_init = any(r.get("systray_init") is not None for r in rows)

    headers = [
        "Run",
        "explorer_s",
        "r2_explorer_s",
        "win_ms",
        "r2_win_ms",
        "pe_win_ms",
        "r2_pe_win_ms",
        "r2_noop_ms",
        "hit_rate",
        "evictions",
        "peak_chrome_rss_mib",
        "wineserver_ready_ms",
        "precomp_ms",
        "last_hydrate_ms",
        "launch->first_trace",
    ]
    if has_x11drv_init:
        headers.append("x11drv_init")
    if has_systray_init:
        headers.append("systray_init")
    headers.extend(
        [
            "desktop_create->display_settings",
            "desktop_create->ready",
            "r1_explorer_s",
            "r1_noop_ms",
            "packed_rebuilds",
            "r2_chrome_rss_mib",
        ]
    )

    lines = [
        "## Boot Profile Trend",
        "",
        "| " + " | ".join(headers) + " |",
        "| --- | " + " | ".join(["---:"] * (len(headers) - 1)) + " |",
    ]

    def _fmt_ms(val: Any) -> str:
        return "-" if val is None else f"{int(val)}ms"

    def _fmt_num(val: Any, suffix: str = "") -> str:
        if val is None:
            return "-"
        if isinstance(val, float):
            return f"{round(val, 4)}{suffix}"
        return f"{val}{suffix}"

    for row in rows:
        cells = [
            f"`{row['label']}`",
            _fmt_num(row["explorer_s"], "s"),
            _fmt_num(row["r2_explorer_s"], "s"),
            _fmt_ms(row["win_ms"]),
            _fmt_ms(row["r2_win_ms"]),
            _fmt_ms(row["pe_win_ms"]),
            _fmt_ms(row["r2_pe_win_ms"]),
            _fmt_ms(row["r2_noop_ms"]),
            _fmt_num(row["hit_rate"]),
            "-" if row["evictions"] is None else f"{int(row['evictions'])}",
            "-" if row["peak_chrome_rss_mib"] is None else f"{float(row['peak_chrome_rss_mib']):.1f}MiB",
            _fmt_ms(row["wineserver_ready_ms"]),
            _fmt_ms(row["precomp_ms"]),
            _fmt_ms(row["last_hydrate_ms"]),
            _fmt_ms(row["launch->first_trace"]),
        ]
        if has_x11drv_init:
            cells.append(_fmt_ms(row["x11drv_init"]))
        if has_systray_init:
            cells.append(_fmt_ms(row["systray_init"]))
        cells.extend(
            [
                _fmt_ms(row["desktop_create->display_settings"]),
                _fmt_ms(row["desktop_create->ready"]),
                _fmt_num(row["r1_explorer_s"], "s"),
                _fmt_ms(row["r1_noop_ms"]),
                "-" if row["packed_rebuilds"] is None else f"{int(row['packed_rebuilds'])}",
                "-" if row["r2_chrome_rss_mib"] is None else f"{float(row['r2_chrome_rss_mib']):.1f}MiB",
            ]
        )
        lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Analyze Chrome DXVK / FEX cold-boot logs.")
    parser.add_argument("logfile", nargs="?", help="Path to acceptance log file")
    parser.add_argument("--json", action="store_true", help="Emit JSON output")
    parser.add_argument("--markdown", action="store_true", help="Emit Markdown output")
    parser.add_argument("--json-out", type=Path, help="Optional path to write JSON report (even when emitting Markdown)")
    parser.add_argument("--compare", nargs=2, metavar=("BASELINE", "OPTIMIZED"), help="Compare two boot logs or JSON summaries")
    parser.add_argument("--trend", nargs="+", metavar="FILE", help="Render multi-run trend summary across boot logs or JSON summaries")
    args = parser.parse_args(argv)

    if args.compare:
        base_path, opt_path = args.compare
        for p in (base_path, opt_path):
            if not Path(p).is_file():
                print(f"analyze-boot-profile: file not found: {p}", file=sys.stderr)
                return 2
        try:
            comp = compare_reports(_load_report_or_json(base_path), _load_report_or_json(opt_path))
            _validate_and_write_json_out(args.json_out, [Path(base_path), Path(opt_path)], comp)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"analyze-boot-profile: {exc}", file=sys.stderr)
            return 2
        if args.json:
            print(json.dumps(comp, indent=2))
        else:
            print(format_compare_markdown(comp))
        return 0

    if args.trend:
        for p in args.trend:
            if not Path(p).is_file():
                print(f"analyze-boot-profile: file not found: {p}", file=sys.stderr)
                return 2
        try:
            labeled_reports = [(Path(p).stem, _load_report_or_json(p)) for p in args.trend]
            trend_payload = {"runs": [extract_trend_row(label, rep) for label, rep in labeled_reports]}
            _validate_and_write_json_out(args.json_out, [Path(p) for p in args.trend], trend_payload)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"analyze-boot-profile: {exc}", file=sys.stderr)
            return 2
        if args.json:
            print(json.dumps(trend_payload, indent=2))
        else:
            print(format_trend_markdown(labeled_reports))
        return 0

    if not args.logfile:
        parser.error("logfile is required unless --compare or --trend is provided")
    if not Path(args.logfile).is_file():
        print(f"analyze-boot-profile: file not found: {args.logfile}", file=sys.stderr)
        return 2

    try:
        report = parse_boot_log_file(args.logfile)
        _validate_and_write_json_out(args.json_out, [Path(args.logfile)], report)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"analyze-boot-profile: {exc}", file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(format_markdown_report(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
