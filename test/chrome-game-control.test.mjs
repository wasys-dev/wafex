// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const CONTROLLER = path.join(REPO_ROOT, "scripts", "chrome-game-control.py");
const ACCEPTANCE_RUNNER = path.join(REPO_ROOT, "scripts", "run-chrome-dxvk-acceptance.py");

test("chrome-game-control maps screenshot coordinates and reports only observed bridge evidence", () => {
  const check = `
import importlib.util
spec = importlib.util.spec_from_file_location("chrome_game_control", ${JSON.stringify(CONTROLLER)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

assert mod.scale_screenshot_point(250, 125, 1000, 500, 500, 250) == (125.0, 62.5)
try:
    mod.scale_screenshot_point(1000, 0, 1000, 500, 500, 250)
except ValueError:
    pass
else:
    raise AssertionError("out-of-screenshot coordinates must be rejected")

right = mod.mouse_events(12.5, 8.0, "right")
assert [event[1]["type"] for event in right] == ["mouseMoved", "mousePressed", "mouseReleased"]
assert right[1][1]["button"] == "right" and right[1][1]["buttons"] == 2
assert right[2][1]["buttons"] == 0
down, up = mod.key_event_pair("KeyA")
assert down["type"] == "keyDown" and down["code"] == "KeyA" and down["text"] == "a"
assert up["type"] == "keyUp" and up["code"] == "KeyA"

target = mod.select_page_target([
    {"targetId": "other", "type": "page", "url": "https://example.invalid/"},
    {"targetId": "runner", "type": "page", "url": "http://127.0.0.1:3333/fex-browser-runner.html?secret=omit"},
])
assert target["targetId"] == "runner"
page = mod.select_playwright_page([
    type("Page", (), {"url": "https://example.invalid/", "title": lambda self: "other"})(),
    type("Page", (), {"url": "http://127.0.0.1:3333/fex-browser-runner.html?secret=omit", "title": lambda self: "runner"})(),
], target)
assert "fex-browser-runner.html" in page.url
try:
    mod.select_page_target([
        {"targetId": "runner-1", "type": "page", "url": "http://127.0.0.1/fex-browser-runner.html"},
        {"targetId": "runner-2", "type": "page", "url": "http://127.0.0.1/fex-browser-runner.html"},
    ])
except mod.ControlError:
    pass
else:
    raise AssertionError("multiple runner pages must require an explicit target ID")

observed = mod.normalize_observation({
    "url": "http://127.0.0.1:3333/fex-browser-runner.html?secret=omit",
    "title": "FEX runner", "ready_state": "complete",
    "viewport_css": {"width": 1280, "height": 800}, "device_pixel_ratio": 2,
    "result": "RUNNING", "progress": "Round 1: waiting", "display_status": "display=active",
    "gpu_status": "gpu=webgpu presents=73 fps=60", "audio_status": "audio=web-audio streams=1",
    "audio_stats": {"chunksReceived": 9, "framesEnqueued": 4800},
    "input_status": "state=active", "input_push_count": 12, "input_ring_count": 3,
    "wayland_compositor_present": True, "console_progress": ["MINIGAME_READY_OK"],
    "page_error_count": 0,
    "rounds": [{"round": 1, "result": "PASS", "app_exit": 0, "stop_cause": "application-exit",
      "actual_frames": 73, "machine_closed": True, "devices_closed": True,
      "timed_out": False, "stalled": False, "page_error_count": 0}],
})
assert observed["page"]["url"] == "http://127.0.0.1:3333/fex-browser-runner.html"
assert observed["runner"]["presents"] == 73
assert observed["runner"]["audio_stats"]["framesEnqueued"] == 4800
assert observed["runner"]["rounds"][0]["machine_closed"] is True
assert observed["runner"]["rounds"][0]["devices_closed"] is True
assert "secret" not in str(observed)
print("ok")
`;
  const result = spawnSync("python3", ["-c", check], { encoding: "utf8" });
  assert.equal(result.status, 0, result.stderr || result.stdout);
  assert.equal(result.stdout.trim(), "ok");
});

test("chrome-game-control exposes inspect, screenshot-scaled click/move, and keyboard commands", () => {
  const result = spawnSync("python3", [CONTROLLER, "--help"], { encoding: "utf8" });
  assert.equal(result.status, 0, result.stderr);
  assert.match(result.stdout, /--cdp-port/);
  assert.doesNotMatch(result.stdout, /--chrome-tmp-dir/);
  assert.match(result.stdout, /inspect/);
  assert.match(result.stdout, /click/);
  assert.match(result.stdout, /move/);
  assert.match(result.stdout, /key/);
});

test("acceptance runner prints the loopback CDP port only after connect_over_cdp succeeds", () => {
  const src = fs.readFileSync(ACCEPTANCE_RUNNER, "utf8");
  const connect = src.indexOf("browser = p.chromium.connect_over_cdp(");
  const marker = src.indexOf('print(f"CHROME_CDP_PORT: {cdp_port}", flush=True)');
  assert.ok(connect >= 0, "expected Playwright CDP connection");
  assert.ok(marker > connect, "CDP port marker must be emitted after connect_over_cdp");
  assert.match(src.slice(connect, marker), /if browser is None:\s+raise RuntimeError\("Timed out connecting to Chrome over CDP"\)/);
});
