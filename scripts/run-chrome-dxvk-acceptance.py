#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Chrome 153 DXVK WebGPU/Vulkan acceptance harness and strict result evaluator."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys

DEFAULT_REQUIRED_MARKERS = [
    "DXVK_CREATEWIN_OK",
    "DXVK_D3D11_DEVICE_OK",
    "DXVK_D3D11_SWAPCHAIN_OK",
    "DXVK_PRESENT_FRAME0_OK",
    "DXVK_PRESENT_FRAMES_OK",
]

_GPU_PRESENTS_RE = re.compile(r"\bpresents=(\d+)\b")


def parse_gpu_presents(gpu_status: str | None, fallback: int | None = None) -> int:
    if isinstance(gpu_status, str):
        m = _GPU_PRESENTS_RE.search(gpu_status)
        if m:
            return int(m.group(1))
    if isinstance(fallback, int) and not isinstance(fallback, bool):
        return fallback
    return 0


def evaluate_acceptance(
    payload: dict[str, object],
    required_markers: list[str],
    require_gpu_presents: int,
    mode: str = "accept",
) -> tuple[bool, list[str], dict[str, object]]:
    failures: list[str] = []

    result_val = payload.get("result")
    if result_val != "PASS":
        failures.append(f"result is {result_val!r}, expected 'PASS'")

    app_exit = payload.get("app_exit")
    if app_exit != 0:
        failures.append(f"app_exit is {app_exit!r}, expected 0")

    timed_out = bool(payload.get("timed_out", False))
    stalled = bool(payload.get("stalled", False))
    if timed_out:
        failures.append("run timed out")
    if stalled:
        failures.append("run stalled")

    console_text = str(payload.get("console_text") or "")
    log_text = str(payload.get("log_text") or "")
    combined_text = f"{console_text}\n{log_text}"
    if "::vm-test::fail" in combined_text:
        failures.append("observed ::vm-test::fail marker in guest output")

    marker_set = set(str(m) for m in (payload.get("markers") or []))
    for marker in required_markers:
        if marker not in marker_set and marker not in combined_text:
            failures.append(f"missing required marker: {marker}")

    gpu_status = payload.get("gpu_status")
    gpu_presents = parse_gpu_presents(
        gpu_status if isinstance(gpu_status, str) else None,
        payload.get("gpu_presents") if isinstance(payload.get("gpu_presents"), int) else None,
    )
    if gpu_presents < require_gpu_presents:
        failures.append(f"gpu_presents={gpu_presents} < required {require_gpu_presents}")

    canvas_non_zero = payload.get("canvas_non_zero")
    if not isinstance(canvas_non_zero, int) or isinstance(canvas_non_zero, bool) or canvas_non_zero <= 0:
        failures.append(f"canvas_non_zero={canvas_non_zero!r}, expected > 0")

    page_errors = payload.get("page_errors")
    if not isinstance(page_errors, list) or len(page_errors) > 0:
        failures.append(f"page_errors must be empty, got {page_errors!r}")

    summary = {
        "mode": mode,
        "ok": len(failures) == 0,
        "result": result_val,
        "app_exit": app_exit,
        "gpu_presents": gpu_presents,
        "canvas_non_zero": canvas_non_zero,
        "page_errors_count": len(page_errors) if isinstance(page_errors, list) else -1,
        "failures": failures,
    }
    return len(failures) == 0, failures, summary


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--initramfs", type=Path, help="Path to initramfs.cpio")
    parser.add_argument("--disk-img", type=Path, help="Path to rootfs/disk image")
    parser.add_argument("--log-path", type=Path, help="Optional path to write acceptance JSON/log summary")
    parser.add_argument("--rounds", type=int, choices=[1, 2], default=1, help="Runner rounds (default: 1)")
    parser.add_argument("--runtime-seconds", type=int, default=1500, help="Guest runtimeSeconds budget (default: 1500)")
    parser.add_argument(
        "--require-marker",
        action="append",
        dest="require_markers",
        default=None,
        help="Required stage marker (repeatable; defaults to DXVK 5-stage markers)",
    )
    parser.add_argument("--require-gpu-presents", type=int, default=1, help="Minimum #gpu-status presents count")
    parser.add_argument("--mode", choices=["accept", "diag"], default="accept", help="Evaluation mode")
    parser.add_argument("--self-test-eval", type=Path, help="Evaluate a saved acceptance JSON payload and exit")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    required_markers = args.require_markers if args.require_markers else list(DEFAULT_REQUIRED_MARKERS)

    if args.self_test_eval is not None:
        raw = args.self_test_eval.read_text(encoding="utf-8")
        payload = json.loads(raw)
        if not isinstance(payload, dict):
            print("run-chrome-dxvk-acceptance: self-test-eval JSON must be an object", file=sys.stderr)
            return 2
        ok, failures, summary = evaluate_acceptance(
            payload,
            required_markers=required_markers,
            require_gpu_presents=args.require_gpu_presents,
            mode=args.mode,
        )
        if args.log_path is not None:
            args.log_path.parent.mkdir(parents=True, exist_ok=True)
            args.log_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(summary))
        if not ok:
            print("FAIL: " + "; ".join(failures), file=sys.stderr)
            return 1
        return 0

    if args.initramfs is None or not args.initramfs.is_file():
        print("run-chrome-dxvk-acceptance: --initramfs must point to an existing file", file=sys.stderr)
        return 2
    if args.disk_img is not None and not args.disk_img.is_file():
        print("run-chrome-dxvk-acceptance: --disk-img must point to an existing file", file=sys.stderr)
        return 2
    if args.runtime_seconds < 1 or args.runtime_seconds > 2400:
        print("run-chrome-dxvk-acceptance: --runtime-seconds must be in 1..2400", file=sys.stderr)
        return 2

    print(
        json.dumps(
            {
                "status": "ready",
                "mode": args.mode,
                "rounds": args.rounds,
                "runtime_seconds": args.runtime_seconds,
                "require_markers": required_markers,
                "require_gpu_presents": args.require_gpu_presents,
            }
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
