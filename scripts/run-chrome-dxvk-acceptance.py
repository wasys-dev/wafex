#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Chrome 153 DXVK WebGPU/Vulkan acceptance harness and strict result evaluator."""

from __future__ import annotations

import argparse
import http.server
import json
from pathlib import Path
import re
import socketserver
import sys
import threading
import time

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


_CANVAS_STATS_JS = """() => {
  const c = document.querySelector('#fex-display');
  const ds = document.querySelector('#display-status')?.textContent || '';
  const gs = document.querySelector('#gpu-status')?.textContent || '';
  const res = document.querySelector('#result')?.textContent || '';
  const m = ds.match(/presents=(\\d+)/);
  const presents = m ? Number(m[1]) : 0;
  if (!c || c.width === 0 || c.height === 0) {
    return { width: 0, height: 0, nonZero: 0, sum: 0, uniq: 0, hash: '', presents, ds, gs, res };
  }
  const ctx = c.getContext('2d');
  if (!ctx) {
    return { width: c.width, height: c.height, nonZero: -1, sum: 0, uniq: 0, hash: 'no2d', presents, ds, gs, res };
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
    hash: h.toString(16).padStart(8, '0'), presents, ds, gs, res
  };
}"""


def run_chrome_live(args: argparse.Namespace, required_markers: list[str]) -> int:
    from playwright.sync_api import sync_playwright

    script_dir = Path(__file__).resolve().parent
    jit_root = script_dir.parent
    swarm_root = jit_root.parent / ".swarm-tmp"
    runtime_dir = swarm_root / "gui-smoke-runtime" / "runtime"
    kernel_dir = swarm_root / "gui-smoke-runtime" / "kernel"
    kernel_dist = (kernel_dir / "dist").resolve()

    static_assets: dict[str, tuple[Path, str]] = {
        "/": (runtime_dir / "fex-browser-runner.html", "text/html; charset=utf-8"),
        "/index.html": (runtime_dir / "fex-browser-runner.html", "text/html; charset=utf-8"),
        "/env-check.js": (jit_root / "runtime/private-display/BrowserEnvCheck.js", "application/javascript; charset=utf-8"),
        "/naga_spv_wgsl.wasm": (swarm_root / "naga_spv_wgsl.wasm", "application/wasm"),
        "/kernel/vmlinux.wasm": (kernel_dir / "vmlinux.wasm", "application/wasm"),
        "/bytes.js": (kernel_dir / "node_modules/@lowland/bytes/dist/index.js", "application/javascript; charset=utf-8"),
        "/initramfs.cpio": (args.initramfs, "application/octet-stream"),
    }
    if args.disk_img is not None:
        static_assets["/disk.img"] = (args.disk_img, "application/octet-stream")

    bytes_re = re.compile(rb'(\bfrom\s+|\bimport\s*(?:\(\s*)?)(["\'])@lowland/bytes\2')

    class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        allow_reuse_address = True

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *a):
            pass

        def end_headers(self):
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cross-Origin-Resource-Policy", "same-origin")
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            super().end_headers()

        def do_HEAD(self):
            self._serve(False)

        def do_GET(self):
            self._serve(True)

        def _serve(self, send_body: bool):
            route = self.path.partition("?")[0]
            rewrite = False
            if route in static_assets:
                path, ctype = static_assets[route]
            elif route.startswith("/kernel/dist/"):
                rel = route[len("/kernel/dist/"):]
                cand = (kernel_dist / rel).resolve()
                if not cand.is_relative_to(kernel_dist) or not cand.is_file():
                    self.send_error(404)
                    return
                path, ctype = cand, "application/javascript; charset=utf-8"
                rewrite = cand.suffix in (".js", ".mjs")
            else:
                self.send_error(404)
                return
            if not path.is_file():
                self.send_error(404)
                return
            if rewrite:
                body = bytes_re.sub(rb"\1\2/bytes.js\2", path.read_bytes())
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

    server = ThreadedHTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()

    disk_q = "&disk=opfs&opfsName=dxvk-accept.img&opfsReset=1" if args.disk_img is not None else ""
    url = (
        f"http://127.0.0.1:{port}/"
        f"?cpus=4&rounds={args.rounds}&runtimeSeconds={args.runtime_seconds}&display=1&gpu=1{disk_q}"
    )

    page_errors: list[str] = []
    console_lines: list[str] = []
    log_f = None
    if args.log_path is not None:
        args.log_path.parent.mkdir(parents=True, exist_ok=True)
        log_f = args.log_path.open("w", encoding="utf-8", buffering=1)

    timed_out = False
    with sync_playwright() as p:
        browser = p.chromium.launch(
            executable_path="/usr/bin/google-chrome",
            headless=True,
            args=[
                "--headless=new",
                "--use-gl=angle",
                "--use-angle=vulkan",
                "--enable-features=Vulkan",
                "--enable-unsafe-webgpu",
                "--ignore-gpu-blocklist",
                "--unlimited-storage",
                "--no-sandbox",
            ],
        )
        print("CHROME_VERSION:", browser.version, flush=True)
        page = browser.new_page(viewport={"width": 1280, "height": 800})
        page.on("pageerror", lambda err: page_errors.append(str(err)))

        def on_console(msg):
            line = msg.text
            console_lines.append(line)
            if log_f is not None:
                log_f.write(line + "\n")

        page.on("console", on_console)
        page.goto(url, wait_until="domcontentloaded")
        start = time.time()
        max_wait = args.runtime_seconds * args.rounds + 60
        while True:
            res = page.evaluate("() => document.querySelector('#result')?.textContent || ''")
            if res.startswith(("PASS", "FAIL")):
                break
            if time.time() - start >= max_wait:
                timed_out = True
                break
            time.sleep(2.0)

        st = page.evaluate(_CANVAS_STATS_JS)
        tail_text = page.evaluate(
            "() => typeof window.__fexReadConsoleTail === 'function' ? window.__fexReadConsoleTail() : ''"
        )
        browser.close()
    if log_f is not None:
        log_f.close()
    server.shutdown()

    all_text = "\n".join(console_lines) + "\n" + tail_text
    seen: set[str] = set()
    diag_keys = (
        "DXVK_", "[fex-vk", "[fex-thr]", "[fex-sample]", "[fex-slow-sys]", "[fex-mmap",
        "[TID", "loaddll", "DXVK_RUNNER_", "err:", "warn:", "info:", "debug:", "::vm-test::",
    )
    for line in all_text.splitlines():
        if any(k in line for k in diag_keys) and line not in seen:
            seen.add(line)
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
        "canvas_non_zero": st.get("nonZero"),
        "page_errors": page_errors,
    }
    ok, failures, summary = evaluate_acceptance(
        payload,
        required_markers=required_markers,
        require_gpu_presents=args.require_gpu_presents,
        mode=args.mode,
    )
    print("DXVK_CANVAS:", json.dumps({k: st[k] for k in ("nonZero", "sum", "uniq", "hash", "presents")}), flush=True)
    print("GPU_STATUS:", st.get("gs") or "", flush=True)
    print("PAGE_ERRORS:", json.dumps(page_errors), flush=True)
    print("ACCEPTANCE_SUMMARY:", json.dumps(summary), flush=True)
    if not ok:
        print("FAIL: " + "; ".join(failures), file=sys.stderr, flush=True)
        return 1
    return 0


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

    return run_chrome_live(args, required_markers)


if __name__ == "__main__":
    raise SystemExit(main())
