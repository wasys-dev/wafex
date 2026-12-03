// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const ACCEPTANCE_PY = path.join(REPO_ROOT, "scripts", "run-chrome-dxvk-acceptance.py");
const GUEST_RUNNER_C = path.join(REPO_ROOT, "scripts", "dxvk-guest-runner.c");
const RUNNER_HTML = path.join(REPO_ROOT, "test", "fex-browser-runner.html");

function runSelfTestEval(payload, extraArgs = []) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-accept-test-"));
  const jsonPath = path.join(dir, "eval.json");
  try {
    fs.writeFileSync(jsonPath, JSON.stringify(payload), "utf8");
    return spawnSync("python3", [ACCEPTANCE_PY, "--self-test-eval", jsonPath, ...extraArgs], {
      encoding: "utf8",
    });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

function makePassingPayload() {
  return {
    result: "PASS",
    app_exit: 0,
    timed_out: false,
    stalled: false,
    console_text: [
      "DXVK_CREATEWIN_OK",
      "DXVK_D3D11_DEVICE_OK",
      "DXVK_D3D11_SWAPCHAIN_OK",
      "DXVK_PRESENT_FRAME0_OK",
      "DXVK_PRESENT_FRAMES_OK",
      "::vm-test::pass",
    ].join("\n"),
    gpu_status: "gpu: webgpu presents=3 draws=12",
    canvas_non_zero: 4096,
    page_errors: [],
  };
}

test("run-chrome-dxvk-acceptance.py --self-test-eval passes when all strict criteria are met", () => {
  const res = runSelfTestEval(makePassingPayload());
  assert.equal(res.status, 0, res.stderr);
  const summary = JSON.parse(res.stdout);
  assert.equal(summary.ok, true);
  assert.equal(summary.gpu_presents, 3);
});

test("run-chrome-dxvk-acceptance.py --self-test-eval rejects missing DXVK_PRESENT_FRAMES_OK, timeout, non-zero exit, gpu_presents==0, page_errors, and non-PASS", () => {
  // 1. Missing DXVK_PRESENT_FRAMES_OK
  const missingMarker = makePassingPayload();
  missingMarker.console_text = missingMarker.console_text.replace("DXVK_PRESENT_FRAMES_OK", "");
  assert.notEqual(runSelfTestEval(missingMarker).status, 0);

  // 2. Timeout
  const timedOut = makePassingPayload();
  timedOut.timed_out = true;
  assert.notEqual(runSelfTestEval(timedOut).status, 0);

  // 3. Non-zero app_exit
  const nonZeroExit = makePassingPayload();
  nonZeroExit.app_exit = 125;
  assert.notEqual(runSelfTestEval(nonZeroExit).status, 0);

  // 4. gpu_presents == 0
  const zeroPresents = makePassingPayload();
  zeroPresents.gpu_status = "gpu: webgpu presents=0 draws=0";
  assert.notEqual(runSelfTestEval(zeroPresents).status, 0);

  // 5. page_errors non-empty
  const withPageErr = makePassingPayload();
  withPageErr.page_errors = ["Uncaught ReferenceError: foo"];
  assert.notEqual(runSelfTestEval(withPageErr).status, 0);

  // 6. Did not wait for PASS (still RUNNING)
  const stillRunning = makePassingPayload();
  stillRunning.result = "RUNNING";
  assert.notEqual(runSelfTestEval(stillRunning).status, 0);

  // 7. canvas_non_zero == 0
  const blankCanvas = makePassingPayload();
  blankCanvas.canvas_non_zero = 0;
  assert.notEqual(runSelfTestEval(blankCanvas).status, 0);
});

test("dxvk-guest-runner.c compiles cleanly with gcc -static -O2 -Wall -Wextra", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-guest-runner-bin-"));
  const outBin = path.join(dir, "dxvk-guest-runner");
  try {
    execFileSync("gcc", ["-static", "-O2", "-Wall", "-Wextra", "-Werror", GUEST_RUNNER_C, "-o", outBin], {
      stdio: "pipe",
    });
    assert.ok(fs.existsSync(outBin));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("fex-browser-runner.html supports ?rounds=1|2 with default 2 and records per-round __fexRounds", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(html, /params\.get\("rounds"\)\s*\?\?\s*"2"/);
  assert.match(html, /roundsArgument !== "1" && roundsArgument !== "2"/);
  assert.match(html, /if\s*\(rounds >= 2\)/);
  assert.match(html, /window\.__fexGetRounds\s*=/);
  assert.match(html, /gpu_presents_delta/);
  assert.match(html, /geometry_check/);
});

function makeD3d9Round(round, overrides = {}) {
  const markers = [
    "DX9_CREATEWIN_OK",
    "DX9_CREATE9_OK",
    "DX9_DEVICE_OK",
    "DX9_FRAME0_OK",
    "DX9_FRAMES_OK",
  ];
  return {
    round,
    result: "PASS",
    app_exit: 0,
    markers,
    gpu_presents_delta: 12,
    geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 8500, uniq: 42 },
    machine_closed: true,
    timed_out: false,
    stalled: false,
    page_errors: [],
    console_text: [...markers, `DXVK_APP_EXIT=0`, "::vm-test::pass"].join("\n"),
    ...overrides,
  };
}

test("run-chrome-dxvk-acceptance.py --profile d3d9-triangle accepts 2 valid rounds and rejects Anti-Case A (no-draw) and Anti-Case B (round 2 desktop-only)", () => {
  const pass2Rounds = {
    result: "PASS",
    timed_out: false,
    stalled: false,
    canvas_non_zero: 24000,
    page_errors: [],
    rounds: [makeD3d9Round(1), makeD3d9Round(2)],
  };
  const passRes = runSelfTestEval(pass2Rounds, ["--profile", "d3d9-triangle"]);
  assert.equal(passRes.status, 0, passRes.stderr);
  const passSummary = JSON.parse(passRes.stdout);
  assert.equal(passSummary.ok, true);
  assert.equal(passSummary.rounds_count, 2);
  assert.equal(passSummary.gpu_presents, 24);

  // Anti-Case A: Clear + Present without Draw -> geometry_check.ok == false must fail
  const antiCaseA = {
    ...pass2Rounds,
    rounds: [
      makeD3d9Round(1),
      makeD3d9Round(2, {
        geometry_check: { ok: false, width: 256, height: 256, nonZero: 65536, nonBg: 0, uniq: 1 },
      }),
    ],
  };
  const resA = runSelfTestEval(antiCaseA, ["--profile", "d3d9-triangle", "--mode", "accept"]);
  assert.notEqual(resA.status, 0);
  assert.match(resA.stderr, /geometry_check\.ok/);

  // Anti-Case B: Round 1 ok, Round 2 only desktop (missing app markers + gpu_presents_delta=0) must fail
  const antiCaseB = {
    ...pass2Rounds,
    rounds: [
      makeD3d9Round(1),
      makeD3d9Round(2, {
        markers: [],
        gpu_presents_delta: 0,
        console_text: "WINE_READY_OK=1\n::vm-test::pass\n",
      }),
    ],
  };
  const resB = runSelfTestEval(antiCaseB, ["--profile", "d3d9-triangle", "--mode", "accept"]);
  assert.notEqual(resB.status, 0);
  assert.match(resB.stderr, /round 2: missing required marker/);
  assert.match(resB.stderr, /round 2: gpu_presents_delta=0/);
});

test("run-chrome-dxvk-acceptance.py streams timestamped milestones and validates per-round PNG pixels", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-png-pixel-test-"));
  try {
    const r1Png = path.join(dir, "cap.round1.png");
    const r2BadPng = path.join(dir, "cap.round2.png");

    // Generate valid triangle PNG (r1Png) and clear-only PNG (r2BadPng) using Python zlib
    const genScript = `
import importlib.util, pathlib, struct, zlib
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

assert acc.round_png_path(pathlib.Path("/tmp/out.png"), 1) == pathlib.Path("/tmp/out.round1.png")
assert acc.round_png_path(pathlib.Path("/tmp/out.png"), 2) == pathlib.Path("/tmp/out.round2.png")
assert acc.format_milestone_line("DXVK_XWAYLAND_READY=1", 1.25) == "[+   1.25s] DXVK_XWAYLAND_READY=1"
assert acc.format_milestone_line("WINE_READY_OK=1", 2.5) == "[+   2.50s] WINE_READY_OK=1"
assert acc.format_milestone_line("[fex-gpu-trace] submit=1", 3.0) == "[+   3.00s] [fex-gpu-trace] submit=1"
assert acc.format_milestone_line("noise line", 4.0) is None

def write_png(path, draw_tri):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if draw_tri and 40 <= y <= 216:
                t = (y - 40) / 176.0
                x_left = 128 - 88 * t
                x_right = 128 + 88 * t
                if x_left <= x <= x_right:
                    span = max(1.0, x_right - x_left)
                    u = (x - x_left) / span
                    w_top = 1.0 - t
                    w_right = t * u
                    w_left = t * (1.0 - u)
                    r = int(round(w_top * 255))
                    g = int(round(w_right * 255))
                    b = int(round(w_left * 255))
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)

write_png(${JSON.stringify(r1Png)}, True)
write_png(${JSON.stringify(r2BadPng)}, False)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    // Valid per-round PNG passes
    const goodPayload = {
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: 24000,
      page_errors: [],
      rounds: [
        makeD3d9Round(1, { png_path: r1Png }),
        makeD3d9Round(2, { png_path: r1Png }),
      ],
    };
    const goodRes = runSelfTestEval(goodPayload, ["--profile", "d3d9-triangle", "--mode", "accept"]);
    assert.equal(goodRes.status, 0, goodRes.stderr);

    // Clear-only round 2 PNG fails even when geometry_check.ok is true
    const badPngPayload = {
      ...goodPayload,
      rounds: [
        makeD3d9Round(1, { png_path: r1Png }),
        makeD3d9Round(2, { png_path: r2BadPng }),
      ],
    };
    const badRes = runSelfTestEval(badPngPayload, ["--profile", "d3d9-triangle", "--mode", "accept"]);
    assert.notEqual(badRes.status, 0);
    assert.match(badRes.stderr, /round 2: pixel_check failed/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("fex-browser-runner.html supports ?gpuTrace=1, forwards guest milestones to console.log, and save_round_png_from_entry writes per-round PNGs", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(html, /params\.get\("gpuTrace"\)\s*===\s*"1"/);
  assert.match(html, /globalThis\.__fexGpuTrace\s*=\s*true/);
  assert.match(html, /line\.includes\("DXVK_"\)/);
  assert.match(html, /line\.includes\("WINE_READY_"\)/);
  assert.match(html, /line\.includes\("\[APP\]"\)/);
  assert.match(html, /canvas_png_data_url:\s*roundCanvasPngDataUrl/);

  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-dataurl-round-"));
  try {
    const capPath = path.join(dir, "capture.png");
    const pyScript = `
import base64, importlib.util, pathlib, struct, zlib
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

# Minimal 256x256 clear-only PNG encoded as data URL
w = h = 256
row = b"\\x00" + bytes((16, 32, 64)) * w
raw = row * h
def chunk(tag, data):
    return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
data_url = "data:image/png;base64," + base64.b64encode(png).decode("ascii")

r_entry = {"round": 2, "canvas_png_data_url": data_url}
out = acc.save_round_png_from_entry(r_entry, pathlib.Path(${JSON.stringify(capPath)}), 2)
assert out == pathlib.Path(${JSON.stringify(path.join(dir, "capture.round2.png"))})
assert out.read_bytes() == png
assert acc.save_round_png_from_entry({"round": 1, "canvas_png_data_url": ""}, pathlib.Path(${JSON.stringify(capPath)}), 1) is None
`;
    execFileSync("python3", ["-c", pyScript], { stdio: "pipe" });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --gpu-trace URL builder, structured per-round summary, and negative-test rejections", () => {
  const pyCheck = `
import argparse, importlib.util, pathlib
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

args_off = argparse.Namespace(disk_img=None, rounds=2, runtime_seconds=1200, gpu_trace=False)
u_off = acc.build_runner_url(8080, args_off)
assert "gpuTrace=1" not in u_off
assert "rounds=2" in u_off

args_on = argparse.Namespace(disk_img=pathlib.Path("/tmp/d.img"), rounds=1, runtime_seconds=900, gpu_trace=True)
u_on = acc.build_runner_url(8080, args_on)
assert "&gpuTrace=1" in u_on
assert "&disk=opfs" in u_on

parsed = acc.build_parser().parse_args(["--gpu-trace", "--self-test-eval", "/tmp/x.json"])
assert parsed.gpu_trace is True
`;
  execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });

  // Structured per-round summary fields (nonBgCount, nonBgBBox, app_exit, gpu_presents, machine_closed, png_path)
  const payloadWithSummary = {
    result: "PASS",
    timed_out: false,
    stalled: false,
    canvas_non_zero: 24000,
    page_errors: [],
    rounds: [
      makeD3d9Round(1, {
        png_path: "/tmp/cap.round1.png",
        pixel_check: { ok: true, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216] },
      }),
      makeD3d9Round(2, {
        png_path: "/tmp/cap.round2.png",
        pixel_check: { ok: true, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216] },
      }),
    ],
  };
  const okRes = runSelfTestEval(payloadWithSummary, ["--profile", "d3d9-triangle", "--gpu-trace"]);
  assert.equal(okRes.status, 0, okRes.stderr);
  const summary = JSON.parse(okRes.stdout);
  assert.equal(summary.rounds.length, 2);
  assert.deepEqual(summary.rounds[0], {
    round: 1,
    result: "PASS",
    app_exit: 0,
    gpu_presents: 12,
    gpu_trace_count: 0,
    machine_closed: true,
    png_path: "/tmp/cap.round1.png",
    nonBgCount: 15488,
    nonBgBBox: [40, 40, 216, 216],
    vertices: null,
    pixel_failures: null,
    diag_failures: null,
    geometry_ok: true,
    pixel_ok: true,
  });

  // Negative cases: machine_closed=false, app_exit=-9, and pixel_check.nonBgCount<=1 must all fail
  const notClosed = {
    ...payloadWithSummary,
    rounds: [makeD3d9Round(1), makeD3d9Round(2, { machine_closed: false })],
  };
  assert.notEqual(runSelfTestEval(notClosed, ["--profile", "d3d9-triangle"]).status, 0);

  const killedExit = {
    ...payloadWithSummary,
    rounds: [makeD3d9Round(1), makeD3d9Round(2, { app_exit: -9 })],
  };
  assert.notEqual(runSelfTestEval(killedExit, ["--profile", "d3d9-triangle"]).status, 0);

  const singlePixelBg = {
    ...payloadWithSummary,
    rounds: [
      makeD3d9Round(1, { pixel_check: { ok: true, nonBgCount: 1, nonBgBBox: [0, 0, 0, 0] } }),
    ],
  };
  const singlePxRes = runSelfTestEval(singlePixelBg, ["--profile", "d3d9-triangle"]);
  assert.notEqual(singlePxRes.status, 0);
  assert.match(singlePxRes.stderr, /nonBgCount=1/);
});

test("run-chrome-dxvk-acceptance.py --expect-negative no-draw passes only when pixel/geometry check fails while structural checks pass", () => {
  // 1. Clear-only no-draw (geometry_check.ok=false, structural checks all pass) -> exit 0
  const noDrawGeom = {
    result: "PASS",
    timed_out: false,
    stalled: false,
    canvas_non_zero: 65536,
    page_errors: [],
    rounds: [
      makeD3d9Round(1, {
        geometry_check: { ok: false, width: 256, height: 256, nonZero: 65536, nonBg: 0, uniq: 1 },
      }),
    ],
  };
  const resGeom = runSelfTestEval(noDrawGeom, ["--profile", "d3d9-triangle", "--expect-negative", "no-draw"]);
  assert.equal(resGeom.status, 0, resGeom.stderr);
  const sumGeom = JSON.parse(resGeom.stdout);
  assert.equal(sumGeom.ok, true);
  assert.equal(sumGeom.expect_negative, "no-draw");
  assert.equal(sumGeom.negative_matched, true);

  // 2. Clear-only PNG (pixel_check.ok=false) -> exit 0
  const noDrawPixel = {
    ...noDrawGeom,
    rounds: [
      makeD3d9Round(1, {
        pixel_check: { ok: false, nonBgCount: 0, nonBgBBox: null },
      }),
    ],
  };
  assert.equal(runSelfTestEval(noDrawPixel, ["--profile", "d3d9-triangle", "--expect-negative", "no-draw"]).status, 0);

  // 3. Valid rendered triangle under --expect-negative no-draw MUST fail
  const drawnTri = {
    ...noDrawGeom,
    rounds: [
      makeD3d9Round(1, {
        pixel_check: { ok: true, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216] },
      }),
    ],
  };
  const resDrawn = runSelfTestEval(drawnTri, ["--profile", "d3d9-triangle", "--expect-negative", "no-draw"]);
  assert.notEqual(resDrawn.status, 0);
  assert.match(resDrawn.stderr, /expected no-draw negative test to fail geometry\/pixel check/);

  // 4. Structural failure (app_exit != 0, machine_closed=false, gpu_presents=0, page_errors!=[]) MUST fail even if geometry fails
  for (const badPatch of [
    { app_exit: 1 },
    { machine_closed: false },
    { gpu_presents_delta: 0 },
    { page_errors: ["boom"] },
  ]) {
    const badStruct = {
      ...noDrawGeom,
      rounds: [
        makeD3d9Round(1, {
          geometry_check: { ok: false, width: 256, height: 256, nonZero: 65536, nonBg: 0, uniq: 1 },
          ...badPatch,
        }),
      ],
    };
    assert.notEqual(
      runSelfTestEval(badStruct, ["--profile", "d3d9-triangle", "--expect-negative", "no-draw"]).status,
      0,
    );
  }
});

function makeD3d11Round(round, overrides = {}) {
  const markers = [
    "DX11_CREATEWIN_OK",
    "DX11_DEVICE_OK",
    "DX11_SWAPCHAIN_OK",
    "DX11_SHADERS_OK",
    "DX11_FRAME0_OK",
    "DX11_FRAMES_OK",
  ];
  return {
    round,
    result: "PASS",
    app_exit: 0,
    markers,
    gpu_presents_delta: 12,
    geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 15488, uniq: 42 },
    machine_closed: true,
    timed_out: false,
    stalled: false,
    page_errors: [],
    console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
    ...overrides,
  };
}

test("run-chrome-dxvk-acceptance.py --profile d3d11-triangle validates markers, per-round PNGs, and --expect-negative no-draw", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-accept-test-"));
  try {
    const r1Png = path.join(dir, "dx11.round1.png");
    const r2ClearPng = path.join(dir, "dx11.round2.clear.png");
    const genScript = `
import pathlib, struct, zlib
def write_png(path, draw_tri):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if draw_tri and 40 <= y <= 216:
                t = (y - 40) / 176.0
                x_left = 128 - 88 * t
                x_right = 128 + 88 * t
                if x_left <= x <= x_right:
                    span = max(1.0, x_right - x_left)
                    u = (x - x_left) / span
                    r = int(round((1.0 - t) * 255))
                    g = int(round((t * u) * 255))
                    b = int(round((t * (1.0 - u)) * 255))
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)

write_png(${JSON.stringify(r1Png)}, True)
write_png(${JSON.stringify(r2ClearPng)}, False)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    // 1. Valid 2-round D3D11 triangle pass
    const passPayload = {
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: 24000,
      page_errors: [],
      rounds: [
        makeD3d11Round(1, { png_path: r1Png }),
        makeD3d11Round(2, { png_path: r1Png }),
      ],
    };
    const passRes = runSelfTestEval(passPayload, ["--profile", "d3d11-triangle", "--mode", "accept"]);
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSum = JSON.parse(passRes.stdout);
    assert.equal(passSum.profile, "d3d11-triangle");
    assert.equal(passSum.rounds_count, 2);
    assert.equal(passSum.gpu_presents, 24);
    assert.equal(passSum.rounds[0].pixel_ok, true);
    assert.equal(passSum.rounds[1].pixel_ok, true);

    // 2. Missing each required DX11 marker fails
    for (const marker of ["DX11_DEVICE_OK", "DX11_SWAPCHAIN_OK", "DX11_FRAME0_OK", "DX11_FRAMES_OK"]) {
      const badMarker = {
        ...passPayload,
        rounds: [
          makeD3d11Round(1, { png_path: r1Png }),
          makeD3d11Round(2, {
            png_path: r1Png,
            markers: makeD3d11Round(2).markers.filter((m) => m !== marker),
            console_text: makeD3d11Round(2).console_text.replace(marker, ""),
          }),
        ],
      };
      const r = runSelfTestEval(badMarker, ["--profile", "d3d11-triangle", "--mode", "accept"]);
      assert.notEqual(r.status, 0);
      assert.match(r.stderr, new RegExp(`round 2: missing required marker: ${marker}`));
    }

    // 3. Clear-only PNG fails normal accept, passes --expect-negative no-draw
    const clearOnly = {
      ...passPayload,
      rounds: [
        makeD3d11Round(1, {
          png_path: r2ClearPng,
          geometry_check: { ok: false, width: 256, height: 256, nonZero: 65536, nonBg: 0, uniq: 1 },
        }),
      ],
    };
    assert.notEqual(runSelfTestEval(clearOnly, ["--profile", "d3d11-triangle", "--mode", "accept"]).status, 0);
    const negRes = runSelfTestEval(clearOnly, [
      "--profile",
      "d3d11-triangle",
      "--mode",
      "accept",
      "--expect-negative",
      "no-draw",
    ]);
    assert.equal(negRes.status, 0, negRes.stderr);
    assert.equal(JSON.parse(negRes.stdout).negative_matched, true);

    // 4. Rendered D3D11 triangle under --expect-negative no-draw must fail
    assert.notEqual(
      runSelfTestEval(passPayload, ["--profile", "d3d11-triangle", "--expect-negative", "no-draw"]).status,
      0,
    );
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
