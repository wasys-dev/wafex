#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Attach to an existing acceptance Chrome page and capture evidence around explicit CDP input."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import time
from datetime import datetime, timezone
from urllib.parse import urlsplit, urlunsplit


PRESENTS_RE = re.compile(r"\bpresents=(\d+)\b")

SPECIAL_KEYS = {
    "Escape": ("Escape", 27),
    "Enter": ("Enter", 13),
    "Space": (" ", 32),
    "Tab": ("Tab", 9),
    "Backspace": ("Backspace", 8),
    "Delete": ("Delete", 46),
    "Insert": ("Insert", 45),
    "Home": ("Home", 36),
    "End": ("End", 35),
    "PageUp": ("PageUp", 33),
    "PageDown": ("PageDown", 34),
    "ArrowLeft": ("ArrowLeft", 37),
    "ArrowUp": ("ArrowUp", 38),
    "ArrowRight": ("ArrowRight", 39),
    "ArrowDown": ("ArrowDown", 40),
    "ShiftLeft": ("Shift", 16),
    "ShiftRight": ("Shift", 16),
    "ControlLeft": ("Control", 17),
    "ControlRight": ("Control", 17),
    "AltLeft": ("Alt", 18),
    "AltRight": ("Alt", 18),
    "CapsLock": ("CapsLock", 20),
}
for _function_key in range(1, 13):
    SPECIAL_KEYS[f"F{_function_key}"] = (f"F{_function_key}", 111 + _function_key)


class ControlError(Exception):
    """A safe-to-report controller error without browser internals."""


def scale_screenshot_point(
    x: float, y: float, image_width: int, image_height: int, css_width: float, css_height: float
) -> tuple[float, float]:
    """Map screenshot PNG pixels to Chrome Input-domain CSS viewport coordinates."""
    if image_width <= 0 or image_height <= 0 or css_width <= 0 or css_height <= 0:
        raise ValueError("screenshot and CSS viewport dimensions must be positive")
    if not (0 <= x < image_width and 0 <= y < image_height):
        raise ValueError("coordinates must fall inside the current screenshot")
    return (x * css_width / image_width, y * css_height / image_height)


def mouse_events(x_css: float, y_css: float, button: str | None = None) -> list[tuple[str, dict]]:
    events = [("Input.dispatchMouseEvent", {"type": "mouseMoved", "x": x_css, "y": y_css, "buttons": 0})]
    if button is not None:
        if button not in ("left", "right"):
            raise ValueError("mouse button must be left or right")
        mask = 1 if button == "left" else 2
        events.extend(
            [
                (
                    "Input.dispatchMouseEvent",
                    {"type": "mousePressed", "x": x_css, "y": y_css, "button": button, "buttons": mask, "clickCount": 1},
                ),
                (
                    "Input.dispatchMouseEvent",
                    {"type": "mouseReleased", "x": x_css, "y": y_css, "button": button, "buttons": 0, "clickCount": 1},
                ),
            ]
        )
    return events


def key_event_pair(code: str) -> tuple[dict, dict]:
    """Build a keyDown/keyUp pair from a DOM KeyboardEvent.code."""
    if code in SPECIAL_KEYS:
        key, vk = SPECIAL_KEYS[code]
        down = {"type": "keyDown", "key": key, "code": code, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk}
        up = {"type": "keyUp", "key": key, "code": code, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk}
        if code == "Space":
            down["text"] = " "
        return down, up
    if re.fullmatch(r"Key[A-Z]", code):
        letter = code[-1]
        vk = ord(letter)
        return (
            {"type": "keyDown", "key": letter.lower(), "code": code, "text": letter.lower(), "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk},
            {"type": "keyUp", "key": letter.lower(), "code": code, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk},
        )
    if re.fullmatch(r"Digit[0-9]", code):
        digit = code[-1]
        vk = ord(digit)
        return (
            {"type": "keyDown", "key": digit, "code": code, "text": digit, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk},
            {"type": "keyUp", "key": digit, "code": code, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk},
        )
    raise ValueError("unsupported key code; use a DOM code such as KeyA, Digit1, Space, Escape, or ArrowRight")


def select_page_target(targets: list[dict], target_id: str | None = None) -> dict:
    pages = [
        target for target in targets
        if target.get("type") == "page" and (target.get("targetId") or target.get("id"))
    ]
    if target_id:
        matches = [target for target in pages if str(target.get("targetId") or target.get("id")) == target_id]
    else:
        runner_pages = [target for target in pages if "fex-browser-runner.html" in str(target.get("url", ""))]
        matches = runner_pages if runner_pages else (pages if len(pages) == 1 else [])
    if len(matches) != 1:
        raise ControlError("could not select exactly one page; pass --target-id from Chrome /json/list")
    return matches[0]


def select_playwright_page(pages: list, target: dict):
    target_url = str(target.get("url") or "")
    target_title = str(target.get("title") or "")
    matches = [page for page in pages if page.url == target_url]
    if len(matches) > 1 and target_title:
        matches = [page for page in matches if page.title() == target_title]
    if len(matches) != 1:
        raise ControlError("could not map the selected CDP target to exactly one Playwright page")
    return matches[0]


def _short_url(url: str) -> str:
    parsed = urlsplit(url)
    return urlunsplit((parsed.scheme, parsed.netloc, parsed.path, "", ""))


def _observation_script() -> str:
    return r"""(() => {
  const text = (selector) => document.querySelector(selector)?.textContent || '';
  let rounds = [];
  try {
    const raw = typeof window.__fexGetRounds === 'function' ? window.__fexGetRounds() : window.__fexRounds;
    if (Array.isArray(raw)) rounds = raw.slice(-8).map((r) => ({
      round: r?.round ?? null,
      result: r?.result ?? null,
      app_exit: Number.isFinite(r?.app_exit) ? r.app_exit : null,
      stop_cause: r?.stop_cause ?? null,
      actual_frames: Number.isFinite(r?.actual_frames) ? r.actual_frames : null,
      machine_closed: typeof r?.machine_closed === 'boolean' ? r.machine_closed : null,
      devices_closed: typeof r?.devices_closed === 'boolean' ? r.devices_closed : null,
      timed_out: typeof r?.timed_out === 'boolean' ? r.timed_out : null,
      stalled: typeof r?.stalled === 'boolean' ? r.stalled : null,
      page_error_count: Array.isArray(r?.page_errors) ? r.page_errors.length : null,
    }));
  } catch {}
  let audioStats = null;
  try { if (typeof window.__fexAudioStats === 'function') audioStats = window.__fexAudioStats(); } catch {}
  let ringCount = null;
  try { if (typeof window.__fexInputRingCount === 'function') ringCount = window.__fexInputRingCount(); } catch {}
  let progressLines = [];
  try {
    const source = Array.isArray(window.__fexConsoleLog) ? window.__fexConsoleLog : [];
    progressLines = source.filter((line) => /(?:DXVK_|DX11_|DX9_|MINIGAME_|AUDIO_|INPUT_|WINE_READY_|SPLIT_|WOW64_|::vm-test::|\[fex-)/i.test(String(line)))
      .slice(-30).map((line) => String(line).slice(0, 500));
  } catch {}
  let pageErrorCount = null;
  try { pageErrorCount = Array.isArray(window.__fexRoundPageErrors) ? window.__fexRoundPageErrors.length : null; } catch {}
  return {
    url: location.origin + location.pathname,
    title: document.title,
    ready_state: document.readyState,
    viewport_css: { width: window.innerWidth, height: window.innerHeight },
    device_pixel_ratio: window.devicePixelRatio,
    result: text('#result'),
    progress: text('#progress').slice(-8000),
    display_status: text('#display-status'),
    gpu_status: text('#gpu-status'),
    audio_status: text('#audio-status'),
    input_status: text('#input-status'),
    audio_stats: audioStats,
    input_push_count: Number.isFinite(window.__fexInputPushCount) ? window.__fexInputPushCount : null,
    input_ring_count: ringCount,
    wayland_compositor_present: !!window.__fexWaylandCompositor,
    console_progress: progressLines,
    page_error_count: pageErrorCount,
    rounds,
  };
})()"""


def normalize_observation(raw: dict) -> dict:
    gpu_status = raw.get("gpu_status") if isinstance(raw.get("gpu_status"), str) else ""
    match = PRESENTS_RE.search(gpu_status)
    presents = int(match.group(1)) if match else None
    rounds = raw.get("rounds") if isinstance(raw.get("rounds"), list) else []
    return {
        "observed_at_utc": datetime.now(timezone.utc).isoformat(timespec="milliseconds"),
        "page": {
            "url": _short_url(str(raw.get("url") or "")),
            "title": str(raw.get("title") or "")[:200],
            "ready_state": raw.get("ready_state"),
            "viewport_css": raw.get("viewport_css") if isinstance(raw.get("viewport_css"), dict) else {},
            "device_pixel_ratio": raw.get("device_pixel_ratio"),
        },
        "runner": {
            "result": str(raw.get("result") or "")[:500],
            "progress": str(raw.get("progress") or "")[-8000:],
            "display_status": str(raw.get("display_status") or "")[:1000],
            "gpu_status": gpu_status[:1000],
            "presents": presents,
            "audio_status": str(raw.get("audio_status") or "")[:1000],
            "audio_stats": raw.get("audio_stats") if isinstance(raw.get("audio_stats"), dict) else None,
            "input_status": str(raw.get("input_status") or "")[:1000],
            "input_push_count": raw.get("input_push_count") if isinstance(raw.get("input_push_count"), int) else None,
            "input_ring_count": raw.get("input_ring_count") if isinstance(raw.get("input_ring_count"), int) else None,
            "wayland_compositor_present": bool(raw.get("wayland_compositor_present")),
            "console_progress": [str(line)[:500] for line in raw.get("console_progress", [])[-30:]],
            "page_error_count": raw.get("page_error_count") if isinstance(raw.get("page_error_count"), int) else None,
            "rounds": [
                {
                    key: entry.get(key)
                    for key in (
                        "round", "result", "app_exit", "stop_cause", "actual_frames", "machine_closed",
                        "devices_closed", "timed_out", "stalled", "page_error_count",
                    )
                }
                for entry in rounds[-8:]
                if isinstance(entry, dict)
            ],
        },
    }


def find_cdp_port(explicit_port: int) -> int:
    if not 1 <= explicit_port <= 65535:
        raise ControlError("CDP port must be between 1 and 65535")
    return explicit_port


def capture_screenshot(page) -> tuple[bytes, int, int]:
    try:
        png = page.screenshot(type="png", full_page=False)
    except Exception as exc:
        raise ControlError("could not capture the selected page screenshot") from exc
    if len(png) < 24 or png[:8] != b"\x89PNG\r\n\x1a\n":
        raise ControlError("Chrome screenshot is not a PNG")
    width, height = struct.unpack(">II", png[16:24])
    if width <= 0 or height <= 0:
        raise ControlError("Chrome screenshot has an empty size")
    return png, width, height


def collect_observation(page) -> dict:
    try:
        raw = page.evaluate(_observation_script())
    except Exception as exc:
        raise ControlError("page observation evaluation failed") from exc
    if not isinstance(raw, dict) or not raw.get("ready_state") or not raw.get("viewport_css", {}).get("width"):
        raise ControlError("selected page did not return runner observations")
    return normalize_observation(raw)


def _write_screenshot(path: Path | None, png: bytes) -> dict:
    if path is None:
        return {}
    dest = path.expanduser().absolute()
    try:
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(png)
    except OSError as exc:
        raise ControlError("could not write screenshot path") from exc
    return {"path": str(dest), "sha256": hashlib.sha256(png).hexdigest()}


def _write_json(path: Path | None, record: dict) -> None:
    payload = json.dumps(record, ensure_ascii=False, indent=2) + "\n"
    if path is None or str(path) == "-":
        sys.stdout.write(payload)
        return
    dest = path.expanduser().absolute()
    try:
        dest.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=dest.parent, prefix=".game-control-", suffix=".tmp", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(payload)
        os.replace(temporary, dest)
    except OSError as exc:
        raise ControlError("could not write JSON output") from exc


def _connect_page(browser, target_id: str | None):
    browser_cdp = None
    try:
        browser_cdp = browser.new_browser_cdp_session()
        targets = browser_cdp.send("Target.getTargets").get("targetInfos", [])
    except Exception as exc:
        raise ControlError("could not list Chrome page targets") from exc
    finally:
        if browser_cdp is not None:
            try:
                browser_cdp.detach()
            except Exception:
                pass
    if not isinstance(targets, list):
        raise ControlError("Chrome page target list is unavailable")
    target = select_page_target(targets, target_id)
    try:
        pages = [page for context in browser.contexts for page in context.pages]
    except Exception as exc:
        raise ControlError("could not enumerate connected Chrome pages") from exc
    page = select_playwright_page(pages, target)
    try:
        cdp = page.context.new_cdp_session(page)
    except Exception as exc:
        raise ControlError("could not attach to the selected Chrome page") from exc
    return cdp, page, target


def _run(args) -> dict:
    port = find_cdp_port(args.cdp_port)
    try:
        from playwright.sync_api import sync_playwright
    except ImportError as exc:
        raise ControlError("page control requires Playwright's Python sync API") from exc

    with sync_playwright() as playwright:
        try:
            browser = playwright.chromium.connect_over_cdp(f"http://127.0.0.1:{port}")
        except Exception as exc:
            raise ControlError("could not connect to Chrome over loopback CDP") from exc
        cdp, page, target = _connect_page(browser, args.target_id)
        try:
            cdp.send("Page.enable")
            phase = args.phase or args.command
            record = {
                "schema_version": 1,
                "phase": phase,
                "browser": {"cdp_port": port},
                "target": {
                    "id": target.get("targetId") or target.get("id"),
                    "title": str(target.get("title") or "")[:200],
                    "url": _short_url(str(target.get("url") or "")),
                },
                "action": None,
                "note": "CDP dispatch is recorded as input delivery only; game-state change is not inferred.",
            }

            if args.command == "inspect":
                observed = collect_observation(page)
                png, width, height = capture_screenshot(page)
                shot = _write_screenshot(args.screenshot, png)
                record.update(
                    {
                        "observation": observed,
                        "screenshot": {"width_px": width, "height_px": height, **shot},
                    }
                )
                return record

            before = collect_observation(page)
            before_png, before_width, before_height = capture_screenshot(page)
            viewport = before["page"]["viewport_css"]
            if args.command in ("click", "move"):
                css_x, css_y = scale_screenshot_point(
                    args.x, args.y, before_width, before_height,
                    float(viewport.get("width") or 0), float(viewport.get("height") or 0),
                )
                events = mouse_events(css_x, css_y, args.button if args.command == "click" else None)
                record["action"] = {
                    "type": args.command,
                    "screenshot_pixel": {"x": args.x, "y": args.y},
                    "css_viewport": {"x": round(css_x, 3), "y": round(css_y, 3)},
                    "source_screenshot": {"width_px": before_width, "height_px": before_height,
                                          "sha256": hashlib.sha256(before_png).hexdigest()},
                    "button": args.button if args.command == "click" else None,
                }
            elif args.command == "key":
                down, up = key_event_pair(args.code)
                events = [("Input.dispatchKeyEvent", down)]
                record["action"] = {"type": "key", "code": args.code, "hold_ms": args.hold_ms}
            else:
                raise ControlError("unsupported action")

            acknowledged = []
            if args.command == "key":
                cdp.send(*events[0])
                acknowledged.append("keyDown")
                try:
                    if args.hold_ms:
                        time.sleep(args.hold_ms / 1000.0)
                finally:
                    cdp.send("Input.dispatchKeyEvent", up)
                    acknowledged.append("keyUp")
            else:
                for method, params in events:
                    cdp.send(method, params)
                    acknowledged.append(params["type"])
            time.sleep(args.settle_ms / 1000.0)
            after = collect_observation(page)
            after_png, width, height = capture_screenshot(page)
            shot = _write_screenshot(args.screenshot, after_png)
            record.update(
                {
                    "action_acknowledged": acknowledged,
                    "before": before,
                    "observation": after,
                    "evidence_delta": {
                        "presents_before": before["runner"]["presents"],
                        "presents_after": after["runner"]["presents"],
                        "presents_delta": (
                            after["runner"]["presents"] - before["runner"]["presents"]
                            if isinstance(after["runner"]["presents"], int) and isinstance(before["runner"]["presents"], int)
                            else None
                        ),
                    },
                    "screenshot": {"width_px": width, "height_px": height, **shot},
                }
            )
            if args.before_screenshot:
                record["source_screenshot"] = {"width_px": before_width, "height_px": before_height,
                                               **_write_screenshot(args.before_screenshot, before_png)}
            return record
        finally:
            try:
                cdp.detach()
            except Exception:
                pass


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cdp-port", type=int, required=True, help="loopback CDP port printed by the acceptance runner")
    parser.add_argument("--target-id", help="page target ID when more than one eligible page is open")
    parser.add_argument("--phase", help="short operator label for this screenshot/action phase")
    parser.add_argument("--screenshot", type=Path, help="write the final screenshot PNG here")
    parser.add_argument("--before-screenshot", type=Path, help="also save the pre-action screenshot")
    parser.add_argument("--json-out", type=Path, default=Path("-"), help="write evidence JSON here (default stdout)")
    parser.add_argument("--settle-ms", type=int, default=300, help="wait after input before post-action evidence (0..5000)")
    subparsers = parser.add_subparsers(dest="command", required=True)
    subparsers.add_parser("inspect", help="capture current page state and screenshot without input")
    click = subparsers.add_parser("click", help="dispatch a real CDP left/right click at screenshot pixel coordinates")
    click.add_argument("--x", type=float, required=True, help="x coordinate in screenshot PNG pixels")
    click.add_argument("--y", type=float, required=True, help="y coordinate in screenshot PNG pixels")
    click.add_argument("--button", choices=("left", "right"), required=True)
    move = subparsers.add_parser("move", help="move the real CDP pointer to screenshot pixel coordinates")
    move.add_argument("--x", type=float, required=True, help="x coordinate in screenshot PNG pixels")
    move.add_argument("--y", type=float, required=True, help="y coordinate in screenshot PNG pixels")
    key = subparsers.add_parser("key", help="dispatch one real CDP key press/release by DOM code")
    key.add_argument("--code", required=True, help="DOM key code such as KeyA, Digit1, Space, Escape, or ArrowRight")
    key.add_argument("--hold-ms", type=int, default=70, help="duration between keyDown and keyUp (0..5000)")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _parser()
    args = parser.parse_args(argv)
    if not 0 <= args.settle_ms <= 5000:
        parser.error("--settle-ms must be between 0 and 5000")
    if args.command == "key" and not 0 <= args.hold_ms <= 5000:
        parser.error("--hold-ms must be between 0 and 5000")
    try:
        record = _run(args)
        _write_json(args.json_out, record)
    except (ControlError, OSError, ValueError) as exc:
        print(f"chrome-game-control: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
