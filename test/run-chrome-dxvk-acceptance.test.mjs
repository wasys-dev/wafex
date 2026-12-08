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

test("run-chrome-dxvk-acceptance.py handles --disk-img and --initramfs variants cleanly without touching baseline paths", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-variant-paths-"));
  try {
    const initramfs = path.join(dir, "w119-initramfs.cpio");
    const nodrawExt4 = path.join(dir, "w119-wine-d3d9-nodraw.ext4");
    const d11Ext4 = path.join(dir, "w119-wine-d11.ext4");
    const emptyFile = path.join(dir, "empty.ext4");
    const unalignedFile = path.join(dir, "unaligned.ext4");

    fs.writeFileSync(initramfs, new Uint8Array(1024));
    fs.writeFileSync(nodrawExt4, new Uint8Array(4096));
    fs.writeFileSync(d11Ext4, new Uint8Array(8192));
    fs.writeFileSync(emptyFile, new Uint8Array(0));
    fs.writeFileSync(unalignedFile, new Uint8Array(513));

    const pyCheck = `
import argparse, importlib.util, pathlib
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

init_p, nodraw_p = acc.resolve_live_paths(pathlib.Path(${JSON.stringify(initramfs)}), pathlib.Path(${JSON.stringify(nodrawExt4)}))
assert init_p == pathlib.Path(${JSON.stringify(initramfs)}).resolve()
assert nodraw_p == pathlib.Path(${JSON.stringify(nodrawExt4)}).resolve()

_, d11_p = acc.resolve_live_paths(pathlib.Path(${JSON.stringify(initramfs)}), pathlib.Path(${JSON.stringify(d11Ext4)}))
assert d11_p == pathlib.Path(${JSON.stringify(d11Ext4)}).resolve()

u_nodraw = acc.build_runner_url(8080, argparse.Namespace(disk_img=nodraw_p, rounds=1, runtime_seconds=900, gpu_trace=False))
u_d11 = acc.build_runner_url(8080, argparse.Namespace(disk_img=d11_p, rounds=2, runtime_seconds=1200, gpu_trace=True))
assert "opfsName=w119-wine-d3d9-nodraw.ext4" in u_nodraw
assert "opfsName=w119-wine-d11.ext4" in u_d11
assert "&gpuTrace=1" in u_d11
assert "w99-wine-d3d9" not in u_nodraw
assert "w99-wine-d3d9" not in u_d11

assets_nodraw = acc.build_static_assets(
    pathlib.Path("/jit"), pathlib.Path("/swarm"), pathlib.Path("/rt"), pathlib.Path("/kern"), init_p, nodraw_p
)
assert assets_nodraw["/initramfs.cpio"][0] == init_p
assert assets_nodraw["/disk.img"][0] == nodraw_p

assets_no_disk = acc.build_static_assets(
    pathlib.Path("/jit"), pathlib.Path("/swarm"), pathlib.Path("/rt"), pathlib.Path("/kern"), init_p, None
)
assert "/disk.img" not in assets_no_disk

# Reject empty initramfs, empty disk, and non-512B-aligned disk
for bad_init, bad_disk in [
    (${JSON.stringify(emptyFile)}, None),
    (${JSON.stringify(initramfs)}, ${JSON.stringify(emptyFile)}),
    (${JSON.stringify(initramfs)}, ${JSON.stringify(unalignedFile)}),
]:
    try:
        acc.resolve_live_paths(pathlib.Path(bad_init), pathlib.Path(bad_disk) if bad_disk else None)
    except ValueError:
        pass
    else:
        raise AssertionError(f"Expected ValueError for {bad_init}, {bad_disk}")
`;
    execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });

    // CLI exits 2 cleanly on missing or unaligned --disk-img before launching Chrome
    const missingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--disk-img", path.join(dir, "missing.ext4")],
      { encoding: "utf8" },
    );
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /must point to an existing file/);

    const unalignedRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--disk-img", unalignedFile],
      { encoding: "utf8" },
    );
    assert.equal(unalignedRes.status, 2);
    assert.match(unalignedRes.stderr, /512-byte sector-aligned/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py and run-chrome-dxvk-acceptance.py report nonBgCount, nonBgBBox, vertex samples, and D3D11 diagnostics", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-diag-test-"));
  try {
    const triPng = path.join(dir, "d3d11.tri.png");
    const noGreenPng = path.join(dir, "d3d11.nogreen.png");
    const genScript = `
import importlib.util, pathlib, struct, zlib
vtp_path = pathlib.Path(${JSON.stringify(REPO_ROOT)}) / "scripts" / "verify-triangle-pixels.py"
spec = importlib.util.spec_from_file_location("vtp", vtp_path)
vtp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vtp)

def write_png(path, zero_green=False):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if 40 <= y <= 216:
                t = (y - 40) / 176.0
                x_left = 128 - 88 * t
                x_right = 128 + 88 * t
                if x_left <= x <= x_right:
                    span = max(1.0, x_right - x_left)
                    u = (x - x_left) / span
                    r = int(round((1.0 - t) * 255))
                    g = 0 if zero_green else int(round((t * u) * 255))
                    b = int(round((t * (1.0 - u)) * 255))
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)

write_png(${JSON.stringify(triPng)}, False)
write_png(${JSON.stringify(noGreenPng)}, True)

bad_dim = vtp.verify_triangle_pixels(0, 0, b"")
assert bad_dim["ok"] is False
assert bad_dim["failureReasons"] == ["invalid-image-dimensions"]
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const markers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];
    const makeRound = (round, pngPath, okGeom = true) => ({
      round,
      result: "PASS",
      app_exit: 0,
      markers,
      gpu_presents_delta: 12,
      geometry_check: { ok: okGeom, width: 256, height: 256, nonZero: 24000, nonBg: 15488, uniq: 42 },
      png_path: pngPath,
      machine_closed: true,
      timed_out: false,
      stalled: false,
      page_errors: [],
      console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
    });

    const evalJson = path.join(dir, "eval.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, triPng), makeRound(2, noGreenPng)],
      }),
      "utf8",
    );
    const badRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "d3d11-triangle", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.notEqual(badRes.status, 0);
    assert.match(badRes.stderr, /round 2: pixel_check failed \(d3d11-triangle\): nonBgCount=/);
    assert.match(badRes.stderr, /nonBgBBox=\[/);
    assert.match(badRes.stderr, /reasons=missing-right_green/);
    const summary = JSON.parse(badRes.stdout);
    assert.equal(summary.rounds[0].pixel_ok, true);
    assert.equal(summary.rounds[0].vertices.length, 3);
    assert.deepEqual(summary.rounds[0].nonBgBBox, [40, 40, 216, 216]);
    assert.equal(summary.rounds[1].pixel_ok, false);
    assert.deepEqual(summary.rounds[1].pixel_failures, ["missing-right_green"]);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("format_acceptance_table renders concise per-round summaries for --expect-negative, d3d11-triangle, and 2-round runs", () => {
  const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

markers = [
    "DX11_CREATEWIN_OK",
    "DX11_DEVICE_OK",
    "DX11_SWAPCHAIN_OK",
    "DX11_SHADERS_OK",
    "DX11_FRAME0_OK",
    "DX11_FRAMES_OK",
]

# 1. Two-round d3d11-triangle run (round 1 pass, round 2 pixel failure)
two_round_payload = {
    "result": "PASS",
    "timed_out": False,
    "stalled": False,
    "canvas_non_zero": 24000,
    "page_errors": [],
    "rounds": [
        {
            "round": 1,
            "result": "PASS",
            "app_exit": 0,
            "markers": markers,
            "gpu_presents_delta": 12,
            "geometry_check": {"ok": True, "width": 256, "height": 256, "nonZero": 24000, "nonBg": 15488, "uniq": 42},
            "pixel_check": {"ok": True, "nonBgCount": 15488, "nonBgBBox": [40, 40, 216, 216], "vertices": [], "failureReasons": []},
            "machine_closed": True,
            "timed_out": False,
            "stalled": False,
            "page_errors": [],
            "console_text": "DXVK_APP_EXIT=0",
        },
        {
            "round": 2,
            "result": "PASS",
            "app_exit": 0,
            "markers": markers,
            "gpu_presents_delta": 14,
            "geometry_check": {"ok": True, "width": 256, "height": 256, "nonZero": 24000, "nonBg": 15488, "uniq": 40},
            "pixel_check": {"ok": False, "nonBgCount": 15488, "nonBgBBox": [40, 40, 216, 216], "vertices": [], "failureReasons": ["missing-right_green"]},
            "machine_closed": True,
            "timed_out": False,
            "stalled": False,
            "page_errors": [],
            "console_text": "DXVK_APP_EXIT=0",
        },
    ],
}
ok_tri, _, summary_tri = acc.evaluate_acceptance(
    two_round_payload,
    required_markers=markers,
    require_gpu_presents=1,
    mode="accept",
    profile="d3d11-triangle",
)
assert ok_tri is False
table_tri = acc.format_acceptance_table(summary_tri)
assert "ok=False mode=accept profile=d3d11-triangle expect_negative=none negative_matched=False rounds=2 presents=26" in table_tri
assert "round | result | exit | presents | closed | geom | pixel" in table_tri
assert "1     | PASS   | 0    | 12       | yes    | PASS | PASS" in table_tri
assert "FAIL(missing-right_green)" in table_tri
assert "[40, 40, 216, 216]" in table_tri

# 2. --expect-negative no-draw run
neg_payload = {
    "result": "PASS",
    "timed_out": False,
    "stalled": False,
    "canvas_non_zero": 1,
    "page_errors": [],
    "rounds": [
        {
            "round": 1,
            "result": "PASS",
            "app_exit": 0,
            "markers": ["DX9_CREATE_OK", "DX9_PRESENT_OK"],
            "gpu_presents_delta": 5,
            "geometry_check": {"ok": False, "reason": "uniform-background", "nonZero": 0, "nonBg": 0, "uniq": 1},
            "pixel_check": {"ok": False, "nonBgCount": 0, "nonBgBBox": None, "vertices": [], "failureReasons": ["no-non-background-pixels"]},
            "machine_closed": True,
            "timed_out": False,
            "stalled": False,
            "page_errors": [],
            "console_text": "DXVK_APP_EXIT=0",
        }
    ],
}
ok_neg, _, summary_neg = acc.evaluate_acceptance(
    neg_payload,
    required_markers=["DX9_CREATE_OK", "DX9_PRESENT_OK"],
    require_gpu_presents=1,
    mode="accept",
    profile="d3d9-triangle",
    expect_negative="no-draw",
)
assert ok_neg is True
table_neg = acc.format_acceptance_table(summary_neg)
assert "ok=True mode=accept profile=d3d9-triangle expect_negative=no-draw negative_matched=True rounds=1 presents=5 failures=0" in table_neg
assert "FAIL(no-non-background-pixels)" in table_neg
`;
  execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });
});

test("run-chrome-dxvk-acceptance.py writes structured JSON summary to --json-out on pass and fail", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-json-out-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOutPass = path.join(dir, "nested", "pass-summary.json");
    const jsonOutFail = path.join(dir, "nested", "fail-summary.json");

    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        result: "PASS",
        app_exit: 0,
        timed_out: false,
        stalled: false,
        gpu_presents: 4,
        canvas_non_zero: 1024,
        page_errors: [],
        console_text: [
          "DXVK_CREATEWIN_OK",
          "DXVK_D3D11_DEVICE_OK",
          "DXVK_D3D11_SWAPCHAIN_OK",
          "DXVK_PRESENT_FRAME0_OK",
          "DXVK_PRESENT_FRAMES_OK",
          "DXVK_APP_EXIT=0",
          "::vm-test::pass",
        ].join("\n"),
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "d3d11-probe", "--json-out", jsonOutPass],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const parsedOutPass = JSON.parse(fs.readFileSync(jsonOutPass, "utf8"));
    assert.deepEqual(parsedOutPass, JSON.parse(passRes.stdout));
    assert.equal(parsedOutPass.ok, true);
    assert.equal(parsedOutPass.profile, "d3d11-probe");

    const failRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        evalJson,
        "--profile",
        "d3d11-probe",
        "--require-gpu-presents",
        "99",
        "--json-out",
        jsonOutFail,
      ],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    const parsedOutFail = JSON.parse(fs.readFileSync(jsonOutFail, "utf8"));
    assert.deepEqual(parsedOutFail, JSON.parse(failRes.stdout));
    assert.equal(parsedOutFail.ok, false);
    assert.match(parsedOutFail.failures[0], /gpu_presents=4 < required 99/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("format_milestone_line and extract_milestone_lines stream all DX11_ stages and diagnostics cleanly", () => {
  const pyCheck = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

dx11_markers = [
    "DX11_CREATEWIN_OK",
    "DX11_DEVICE_OK",
    "DX11_SWAPCHAIN_OK",
    "DX11_SHADERS_OK",
    "DX11_FRAME0_OK",
    "DX11_FRAMES_OK",
]
for m in dx11_markers:
    formatted = acc.format_milestone_line(m + "\\r", 12.5)
    assert formatted == f"[+  12.50s] {m}", f"unexpected: {formatted!r}"

assert acc.format_milestone_line("unrelated noise", 1.0) is None
assert acc.format_milestone_line("err:d3d11: D3D11InternalCreateDevice: Minimum required feature level", 5.0) is not None
assert acc.format_milestone_line("DXVK_RUNNER_STALL_EARLY_EXIT", 9.0) is not None

multi = "\\n".join([
    "noise line",
    "DX11_CREATEWIN_OK",
    "more noise",
    "DX11_DEVICE_OK",
    "DX11_SWAPCHAIN_OK",
    "DX11_SHADERS_OK",
    "DX11_FRAME0_OK",
    "DX11_FRAMES_OK",
])
streamed = acc.extract_milestone_lines(multi, 3.25)
assert len(streamed) == 6
assert streamed[0] == "[+   3.25s] DX11_CREATEWIN_OK"
assert streamed[-1] == "[+   3.25s] DX11_FRAMES_OK"
`;
  execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });
});

test("run-chrome-dxvk-acceptance.py supports 2-round d3d11-triangle acceptance and enforces --rounds 2", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-2round-accept-"));
  try {
    const triPng = path.join(dir, "d3d11.tri.png");
    const genScript = `
import pathlib, struct, zlib
w = h = 256
rows = []
for y in range(h):
    row = bytearray([0])
    for x in range(w):
        r, g, b = 16, 32, 64
        if 40 <= y <= 216:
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
pathlib.Path(${JSON.stringify(triPng)}).write_bytes(png)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const markers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];
    const makeRound = (round, presents) => ({
      round,
      result: "PASS",
      app_exit: 0,
      markers,
      gpu_presents_delta: presents,
      geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 15488, uniq: 42 },
      png_path: triPng,
      machine_closed: true,
      timed_out: false,
      stalled: false,
      page_errors: [],
      console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
    });

    const twoRoundJson = path.join(dir, "d3d11-2round.json");
    const jsonOut = path.join(dir, "d3d11-2round-summary.json");
    fs.writeFileSync(
      twoRoundJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, 12), makeRound(2, 14)],
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        twoRoundJson,
        "--profile",
        "d3d11-triangle",
        "--rounds",
        "2",
        "--mode",
        "accept",
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, true);
    assert.equal(summary.profile, "d3d11-triangle");
    assert.equal(summary.rounds_count, 2);
    assert.equal(summary.gpu_presents, 26);
    assert.equal(summary.rounds[0].pixel_ok, true);
    assert.equal(summary.rounds[1].pixel_ok, true);

    // Enforces --rounds 2 when only 1 round is present
    const oneRoundJson = path.join(dir, "d3d11-1round.json");
    fs.writeFileSync(
      oneRoundJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, 12)],
      }),
      "utf8",
    );
    const shortRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", oneRoundJson, "--profile", "d3d11-triangle", "--rounds", "2"],
      { encoding: "utf8" },
    );
    assert.equal(shortRes.status, 1);
    const shortSummary = JSON.parse(shortRes.stdout);
    assert.equal(shortSummary.ok, false);
    assert.match(shortSummary.failures.join("; "), /expected 2 rounds, got 1/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --expect-negative no-draw with d3d11-triangle still requires DX11_* markers", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-neg-nodraw-"));
  try {
    const clearPng = path.join(dir, "clear.png");
    const triPng = path.join(dir, "tri.png");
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
write_png(${JSON.stringify(clearPng)}, False)
write_png(${JSON.stringify(triPng)}, True)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const allMarkers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];
    const makePayload = (pngPath, markers, nonBg = 0, geomOk = false) => ({
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: 1,
      page_errors: [],
      rounds: [
        {
          round: 1,
          result: "PASS",
          app_exit: 0,
          markers,
          gpu_presents_delta: 4,
          geometry_check: { ok: geomOk, width: 256, height: 256, nonZero: nonBg, nonBg, uniq: geomOk ? 42 : 1 },
          png_path: pngPath,
          machine_closed: true,
          timed_out: false,
          stalled: false,
          page_errors: [],
          console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
        },
      ],
    });

    // 1. Clear-only PNG with all 6 DX11_* markers passes --expect-negative no-draw
    const negPassJson = path.join(dir, "neg-pass.json");
    fs.writeFileSync(negPassJson, JSON.stringify(makePayload(clearPng, allMarkers, 0, false)), "utf8");
    const negPassRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negPassJson, "--profile", "d3d11-triangle", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negPassRes.status, 0);
    const negPassSummary = JSON.parse(negPassRes.stdout);
    assert.equal(negPassSummary.ok, true);
    assert.equal(negPassSummary.negative_matched, true);
    assert.equal(negPassSummary.rounds[0].pixel_ok, false);
    assert.equal(negPassSummary.rounds[0].nonBgCount, 0);

    // 2. Clear-only PNG missing DX11_SHADERS_OK / DX11_FRAME0_OK / DX11_FRAMES_OK still fails
    const missingMarkersJson = path.join(dir, "neg-missing-markers.json");
    fs.writeFileSync(
      missingMarkersJson,
      JSON.stringify(makePayload(clearPng, ["DX11_CREATEWIN_OK", "DX11_DEVICE_OK", "DX11_SWAPCHAIN_OK"], 0, false)),
      "utf8",
    );
    const missingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", missingMarkersJson, "--profile", "d3d11-triangle", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(missingRes.status, 1);
    const missingSummary = JSON.parse(missingRes.stdout);
    assert.equal(missingSummary.ok, false);
    assert.equal(missingSummary.negative_matched, false);
    assert.match(missingSummary.failures.join("; "), /missing required marker: DX11_SHADERS_OK/);
    assert.match(missingSummary.failures.join("; "), /missing required marker: DX11_FRAME0_OK/);
    assert.match(missingSummary.failures.join("; "), /missing required marker: DX11_FRAMES_OK/);

    // 3. Valid triangle PNG fails --expect-negative no-draw
    const unexpectedDrawJson = path.join(dir, "neg-unexpected-draw.json");
    fs.writeFileSync(unexpectedDrawJson, JSON.stringify(makePayload(triPng, allMarkers, 15488, true)), "utf8");
    const drawRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", unexpectedDrawJson, "--profile", "d3d11-triangle", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(drawRes.status, 1);
    const drawSummary = JSON.parse(drawRes.stdout);
    assert.equal(drawSummary.ok, false);
    assert.equal(drawSummary.negative_matched, false);
    assert.match(drawSummary.failures.join("; "), /expected no-draw negative test to fail geometry\/pixel check, but it passed/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("evaluate_acceptance and format_acceptance_table surface DX11_*_FAIL and gpu_trace diagnostics", () => {
  const pyCheck = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

payload = {
    "result": "FAIL",
    "timed_out": False,
    "stalled": False,
    "canvas_non_zero": 0,
    "page_errors": [],
    "rounds": [
        {
            "round": 1,
            "result": "FAIL",
            "app_exit": 1,
            "markers": ["DX11_CREATEWIN_OK", "DX11_DEVICE_FAIL=0x80004005"],
            "gpu_presents_delta": 0,
            "gpu_trace": ["frame0", "frame1"],
            "machine_closed": True,
            "timed_out": False,
            "stalled": False,
            "page_errors": [],
            "console_text": "\\n".join([
                "DX11_CREATEWIN_OK",
                "DX11_DEVICE_FAIL=0x80004005",
                "DX11_SWAPCHAIN_FAIL=0x887a0001",
                "DX11_SHADERS_FAIL=0x80070057",
                "DX11_PRESENT_FAIL=0x887a0005",
                "[fex-gpu-trace] submit=1",
                "DXVK_APP_EXIT=1",
            ]),
        }
    ],
}
ok, failures, summary = acc.evaluate_acceptance(
    payload,
    required_markers=acc.PROFILE_REQUIRED_MARKERS["d3d11-triangle"],
    require_gpu_presents=1,
    mode="accept",
    profile="d3d11-triangle",
)
assert ok is False
joined = "; ".join(failures)
for tok in (
    "DX11_DEVICE_FAIL=0x80004005",
    "DX11_SWAPCHAIN_FAIL=0x887a0001",
    "DX11_SHADERS_FAIL=0x80070057",
    "DX11_PRESENT_FAIL=0x887a0005",
):
    assert tok in joined, f"missing {tok} in {joined}"
assert summary["rounds"][0]["gpu_trace_count"] == 2
assert summary["rounds"][0]["diag_failures"] == [
    "DX11_DEVICE_FAIL=0x80004005",
    "DX11_SWAPCHAIN_FAIL=0x887a0001",
    "DX11_SHADERS_FAIL=0x80070057",
    "DX11_PRESENT_FAIL=0x887a0005",
]
table = acc.format_acceptance_table(summary)
assert "DX11_DEVICE_FAIL=0x80004005" in table
assert "DX11_PRESENT_FAIL=0x887a0005" in table
`;
  execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });
});

test("run-chrome-dxvk-acceptance.py aggregates --gpu-trace summary fields and enforces --expect-negative across all rounds", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-trace-neg-"));
  try {
    const triPng = path.join(dir, "tri.png");
    const clearPng = path.join(dir, "clear.png");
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
write_png(${JSON.stringify(triPng)}, True)
write_png(${JSON.stringify(clearPng)}, False)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const markers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];

    const mixedJson = path.join(dir, "mixed-2round.json");
    fs.writeFileSync(
      mixedJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers,
            gpu_presents_delta: 6,
            gpu_trace: ["t1", "t2"],
            geometry_check: { ok: false, reason: "uniform-background", nonZero: 0, nonBg: 0, uniq: 1 },
            png_path: clearPng,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...markers, "[fex-gpu-trace] r1", "DXVK_APP_EXIT=0"].join("\n"),
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            markers,
            gpu_presents_delta: 8,
            geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 15488, uniq: 42 },
            png_path: triPng,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...markers, "[fex-gpu-trace] r2a", "[fex-gpu-trace] r2b", "DXVK_APP_EXIT=0"].join("\n"),
          },
        ],
      }),
      "utf8",
    );

    const mixedRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        mixedJson,
        "--profile",
        "d3d11-triangle",
        "--rounds",
        "2",
        "--gpu-trace",
        "--expect-negative",
        "no-draw",
      ],
      { encoding: "utf8" },
    );
    assert.equal(mixedRes.status, 1);
    const mixedSummary = JSON.parse(mixedRes.stdout);
    assert.equal(mixedSummary.gpu_trace, true);
    assert.equal(mixedSummary.gpu_trace_count, 4);
    assert.equal(mixedSummary.negative_matched, false);
    assert.match(mixedSummary.failures.join("; "), /passed in round\(s\) \[2\]/);

    // Rejects --expect-negative no-draw when --mode diag or non-triangle profile is used
    const diagRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", mixedJson, "--profile", "d3d11-triangle", "--mode", "diag", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(diagRes.status, 1);
    const diagSummary = JSON.parse(diagRes.stdout);
    assert.match(diagSummary.failures.join("; "), /requires triangle(\/cube)? profile and accept mode/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py handles --rounds 2 + d3d11-triangle + --gpu-trace + --json-out edge cases", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-2round-trace-"));
  try {
    const triPng = path.join(dir, "d3d11.tri.png");
    const genScript = `
import pathlib, struct, zlib
w = h = 256
rows = []
for y in range(h):
    row = bytearray([0])
    for x in range(w):
        r, g, b = 16, 32, 64
        if 40 <= y <= 216:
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
pathlib.Path(${JSON.stringify(triPng)}).write_bytes(png)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const markers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];
    const makeRound = (round, presents) => ({
      round,
      result: "PASS",
      app_exit: 0,
      markers,
      gpu_presents_delta: presents,
      gpu_trace: [`r${round}_submit0`, `r${round}_submit1`],
      geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 15488, uniq: 42 },
      png_path: triPng,
      machine_closed: true,
      timed_out: false,
      stalled: false,
      page_errors: [],
      console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
    });

    const evalJson = path.join(dir, "d3d11-2round-trace.json");
    const jsonOut = path.join(dir, "out", "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, 10), makeRound(2, 12)],
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        evalJson,
        "--profile",
        "d3d11-triangle",
        "--rounds",
        "2",
        "--gpu-trace",
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, true);
    assert.equal(summary.gpu_trace, true);
    assert.equal(summary.gpu_trace_count, 4);
    assert.equal(summary.rounds_count, 2);

    // format_acceptance_table surfaces gpu_trace=4 in header when gpu_trace is True
    const tableOut = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util, json, pathlib; spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)}); acc = importlib.util.module_from_spec(spec); spec.loader.exec_module(acc); s = json.loads(pathlib.Path(${JSON.stringify(jsonOut)}).read_text()); print(acc.format_acceptance_table(s))`,
      ],
      { encoding: "utf8" },
    );
    assert.match(tableOut, /gpu_trace=4/);

    // Clean exit 2 on --json-out pointing to directory or colliding with --self-test-eval
    const dirOutRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--json-out", dir],
      { encoding: "utf8" },
    );
    assert.equal(dirOutRes.status, 2);
    assert.match(dirOutRes.stderr, /--json-out points to a directory/);

    const collideRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--json-out", evalJson],
      { encoding: "utf8" },
    );
    assert.equal(collideRes.status, 2);
    assert.match(collideRes.stderr, /must not point to the same file/);

    const missingEvalRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", path.join(dir, "missing.json")],
      { encoding: "utf8" },
    );
    assert.equal(missingEvalRes.status, 2);
    assert.match(missingEvalRes.stderr, /^run-chrome-dxvk-acceptance:/);
    assert.doesNotMatch(missingEvalRes.stderr, /Traceback/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py passes 2-round d3d11-triangle --expect-negative no-draw and rejects duplicate round numbers", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-2round-neg-dup-"));
  try {
    const clearPng = path.join(dir, "clear.png");
    const genScript = `
import pathlib, struct, zlib
w = h = 256
raw = b"".join(b"\\x00" + bytes((16, 32, 64)) * w for _ in range(h))
def chunk(tag, data):
    return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
pathlib.Path(${JSON.stringify(clearPng)}).write_bytes(png)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const markers = [
      "DX11_CREATEWIN_OK",
      "DX11_DEVICE_OK",
      "DX11_SWAPCHAIN_OK",
      "DX11_SHADERS_OK",
      "DX11_FRAME0_OK",
      "DX11_FRAMES_OK",
    ];
    const makeClearRound = (round, presents) => ({
      round,
      result: "PASS",
      app_exit: 0,
      markers,
      gpu_presents_delta: presents,
      geometry_check: { ok: false, reason: "uniform-background", nonZero: 0, nonBg: 0, uniq: 1 },
      png_path: clearPng,
      machine_closed: true,
      timed_out: false,
      stalled: false,
      page_errors: [],
      console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
    });

    const twoClearJson = path.join(dir, "2round-clear.json");
    fs.writeFileSync(
      twoClearJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1,
        page_errors: [],
        rounds: [makeClearRound(1, 5), makeClearRound(2, 6)],
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        twoClearJson,
        "--profile",
        "d3d11-triangle",
        "--rounds",
        "2",
        "--expect-negative",
        "no-draw",
      ],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const passSummary = JSON.parse(passRes.stdout);
    assert.equal(passSummary.ok, true);
    assert.equal(passSummary.negative_matched, true);
    assert.equal(passSummary.rounds_count, 2);
    assert.equal(passSummary.gpu_presents, 11);

    // Reject duplicate round numbers
    const dupJson = path.join(dir, "dup-round.json");
    fs.writeFileSync(
      dupJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1,
        page_errors: [],
        rounds: [makeClearRound(1, 5), makeClearRound(1, 6)],
      }),
      "utf8",
    );
    const dupRes = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        dupJson,
        "--profile",
        "d3d11-triangle",
        "--rounds",
        "2",
        "--expect-negative",
        "no-draw",
      ],
      { encoding: "utf8" },
    );
    assert.equal(dupRes.status, 1);
    const dupSummary = JSON.parse(dupRes.stdout);
    assert.equal(dupSummary.ok, false);
    assert.match(dupSummary.failures.join("; "), /duplicate round number 1/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py guards --log-path/--capture-png/--json-out collisions and non-dict rounds in format_acceptance_table", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-out-guards-"));
  try {
    const initramfs = path.join(dir, "initramfs.cpio");
    const evalJson = path.join(dir, "eval.json");
    const sharedOut = path.join(dir, "shared.out");
    fs.writeFileSync(initramfs, new Uint8Array(1024));
    fs.writeFileSync(evalJson, JSON.stringify({ result: "PASS", app_exit: 0 }), "utf8");

    // 1. Live mode fails fast with exit 2 on --log-path == --capture-png before launching Chrome
    const liveCollide = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--log-path", sharedOut, "--capture-png", sharedOut],
      { encoding: "utf8" },
    );
    assert.equal(liveCollide.status, 2);
    assert.match(liveCollide.stderr, /--log-path and --capture-png must not point to the same file/);

    // 2. Live mode fails fast with exit 2 when --capture-png is a directory
    const dirCapture = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--capture-png", dir],
      { encoding: "utf8" },
    );
    assert.equal(dirCapture.status, 2);
    assert.match(dirCapture.stderr, /--capture-png points to a directory/);

    // 3. --self-test-eval rejects --log-path == --json-out
    const evalCollide = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--log-path", sharedOut, "--json-out", sharedOut],
      { encoding: "utf8" },
    );
    assert.equal(evalCollide.status, 2);
    assert.match(evalCollide.stderr, /--log-path and --json-out must not point to the same file/);

    // 4. format_acceptance_table handles rounds containing only non-dict entries gracefully
    const tableOut = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util; spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)}); acc = importlib.util.module_from_spec(spec); spec.loader.exec_module(acc); print(acc.format_acceptance_table({"ok": False, "mode": "accept", "profile": "d3d11-triangle", "rounds_count": 1, "rounds": [None], "failures": ["round 1: entry must be an object"]}))`,
      ],
      { encoding: "utf8" },
    );
    assert.match(tableOut, /\(no per-round entries\)/);
    assert.match(tableOut, /failures: round 1: entry must be an object/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py supports d3d11-cube profile with verify-cube-pixels.py", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-cube-accept-"));
  try {
    const cubePng = path.join(dir, "cube.png");
    const monoPng = path.join(dir, "mono.png");
    const genScript = `
import pathlib, struct, zlib
def write_png(path, mode):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if 73 <= x < 183 and 73 <= y < 183:
                if mode == "cube":
                    if x < 128 and y < 128: r, g, b = 240, 20, 20
                    elif x >= 128 and y < 128: r, g, b = 20, 240, 20
                    elif x < 128 and y >= 128: r, g, b = 20, 20, 240
                    else: r, g, b = 240, 240, 20
                else:
                    r, g, b = 240, 20, 20
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)
write_png(${JSON.stringify(cubePng)}, "cube")
write_png(${JSON.stringify(monoPng)}, "mono")
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const cubeMarkers = [
      "DX11_CUBE_CREATEWIN_OK",
      "DX11_CUBE_DEVICE_OK",
      "DX11_CUBE_SWAPCHAIN_OK",
      "DX11_CUBE_RESOURCES_OK",
      "DX11_CUBE_SHADERS_OK",
      "DX11_CUBE_FRAME0_OK",
      "DX11_CUBE_FRAMES_OK",
    ];
    const makeRound = (round, pngPath) => ({
      round,
      result: "PASS",
      app_exit: 0,
      markers: cubeMarkers,
      gpu_presents_delta: 10,
      geometry_check: { ok: true, width: 256, height: 256, nonZero: 24000, nonBg: 12100, uniq: 5 },
      png_path: pngPath,
      machine_closed: true,
      timed_out: false,
      stalled: false,
      page_errors: [],
      console_text: [...cubeMarkers, "DXVK_TIMING xwayland_s=1.200 explorer_s=4.500 app_s=8.900", "DXVK_APP_EXIT=0"].join("\n"),
    });

    const passJson = path.join(dir, "cube-pass.json");
    fs.writeFileSync(
      passJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, cubePng)],
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", "d3d11-cube", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const passSummary = JSON.parse(passRes.stdout);
    assert.equal(passSummary.ok, true);
    assert.equal(passSummary.profile, "d3d11-cube");
    assert.equal(passSummary.rounds[0].pixel_ok, true);
    assert.equal(passSummary.rounds[0].nonBgCount, 12100);

    const failJson = path.join(dir, "cube-fail.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [makeRound(1, monoPng)],
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failJson, "--profile", "d3d11-cube", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stderr, /pixel_check failed \(d3d11-cube\):/);
    assert.match(failRes.stderr, /reasons=insufficient-cube-colors/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts DXVK_TIMING into summary.timing for single and multi-round runs", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-timing-"));
  try {
    const singleJson = path.join(dir, "single.json");
    fs.writeFileSync(
      singleJson,
      JSON.stringify({
        result: "PASS",
        app_exit: 0,
        timed_out: false,
        stalled: false,
        gpu_presents: 4,
        canvas_non_zero: 1024,
        page_errors: [],
        console_text: [
          "DXVK_CREATEWIN_OK",
          "DXVK_D3D11_DEVICE_OK",
          "DXVK_D3D11_SWAPCHAIN_OK",
          "DXVK_PRESENT_FRAME0_OK",
          "DXVK_PRESENT_FRAMES_OK",
          "DXVK_TIMING xwayland_s=1.250 explorer_s=4.500 app_s=8.750",
          "DXVK_APP_EXIT=0",
        ].join("\n"),
      }),
      "utf8",
    );

    const singleRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", singleJson, "--profile", "d3d11-probe"],
      { encoding: "utf8" },
    );
    assert.equal(singleRes.status, 0);
    const singleSummary = JSON.parse(singleRes.stdout);
    assert.deepEqual(singleSummary.timing, { xwayland_s: 1.25, explorer_s: 4.5, app_s: 8.75 });

    const twoRoundJson = path.join(dir, "two-round.json");
    fs.writeFileSync(
      twoRoundJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1024,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            gpu_presents_delta: 4,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [
              "DXVK_CREATEWIN_OK",
              "DXVK_D3D11_DEVICE_OK",
              "DXVK_D3D11_SWAPCHAIN_OK",
              "DXVK_PRESENT_FRAME0_OK",
              "DXVK_PRESENT_FRAMES_OK",
              "DXVK_TIMING xwayland_s=1.000 explorer_s=4.000 app_s=10.000",
            ].join("\n"),
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            gpu_presents_delta: 4,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [
              "DXVK_CREATEWIN_OK",
              "DXVK_D3D11_DEVICE_OK",
              "DXVK_D3D11_SWAPCHAIN_OK",
              "DXVK_PRESENT_FRAME0_OK",
              "DXVK_PRESENT_FRAMES_OK",
              "DXVK_TIMING xwayland_s=0.500 explorer_s=2.000 app_s=6.250",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );

    const twoRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", twoRoundJson, "--profile", "d3d11-probe", "--rounds", "2"],
      { encoding: "utf8" },
    );
    assert.equal(twoRes.status, 0);
    const twoSummary = JSON.parse(twoRes.stdout);
    assert.deepEqual(twoSummary.rounds[0].timing, { xwayland_s: 1, explorer_s: 4, app_s: 10 });
    assert.deepEqual(twoSummary.rounds[1].timing, { xwayland_s: 0.5, explorer_s: 2, app_s: 6.25 });
    assert.deepEqual(twoSummary.timing, { xwayland_s: 1.5, explorer_s: 6, app_s: 16.25 });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("diagnostic frame-stop benchmark reports 60+60 separately from a 60+16 timeout", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-frame-benchmark-"));
  const evalJson = path.join(dir, "eval.json");
  const fpsSample = (present) => ({
    present,
    windowStartPresent: present > 5 ? 5 : 1,
    windowFrames: Math.max(0, present > 5 ? present - 5 : present - 1),
    intervalMs: present > 1 ? 1000 : 0,
    avgFrameMs: present > 1 ? 20 : 0,
    steadyFps: present > 1 ? 50 : 0,
  });
  const round = (n, frames = 60) => ({
    round: n,
    result: "DIAGNOSTIC_STOP",
    app_exit: null,
    gpu_presents_delta: frames,
    actual_frames: frames,
    stop_after_presents: 60,
    stop_trigger_presents: 60,
    stop_cause: "diagnostic-presents",
    stopped_after_presents: true,
    gpu_fps_samples: [fpsSample(frames)],
    machine_closed: true,
    devices_closed: true,
    devices_count: 2,
    timed_out: false,
    stalled: false,
    page_errors: [],
    console_text: "",
  });
  const runEval = (payload, mode = "diag", rounds = 2, requestedFrames = 60) => {
    fs.writeFileSync(evalJson, JSON.stringify(payload), "utf8");
    return spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "d3d11-probe", "--mode", mode,
        "--diag-stop-after-presents", String(requestedFrames), "--rounds", String(rounds)],
      { encoding: "utf8" },
    );
  };

  try {
    const complete = {
      result: "DIAG_STOP",
      timed_out: false,
      stalled: false,
      page_errors: [],
      rounds: [round(1), round(2)],
    };
    const completeRes = runEval(complete);
    assert.equal(completeRes.status, 1, "strict app acceptance must remain failed without app exit=0");
    const completeSummary = JSON.parse(completeRes.stdout);
    assert.equal(completeSummary.ok, false);
    assert.equal(completeSummary.app_exit, null);
    assert.equal(completeSummary.benchmark_outcome.status, "PASS");
    assert.deepEqual(completeSummary.benchmark_outcome.rounds.map((r) => r.actual_frames), [60, 60]);
    assert.equal(completeSummary.benchmark_outcome.rounds[0].fps_window.window_frames, 55);
    assert.equal(completeSummary.benchmark_outcome.rounds[1].clean_close, true);
    assert.equal(completeSummary.benchmark_outcome.rounds[0].devices_count, 2);
    const tableRes = spawnSync("python3", ["-c", `
import importlib.util, json, sys
spec = importlib.util.spec_from_file_location("acceptance", ${JSON.stringify(ACCEPTANCE_PY)})
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
print(module.format_acceptance_table(json.load(sys.stdin)))
`], { input: JSON.stringify(completeSummary), encoding: "utf8" });
    assert.equal(tableRes.status, 0);
    assert.match(tableRes.stdout, /benchmark_outcome: diagnostic-frame-stop status=PASS/);

    const timeoutRound = {
      ...round(2, 16),
      result: "FAIL",
      stop_trigger_presents: null,
      stop_cause: "runtime-timeout",
      stopped_after_presents: false,
      timed_out: true,
      gpu_fps_samples: [fpsSample(15)],
    };
    const timeoutRes = runEval({
      ...complete,
      result: "FAIL: Round 2 runtime timed out",
      rounds: [round(1), timeoutRound],
    });
    assert.equal(timeoutRes.status, 1);
    const timeoutSummary = JSON.parse(timeoutRes.stdout);
    assert.equal(timeoutSummary.ok, false);
    assert.equal(timeoutSummary.benchmark_outcome.status, "FAIL");
    assert.ok(timeoutSummary.benchmark_outcome.issues.includes("runner result is FAIL"));
    assert.equal(timeoutSummary.benchmark_outcome.rounds[0].status, "PASS");
    assert.equal(timeoutSummary.benchmark_outcome.rounds[1].actual_frames, 16);
    assert.equal(timeoutSummary.benchmark_outcome.rounds[1].stop_cause, "runtime-timeout");
    assert.match(timeoutSummary.benchmark_outcome.issues.join(" "), /round timeout at 16\/60 frames/);
    assert.equal(timeoutSummary.benchmark_outcome.rounds[1].fps_window.present, 15);

    const closeFailure = runEval({
      ...complete,
      result: "FAIL: Round 2 device shutdown failed",
      rounds: [round(1), { ...round(2), result: "FAIL", devices_closed: false }],
    });
    const closeFailureSummary = JSON.parse(closeFailure.stdout);
    assert.equal(closeFailureSummary.benchmark_outcome.status, "FAIL");
    assert.equal(closeFailureSummary.benchmark_outcome.rounds[1].clean_close, false);

    const pageError = runEval({ ...complete, page_errors: ["uncaught error"] });
    const pageErrorSummary = JSON.parse(pageError.stdout);
    assert.equal(pageErrorSummary.benchmark_outcome.status, "FAIL");
    assert.match(pageErrorSummary.benchmark_outcome.issues.join(" "), /run page errors: 1/);

    const naturalExit = runEval({
      result: "PASS",
      timed_out: false,
      stalled: false,
      page_errors: [],
      rounds: [{
        ...round(1, 16),
        result: "PASS",
        app_exit: 0,
        stop_trigger_presents: null,
        stop_cause: "application-exit",
        stopped_after_presents: false,
        gpu_fps_samples: [fpsSample(15)],
      }],
    }, "diag", 1);
    const naturalExitSummary = JSON.parse(naturalExit.stdout);
    assert.equal(naturalExitSummary.benchmark_outcome.status, "FAIL");
    assert.equal(naturalExitSummary.benchmark_outcome.rounds[0].stop_cause, "application-exit");

    const droppedRound = runEval({ ...complete, rounds: [round(1)] });
    const droppedSummary = JSON.parse(droppedRound.stdout);
    assert.equal(droppedSummary.benchmark_outcome.status, "FAIL");
    assert.match(droppedSummary.benchmark_outcome.issues.join(" "), /expected 2 rounds, got 1/);

    const oneFrame = runEval({
      result: "DIAG_STOP",
      timed_out: false,
      stalled: false,
      page_errors: [],
      rounds: [{ ...round(1, 1), stop_after_presents: 1, stop_trigger_presents: 1, gpu_fps_samples: [fpsSample(1)] }],
    }, "diag", 1, 1);
    const oneFrameSummary = JSON.parse(oneFrame.stdout);
    assert.equal(oneFrameSummary.benchmark_outcome.rounds[0].actual_frames, 1);
    assert.equal(oneFrameSummary.benchmark_outcome.status, "INCOMPLETE");

    const acceptMode = runEval(complete, "accept", 2);
    assert.equal(acceptMode.status, 2);
    assert.match(acceptMode.stderr, /requires --mode diag/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --self-test-eval d3d11-cube positive & --expect-negative no-draw (colorsOk/presentColors/DX11_CUBE_*_OK)", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-cube-pos-neg-"));
  try {
    const cubePng = path.join(dir, "cube.png");
    const clearPng = path.join(dir, "clear.png");
    const genScript = `
import pathlib, struct, zlib
def write_png(path, draw_cube):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if draw_cube and 73 <= x < 183 and 73 <= y < 183:
                if x < 128 and y < 128: r, g, b = 240, 20, 20
                elif x >= 128 and y < 128: r, g, b = 20, 240, 20
                elif x < 128 and y >= 128: r, g, b = 20, 20, 240
                else: r, g, b = 240, 240, 20
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)
write_png(${JSON.stringify(cubePng)}, True)
write_png(${JSON.stringify(clearPng)}, False)
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const cubeMarkers = [
      "DX11_CUBE_CREATEWIN_OK",
      "DX11_CUBE_DEVICE_OK",
      "DX11_CUBE_SWAPCHAIN_OK",
      "DX11_CUBE_RESOURCES_OK",
      "DX11_CUBE_SHADERS_OK",
      "DX11_CUBE_FRAME0_OK",
      "DX11_CUBE_FRAMES_OK",
    ];
    const makePayload = (pngPath, markers, nonBg, geomOk) => ({
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: nonBg > 0 ? 24000 : 1,
      page_errors: [],
      rounds: [
        {
          round: 1,
          result: "PASS",
          app_exit: 0,
          markers,
          gpu_presents_delta: 10,
          geometry_check: { ok: geomOk, width: 256, height: 256, nonZero: nonBg, nonBg, uniq: geomOk ? 5 : 1 },
          png_path: pngPath,
          machine_closed: true,
          timed_out: false,
          stalled: false,
          page_errors: [],
          console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
        },
      ],
    });

    // 1. Positive d3d11-cube --self-test-eval exposes colorsOk & presentColors
    const posJson = path.join(dir, "cube-pos.json");
    fs.writeFileSync(posJson, JSON.stringify(makePayload(cubePng, cubeMarkers, 12100, true)), "utf8");
    const posRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d11-cube", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(posRes.status, 0);
    const posSummary = JSON.parse(posRes.stdout);
    assert.equal(posSummary.ok, true);
    assert.equal(posSummary.rounds[0].pixel_ok, true);
    assert.equal(posSummary.rounds[0].colorsOk, true);
    assert.deepEqual(posSummary.rounds[0].presentColors, ["red", "green", "blue", "yellow"]);

    // 2. Clear-only d3d11-cube passes --expect-negative no-draw when all 7 DX11_CUBE_*_OK markers are present
    const negPassJson = path.join(dir, "cube-neg-pass.json");
    fs.writeFileSync(negPassJson, JSON.stringify(makePayload(clearPng, cubeMarkers, 0, false)), "utf8");
    const negPassRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negPassJson, "--profile", "d3d11-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negPassRes.status, 0);
    const negPassSummary = JSON.parse(negPassRes.stdout);
    assert.equal(negPassSummary.ok, true);
    assert.equal(negPassSummary.negative_matched, true);
    assert.equal(negPassSummary.rounds[0].pixel_ok, false);
    assert.equal(negPassSummary.rounds[0].colorsOk, false);
    assert.deepEqual(negPassSummary.rounds[0].presentColors, []);

    // 3. Clear-only d3d11-cube missing DX11_CUBE_RESOURCES_OK / DX11_CUBE_SHADERS_OK still fails --expect-negative no-draw
    const negMissingJson = path.join(dir, "cube-neg-missing.json");
    fs.writeFileSync(
      negMissingJson,
      JSON.stringify(makePayload(clearPng, ["DX11_CUBE_CREATEWIN_OK", "DX11_CUBE_DEVICE_OK", "DX11_CUBE_SWAPCHAIN_OK"], 0, false)),
      "utf8",
    );
    const negMissingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negMissingJson, "--profile", "d3d11-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negMissingRes.status, 1);
    const negMissingSummary = JSON.parse(negMissingRes.stdout);
    assert.equal(negMissingSummary.ok, false);
    assert.match(negMissingSummary.failures.join("; "), /missing required marker: DX11_CUBE_RESOURCES_OK/);
    assert.match(negMissingSummary.failures.join("; "), /missing required marker: DX11_CUBE_SHADERS_OK/);

    // 4. Drawn cube fails --expect-negative no-draw
    const negDrawRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d11-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negDrawRes.status, 1);
    const negDrawSummary = JSON.parse(negDrawRes.stdout);
    assert.equal(negDrawSummary.ok, false);
    assert.equal(negDrawSummary.negative_matched, false);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --self-test-eval d3d9-cube positive, mono fail, & --expect-negative no-draw (DX9_CUBE_*_OK)", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx9-cube-pos-neg-"));
  try {
    const cubePng = path.join(dir, "cube.png");
    const monoPng = path.join(dir, "mono.png");
    const clearPng = path.join(dir, "clear.png");
    const genScript = `
import pathlib, struct, zlib
def write_png(path, mode):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if mode != "clear" and 73 <= x < 183 and 73 <= y < 183:
                if mode == "cube":
                    if x < 128 and y < 128: r, g, b = 240, 20, 20
                    elif x >= 128 and y < 128: r, g, b = 20, 240, 20
                    elif x < 128 and y >= 128: r, g, b = 20, 20, 240
                    else: r, g, b = 240, 240, 20
                else:
                    r, g, b = 240, 20, 20
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)
write_png(${JSON.stringify(cubePng)}, "cube")
write_png(${JSON.stringify(monoPng)}, "mono")
write_png(${JSON.stringify(clearPng)}, "clear")
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const cubeMarkers = [
      "DX9_CUBE_CREATEWIN_OK",
      "DX9_CUBE_CREATE9_OK",
      "DX9_CUBE_DEVICE_OK",
      "DX9_CUBE_RESOURCES_OK",
      "DX9_CUBE_FRAME0_OK",
      "DX9_CUBE_FRAMES_OK",
    ];
    const makePayload = (pngPath, markers, nonBg, geomOk) => ({
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: nonBg > 0 ? 24000 : 1,
      page_errors: [],
      rounds: [
        {
          round: 1,
          result: "PASS",
          app_exit: 0,
          markers,
          gpu_presents_delta: 10,
          geometry_check: { ok: geomOk, width: 256, height: 256, nonZero: nonBg, nonBg, uniq: geomOk ? 5 : 1 },
          png_path: pngPath,
          machine_closed: true,
          timed_out: false,
          stalled: false,
          page_errors: [],
          console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
        },
      ],
    });

    // 1. Positive d3d9-cube --self-test-eval passes with verify-cube-pixels.py & exposes colorsOk/presentColors
    const posJson = path.join(dir, "dx9-cube-pos.json");
    fs.writeFileSync(posJson, JSON.stringify(makePayload(cubePng, cubeMarkers, 12100, true)), "utf8");
    const posRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d9-cube", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(posRes.status, 0);
    const posSummary = JSON.parse(posRes.stdout);
    assert.equal(posSummary.ok, true);
    assert.equal(posSummary.profile, "d3d9-cube");
    assert.equal(posSummary.rounds[0].pixel_ok, true);
    assert.equal(posSummary.rounds[0].colorsOk, true);
    assert.deepEqual(posSummary.rounds[0].presentColors, ["red", "green", "blue", "yellow"]);

    // 2. Monochrome cube fails pixel_check for d3d9-cube
    const monoJson = path.join(dir, "dx9-cube-mono.json");
    fs.writeFileSync(monoJson, JSON.stringify(makePayload(monoPng, cubeMarkers, 12100, true)), "utf8");
    const monoRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", monoJson, "--profile", "d3d9-cube", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(monoRes.status, 1);
    assert.match(monoRes.stderr, /pixel_check failed \(d3d9-cube\):/);
    assert.match(monoRes.stderr, /reasons=insufficient-cube-colors/);

    // 3. Clear-only d3d9-cube passes --expect-negative no-draw when all 6 DX9_CUBE_*_OK markers are present
    const negPassJson = path.join(dir, "dx9-cube-neg-pass.json");
    fs.writeFileSync(negPassJson, JSON.stringify(makePayload(clearPng, cubeMarkers, 0, false)), "utf8");
    const negPassRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negPassJson, "--profile", "d3d9-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negPassRes.status, 0);
    const negPassSummary = JSON.parse(negPassRes.stdout);
    assert.equal(negPassSummary.ok, true);
    assert.equal(negPassSummary.negative_matched, true);
    assert.equal(negPassSummary.rounds[0].pixel_ok, false);
    assert.equal(negPassSummary.rounds[0].colorsOk, false);
    assert.deepEqual(negPassSummary.rounds[0].presentColors, []);

    // 4. Clear-only d3d9-cube missing DX9_CUBE_RESOURCES_OK fails --expect-negative no-draw
    const negMissingJson = path.join(dir, "dx9-cube-neg-missing.json");
    fs.writeFileSync(
      negMissingJson,
      JSON.stringify(makePayload(clearPng, ["DX9_CUBE_CREATEWIN_OK", "DX9_CUBE_CREATE9_OK", "DX9_CUBE_DEVICE_OK"], 0, false)),
      "utf8",
    );
    const negMissingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negMissingJson, "--profile", "d3d9-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negMissingRes.status, 1);
    const negMissingSummary = JSON.parse(negMissingRes.stdout);
    assert.equal(negMissingSummary.ok, false);
    assert.match(negMissingSummary.failures.join("; "), /missing required marker: DX9_CUBE_RESOURCES_OK/);

    // 5. Drawn cube fails --expect-negative no-draw
    const negDrawRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d9-cube", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negDrawRes.status, 1);
    const negDrawSummary = JSON.parse(negDrawRes.stdout);
    assert.equal(negDrawSummary.ok, false);
    assert.equal(negDrawSummary.negative_matched, false);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py supports wow64-probe and input-probe profiles without pixel check or gpu_presents", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-probe-profiles-"));
  try {
    for (const [profile, marker] of [
      ["wow64-probe", "WOW64_PROBE_OK"],
      ["input-probe", "INPUT_PROBE_OK"],
    ]) {
      const passJson = path.join(dir, `${profile}-pass.json`);
      fs.writeFileSync(
        passJson,
        JSON.stringify({
          result: "PASS",
          timed_out: false,
          stalled: false,
          canvas_non_zero: 0,
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: [marker],
              gpu_presents_delta: 0,
              machine_closed: true,
              timed_out: false,
              stalled: false,
              page_errors: [],
              console_text: `${marker}\nDXVK_APP_EXIT=0\n::vm-test::pass\n`,
            },
          ],
        }),
        "utf8",
      );
      const passRes = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", profile, "--mode", "accept"],
        { encoding: "utf8" },
      );
      assert.equal(passRes.status, 0, `${profile} pass stderr=${passRes.stderr}`);
      const passSummary = JSON.parse(passRes.stdout);
      assert.equal(passSummary.ok, true);
      assert.equal(passSummary.profile, profile);
      assert.equal(passSummary.gpu_presents, 0);
      assert.equal(passSummary.rounds[0].pixel_ok, null);
      assert.equal(passSummary.rounds[0].geometry_ok, null);

      const failJson = path.join(dir, `${profile}-fail.json`);
      fs.writeFileSync(
        failJson,
        JSON.stringify({
          result: "PASS",
          timed_out: false,
          stalled: false,
          canvas_non_zero: 0,
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: [],
              gpu_presents_delta: 0,
              machine_closed: true,
              timed_out: false,
              stalled: false,
              page_errors: [],
              console_text: "DXVK_APP_EXIT=0\n::vm-test::pass\n",
            },
          ],
        }),
        "utf8",
      );
      const failRes = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", failJson, "--profile", profile, "--mode", "accept"],
        { encoding: "utf8" },
      );
      assert.equal(failRes.status, 1);
      assert.match(failRes.stderr, new RegExp(`missing required marker: ${marker}`));
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --self-test-eval d3d11-scene positive, mono fail, & --expect-negative no-draw", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-scene-pos-neg-"));
  try {
    const scenePng = path.join(dir, "scene.png");
    const monoPng = path.join(dir, "mono.png");
    const clearPng = path.join(dir, "clear.png");
    const genScript = `
import pathlib, struct, zlib
def write_png(path, mode):
    w = h = 256
    rows = []
    for y in range(h):
        row = bytearray([0])
        for x in range(w):
            r, g, b = 16, 32, 64
            if mode != "clear" and 73 <= x < 183 and 73 <= y < 183:
                if mode == "scene":
                    if x < 128 and y < 128: r, g, b = 240, 20, 20
                    elif x >= 128 and y < 128: r, g, b = 20, 240, 20
                    elif x < 128 and y >= 128: r, g, b = 20, 20, 240
                    else: r, g, b = 240, 240, 20
                else:
                    r, g, b = 240, 20, 20
            row.extend((r, g, b))
        rows.append(bytes(row))
    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)
write_png(${JSON.stringify(scenePng)}, "scene")
write_png(${JSON.stringify(monoPng)}, "mono")
write_png(${JSON.stringify(clearPng)}, "clear")
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    const sceneMarkers = [
      "DX11_SCENE_CREATEWIN_OK",
      "DX11_SCENE_DEVICE_OK",
      "DX11_SCENE_SWAPCHAIN_OK",
      "DX11_SCENE_RESOURCES_OK",
      "DX11_SCENE_SHADERS_OK",
      "DX11_SCENE_FRAME0_OK",
      "DX11_SCENE_FRAMES_OK",
    ];
    const makePayload = (pngPath, markers, nonBg, geomOk) => ({
      result: "PASS",
      timed_out: false,
      stalled: false,
      canvas_non_zero: nonBg > 0 ? 24000 : 1,
      page_errors: [],
      rounds: [
        {
          round: 1,
          result: "PASS",
          app_exit: 0,
          markers,
          gpu_presents_delta: 10,
          geometry_check: { ok: geomOk, width: 256, height: 256, nonZero: nonBg, nonBg, uniq: geomOk ? 5 : 1 },
          png_path: pngPath,
          machine_closed: true,
          timed_out: false,
          stalled: false,
          page_errors: [],
          console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
        },
      ],
    });

    // 1. Positive d3d11-scene passes with verify-cube-pixels.py & exposes colorsOk/presentColors
    const posJson = path.join(dir, "dx11-scene-pos.json");
    fs.writeFileSync(posJson, JSON.stringify(makePayload(scenePng, sceneMarkers, 12100, true)), "utf8");
    const posRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d11-scene", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(posRes.status, 0);
    const posSummary = JSON.parse(posRes.stdout);
    assert.equal(posSummary.ok, true);
    assert.equal(posSummary.profile, "d3d11-scene");
    assert.equal(posSummary.rounds[0].pixel_ok, true);
    assert.equal(posSummary.rounds[0].colorsOk, true);
    assert.deepEqual(posSummary.rounds[0].presentColors, ["red", "green", "blue", "yellow"]);

    // 2. Monochrome scene fails pixel_check for d3d11-scene
    const monoJson = path.join(dir, "dx11-scene-mono.json");
    fs.writeFileSync(monoJson, JSON.stringify(makePayload(monoPng, sceneMarkers, 12100, true)), "utf8");
    const monoRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", monoJson, "--profile", "d3d11-scene", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(monoRes.status, 1);
    assert.match(monoRes.stderr, /pixel_check failed \(d3d11-scene\):/);
    assert.match(monoRes.stderr, /reasons=insufficient-cube-colors/);

    // 3. Clear-only d3d11-scene passes --expect-negative no-draw when all 7 DX11_SCENE_*_OK markers are present
    const negPassJson = path.join(dir, "dx11-scene-neg-pass.json");
    fs.writeFileSync(negPassJson, JSON.stringify(makePayload(clearPng, sceneMarkers, 0, false)), "utf8");
    const negPassRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negPassJson, "--profile", "d3d11-scene", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negPassRes.status, 0);
    const negPassSummary = JSON.parse(negPassRes.stdout);
    assert.equal(negPassSummary.ok, true);
    assert.equal(negPassSummary.negative_matched, true);

    // 4. Clear-only d3d11-scene missing DX11_SCENE_RESOURCES_OK fails --expect-negative no-draw
    const negMissingJson = path.join(dir, "dx11-scene-neg-missing.json");
    fs.writeFileSync(
      negMissingJson,
      JSON.stringify(makePayload(clearPng, ["DX11_SCENE_CREATEWIN_OK", "DX11_SCENE_DEVICE_OK", "DX11_SCENE_SWAPCHAIN_OK"], 0, false)),
      "utf8",
    );
    const negMissingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", negMissingJson, "--profile", "d3d11-scene", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negMissingRes.status, 1);
    const negMissingSummary = JSON.parse(negMissingRes.stdout);
    assert.equal(negMissingSummary.ok, false);
    assert.match(negMissingSummary.failures.join("; "), /missing required marker: DX11_SCENE_RESOURCES_OK/);

    // 5. Drawn scene fails --expect-negative no-draw
    const negDrawRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", posJson, "--profile", "d3d11-scene", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negDrawRes.status, 1);
    const negDrawSummary = JSON.parse(negDrawRes.stdout);
    assert.equal(negDrawSummary.ok, false);
    assert.equal(negDrawSummary.negative_matched, false);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py builds memory-bounded Chrome launch args and CDP input-probe sequence", () => {
  const pyCheck = `
import importlib.util, json
from pathlib import Path

spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

cmd_xvfb = mod.build_chrome_launch_command(9222, Path("/tmp/ud"), use_xvfb=True)
cmd_headless = mod.build_chrome_launch_command(9223, Path("/tmp/ud2"), use_xvfb=False)
seq = mod.build_input_probe_cdp_sequence({"x": 100.0, "y": 50.0, "width": 256.0, "height": 256.0})
seq_default = mod.build_input_probe_cdp_sequence(None)

class FakeLocator:
    def bounding_box(self):
        return {"x": 10.0, "y": 20.0, "width": 200.0, "height": 100.0}

class FakePage:
    def evaluate(self, js):
        return True
    def locator(self, sel):
        assert sel == "#fex-display"
        return FakeLocator()

class FakeCdp:
    def __init__(self):
        self.calls = []
    def send(self, method, params):
        self.calls.append([method, params])

cdp = FakeCdp()
dispatched = mod.dispatch_input_probe_cdp(cdp, FakePage())
print(json.dumps({
    "cmd_xvfb": cmd_xvfb,
    "cmd_headless": cmd_headless,
    "seq": seq,
    "seq_default": seq_default,
    "dispatched": dispatched,
    "cdp_calls": cdp.calls,
}))
`;
  const res = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" });
  const data = JSON.parse(res);

  assert.equal(data.cmd_xvfb.includes("--headless=new"), false);
  assert.equal(data.cmd_headless.includes("--headless=new"), true);
  for (const flag of [
    "--enable-features=Vulkan",
    "--enable-unsafe-webgpu",
    "--disable-dev-shm-usage",
    "--disable-extensions",
    "--js-flags=--max-old-space-size=4096",
  ]) {
    assert.ok(data.cmd_xvfb.includes(flag), `missing flag ${flag}`);
  }

  assert.equal(data.seq.length, 5);
  assert.deepEqual(
    data.seq.map(([m, p]) => [m, p.type]),
    [
      ["Input.dispatchMouseEvent", "mouseMoved"],
      ["Input.dispatchMouseEvent", "mousePressed"],
      ["Input.dispatchMouseEvent", "mouseReleased"],
      ["Input.dispatchKeyEvent", "keyDown"],
      ["Input.dispatchKeyEvent", "keyUp"],
    ],
  );
  assert.equal(data.seq[0][1].x, 228);
  assert.equal(data.seq[0][1].y, 178);
  assert.equal(data.seq_default[0][1].x, 640);
  assert.equal(data.seq_default[0][1].y, 400);

  assert.equal(data.dispatched, true);
  assert.equal(data.cdp_calls.length, 5);
  assert.equal(data.cdp_calls[0][1].x, 110);
  assert.equal(data.cdp_calls[0][1].y, 70);
  assert.equal(data.cdp_calls[3][1].code, "KeyA");
});

test("run-chrome-dxvk-acceptance.py collects codeCacheStats into round/summary JSON and tolerates missing __fexCodeCacheStats", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-cc-stats-"));
  try {
    const ccJson = path.join(dir, "cc-present.json");
    fs.writeFileSync(
      ccJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: { hits: 10, misses: 90, entries: 90, hydratedMs: 12.5 },
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: { hits: 85, misses: 15, entries: 105, hydratedMs: 4.2 },
          },
        ],
      }),
      "utf8",
    );

    const evalRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", ccJson, "--profile", "wow64-probe", "--rounds", "2"],
      { encoding: "utf8" },
    );
    assert.equal(evalRes.status, 0, evalRes.stderr);
    const summary = JSON.parse(evalRes.stdout);
    assert.equal(summary.ok, true);
    assert.deepEqual(summary.rounds[0].codeCacheStats, { hits: 10, misses: 90, entries: 90, hydratedMs: 12.5 });
    assert.deepEqual(summary.rounds[1].codeCacheStats, { hits: 85, misses: 15, entries: 105, hydratedMs: 4.2 });
    assert.deepEqual(summary.codeCacheStats, { hits: 85, misses: 15, entries: 105, hydratedMs: 4.2 });

    const pyHelperCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class PresentPage:
    def evaluate(self, js):
        return {"hits": 42, "misses": 3, "entries": 45}

class ThrowingPage:
    def evaluate(self, js):
        raise RuntimeError("legacy runtime")

class EmptyPage:
    def evaluate(self, js):
        return None

present = mod.read_code_cache_stats_from_page(PresentPage())
throwing = mod.read_code_cache_stats_from_page(ThrowingPage())
empty = mod.read_code_cache_stats_from_page(EmptyPage())
print(json.dumps({
    "present": present,
    "throwing": throwing,
    "empty": empty,
    "line": mod.format_code_cache_stats_line(present),
    "none_line": mod.format_code_cache_stats_line(empty),
}))
`;
    const helperRes = execFileSync("python3", ["-c", pyHelperCheck], { encoding: "utf8" });
    const helperData = JSON.parse(helperRes);
    assert.deepEqual(helperData.present, { hits: 42, misses: 3, entries: 45 });
    assert.equal(helperData.throwing, null);
    assert.equal(helperData.empty, null);
    assert.equal(helperData.line, 'CODE_CACHE_STATS: {"entries": 45, "hits": 42, "misses": 3}');
    assert.equal(helperData.none_line, null);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py supports audio-probe profile without gpu_presents and surfaces AUDIO_PROBE_*_FAIL & audio_status", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-audio-probe-"));
  try {
    const passJson = path.join(dir, "audio-pass.json");
    fs.writeFileSync(
      passJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        audio_status: "state=running frames=4410",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
          },
        ],
      }),
      "utf8",
    );
    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", "audio-probe", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSummary = JSON.parse(passRes.stdout);
    assert.equal(passSummary.ok, true);
    assert.equal(passSummary.profile, "audio-probe");
    assert.equal(passSummary.gpu_presents, 0);
    assert.equal(passSummary.audio_status, "state=running frames=4410");
    assert.equal(passSummary.rounds[0].pixel_ok, null);

    const failJson = path.join(dir, "audio-fail.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_FAIL=0x00000002"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_FAIL=0x00000002\nDXVK_APP_EXIT=0\n",
          },
        ],
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failJson, "--profile", "audio-probe", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stderr, /diagnostic failure marker\(s\): AUDIO_PROBE_OPEN_FAIL=0x00000002/);
    assert.match(failRes.stderr, /missing required marker: AUDIO_PROBE_OK/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py d3d11-scene & d3d9-cube surface DX11_SCENE_*_FAIL and clear-only no-draw colorsOk=false", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dx11-scene-fail-"));
  try {
    const clearPng = path.join(dir, "clear.png");
    const genScript = `
import pathlib, struct, zlib
w = h = 256
row = bytes([0] + [16, 32, 64] * w)
raw = row * h
def chunk(tag, data):
    return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
pathlib.Path(${JSON.stringify(clearPng)}).write_bytes(b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
`;
    execFileSync("python3", ["-c", genScript], { stdio: "pipe" });

    // d3d11-scene --expect-negative no-draw reports colorsOk=false and presentColors=[]
    const sceneNegJson = path.join(dir, "scene-neg.json");
    const sceneMarkers = [
      "DX11_SCENE_CREATEWIN_OK",
      "DX11_SCENE_DEVICE_OK",
      "DX11_SCENE_SWAPCHAIN_OK",
      "DX11_SCENE_RESOURCES_OK",
      "DX11_SCENE_SHADERS_OK",
      "DX11_SCENE_FRAME0_OK",
      "DX11_SCENE_FRAMES_OK",
    ];
    fs.writeFileSync(
      sceneNegJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: sceneMarkers,
            gpu_presents_delta: 5,
            geometry_check: { ok: false, width: 256, height: 256, nonZero: 0, nonBg: 0, uniq: 1 },
            png_path: clearPng,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...sceneMarkers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const negRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", sceneNegJson, "--profile", "d3d11-scene", "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negRes.status, 0, negRes.stderr);
    const negSummary = JSON.parse(negRes.stdout);
    assert.equal(negSummary.ok, true);
    assert.equal(negSummary.negative_matched, true);
    assert.equal(negSummary.rounds[0].colorsOk, false);
    assert.deepEqual(negSummary.rounds[0].presentColors, []);

    // DX11_SCENE_SHADERS_FAIL diagnostic marker fails acceptance cleanly
    const sceneFailJson = path.join(dir, "scene-fail.json");
    fs.writeFileSync(
      sceneFailJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 1,
            markers: ["DX11_SCENE_CREATEWIN_OK", "DX11_SCENE_SHADERS_FAIL=0x80070057"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "DX11_SCENE_CREATEWIN_OK\nDX11_SCENE_SHADERS_FAIL=0x80070057\nDXVK_APP_EXIT=1\n",
          },
        ],
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", sceneFailJson, "--profile", "d3d11-scene", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stderr, /diagnostic failure marker\(s\): DX11_SCENE_SHADERS_FAIL=0x80070057/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py supports all wow64-probe modes (console/gui/d3d9/d3d11) and WOW64_*_PROBE_FAIL", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-wow64-modes-"));
  try {
    for (const [mode, marker] of [
      ["console", "WOW64_PROBE_OK"],
      ["gui", "WOW64_GUI_PROBE_OK"],
      ["d3d9", "WOW64_D3D9_PROBE_OK"],
      ["d3d11", "WOW64_D3D11_PROBE_OK"],
      ["d3d9-draw", "WOW64_D3D9_DRAW_OK"],
      ["d3d11-draw", "WOW64_D3D11_DRAW_OK"],
    ]) {
      const isDraw = mode === "d3d9-draw" || mode === "d3d11-draw";
      const passJson = path.join(dir, `wow64-${mode}.json`);
      fs.writeFileSync(
        passJson,
        JSON.stringify({
          result: "PASS",
          timed_out: false,
          stalled: false,
          canvas_non_zero: isDraw ? 256 : 0,
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: [marker],
              gpu_presents_delta: isDraw ? 1 : 0,
              machine_closed: true,
              timed_out: false,
              stalled: false,
              page_errors: [],
              ...(isDraw ? { pixel_check: { ok: true, nonBgCount: 256 } } : {}),
              console_text: `${marker}\nDXVK_APP_EXIT=0\n::vm-test::pass\n`,
            },
          ],
        }),
        "utf8",
      );

      // Default --profile wow64-probe accepts any of the 4 mode markers
      const autoRes = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", "wow64-probe"],
        { encoding: "utf8" },
      );
      assert.equal(autoRes.status, 0, `${mode} auto stderr=${autoRes.stderr}`);

      // Explicit --wow64-mode strictly enforces that mode's marker
      const strictRes = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", "wow64-probe", "--wow64-mode", mode],
        { encoding: "utf8" },
      );
      assert.equal(strictRes.status, 0, `${mode} strict stderr=${strictRes.stderr}`);
    }

    // Mismatched --wow64-mode d3d9 fails on gui marker
    const guiJson = path.join(dir, "wow64-gui.json");
    const mismatchRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", guiJson, "--profile", "wow64-probe", "--wow64-mode", "d3d9"],
      { encoding: "utf8" },
    );
    assert.equal(mismatchRes.status, 1);
    assert.match(mismatchRes.stderr, /missing required marker: WOW64_D3D9_PROBE_OK/);

    // WOW64_D3D9_PROBE_FAIL diagnostic marker fails cleanly
    const failJson = path.join(dir, "wow64-d3d9-fail.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 1,
            markers: ["WOW64_D3D9_PROBE_FAIL=create9"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_D3D9_PROBE_FAIL=create9\nDXVK_APP_EXIT=1\n",
          },
        ],
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failJson, "--profile", "wow64-probe", "--wow64-mode", "d3d9"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stderr, /diagnostic failure marker\(s\): WOW64_D3D9_PROBE_FAIL=create9/);

    // WOW64_D3D9_DRAW_FAIL=pixel diagnostic marker fails cleanly
    const drawFailJson = path.join(dir, "wow64-d3d9-draw-fail.json");
    fs.writeFileSync(
      drawFailJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 1,
            markers: ["WOW64_D3D9_DRAW_FAIL=pixel"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_D3D9_DRAW_FAIL=pixel\nDXVK_APP_EXIT=1\n",
          },
        ],
      }),
      "utf8",
    );
    const drawFailRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", drawFailJson, "--profile", "wow64-probe", "--wow64-mode", "d3d9-draw"],
      { encoding: "utf8" },
    );
    assert.equal(drawFailRes.status, 1);
    assert.match(drawFailRes.stderr, /diagnostic failure marker\(s\): WOW64_D3D9_DRAW_FAIL=pixel/);
    assert.match(drawFailRes.stderr, /missing required marker: WOW64_D3D9_DRAW_OK/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py preserves multi-round codeCacheStats IDB/hitRate fields and records --wow64-mode / --wineserver-mode metadata", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-cc-meta-"));
  try {
    const ccJson = path.join(dir, "multi-round-cc.json");
    fs.writeFileSync(
      ccJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_D3D9_DRAW_OK"],
            gpu_presents_delta: 1,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 256 },
            console_text: "WOW64_D3D9_DRAW_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: {
              hits: 20,
              misses: 80,
              stores: 80,
              entries: 80,
              idbTransactions: 2,
              idbCommittedTransactions: 2,
              bytesSaved: 65536,
            },
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_D3D9_DRAW_OK"],
            gpu_presents_delta: 1,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 256 },
            console_text: "WOW64_D3D9_DRAW_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: {
              hits: 90,
              misses: 10,
              stores: 10,
              entries: 90,
              hydratedEntries: 80,
              lazyMaterializations: 75,
              lazyMaterializeMs: 123.5,
              idbTransactions: 3,
              idbCommittedTransactions: 3,
              bytesSaved: 524288,
              hitRate: 0.9,
            },
          },
        ],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        ccJson,
        "--profile",
        "wow64-probe",
        "--wow64-mode",
        "d3d9-draw",
        "--wineserver-mode",
        "wasm64",
        "--rounds",
        "2",
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(res.stdout);
    assert.equal(summary.ok, true);
    assert.equal(summary.wow64_mode, "d3d9-draw");
    assert.equal(summary.wineserver_mode, "wasm64");
    assert.deepEqual(summary.wineserver, { mode: "wasm64" });
    assert.equal(summary.rounds[0].codeCacheStats.idbTransactions, 2);
    assert.equal(summary.rounds[0].codeCacheStats.idbCommittedTransactions, 2);
    assert.equal(summary.rounds[0].codeCacheStats.bytesSaved, 65536);
    assert.equal(summary.rounds[1].codeCacheStats.hitRate, 0.9);
    assert.equal(summary.codeCacheSummary.idbCommittedTransactions, 3);
    assert.equal(summary.codeCacheSummary.bytesSaved, 524288);
    assert.equal(summary.codeCacheSummary.hitRate, 0.9);
    assert.equal(summary.codeCacheSummary.round1HitRate, 0.2);
    assert.equal(summary.codeCacheSummary.round2HitRate, 0.9);
    assert.equal(summary.codeCacheSummary.hitRateDelta, 0.7);
    assert.equal(summary.codeCacheSummary.round1_idb_committed, 2);
    assert.equal(summary.codeCacheSummary.round2_hydrated, 80);
    assert.equal(summary.codeCacheSummary.lazyMaterializations, 75);
    assert.equal(summary.codeCacheSummary.lazyMaterializeMs, 123.5);
    assert.deepEqual(summary.codeCacheSummary.roundHitRates, { round1: 0.2, round2: 0.9 });

    const pySummaryLineCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(json.dumps({
    "line": mod.format_code_cache_summary_line({"hitRate": 0.9, "round1HitRate": 0.2, "round2HitRate": 0.9, "hitRateDelta": 0.7}),
    "line_with_summary": mod.format_code_cache_summary_line(summary["codeCacheSummary"], summary),
    "table": mod.format_acceptance_table(summary),
    "empty": mod.format_code_cache_summary_line(None),
}))
`;
    const sumLineRes = JSON.parse(execFileSync("python3", ["-c", pySummaryLineCheck], { encoding: "utf8" }));
    assert.equal(
      sumLineRes.line,
      'CODE_CACHE_SUMMARY: {"hitRate": 0.9, "hitRateDelta": 0.7, "round1HitRate": 0.2, "round2HitRate": 0.9}',
    );
    assert.match(sumLineRes.line_with_summary, /"wineserver_mode": "wasm64"/);
    assert.match(sumLineRes.line_with_summary, /"round1_idb_committed": 2/);
    assert.match(sumLineRes.line_with_summary, /"round2_hydrated": 80/);
    assert.match(sumLineRes.line_with_summary, /"lazyMaterializations": 75/);
    assert.match(sumLineRes.line_with_summary, /"lazyMaterializeMs": 123\.5/);
    assert.match(sumLineRes.table, /wineserver_mode=wasm64/);
    assert.match(sumLineRes.table, /round1_idb_committed=2 round2_hydrated=80 lazyMaterializations=75 lazyMaterializeMs=123\.5/);
    assert.equal(sumLineRes.empty, null);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py passes through --bcn and --dynamic-vb metadata into summary.json, ACCEPTANCE_TABLE, and CODE_CACHE_SUMMARY", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-bcn-dynvb-"));
  try {
    const jsonPath = path.join(dir, "meta.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_D3D9_DRAW_OK"],
            gpu_presents_delta: 1,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 256 },
            console_text: "WOW64_D3D9_DRAW_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: { hits: 10, misses: 90, stores: 90, entries: 90 },
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_D3D9_DRAW_OK"],
            gpu_presents_delta: 1,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 256 },
            console_text: "WOW64_D3D9_DRAW_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            codeCacheStats: { hits: 85, misses: 15, stores: 15, entries: 105 },
          },
        ],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        jsonPath,
        "--profile",
        "wow64-probe",
        "--wow64-mode",
        "d3d9-draw",
        "--bcn",
        "--bc3",
        "--dynamic-vb",
        "--rounds",
        "2",
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(res.stdout);
    assert.equal(summary.ok, true);
    assert.equal(summary.bcn, true);
    assert.equal(summary.bc3, true);
    assert.equal(summary.dynamicVb, true);

    const pyTableCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(json.dumps({
    "table": mod.format_acceptance_table(summary),
    "cc_line": mod.format_code_cache_summary_line(summary["codeCacheSummary"], summary),
}))
`;
    const fmt = JSON.parse(execFileSync("python3", ["-c", pyTableCheck], { encoding: "utf8" }));
    assert.match(fmt.table, /bcn=true bc3=true dynamic_vb=true/);
    assert.match(fmt.cc_line, /"bcn": true/);
    assert.match(fmt.cc_line, /"bc3": true/);
    assert.match(fmt.cc_line, /"dynamicVb": true/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py validates #audio-status for audio-probe and computes multi-round timing_delta", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-audio-tdelta-"));
  try {
    // 1. Unhealthy audio_status (frames=0 / state=closed / empty) fails audio-probe accept mode
    for (const [label, badStatus, expectedErr] of [
      ["zero-frames", "state=running frames=0", /audio_status frames=0, expected > 0/],
      ["closed", "state=closed frames=4410", /audio_status unhealthy/],
      ["empty", "", /audio_status is empty/],
    ]) {
      const p = path.join(dir, `audio-${label}.json`);
      fs.writeFileSync(
        p,
        JSON.stringify({
          result: "PASS",
          timed_out: false,
          stalled: false,
          canvas_non_zero: 0,
          audio_status: badStatus,
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
              gpu_presents_delta: 0,
              machine_closed: true,
              timed_out: false,
              stalled: false,
              page_errors: [],
              console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n",
            },
          ],
        }),
        "utf8",
      );
      const res = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", p, "--profile", "audio-probe", "--mode", "accept"],
        { encoding: "utf8" },
      );
      assert.equal(res.status, 1, `${label} should fail`);
      assert.match(res.stderr, expectedErr);
    }

    // 2. Multi-round DXVK_TIMING computes timing_delta (round2 - round1) and speedup
    const twoRoundPath = path.join(dir, "two-round-timing.json");
    fs.writeFileSync(
      twoRoundPath,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_PROBE_OK\nDXVK_TIMING xwayland_s=6.000 explorer_s=40.000 app_s=100.000\nDXVK_APP_EXIT=0\n",
          },
          {
            round: 2,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_PROBE_OK\nDXVK_TIMING xwayland_s=3.000 explorer_s=10.000 app_s=25.000\nDXVK_APP_EXIT=0\n",
          },
        ],
      }),
      "utf8",
    );
    const tRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", twoRoundPath, "--profile", "wow64-probe", "--rounds", "2"],
      { encoding: "utf8" },
    );
    assert.equal(tRes.status, 0, tRes.stderr);
    const tSummary = JSON.parse(tRes.stdout);
    assert.deepEqual(tSummary.timing_delta, {
      round1_xwayland_s: 6,
      round2_xwayland_s: 3,
      xwayland_s_delta: -3,
      xwayland_s_speedup: 2,
      round1_explorer_s: 40,
      round2_explorer_s: 10,
      explorer_s_delta: -30,
      explorer_s_speedup: 4,
      round1_app_s: 100,
      round2_app_s: 25,
      app_s_delta: -75,
      app_s_speedup: 4,
    });

    const tableOut = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util, json; spec=importlib.util.spec_from_file_location('a', ${JSON.stringify(ACCEPTANCE_PY)}); m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m); print(m.format_acceptance_table(json.loads(${JSON.stringify(JSON.stringify(tSummary))})))`,
      ],
      { encoding: "utf8" },
    );
    assert.match(tableOut, /app_delta=-75(?:\.0)?s app_speedup=4(?:\.0)?x/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py validates #input-status for input-probe", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-input-status-"));
  try {
    const passPath = path.join(dir, "input-pass.json");
    fs.writeFileSync(
      passPath,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        input_status: "state=active events=5 keys=3 mouse=2",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["INPUT_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "INPUT_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
          },
        ],
      }),
      "utf8",
    );
    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passPath, "--profile", "input-probe", "--mode", "accept"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSummary = JSON.parse(passRes.stdout);
    assert.equal(passSummary.ok, true);
    assert.equal(passSummary.input_status, "state=active events=5 keys=3 mouse=2");
    assert.deepEqual(passSummary.input_summary, { state: "active", events: 5, keys: 3, mouse: 2 });

    for (const [label, badStatus, expectedErr] of [
      ["zero-events", "state=active events=0", /input_status events=0, expected > 0/],
      ["zero-keys-mouse", "state=active keys=0 mouse=0", /input_status keys=0 mouse=0, expected > 0/],
      ["error-state", "state=error events=2", /input_status unhealthy/],
      ["empty", "", /input_status is empty/],
    ]) {
      const badPath = path.join(dir, `input-${label}.json`);
      fs.writeFileSync(
        badPath,
        JSON.stringify({
          result: "PASS",
          timed_out: false,
          stalled: false,
          canvas_non_zero: 0,
          input_status: badStatus,
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: ["INPUT_PROBE_OK"],
              gpu_presents_delta: 0,
              machine_closed: true,
              timed_out: false,
              stalled: false,
              page_errors: [],
              console_text: "INPUT_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
            },
          ],
        }),
        "utf8",
      );
      const res = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", badPath, "--profile", "input-probe", "--mode", "accept"],
        { encoding: "utf8" },
      );
      assert.equal(res.status, 1, `${label} should fail`);
      assert.match(res.stderr, expectedErr);
    }

    const scriptSrc = fs.readFileSync(ACCEPTANCE_PY, "utf8");
    assert.match(scriptSrc, /#input-status/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py samples /proc/meminfo & Chrome process-tree RSS into HOST_MEM and summary.json", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-host-mem-"));
  try {
    const meminfo1 = path.join(dir, "meminfo1");
    const meminfo2 = path.join(dir, "meminfo2");
    fs.writeFileSync(
      meminfo1,
      [
        "MemTotal:       32768000 kB",
        "MemFree:         2048000 kB",
        "MemAvailable:   16384000 kB",
        "SwapTotal:       8388608 kB",
        "SwapFree:        8192000 kB",
      ].join("\n") + "\n",
      "utf8",
    );
    fs.writeFileSync(
      meminfo2,
      [
        "MemTotal:       32768000 kB",
        "MemFree:          512000 kB",
        "MemAvailable:   10240000 kB",
        "SwapTotal:       8388608 kB",
        "SwapFree:        6144000 kB",
      ].join("\n") + "\n",
      "utf8",
    );

    const proc1 = path.join(dir, "proc1");
    const proc2 = path.join(dir, "proc2");
    for (const [procDir, rssMap] of [
      [proc1, { 100: [1, 102400], 101: [100, 204800], 999: [1, 999999] }],
      [proc2, { 100: [1, 153600], 101: [100, 512000], 102: [101, 256000], 999: [1, 999999] }],
    ]) {
      fs.mkdirSync(procDir, { recursive: true });
      for (const [pid, [ppid, rssKb]] of Object.entries(rssMap)) {
        const pdir = path.join(procDir, pid);
        fs.mkdirSync(pdir, { recursive: true });
        fs.writeFileSync(pdir + "/stat", `${pid} (chrome helper) S ${ppid} 100 100 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 1 0 0\n`, "utf8");
        fs.writeFileSync(pdir + "/status", `Name:\tchrome\nPid:\t${pid}\nPPid:\t${ppid}\nVmRSS:\t${rssKb} kB\n`, "utf8");
      }
    }

    const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

base = mod.sample_host_mem(100, meminfo_path=${JSON.stringify(meminfo1)}, proc_root=${JSON.stringify(proc1)})
r1 = mod.sample_host_mem(100, meminfo_path=${JSON.stringify(meminfo2)}, proc_root=${JSON.stringify(proc2)})
r1["round"] = 1
line = mod.format_host_mem_line(r1, round_num=1)
summary = mod.summarize_host_mem(base, [r1])
print(json.dumps({"base": base, "r1": r1, "line": line, "summary": summary}))
`;
    const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
  const data = JSON.parse(rawOut[rawOut.length - 1]);
    assert.equal(data.base.mem_available_mib, 16000);
    assert.equal(data.base.swap_free_mib, 8000);
    assert.equal(data.base.swap_used_mib, 192);
    assert.equal(data.base.chrome_rss_mib, 300);
    assert.equal(data.base.chrome_procs, 2);

    assert.equal(data.r1.mem_available_mib, 10000);
    assert.equal(data.r1.swap_free_mib, 6000);
    assert.equal(data.r1.swap_used_mib, 2192);
    assert.equal(data.r1.chrome_rss_mib, 900);
    assert.equal(data.r1.chrome_procs, 3);

    assert.match(data.line, /^HOST_MEM: round=1 mem_available_mib=10000\.0 swap_free_mib=6000\.0 swap_used_mib=2192\.0 chrome_rss_mib=900\.0 chrome_procs=3$/);
    assert.equal(data.summary.min_mem_available_mib, 10000);
    assert.equal(data.summary.min_swap_free_mib, 6000);
    assert.equal(data.summary.peak_swap_used_mib, 2192);
    assert.equal(data.summary.peak_chrome_rss_mib, 900);
    assert.equal(data.summary.mem_available_mib_delta, -6000);
    assert.equal(data.summary.swap_free_mib_delta, -2000);
    assert.equal(data.summary.swap_used_mib_delta, 2000);
    assert.equal(data.summary.chrome_rss_mib_delta, 600);

    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        host_mem: data.summary,
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["WOW64_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "WOW64_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
          },
        ],
      }),
      "utf8",
    );
    const evalRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "wow64-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(evalRes.status, 0, evalRes.stderr);
    const writtenSummary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.deepEqual(writtenSummary.host_mem, data.summary);

    const tableCheck = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util, json; spec=importlib.util.spec_from_file_location('a', ${JSON.stringify(ACCEPTANCE_PY)}); m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m); print(m.format_acceptance_table(json.loads(${JSON.stringify(JSON.stringify(writtenSummary))})))`,
      ],
      { encoding: "utf8" },
    );
    assert.match(
      tableCheck,
      /peak_chrome_rss_mib=900(?:\.0)? peak_swap_used_mib=2192(?:\.0)? min_mem_available_mib=10000(?:\.0)? chrome_rss_mib_delta=600(?:\.0)? swap_used_mib_delta=2000(?:\.0)?/,
    );

    const sceneJson = path.join(dir, "d3d11-scene.json");
    fs.writeFileSync(
      sceneJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 1200,
        page_errors: [],
        host_mem: data.summary,
        codeCacheStats: { hits: 45, misses: 5, stores: 5, entries: 50, hitRate: 0.9, bytesSaved: 65536 },
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: [
              "DX11_SCENE_CREATEWIN_OK",
              "DX11_SCENE_DEVICE_OK",
              "DX11_SCENE_SWAPCHAIN_OK",
              "DX11_SCENE_RESOURCES_OK",
              "DX11_SCENE_SHADERS_OK",
              "DX11_SCENE_FRAME0_OK",
              "DX11_SCENE_FRAMES_OK",
            ],
            gpu_presents_delta: 2,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            geometry_check: {
              ok: true,
              nonBgCount: 36000,
              cornersOk: true,
              centerOk: true,
              colorsOk: true,
              presentColors: ["red", "green", "blue", "yellow"],
            },
            console_text:
              "DX11_SCENE_CREATEWIN_OK\nDX11_SCENE_DEVICE_OK\nDX11_SCENE_SWAPCHAIN_OK\nDX11_SCENE_RESOURCES_OK\nDX11_SCENE_SHADERS_OK\nDX11_SCENE_FRAME0_OK\nDX11_SCENE_FRAMES_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
          },
        ],
      }),
      "utf8",
    );
    const sceneRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", sceneJson, "--profile", "d3d11-scene", "--bcn", "--bc3", "--dynamic-vb"],
      { encoding: "utf8" },
    );
    assert.equal(sceneRes.status, 0, sceneRes.stderr);
    const sceneSummary = JSON.parse(sceneRes.stdout);
    assert.equal(sceneSummary.ok, true);
    assert.equal(sceneSummary.profile, "d3d11-scene");
    assert.equal(sceneSummary.bcn, true);
    assert.equal(sceneSummary.bc3, true);
    assert.equal(sceneSummary.dynamicVb, true);

    const lowMemRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", sceneJson, "--profile", "d3d11-scene", "--bcn", "--bc3", "--dynamic-vb", "--chrome-low-mem", "--wineserver-mode", "wasm64"],
      { encoding: "utf8" },
    );
    assert.equal(lowMemRes.status, 0, lowMemRes.stderr);
    const lowMemSummary = JSON.parse(lowMemRes.stdout);
    assert.equal(lowMemSummary.profile, "d3d11-scene");
    assert.equal(lowMemSummary.bcn, true);
    assert.equal(lowMemSummary.bc3, true);
    assert.equal(lowMemSummary.dynamicVb, true);
    assert.equal(lowMemSummary.chrome_low_mem, true);
    assert.equal(lowMemSummary.wineserver_mode, "wasm64");
    assert.deepEqual(lowMemSummary.wineserver, { mode: "wasm64" });
    assert.equal(lowMemSummary.host_mem.peak_chrome_rss_mib, 900);
    assert.equal(lowMemSummary.host_mem.peak_swap_used_mib, 2192);
    assert.equal(lowMemSummary.host_mem.min_mem_available_mib, 10000);

    const pyLowMemCheck = `
import importlib.util, json
from pathlib import Path
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(lowMemSummary))})
default_cmd = mod.build_chrome_launch_command(9222, Path("/tmp/ud"), use_xvfb=True)
low_cmd = mod.build_chrome_launch_command(9222, Path("/tmp/ud"), use_xvfb=True, low_mem=True)
table = mod.format_acceptance_table(summary)
cc_line = mod.format_code_cache_summary_line(summary["codeCacheSummary"], summary)
print(json.dumps({"default_cmd": default_cmd, "low_cmd": low_cmd, "table": table, "cc_line": cc_line}))
`;
    const lmData = JSON.parse(execFileSync("python3", ["-c", pyLowMemCheck], { encoding: "utf8" }));
    assert.equal(lmData.default_cmd.includes("--js-flags=--max-old-space-size=4096"), true);
    assert.equal(lmData.default_cmd.includes("--renderer-process-limit=1"), false);
    assert.equal(lmData.low_cmd.includes("--js-flags=--max-old-space-size=2048 --optimize-for-size"), true);
    assert.equal(lmData.low_cmd.includes("--renderer-process-limit=1"), true);
    assert.equal(lmData.low_cmd.includes("--disable-features=BackForwardCache,Translate"), true);
    assert.match(lmData.table, /chrome_low_mem=true/);
    assert.match(lmData.table, /wineserver_mode=wasm64/);
    const ccPayload = JSON.parse(lmData.cc_line.replace(/^CODE_CACHE_SUMMARY:\s*/, ""));
    assert.equal(ccPayload.bcn, true);
    assert.equal(ccPayload.bc3, true);
    assert.equal(ccPayload.dynamicVb, true);
    assert.equal(ccPayload.chrome_low_mem, true);
    assert.equal(ccPayload.wineserver_mode, "wasm64");
    assert.equal(ccPayload.peak_chrome_rss_mib, 900);
    assert.equal(ccPayload.peak_swap_used_mib, 2192);
    assert.equal(ccPayload.min_mem_available_mib, 10000);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts DXVK_WINESERVER_EXITED, c000007b, and wineserver-wasm64 timeout into diag_failures", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-ws-diag-"));
  try {
    const diagJson = path.join(dir, "ws-diag.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      diagJson,
      JSON.stringify({
        result: "FAIL",
        timed_out: true,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "FAIL",
            app_exit: 123,
            markers: [],
            gpu_presents_delta: 0,
            machine_closed: false,
            timed_out: true,
            stalled: false,
            page_errors: [],
            console_text: [
              "DXVK_WINESERVER_READY=0 reason=timeout mode=wineserver-wasm64",
              "[EXPLORER] wine: failed to load start.exe: c000007b",
              "DXVK_WINESERVER_EXITED status=123 phase=explorer",
              "DXVK_APP_EXIT=123",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", diagJson, "--profile", "d3d11-cube", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 1);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.deepEqual(summary.rounds[0].diag_failures, [
      "DXVK_WINESERVER_EXITED(status=123,phase=explorer)",
      "c000007b",
      "WINESERVER_WASM64_TIMEOUT",
    ]);
    assert.deepEqual(summary.diag_failures, [
      "DXVK_WINESERVER_EXITED(status=123,phase=explorer)",
      "c000007b",
      "WINESERVER_WASM64_TIMEOUT",
    ]);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py formats --chrome-low-mem --expect-negative no-draw with verify-cube-pixels negative match", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-lowmem-neg-"));
  try {
    const clearPng = path.join(dir, "clear.png");
    const genClearPy = `
import pathlib, struct, zlib
w = h = 256
row = bytes([0] + [16, 32, 64] * w)
raw = row * h
def chunk(tag, data):
    return struct.pack(">I4s", len(data), tag) + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
pathlib.Path(${JSON.stringify(clearPng)}).write_bytes(png)
`;
    execFileSync("python3", ["-c", genClearPy], { stdio: "pipe" });

    const verifyCubePy = path.resolve(path.dirname(ACCEPTANCE_PY), "verify-cube-pixels.py");
    const vcpRes = spawnSync(
      "python3",
      [verifyCubePy, clearPng, "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(vcpRes.status, 0, vcpRes.stderr);
    const vcpOut = JSON.parse(vcpRes.stdout);
    assert.equal(vcpOut.negativeMatched, true);
    assert.equal(vcpOut.nonBgCount, 0);
    assert.equal(vcpOut.cornersOk, true);
    assert.equal(vcpOut.colorsOk, false);

    const markers = [
      "DX9_CUBE_CREATEWIN_OK",
      "DX9_CUBE_CREATE9_OK",
      "DX9_CUBE_DEVICE_OK",
      "DX9_CUBE_RESOURCES_OK",
      "DX9_CUBE_FRAME0_OK",
      "DX9_CUBE_FRAMES_OK",
    ];
    const negJson = path.join(dir, "neg.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      negJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        codeCacheStats: { hits: 10, misses: 90, stores: 90, entries: 100, hitRate: 0.1 },
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers,
            gpu_presents_delta: 10,
            geometry_check: { ok: false, width: 256, height: 256, nonZero: 0, nonBg: 0, uniq: 1 },
            png_path: clearPng,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
          },
        ],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        ACCEPTANCE_PY,
        "--self-test-eval",
        negJson,
        "--profile",
        "d3d9-cube",
        "--expect-negative",
        "no-draw",
        "--chrome-low-mem",
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, true);
    assert.equal(summary.expect_negative, "no-draw");
    assert.equal(summary.negative_matched, true);
    assert.equal(summary.chrome_low_mem, true);
    assert.equal(summary.rounds[0].pixel_ok, false);
    assert.equal(summary.rounds[0].colorsOk, false);
    assert.equal(summary.rounds[0].nonBgCount, 0);

    const fmtCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(json.dumps({
    "table": mod.format_acceptance_table(summary),
    "cc_line": mod.format_code_cache_summary_line(summary["codeCacheSummary"], summary),
}))
`;
    const fmt = JSON.parse(execFileSync("python3", ["-c", fmtCheck], { encoding: "utf8" }));
    assert.match(fmt.table, /ok=True mode=accept profile=d3d9-cube expect_negative=no-draw negative_matched=True .* chrome_low_mem=true/);
    assert.match(fmt.table, /FAIL\(center-is-bg,insufficient-non-bg-pixels,insufficient-cube-colors\)/);
    const ccPayload = JSON.parse(fmt.cc_line.replace(/^CODE_CACHE_SUMMARY:\s*/, ""));
    assert.equal(ccPayload.chrome_low_mem, true);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py targets top-left 256x256 window and waits for INPUT_PROBE_CREATEWIN_OK before CDP dispatch", () => {
  const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

large_seq = mod.build_input_probe_cdp_sequence({"x": 0.0, "y": 0.0, "width": 1280.0, "height": 800.0})
lines_boot = ["DXVK_EXPLORER_READY=1", "WINE_READY_OK"]
lines_ready = ["DXVK_EXPLORER_READY=1", "WINE_READY_OK", "INPUT_PROBE_READY"]
lines_win = ["DXVK_EXPLORER_READY=1", "WINE_READY_OK", "INPUT_PROBE_CREATEWIN_OK"]
print(json.dumps({
    "large_seq": large_seq,
    "before_win": mod.should_dispatch_input_probe(lines_boot, 0),
    "at_ready": mod.should_dispatch_input_probe(lines_ready, 0),
    "at_win": mod.should_dispatch_input_probe(lines_win, 0),
    "next_round_before_win": mod.should_dispatch_input_probe([*lines_ready, "WINE_READY_OK"], 3),
    "next_round_at_ready": mod.should_dispatch_input_probe([*lines_ready, "WINE_READY_OK", "INPUT_PROBE_READY"], 3),
    "retry_while_waiting": mod.should_retry_input_probe(lines_ready, 0, 1, 3),
    "stop_at_max": mod.should_retry_input_probe(lines_ready, 0, 3, 3),
    "stop_at_ok": mod.should_retry_input_probe([*lines_ready, "INPUT_PROBE_OK"], 0, 1, 3),
    "stop_at_fail": mod.should_retry_input_probe([*lines_ready, "INPUT_PROBE_FAIL=timeout"], 0, 1, 3),
}))
`;
  const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
  const data = JSON.parse(rawOut[rawOut.length - 1]);
  assert.equal(data.large_seq[0][1].x, 128);
  assert.equal(data.large_seq[0][1].y, 128);
  assert.equal(data.large_seq[1][1].buttons, 1);
  assert.equal(data.large_seq[2][1].buttons, 0);
  assert.equal(data.before_win, false);
  assert.equal(data.at_ready, true);
  assert.equal(data.at_win, true);
  assert.equal(data.next_round_before_win, false);
  assert.equal(data.next_round_at_ready, true);
  assert.equal(data.retry_while_waiting, true);
  assert.equal(data.stop_at_max, false);
  assert.equal(data.stop_at_ok, false);
  assert.equal(data.stop_at_fail, false);

  const diagCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
class FakeDiagPage:
    def evaluate(self, js):
        return {"inputStatus": "state=active events=5", "pushCount": 5, "hasWaylandCompositor": True, "inputState": {"keys": 1}}
class BrokenPage:
    def evaluate(self, js):
        raise RuntimeError("detached")
print(json.dumps({
    "ok": mod.read_input_probe_diagnostics(FakeDiagPage()),
    "broken": mod.read_input_probe_diagnostics(BrokenPage()),
}))
`;
  const diag = JSON.parse(execFileSync("python3", ["-c", diagCheck], { encoding: "utf8" }));
  assert.equal(diag.ok.pushCount, 5);
  assert.equal(diag.ok.hasWaylandCompositor, true);
  assert.deepEqual(diag.ok.inputState, { keys: 1 });
  assert.deepEqual(diag.broken, {});

  const fallbackCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
class FakeLoc:
    def bounding_box(self):
        return {"x": 10.0, "y": 20.0, "width": 256.0, "height": 256.0}
class FallbackPage:
    def __init__(self):
        self.selectors = []
    def evaluate(self, js):
        return {"ready": True, "selector": '#multi-windows canvas[data-fex-cdp-target="1"]', "width": 256, "height": 256, "hidden": False, "multiCanvasCount": 1}
    def locator(self, sel):
        self.selectors.append(sel)
        return FakeLoc()
class NotReadyPage:
    def evaluate(self, js):
        return {"ready": False, "selector": "#fex-display", "width": 0, "height": 0, "hidden": True, "multiCanvasCount": 0}
class FakeCdp:
    def __init__(self):
        self.calls = []
    def send(self, m, p):
        self.calls.append((m, p))
fp = FallbackPage()
cdp = FakeCdp()
ok_fb = mod.dispatch_input_probe_cdp(cdp, fp)
nr = NotReadyPage()
ok_nr = mod.dispatch_input_probe_cdp(cdp, nr)
info_nr = mod.inspect_input_probe_canvas(nr)
print(json.dumps({"ok_fb": ok_fb, "selectors": fp.selectors, "calls": len(cdp.calls), "ok_nr": ok_nr, "info_nr": info_nr}))
`;
  const fb = JSON.parse(execFileSync("python3", ["-c", fallbackCheck], { encoding: "utf8" }));
  assert.equal(fb.ok_fb, true);
  assert.deepEqual(fb.selectors, ['#multi-windows canvas[data-fex-cdp-target="1"]']);
  assert.equal(fb.calls, 5);
  assert.equal(fb.ok_nr, false);
  assert.deepEqual(fb.info_nr, {
    ready: false,
    selector: "#fex-display",
    width: 0,
    height: 0,
    hidden: true,
    multiCanvasCount: 0,
  });

  const runnerHtml = fs.readFileSync(new URL("./fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /attachCanvasInputListeners\(canvas, \(\) => canvas\);/);
  assert.match(runnerHtml, /attachCanvasInputListeners\(\s*multiWinContainer,/);
});

test("run-chrome-dxvk-acceptance.py supports --input-probe-external flag and extracts INPUT_PROBE_CREATEWIN_OK / AUDIO_PROBE_OPEN_OK milestones", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-ext-inp-"));
  try {
    const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
lines = mod.extract_milestone_lines("INPUT_PROBE_CREATEWIN_OK\\nINPUT_PROBE_CDP_DISPATCHED round=1\\nINPUT_KEY_OK\\nINPUT_MOUSE_MOVE_OK\\nINPUT_MOUSE_CLICK_OK\\nAUDIO_PROBE_OPEN_OK\\nnoise\\n", 1.25)
print(json.dumps(lines))
`;
    const milestones = JSON.parse(execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }));
    assert.equal(milestones.length, 6);
    assert.match(milestones[0], /INPUT_PROBE_CREATEWIN_OK/);
    assert.match(milestones[1], /INPUT_PROBE_CDP_DISPATCHED/);
    assert.match(milestones[2], /INPUT_KEY_OK/);
    assert.match(milestones[3], /INPUT_MOUSE_MOVE_OK/);
    assert.match(milestones[4], /INPUT_MOUSE_CLICK_OK/);
    assert.match(milestones[5], /AUDIO_PROBE_OPEN_OK/);

    const inpJson = path.join(dir, "inp.json");
    fs.writeFileSync(
      inpJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        input_status: "state=active events=3 keys=1 mouse=2",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["INPUT_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "INPUT_PROBE_CREATEWIN_OK\nINPUT_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass\n",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", inpJson, "--profile", "input-probe", "--input-probe-external"],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(res.stdout);
    assert.equal(summary.ok, true);
    assert.equal(summary.input_probe_external, true);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py detects DXVK_RUNNER_START profile mismatch and fails fast in evaluate_acceptance", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-prof-mismatch-"));
  try {
    const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
same = mod.detect_runner_profile_mismatch("DXVK_RUNNER_START mode=dxvk profile=audio-probe pe=foo marker=AUDIO_PROBE_OK", "audio-probe")
diff = mod.detect_runner_profile_mismatch("DXVK_RUNNER_START mode=dxvk profile=d3d11-triangle pe=bar marker=DX11_FRAME0_OK", "audio-probe")
print(json.dumps({"same": same, "diff": diff}))
`;
    const parsed = JSON.parse(execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }));
    assert.equal(parsed.same, null);
    assert.match(parsed.diff, /runner profile mismatch: DXVK_RUNNER_START reported profile='d3d11-triangle', expected --profile 'audio-probe'/);

    const mismatchJson = path.join(dir, "mismatch.json");
    fs.writeFileSync(
      mismatchJson,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 0,
        page_errors: [],
        app_exit: 0,
        audio_status: "state=running frames=64",
        console_text: "DXVK_RUNNER_START mode=dxvk profile=d3d11-triangle pe=C:\\\\d3d11.exe\nAUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n",
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--profile", "audio-probe", "--self-test-eval", mismatchJson],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 1);
    assert.match(res.stderr, /runner profile mismatch: DXVK_RUNNER_START reported profile='d3d11-triangle', expected --profile 'audio-probe'/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py preflight_disk_img_profile and check_temp_disk_headroom fail fast", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-preflight-"));
  try {
    const initramfs = path.join(dir, "initramfs.cpio");
    const diskImg = path.join(dir, "disk.ext4");
    const fakeDebugfs = path.join(dir, "fake-debugfs.sh");
    fs.writeFileSync(initramfs, "cpio", "utf8");
    fs.writeFileSync(diskImg, Buffer.alloc(4096));
    fs.writeFileSync(fakeDebugfs, "#!/usr/bin/env bash\necho 'd3d11-triangle'\n", { mode: 0o755 });

    const pyCheck = `
import importlib.util, json
from pathlib import Path
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
mismatch = mod.preflight_disk_img_profile(Path(${JSON.stringify(diskImg)}), "audio-probe", debugfs_bin=${JSON.stringify(fakeDebugfs)})
match = mod.preflight_disk_img_profile(Path(${JSON.stringify(diskImg)}), "d3d11-triangle", debugfs_bin=${JSON.stringify(fakeDebugfs)})
headroom_err = None
try:
    mod.check_temp_disk_headroom(min_mib=10**12, path=Path(${JSON.stringify(dir)}))
except ValueError as e:
    headroom_err = str(e)
print(json.dumps({"mismatch": mismatch, "match": match, "headroom_err": headroom_err}))
`;
    const parsed = JSON.parse(execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }));
    assert.match(parsed.mismatch, /disk-img \/etc\/dxvk-runner-profile mismatch: .* has profile='d3d11-triangle', expected --profile 'audio-probe'/);
    assert.equal(parsed.match, null);
    assert.match(parsed.headroom_err, /insufficient free space in/);

    const cliRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--disk-img", diskImg, "--profile", "audio-probe"],
      { encoding: "utf8", env: { ...process.env, DEBUGFS_BIN: fakeDebugfs } },
    );
    assert.equal(cliRes.status, 2);
    assert.match(cliRes.stderr, /disk-img \/etc\/dxvk-runner-profile mismatch:/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py format_acceptance_table surfaces input_probe_external, audio_frames/state, and input_events/state", () => {
  const pyCheck = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
print(mod.format_acceptance_table({
  "ok": True,
  "mode": "accept",
  "profile": "input-probe",
  "expect_negative": None,
  "negative_matched": False,
  "rounds_count": 1,
  "gpu_presents": 0,
  "failures": [],
  "input_probe_external": True,
  "input_summary": {"events": 4, "state": "ok"},
  "audio_summary": {"frames": 128, "state": "running"},
  "rounds": [],
}))
`;
  const table = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" });
  assert.match(table, /input_probe_external=true/);
  assert.match(table, /audio_frames=128 audio_state=running/);
  assert.match(table, /input_events=4 input_state=ok/);
});

test("run-chrome-dxvk-acceptance.py validates default --runtime-seconds (1500) and --initramfs path guards", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-initramfs-guard-"));
  try {
    const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
parser = mod.build_parser()
defaults = {p: parser.parse_args(["--profile", p]).runtime_seconds for p in ("d3d11-scene", "d3d9-cube", "audio-probe", "input-probe")}
print(json.dumps(defaults))
`;
    const defaults = JSON.parse(execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }));
    assert.deepEqual(defaults, {
      "d3d11-scene": 1500,
      "d3d9-cube": 1500,
      "audio-probe": 1500,
      "input-probe": 1500,
    });

    const emptyInitramfs = path.join(dir, "empty.cpio");
    fs.writeFileSync(emptyInitramfs, "", "utf8");
    const emptyRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", emptyInitramfs, "--profile", "d3d11-scene"],
      { encoding: "utf8" },
    );
    assert.equal(emptyRes.status, 2);
    assert.match(emptyRes.stderr, /--initramfs file must be non-empty/);

    const dirRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", dir, "--profile", "audio-probe"],
      { encoding: "utf8" },
    );
    assert.equal(dirRes.status, 2);
    assert.match(dirRes.stderr, /--initramfs must point to an existing file/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py HTTP server suppresses benign BrokenPipeError on early client disconnect", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-http-broken-pipe-"));
  try {
    const bigFile = path.join(dir, "big.bin");
    fs.writeFileSync(bigFile, Buffer.alloc(4 * 1024 * 1024, 0x41));
    const pyCheck = `
import importlib.util, socket, threading, time
from pathlib import Path
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
srv = mod.create_acceptance_http_server({"/big.bin": (Path(${JSON.stringify(bigFile)}), "application/octet-stream")}, Path(${JSON.stringify(dir)}))
port = srv.server_address[1]
t = threading.Thread(target=srv.serve_forever, daemon=True)
t.start()
try:
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(b"GET /big.bin HTTP/1.1\\r\\nHost: localhost\\r\\n\\r\\n")
        s.recv(128)
    time.sleep(0.15)
finally:
    srv.shutdown()
    srv.server_close()
print("OK")
`;
    const res = spawnSync("python3", ["-c", pyCheck], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "OK");
    assert.equal(res.stderr.trim(), "");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py --profile startup-split validates all 9 startup-split markers", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-startup-split-"));
  try {
    const markers = [
      "SPLIT_NOOP_LAUNCH",
      "SPLIT_NOOP_ENTRY",
      "SPLIT_NOOP_EXIT",
      "SPLIT_WIN_LAUNCH",
      "SPLIT_WIN_ENTRY",
      "SPLIT_WIN_CREATEWIN_OK",
      "SPLIT_WIN_FIRST_MSG_OK",
      "SPLIT_WIN_EXIT",
      "STARTUP_SPLIT_OK",
    ];
    const passIn = path.join(dir, "pass.json");
    const passOut = path.join(dir, "pass-summary.json");
    fs.writeFileSync(
      passIn,
      JSON.stringify({
        result: "PASS",
        timed_out: false,
        stalled: false,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            gpu_presents_delta: 0,
            markers,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...markers, "DXVK_RUNNER_PASS", "::vm-test::pass"].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passIn, "--profile", "startup-split", "--json-out", passOut],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSummary = JSON.parse(fs.readFileSync(passOut, "utf8"));
    assert.equal(passSummary.ok, true);

    const failIn = path.join(dir, "fail.json");
    const failOut = path.join(dir, "fail-summary.json");
    const missingMarkers = markers.filter((m) => m !== "SPLIT_WIN_FIRST_MSG_OK");
    fs.writeFileSync(
      failIn,
      JSON.stringify({
        result: "FAIL",
        timed_out: false,
        stalled: false,
        rounds: [
          {
            round: 1,
            result: "FAIL",
            app_exit: 2,
            markers: missingMarkers,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: missingMarkers.join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failIn, "--profile", "startup-split", "--json-out", failOut],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    const failSummary = JSON.parse(fs.readFileSync(failOut, "utf8"));
    assert.equal(failSummary.ok, false);
    assert.ok(failSummary.failures.some((f) => f.includes("SPLIT_WIN_FIRST_MSG_OK")));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("fex-browser-runner.html and run-chrome-dxvk-acceptance.py forward startup-split, probe, and thunk debug lines", () => {
  const html = fs.readFileSync(path.join(REPO_ROOT, "test", "fex-browser-runner.html"), "utf8");
  for (const tok of ["SPLIT_", "STARTUP_SPLIT_", "AUDIO_PROBE_", "INPUT_PROBE_", "WOW64_PROBE_", "[fex-alsa]", "[fex-wl]"]) {
    assert.ok(html.includes(`line.includes("${tok}")`), `fex-browser-runner.html missing ${tok}`);
  }
  const py = fs.readFileSync(ACCEPTANCE_PY, "utf8");
  for (const tok of ["SPLIT_", "STARTUP_SPLIT_", "WOW64_", "[fex-alsa]", "[fex-wl]"]) {
    assert.ok(py.includes(`"${tok}"`), `run-chrome-dxvk-acceptance.py missing ${tok}`);
  }
});

test("run-chrome-dxvk-acceptance.py --interactive gates CDP retry on DX11_SCENE_INTERACTIVE_READY and requires DX11_SCENE_INTERACTIVE_INPUT_OK", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-interactive-"));
  try {
    const helperOut = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util, json
spec = importlib.util.spec_from_file_location('acc', ${JSON.stringify(ACCEPTANCE_PY)})
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
print(json.dumps({
  "beforeReady": m.should_retry_input_probe(["DX11_SCENE_FRAME0_OK"], 0, 0, 3, interactive=True),
  "atReady": m.should_retry_input_probe(["DX11_SCENE_FRAME0_OK", "DX11_SCENE_INTERACTIVE_READY"], 0, 0, 3, interactive=True),
  "retry2": m.should_retry_input_probe(["DX11_SCENE_INTERACTIVE_READY"], 0, 2, 3, interactive=True),
  "maxed": m.should_retry_input_probe(["DX11_SCENE_INTERACTIVE_READY"], 0, 3, 3, interactive=True),
  "afterOk": m.should_retry_input_probe(["DX11_SCENE_INTERACTIVE_READY", "DX11_SCENE_INTERACTIVE_INPUT_OK key=1 move=1 click=1"], 0, 1, 3, interactive=True),
  "afterFail": m.should_retry_input_probe(["DX11_SCENE_INTERACTIVE_READY", "DX11_SCENE_INTERACTIVE_FAIL=timeout"], 0, 1, 3, interactive=True),
}))`,
      ],
      { encoding: "utf8" },
    );
    const states = JSON.parse(helperOut);
    assert.deepEqual(states, {
      beforeReady: false,
      atReady: true,
      retry2: true,
      maxed: false,
      afterOk: false,
      afterFail: false,
    });

    const baseMarkers = [
      "DX11_SCENE_CREATEWIN_OK",
      "DX11_SCENE_DEVICE_OK",
      "DX11_SCENE_SWAPCHAIN_OK",
      "DX11_SCENE_RESOURCES_OK",
      "DX11_SCENE_SHADERS_OK",
      "DX11_SCENE_FRAME0_OK",
      "DX11_SCENE_FRAMES_OK",
    ];
    const passIn = path.join(dir, "pass.json");
    const missingIn = path.join(dir, "missing.json");
    const mkPayload = (extra) => {
      const markers = [...baseMarkers, ...extra];
      return {
        result: "PASS",
        timed_out: false,
        stalled: false,
        canvas_non_zero: 24000,
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers,
            gpu_presents_delta: 2,
            geometry_check: { ok: true, width: 256, height: 256, nonZero: 12100, nonBg: 12100, uniq: 5 },
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
          },
        ],
        console_text: [...markers, "DXVK_APP_EXIT=0", "::vm-test::pass"].join("\n"),
      };
    };
    fs.writeFileSync(passIn, JSON.stringify(mkPayload(["DX11_SCENE_INTERACTIVE_READY", "DX11_SCENE_INTERACTIVE_INPUT_OK key=1 move=1 click=1"])));
    fs.writeFileSync(missingIn, JSON.stringify(mkPayload(["DX11_SCENE_INTERACTIVE_READY"])));

    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passIn, "--profile", "d3d11-scene", "--interactive"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const passSummary = JSON.parse(passRes.stdout);
    assert.equal(passSummary.ok, true);
    assert.equal(passSummary.interactive, true);

    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", missingIn, "--profile", "d3d11-scene", "--interactive"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    const failSummary = JSON.parse(failRes.stdout);
    assert.equal(failSummary.ok, false);
    assert.ok(failSummary.failures.some((f) => f.includes("DX11_SCENE_INTERACTIVE_INPUT_OK")));

    const badProf = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passIn, "--profile", "d3d9-triangle", "--interactive"],
      { encoding: "utf8" },
    );
    assert.notEqual(badProf.status, 0);
    assert.match(badProf.stderr, /--interactive requires --profile d3d11-scene/);

    // Verify input_status events=0 fails for d3d11-scene --interactive and DXVK_RUNNER_START lines are skipped
    const zeroInputIn = path.join(dir, "zero_input.json");
    const zeroPayload = mkPayload(["DX11_SCENE_INTERACTIVE_READY", "DX11_SCENE_INTERACTIVE_INPUT_OK key=1 move=0 click=0"]);
    zeroPayload.input_status = "state=ready rings=1 events=0 keys=0 mouse=0";
    fs.writeFileSync(zeroInputIn, JSON.stringify(zeroPayload));
    const zeroRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", zeroInputIn, "--profile", "d3d11-scene", "--interactive"],
      { encoding: "utf8" },
    );
    assert.equal(zeroRes.status, 1);
    const zeroSummary = JSON.parse(zeroRes.stdout);
    assert.ok(zeroSummary.failures.some((f) => f.includes("input_status events=0, expected > 0")));

    const startLinePy = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
runner_start = ["[APP] DXVK_RUNNER_START profile=d3d11-scene marker=DX11_SCENE_INTERACTIVE_INPUT_OK DX11_SCENE_INTERACTIVE_READY"]
print(json.dumps({
    "dispatch_on_start": mod.should_dispatch_input_probe(runner_start, 0, interactive=True),
    "finished_on_start": mod.has_input_probe_finished(runner_start, 0, interactive=True),
    "dispatch_after_ready": mod.should_dispatch_input_probe(runner_start + ["DX11_SCENE_INTERACTIVE_READY"], 0, interactive=True),
    "finished_after_ok": mod.has_input_probe_finished(runner_start + ["DX11_SCENE_INTERACTIVE_INPUT_OK key=1 move=0 click=0"], 0, interactive=True),
}))
`;
    const startCheck = JSON.parse(execFileSync("python3", ["-c", startLinePy], { encoding: "utf8" }));
    assert.equal(startCheck.dispatch_on_start, false);
    assert.equal(startCheck.finished_on_start, false);
    assert.equal(startCheck.dispatch_after_ready, true);
    assert.equal(startCheck.finished_after_ok, true);

    const compatPy = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
seq_640 = mod.build_input_probe_cdp_sequence({"x": 20.0, "y": 40.0, "width": 640.0, "height": 480.0})
print(json.dumps({
    "move_xy": [seq_640[0][1]["x"], seq_640[0][1]["y"]],
    "d3d11_interactive_ok": mod.has_input_probe_finished(["D3D11_SCENE_INTERACTIVE_OK"], 0, interactive=True),
    "d3d11_input_ok": mod.has_input_probe_finished(["D3D11_SCENE_INPUT_OK"], 0, interactive=True),
}))
`;
    const compatCheck = JSON.parse(execFileSync("python3", ["-c", compatPy], { encoding: "utf8" }));
    assert.deepEqual(compatCheck.move_xy, [148, 168]); // (20+128, 40+128) inside 640x480 window
    assert.equal(compatCheck.d3d11_interactive_ok, true);
    assert.equal(compatCheck.d3d11_input_ok, true);

    // Combined --bc3 --dynamic-vb --interactive pass + gpu_presents=0 & nonBgCount<=1 failure guards
    const comboPassIn = path.join(dir, "combo_pass.json");
    const comboPayload = mkPayload(["DX11_SCENE_INTERACTIVE_READY", "DX11_SCENE_INTERACTIVE_INPUT_OK key=1 move=1 click=1"]);
    comboPayload.input_status = "state=ready rings=1 events=5 keys=2 mouse=3";
    comboPayload.rounds[0].pixel_check = { ok: true, nonBgCount: 12100 };
    fs.writeFileSync(comboPassIn, JSON.stringify(comboPayload));
    const comboPassRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", comboPassIn, "--profile", "d3d11-scene", "--interactive", "--bc3", "--dynamic-vb"],
      { encoding: "utf8" },
    );
    assert.equal(comboPassRes.status, 0);
    const comboPassSummary = JSON.parse(comboPassRes.stdout);
    assert.equal(comboPassSummary.ok, true);
    assert.equal(comboPassSummary.interactive, true);
    assert.equal(comboPassSummary.bc3, true);
    assert.equal(comboPassSummary.dynamicVb, true);
    assert.equal(comboPassSummary.gpu_presents, 2);

    const zeroPresentsIn = path.join(dir, "zero_presents.json");
    const zeroPresentsPayload = JSON.parse(JSON.stringify(comboPayload));
    zeroPresentsPayload.rounds[0].gpu_presents_delta = 0;
    fs.writeFileSync(zeroPresentsIn, JSON.stringify(zeroPresentsPayload));
    const zeroPresentsRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", zeroPresentsIn, "--profile", "d3d11-scene", "--interactive", "--bc3", "--dynamic-vb"],
      { encoding: "utf8" },
    );
    assert.equal(zeroPresentsRes.status, 1);
    const zeroPresentsSummary = JSON.parse(zeroPresentsRes.stdout);
    assert.ok(zeroPresentsSummary.failures.some((f) => f.includes("gpu_presents_delta=0 < required 1")));

    const lowNonBgIn = path.join(dir, "low_nonbg.json");
    const lowNonBgPayload = JSON.parse(JSON.stringify(comboPayload));
    lowNonBgPayload.rounds[0].pixel_check = { ok: true, nonBgCount: 1 };
    fs.writeFileSync(lowNonBgIn, JSON.stringify(lowNonBgPayload));
    const lowNonBgRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", lowNonBgIn, "--profile", "d3d11-scene", "--interactive"],
      { encoding: "utf8" },
    );
    assert.equal(lowNonBgRes.status, 1);
    const lowNonBgSummary = JSON.parse(lowNonBgRes.stdout);
    assert.ok(lowNonBgSummary.failures.some((f) => f.includes("pixel_check.nonBgCount=1, expected > 1")));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py maybe_dispatch_input_probe runs before/after #result evaluate with 500ms wait_for_timeout", () => {
  const pyCheck = `
import contextlib, importlib.util, io, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class FakeLoc:
    def bounding_box(self):
        return {"x": 0.0, "y": 0.0, "width": 256.0, "height": 256.0}

class FakePage:
    def __init__(self, ready):
        self.ready = ready
    def evaluate(self, js):
        if "ready:" in js or "multi-windows" in js:
            return {"ready": self.ready, "selector": "#fex-display", "width": 256 if self.ready else 0, "height": 256 if self.ready else 0, "hidden": not self.ready, "multiCanvasCount": 0}
        return {"inputStatus": "state=active", "pushCount": 5, "ringCount": 1, "hasWaylandCompositor": False, "inputState": None}
    def locator(self, sel):
        return FakeLoc()

class FakeCdp:
    def __init__(self):
        self.calls = []
    def send(self, m, p):
        self.calls.append(m)

cdp = FakeCdp()
attempts = {}
pushes = {}
not_ready = set()
buf = io.StringIO()
with contextlib.redirect_stdout(buf):
    dispatched = mod.maybe_dispatch_input_probe(
        profile="input-probe",
        interactive=False,
        done_count=0,
        console_lines=["INPUT_PROBE_READY"],
        round_console_start=0,
        injected_attempts=attempts,
        last_push_count_by_round=pushes,
        not_ready_logged_rounds=not_ready,
        cdp_session=cdp,
        page=FakePage(True),
    )
    skipped_other = mod.maybe_dispatch_input_probe(
        profile="d3d11-triangle",
        interactive=False,
        done_count=0,
        console_lines=["INPUT_PROBE_READY"],
        round_console_start=0,
        injected_attempts={},
        last_push_count_by_round={},
        not_ready_logged_rounds=set(),
        cdp_session=cdp,
        page=FakePage(True),
    )
    scene_attempts = {}
    scene_pushes = {}
    dispatched_scene = mod.maybe_dispatch_input_probe(
        profile="d3d11-scene",
        interactive=True,
        done_count=0,
        console_lines=["DX11_SCENE_FRAME0_OK", "DX11_SCENE_INTERACTIVE_READY"],
        round_console_start=0,
        injected_attempts=scene_attempts,
        last_push_count_by_round=scene_pushes,
        not_ready_logged_rounds=set(),
        cdp_session=cdp,
        page=FakePage(True),
    )
print(json.dumps({"dispatched": dispatched, "attempts": attempts, "pushes": pushes, "calls": len(cdp.calls), "skipped_other": skipped_other, "dispatched_scene": dispatched_scene, "scene_attempts": scene_attempts, "logs": buf.getvalue()}))
`;
  const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
  const data = JSON.parse(rawOut[rawOut.length - 1]);
  assert.equal(data.dispatched, true);
  assert.equal(data.attempts["1"], 1);
  assert.equal(data.pushes["1"], 5);
  assert.equal(data.calls, 10);
  assert.equal(data.skipped_other, false);
  assert.equal(data.dispatched_scene, true);
  assert.equal(data.scene_attempts["1"], 1);
  assert.match(data.logs, /INPUT_PROBE_CDP_DISPATCHED round=1 attempt=1 pushCount=5 pushDelta=5 ringCount=1/);

  const accSrc = fs.readFileSync(ACCEPTANCE_PY, "utf8");
  assert.match(
    accSrc,
    /maybe_dispatch_input_probe\([\s\S]*?res = page\.evaluate\([\s\S]*?maybe_dispatch_input_probe\(/,
  );
  assert.match(accSrc, /if args\.profile == "input-probe" or args\.interactive or args\.profile == "d3d11-minigame":\s+page\.wait_for_timeout\(500\)/);
});

test("has_input_probe_finished ignores DXVK_RUNNER_START marker=INPUT_PROBE_OK and only triggers on standalone markers", () => {
  const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
start_line = "Round 1: DXVK_RUNNER_START mode=dxvk profile=input-probe pe=C:\\\\windows\\\\system32\\\\input_probe.exe marker=INPUT_PROBE_OK"
ready_line = "Round 1: [APP] INPUT_PROBE_READY"
ok_line = "Round 1: [APP] INPUT_PROBE_OK"
fail_line = "Round 1: [APP] INPUT_PROBE_FAIL=timeout"
lines_ready = [start_line, ready_line]
lines_ok = [start_line, ready_line, ok_line]
lines_fail = [start_line, ready_line, fail_line]
print(json.dumps({
    "finished_ready": mod.has_input_probe_finished(lines_ready, 0),
    "retry_ready": mod.should_retry_input_probe(lines_ready, 0, attempts=0, max_attempts=3),
    "finished_ok": mod.has_input_probe_finished(lines_ok, 0),
    "retry_ok": mod.should_retry_input_probe(lines_ok, 0, attempts=0, max_attempts=3),
    "finished_fail": mod.has_input_probe_finished(lines_fail, 0),
    "retry_fail": mod.should_retry_input_probe(lines_fail, 0, attempts=0, max_attempts=3),
}))
`;
  const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
  const data = JSON.parse(rawOut[rawOut.length - 1]);
  assert.equal(data.finished_ready, false);
  assert.equal(data.retry_ready, true);
  assert.equal(data.finished_ok, true);
  assert.equal(data.retry_ok, false);
  assert.equal(data.finished_fail, true);
  assert.equal(data.retry_fail, false);
});

test("maybe_dispatch_input_probe paces retries by min_retry_interval_s up to max_attempts=8", () => {
  const pyCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class FakeLocator:
    def bounding_box(self):
        return {"x": 0.0, "y": 0.0, "width": 640.0, "height": 480.0}

class FakePage:
    def locator(self, sel):
        return FakeLocator()
    def evaluate(self, expr):
        if "#fex-display" in expr:
            return {"ready": True, "selector": "#fex-display", "width": 640, "height": 480, "hidden": False, "multiCanvasCount": 0}
        return {"inputStatus": "state=ready", "pushCount": 10, "ringCount": 1, "hasWaylandCompositor": False}

class FakeCdp:
    def __init__(self):
        self.calls = 0
    def send(self, method, params):
        self.calls += 1

now_val = [100.0]
cdp = FakeCdp()
page = FakePage()
injected = {}
last_push = {}
last_ts = {}
not_ready = set()
lines = ["Round 1: [APP] INPUT_PROBE_READY"]

results = []
for t in [100.0, 100.5, 101.0, 102.1, 102.5, 104.2, 106.3, 108.4, 110.5, 112.6, 114.7, 116.8]:
    now_val[0] = t
    ok = mod.maybe_dispatch_input_probe(
        profile="input-probe",
        interactive=False,
        done_count=0,
        console_lines=lines,
        round_console_start=0,
        injected_attempts=injected,
        last_push_count_by_round=last_push,
        not_ready_logged_rounds=not_ready,
        cdp_session=cdp,
        page=page,
        last_dispatch_ts_by_round=last_ts,
        min_retry_interval_s=2.0,
        max_attempts=8,
        now_fn=lambda: now_val[0],
    )
    results.append(ok)

print(json.dumps({"results": results, "attempts": injected.get(1), "cdp_calls": cdp.calls}))
`;
  const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
  const data = JSON.parse(rawOut[rawOut.length - 1]);
  assert.deepEqual(data.results, [true, false, false, true, false, true, true, true, true, true, true, false]);
  assert.equal(data.attempts, 8);
  assert.equal(data.cdp_calls, 8 * 5);
});

test("verify_profile_png_file checks active (25, 191, 89) background for interactive d3d11-scene", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-interactive-px-"));
  try {
    const pyCheck = `
import importlib.util, json
from pathlib import Path
from PIL import Image

spec = importlib.util.spec_from_file_location("run_chrome_dxvk_acceptance", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

def make_scene(bg_rgb, path):
    im = Image.new("RGB", (256, 256), bg_rgb)
    # Draw 4 colored quadrants in the center so silhouette and colors checks pass
    for y in range(64, 128):
        for x in range(64, 128):
            im.putpixel((x, y), (220, 30, 30))
        for x in range(128, 192):
            im.putpixel((x, y), (30, 220, 30))
    for y in range(128, 192):
        for x in range(64, 128):
            im.putpixel((x, y), (30, 30, 220))
        for x in range(128, 192):
            im.putpixel((x, y), (220, 220, 30))
    im.save(path)

active_png = Path(${JSON.stringify(path.join(tmpDir, "active.png"))})
idle_png = Path(${JSON.stringify(path.join(tmpDir, "idle.png"))})
make_scene((25, 191, 89), active_png)
make_scene((16, 32, 64), idle_png)

res_active = mod.verify_profile_png_file(active_png, "d3d11-scene", interactive=True)
res_idle_as_interactive = mod.verify_profile_png_file(idle_png, "d3d11-scene", interactive=True)
res_idle = mod.verify_profile_png_file(idle_png, "d3d11-scene", interactive=False)
print(json.dumps({
    "active_ok": res_active.get("ok"),
    "active_clear": res_active.get("clearRgb"),
    "idle_as_interactive_ok": res_idle_as_interactive.get("ok"),
    "idle_ok": res_idle.get("ok"),
}))
`;
    const rawOut = execFileSync("python3", ["-c", pyCheck], { encoding: "utf8" }).trim().split(/\r?\n/);
    const data = JSON.parse(rawOut[rawOut.length - 1]);
    assert.equal(data.active_ok, true);
    assert.deepEqual(data.active_clear, [25, 191, 89]);
    assert.equal(data.idle_as_interactive_ok, false);
    assert.equal(data.idle_ok, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts gcStats and max lazyMaterializeMs into summary.json and ACCEPTANCE_TABLE", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-gc-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        page_errors: [],
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 500,
            misses: 100,
            lazyMaterializations: 80,
            lazyMaterializeMs: 120.5,
            gcStats: { nudges: 2, uncollected: 14, idleModuleDrops: 5 },
          },
          {
            round: 1,
            phase: "live",
            hits: 900,
            misses: 50,
            lazyMaterializations: 150,
            lazyMaterializeMs: 345.75,
            gcStats: { nudges: 4, uncollected: 22, idleModuleDrops: 11 },
          },
        ],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.codeCacheSummary.lazyMaterializeMs, 345.75);
    assert.equal(summary.codeCacheSummary.gc_nudges, 4);
    assert.equal(summary.codeCacheSummary.gc_uncollected, 22);
    assert.equal(summary.codeCacheSummary.gc_idle_drops, 11);

    const fmtCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(mod.format_acceptance_table(summary))
`;
    const table = execFileSync("python3", ["-c", fmtCheck], { encoding: "utf8" });
    assert.match(table, /lazyMaterializeMs=345\.75 gc_nudges=4 gc_uncollected=22 gc_idle_drops=11/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts hostHydrateStats compiledModuleShares and compiledModuleFallbacks into summary.json and ACCEPTANCE_TABLE", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-modshare-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        page_errors: [],
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 100,
            misses: 10,
            hostHydrateStats: {
              requests: 1,
              idbReads: 1,
              sharedHits: 0,
              compiledModuleShares: 12,
              compiledModuleFallbacks: 1,
              precompiledModules: 16,
              precompileMs: 45.2,
            },
          },
          {
            round: 2,
            phase: "live",
            hits: 300,
            misses: 5,
            hostHydrateStats: {
              requests: 2,
              idbReads: 1,
              sharedHits: 1,
              compiledModuleShares: 42,
              compiledModuleFallbacks: 3,
              precompiledModules: 256,
              precompileMs: 189.5,
            },
          },
        ],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.codeCacheSummary.compiledModuleShares, 42);
    assert.equal(summary.codeCacheSummary.compiledModuleFallbacks, 3);
    assert.equal(summary.codeCacheSummary.precompiledModules, 256);
    assert.equal(summary.codeCacheSummary.precompileMs, 189.5);

    const fmtCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(mod.format_acceptance_table(summary))
`;
    const table = execFileSync("python3", ["-c", fmtCheck], { encoding: "utf8" });
    assert.match(table, /mod_shares=42 mod_fallbacks=3 precomp_mods=256 precomp_ms=189\.5/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts unique Wine error lines into round.wine_errors capped at 20", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-wine-err-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    const extraErrs = Array.from({ length: 22 }, (_, i) => `0042:err:module:import_dll Library missing_${i}.dll`);
    const consoleLines = [
      "ShellExecuteEx failed: File not found.",
      "ShellExecuteEx failed: File not found.",
      "0024:winediag:LdrInitializeThunk wine-9.0 (Ubuntu 9.0~repack-4build3)",
      "Application could not be started, or no application associated with the specified file.",
      ...extraErrs,
      "AUDIO_PROBE_OPEN_OK",
      "AUDIO_PROBE_WRITE_OK",
      "AUDIO_PROBE_OK",
      "DXVK_APP_EXIT=0",
      "::vm-test::pass",
    ];
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: consoleLines.join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const wineErrors = summary.rounds[0].wine_errors;
    assert.ok(Array.isArray(wineErrors));
    assert.equal(wineErrors.length, 20);
    assert.equal(wineErrors[0], "ShellExecuteEx failed: File not found.");
    assert.equal(wineErrors[1], "0024:winediag:LdrInitializeThunk wine-9.0 (Ubuntu 9.0~repack-4build3)");
    assert.equal(
      wineErrors[2],
      "Application could not be started, or no application associated with the specified file.",
    );
    assert.equal(wineErrors[19], "0042:err:module:import_dll Library missing_16.dll");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts unique Wasm/JIT error lines into round.wasm_errors capped at 20", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-wasm-err-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    const extraRuntimeErrs = Array.from({ length: 22 }, (_, i) => `RuntimeError: table index is out of bounds #${i}`);
    const consoleLines = [
      "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
      "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
      "RuntimeError: unreachable executed",
      ...extraRuntimeErrs,
      "AUDIO_PROBE_OPEN_OK",
      "AUDIO_PROBE_WRITE_OK",
      "AUDIO_PROBE_OK",
      "DXVK_APP_EXIT=0",
      "::vm-test::pass",
    ];
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: consoleLines.join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const wasmErrors = summary.rounds[0].wasm_errors;
    assert.ok(Array.isArray(wasmErrors));
    assert.equal(wasmErrors.length, 20);
    assert.equal(
      wasmErrors[0],
      "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
    );
    assert.equal(wasmErrors[1], "RuntimeError: unreachable executed");
    assert.equal(wasmErrors[19], "RuntimeError: table index is out of bounds #17");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py scans top-level console_text and page_errors for round.wasm_errors", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-wasm-top-err-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        console_text: [
          "worker: [fex-code-arena] publish failed: CompileError bad signature",
          "error running user module: RuntimeError: unreachable",
        ].join("\n"),
        page_errors: ["RuntimeError: memory access out of bounds"],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 1, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, false);
    assert.deepEqual(summary.rounds[0].wasm_errors, [
      "worker: [fex-code-arena] publish failed: CompileError bad signature",
      "error running user module: RuntimeError: unreachable",
      "RuntimeError: memory access out of bounds",
    ]);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py surfaces packedRebuilds and sharedModuleHits in codeCacheSummary and ACCEPTANCE_TABLE", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-rebuilds-smh-"));
  try {
    const evalJson = path.join(dir, "eval.json");
    const jsonOut = path.join(dir, "summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        ok: true,
        result: "PASS",
        page_errors: [],
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 200,
            misses: 10,
            sharedModuleHits: 18,
            hostHydrateStats: { requests: 2, packedRebuilds: 1 },
          },
          {
            round: 2,
            phase: "live",
            hits: 500,
            misses: 2,
            sharedModuleHits: 95,
            hostHydrateStats: { requests: 4, packedRebuilds: 3 },
          },
        ],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            timed_out: false,
            stalled: false,
            page_errors: [],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "audio-probe", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.codeCacheSummary.packedRebuilds, 3);
    assert.equal(summary.codeCacheSummary.sharedModuleHits, 95);

    const fmtCheck = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
summary = json.loads(${JSON.stringify(JSON.stringify(summary))})
print(mod.format_acceptance_table(summary))
`;
    const table = execFileSync("python3", ["-c", fmtCheck], { encoding: "utf8" });
    assert.match(table, /packed_rebuilds=3 shared_mod_hits=95/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extracts startup_split metadata and throttles external CDP input retries", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-w225b-"));
  try {
    const evalJson = path.join(dir, "startup-split.eval.json");
    const jsonOut = path.join(dir, "startup-split.summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        mode: "accept",
        profile: "startup-split",
        result: "PASS",
        app_exit: 0,
        page_errors: [],
        markers: [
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
        console_text: [
          "SPLIT_NOOP_LAUNCH ts_ms=1000",
          "SPLIT_NOOP_ENTRY",
          "SPLIT_NOOP_EXIT status=0 ts_ms=15500 dt_ms=14500",
          "SPLIT_WIN_LAUNCH ts_ms=16000",
          "SPLIT_WIN_ENTRY",
          "SPLIT_WIN_CREATEWIN_OK",
          "SPLIT_WIN_FIRST_MSG_OK",
          "SPLIT_WIN_EXIT status=0 ts_ms=418000 dt_ms=402000",
          "STARTUP_SPLIT_OK ts_ms=418100 noop_ms=14500 win_ms=402000",
          "DXVK_APP_EXIT=0",
          "::vm-test::pass",
        ].join("\n"),
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "startup-split", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, true);
    assert.deepEqual(summary.startup_split, {
      noop_ms: 14500,
      win_ms: 402000,
      ok: true,
      win_overhead_ms: 387500,
    });

    const cdpPy = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class FakeLocator:
    def bounding_box(self):
        return {"x": 10, "y": 20, "width": 640, "height": 480}

class FakePage:
    def evaluate(self, js):
        if "#fex-display" in js:
            return {"ready": True, "selector": "#fex-display", "width": 640, "height": 480, "hidden": False, "multiCanvasCount": 0}
        return {"inputStatus": "ok", "pushCount": 5, "ringCount": 1, "hasWaylandCompositor": True}
    def locator(self, sel):
        return FakeLocator()

class FakeCdp:
    def __init__(self):
        self.calls = []
    def send(self, method, params):
        self.calls.append((method, params))

cdp = FakeCdp()
page = FakePage()
attempts = {}
last_push = {}
not_ready = set()
last_ts = {}
t = [10.0]

# Not ready while only DXVK_RUNNER_START is present
assert not mod.maybe_dispatch_input_probe(
    profile="input-probe", interactive=False, done_count=0,
    console_lines=["DXVK_RUNNER_START profile=input-probe INPUT_PROBE_READY"],
    round_console_start=0, injected_attempts=attempts,
    last_push_count_by_round=last_push, not_ready_logged_rounds=not_ready,
    cdp_session=cdp, page=page, last_dispatch_ts_by_round=last_ts, now_fn=lambda: t[0],
)
assert len(cdp.calls) == 0

# First dispatch succeeds after INPUT_PROBE_READY
lines = ["INPUT_PROBE_READY"]
assert mod.maybe_dispatch_input_probe(
    profile="input-probe", interactive=False, done_count=0,
    console_lines=lines, round_console_start=0, injected_attempts=attempts,
    last_push_count_by_round=last_push, not_ready_logged_rounds=not_ready,
    cdp_session=cdp, page=page, last_dispatch_ts_by_round=last_ts, now_fn=lambda: t[0],
)
assert attempts[1] == 1
assert len(cdp.calls) == 5

# Throttled within min_retry_interval_s (1.0s < 2.0s)
t[0] = 11.0
assert not mod.maybe_dispatch_input_probe(
    profile="input-probe", interactive=False, done_count=0,
    console_lines=lines, round_console_start=0, injected_attempts=attempts,
    last_push_count_by_round=last_push, not_ready_logged_rounds=not_ready,
    cdp_session=cdp, page=page, last_dispatch_ts_by_round=last_ts, now_fn=lambda: t[0],
)
assert attempts[1] == 1

# Retries after interval elapses (>= 2.0s)
t[0] = 12.5
assert mod.maybe_dispatch_input_probe(
    profile="input-probe", interactive=False, done_count=0,
    console_lines=lines, round_console_start=0, injected_attempts=attempts,
    last_push_count_by_round=last_push, not_ready_logged_rounds=not_ready,
    cdp_session=cdp, page=page, last_dispatch_ts_by_round=last_ts, now_fn=lambda: t[0],
)
assert attempts[1] == 2

# Stops once INPUT_PROBE_OK arrives
lines.append("INPUT_PROBE_OK")
t[0] = 20.0
assert not mod.maybe_dispatch_input_probe(
    profile="input-probe", interactive=False, done_count=0,
    console_lines=lines, round_console_start=0, injected_attempts=attempts,
    last_push_count_by_round=last_push, not_ready_logged_rounds=not_ready,
    cdp_session=cdp, page=page, last_dispatch_ts_by_round=last_ts, now_fn=lambda: t[0],
)
print("CDP_RETRY_OK")
`;
    const cdpRes = execFileSync("python3", ["-c", cdpPy], { encoding: "utf8" });
    assert.match(cdpRes, /CDP_RETRY_OK/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extract_startup_split_summary computes sub-stage ms from [+ ...] timestamps", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-w228b-"));
  try {
    const evalJson = path.join(dir, "startup-split-ts.eval.json");
    const jsonOut = path.join(dir, "startup-split-ts.summary.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        mode: "accept",
        profile: "startup-split",
        result: "PASS",
        app_exit: 0,
        page_errors: [],
        markers: [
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
        console_text: [
          "[+10.000s] SPLIT_NOOP_LAUNCH ts_ms=10000",
          "[+ 14.250s] SPLIT_NOOP_ENTRY",
          "[+14.500s] SPLIT_NOOP_EXIT status=0 ts_ms=14500 dt_ms=4500",
          "[+15.000s] SPLIT_WIN_LAUNCH ts_ms=15000",
          "[+415.000s] SPLIT_WIN_ENTRY",
          "[+416.500s] SPLIT_WIN_CREATEWIN_OK",
          "[+416.750s] SPLIT_WIN_FIRST_MSG_OK",
          "[+417.000s] SPLIT_WIN_EXIT status=0 ts_ms=417000 dt_ms=402000",
          "[+417.100s] STARTUP_SPLIT_OK ts_ms=417100 noop_ms=4500 win_ms=402000",
          "DXVK_APP_EXIT=0",
          "::vm-test::pass",
        ].join("\n"),
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "startup-split", "--json-out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(summary.ok, true);
    assert.deepEqual(summary.startup_split, {
      noop_ms: 4500,
      win_ms: 402000,
      ok: true,
      win_overhead_ms: 397500,
      split_noop_entry_ms: 4250,
      split_win_pre_entry_ms: 400000,
      split_win_createwin_ms: 1500,
      split_win_first_msg_ms: 250,
    });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py extract_wow64_probe_summary parses WOW64_*_OK and [fex-compile-fail]", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-w231-"));
  try {
    const passEval = path.join(dir, "wow64-pass.eval.json");
    const passOut = path.join(dir, "wow64-pass.summary.json");
    fs.writeFileSync(
      passEval,
      JSON.stringify({
        mode: "accept",
        profile: "wow64-probe",
        wow64_mode: "d3d11",
        result: "PASS",
        app_exit: 0,
        page_errors: [],
        markers: ["WOW64_CONSOLE_OK", "WOW64_GUI_OK", "WOW64_D3D9_OK", "WOW64_D3D11_OK", "WOW64_D3D11_PROBE_OK", "WOW64_PROBE_OK"],
        console_text: [
          "DXVK_RUNNER_START profile=wow64-probe marker=WOW64_PROBE_OK",
          "WOW64_CONSOLE_OK",
          "WOW64_GUI_OK",
          "WOW64_D3D9_OK",
          "WOW64_D3D11_OK",
          "WOW64_D3D11_PROBE_OK",
          "WOW64_PROBE_OK",
          "DXVK_APP_EXIT=0",
          "::vm-test::pass",
        ].join("\n"),
      }),
      "utf8",
    );
    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passEval, "--profile", "wow64-probe", "--wow64-mode", "d3d11", "--json-out", passOut],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSum = JSON.parse(fs.readFileSync(passOut, "utf8"));
    assert.equal(passSum.ok, true);
    assert.equal(passSum.wow64_probe.mode, "d3d11");
    assert.equal(passSum.wow64_probe.probe_ok, true);
    assert.equal(passSum.wow64_probe.console_ok, true);
    assert.equal(passSum.wow64_probe.gui_ok, true);
    assert.equal(passSum.wow64_probe.d3d9_ok, true);
    assert.equal(passSum.wow64_probe.d3d11_ok, true);
    assert.equal(passSum.wow64_probe.compile_fail_count, 0);

    const failEval = path.join(dir, "wow64-fail.eval.json");
    const failOut = path.join(dir, "wow64-fail.summary.json");
    fs.writeFileSync(
      failEval,
      JSON.stringify({
        mode: "accept",
        profile: "wow64-probe",
        result: "FAIL",
        app_exit: 134,
        page_errors: [],
        markers: [],
        console_text: [
          "DXVK_RUNNER_START profile=wow64-probe marker=WOW64_PROBE_OK",
          "[fex-compile-fail] tid=83 rip=0x7b012340 cs_idx=0x23 is64=0 bytes=55 89 e5",
          "[fex-compile-fail] stage=CompileWasmBlock rip=0x7b012340 cs_idx=0x23 is64=0 wasm_status=missing_entrypoint",
        ].join("\n"),
      }),
      "utf8",
    );
    const failRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failEval, "--profile", "wow64-probe", "--json-out", failOut],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    const failSum = JSON.parse(fs.readFileSync(failOut, "utf8"));
    assert.equal(failSum.ok, false);
    assert.equal(failSum.wow64_probe.probe_ok, false);
    assert.equal(failSum.wow64_probe.compile_fail_count, 2);
    assert.match(failSum.wow64_probe.compile_fails[0], /cs_idx=0x23/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py summarize_code_cache_stats preserves hydrateDebug", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

hd = {"sharedBufferBytes": 1048576, "rowCount": 9367, "deltaCount": 12, "modCount": 372, "skipReason": "compiled_only_no_shared_buffer"}
s_list = mod.summarize_code_cache_stats([{"round": 1, "phase": "live", "hits": 46, "misses": 6354, "hydrateDebug": hd}])
assert s_list["hydrateDebug"] == hd
s_dict = mod.summarize_code_cache_stats({"hits": 10, "misses": 2, "hydrateDebug": hd})
assert s_dict["hydrateDebug"] == hd
print("HYDRATE_DEBUG_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /HYDRATE_DEBUG_OK/);
});

test("run-chrome-dxvk-acceptance.py extract_wow64_probe_summary covers all 6 modes and fail_markers", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

cases = [
    ("console", "WOW64_PROBE_OK", "console_ok"),
    ("gui", "WOW64_GUI_PROBE_OK", "gui_ok"),
    ("d3d9", "WOW64_D3D9_PROBE_OK", "d3d9_ok"),
    ("d3d11", "WOW64_D3D11_PROBE_OK", "d3d11_ok"),
    ("d3d9-draw", "WOW64_D3D9_DRAW_OK", "d3d9_draw_ok"),
    ("d3d11-draw", "WOW64_D3D11_DRAW_OK", "d3d11_draw_ok"),
]
for expected_mode, marker, flag in cases:
    res = mod.extract_wow64_probe_summary(marker + "\\n", {"markers": [marker]})
    assert res["mode"] == expected_mode, (expected_mode, res)
    assert res["probe_ok"] is True
    assert res[flag] is True, (expected_mode, flag, res)

fail_res = mod.extract_wow64_probe_summary("WOW64_D3D11_DRAW_FAIL=pixel\\n", {"markers": ["WOW64_D3D11_DRAW_FAIL=pixel"]}, wow64_mode="d3d11-draw")
assert fail_res["mode"] == "d3d11-draw"
assert fail_res["probe_ok"] is False
assert fail_res["fail_markers"] == ["WOW64_D3D11_DRAW_FAIL=pixel"]
print("WOW64_6_MODES_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /WOW64_6_MODES_OK/);
});

test("run-chrome-dxvk-acceptance.py wow64-probe d3d9-draw/d3d11-draw fail on gpu_presents=0 or missing pixel evidence", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-wow64-strict-"));
  try {
    for (const [modeName, marker] of [
      ["d3d9-draw", "WOW64_D3D9_DRAW_OK"],
      ["d3d11-draw", "WOW64_D3D11_DRAW_OK"],
    ]) {
      const zeroPresentsJson = path.join(dir, `${modeName}-zero-presents.json`);
      fs.writeFileSync(
        zeroPresentsJson,
        JSON.stringify({
          result: "PASS",
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: [marker],
              gpu_presents_delta: 0,
              machine_closed: true,
              page_errors: [],
              pixel_check: { ok: true, nonBgCount: 256 },
            },
          ],
        }),
        "utf8",
      );
      const resZero = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", zeroPresentsJson, "--profile", "wow64-probe", "--wow64-mode", modeName],
        { encoding: "utf8" },
      );
      assert.equal(resZero.status, 1);
      assert.match(resZero.stderr, /gpu_presents_delta=0 < required 1/);

      const noPixelJson = path.join(dir, `${modeName}-no-pixel.json`);
      fs.writeFileSync(
        noPixelJson,
        JSON.stringify({
          result: "PASS",
          page_errors: [],
          rounds: [
            {
              round: 1,
              result: "PASS",
              app_exit: 0,
              markers: [marker],
              gpu_presents_delta: 1,
              machine_closed: true,
              page_errors: [],
            },
          ],
        }),
        "utf8",
      );
      const resNoPx = spawnSync(
        "python3",
        [ACCEPTANCE_PY, "--self-test-eval", noPixelJson, "--profile", "wow64-probe", "--wow64-mode", modeName],
        { encoding: "utf8" },
      );
      assert.equal(resNoPx.status, 1);
      assert.match(resNoPx.stderr, /missing pixel evidence/);
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py d3d11-minigame requires >= 2 distinct MINIGAME_FRAME_STATE= states", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-minigame-state-"));
  try {
    const passJson = path.join(dir, "minigame-pass.json");
    fs.writeFileSync(
      passJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
            gpu_presents_delta: 2,
            machine_closed: true,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 512 },
            canvas_non_zero: 512,
            console_text: [
              "MINIGAME_READY_OK",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:0",
              "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1",
              "MINIGAME_INPUT_DELTA=dx:0.10,dy:0.00,dscore:1",
              "MINIGAME_PIXEL_CHANGE=1",
              "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1",
              "MINIGAME_INPUT_CHANGED_FRAME_OK",
              "MINIGAME_EXIT_OK",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const passRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passJson, "--profile", "d3d11-minigame"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0, passRes.stderr);
    const passSummary = JSON.parse(passRes.stdout);
    assert.deepEqual(passSummary.minigame_frame_states, [
      "px:0.00,py:0.00,score:0",
      "px:0.10,py:0.00,score:1",
    ]);
    assert.deepEqual(passSummary.minigame_input_deltas, ["dx:0.10,dy:0.00,dscore:1"]);
    assert.equal(passSummary.minigame_pixel_change, true);
    assert.equal(passSummary.minigame_pixel_readbacks.length, 2);
    assert.equal(passSummary.minigame_pixel_readbacks[0].bg, "0xff102040");
    assert.equal(passSummary.minigame_pixel_readbacks[1].changed, true);
    assert.equal(passSummary.readback_changed, true);
    assert.equal(passSummary.readback_nonzero, true);

    const zeroCnzJson = path.join(dir, "minigame-zero-cnz.json");
    fs.writeFileSync(
      zeroCnzJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        canvas_non_zero: 0,
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
            gpu_presents_delta: 2,
            machine_closed: true,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 512 },
            console_text: [
              "MINIGAME_READY_OK",
              "[fex-gpu-error] Validation error on Queue",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1",
              "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1",
              "MINIGAME_INPUT_CHANGED_FRAME_OK",
              "MINIGAME_EXIT_OK",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const zeroCnzRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", zeroCnzJson, "--profile", "d3d11-minigame"],
      { encoding: "utf8" },
    );
    assert.notEqual(zeroCnzRes.status, 0);
    const zeroCnzSummary = JSON.parse(zeroCnzRes.stdout);
    assert.equal(zeroCnzSummary.ok, false);
    assert.deepEqual(zeroCnzSummary.gpu_errors, ["[fex-gpu-error] Validation error on Queue"]);

    const sameStateJson = path.join(dir, "minigame-same-state.json");
    fs.writeFileSync(
      sameStateJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
            gpu_presents_delta: 2,
            machine_closed: true,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 512 },
            canvas_non_zero: 512,
            console_text: [
              "MINIGAME_READY_OK",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_INPUT_CHANGED_FRAME_OK",
              "MINIGAME_EXIT_OK",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const sameRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", sameStateJson, "--profile", "d3d11-minigame"],
      { encoding: "utf8" },
    );
    assert.equal(sameRes.status, 1);
    assert.match(sameRes.stderr, /requires >= 2 distinct MINIGAME_FRAME_STATE= states/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py preserves rolled-over early markers from streamed console_text", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-rollover-"));
  try {
    const evalJson = path.join(dir, "rollover-startup-split.json");
    fs.writeFileSync(
      evalJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        console_text: [
          "DXVK_RUNNER_START profile=startup-split",
          "SPLIT_NOOP_LAUNCH ts_ms=1000",
          "SPLIT_NOOP_ENTRY",
          "SPLIT_NOOP_EXIT status=0 ts_ms=1050 dt_ms=50",
          "SPLIT_WIN_LAUNCH ts_ms=1100",
          "SPLIT_WIN_ENTRY",
          "SPLIT_WIN_CREATEWIN_OK",
          "SPLIT_WIN_FIRST_MSG_OK",
          "SPLIT_WIN_EXIT status=0 ts_ms=1300 dt_ms=200",
          "STARTUP_SPLIT_OK=1",
        ].join("\n"),
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["STARTUP_SPLIT_OK"],
            gpu_presents_delta: 0,
            machine_closed: true,
            page_errors: [],
            console_text: "SPLIT_WIN_FIRST_MSG_OK\nSPLIT_WIN_EXIT status=0 ts_ms=1300 dt_ms=200\nSTARTUP_SPLIT_OK=1\n",
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", evalJson, "--profile", "startup-split"],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const summary = JSON.parse(res.stdout);
    assert.equal(summary.ok, true);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py d3d11-minigame CDP dispatch is two-phase (gameplay before Escape)", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class FakeLocator:
    def bounding_box(self):
        return {"x": 0.0, "y": 0.0, "width": 640.0, "height": 480.0}
class FakePage:
    def evaluate(self, _s):
        return {"ready": True, "selector": "#fex-display", "width": 640, "height": 480}
    def locator(self, _s):
        return FakeLocator()
class FakeCDP:
    def __init__(self):
        self.events = []
    def send(self, m, p):
        self.events.append((m, p))

cdp = FakeCDP()
page = FakePage()
assert mod.dispatch_input_probe_cdp(cdp, page, profile="d3d11-minigame", minigame_phase="gameplay") is True
k1 = [p["key"] for m, p in cdp.events if m == "Input.dispatchKeyEvent" and p["type"] == "keyDown"]
assert k1 == ["ArrowRight", "d"], k1

cdp.events.clear()
assert mod.dispatch_input_probe_cdp(cdp, page, profile="d3d11-minigame", minigame_phase="exit") is True
k2 = [p["key"] for m, p in cdp.events if m == "Input.dispatchKeyEvent" and p["type"] == "keyDown"]
assert k2 == ["Escape"], k2
print("MINIGAME_TWO_PHASE_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /MINIGAME_TWO_PHASE_OK/);
});

test("run-chrome-dxvk-acceptance.py format_acceptance_table surfaces minigame_states/minigame_pixel_change and wow64 runtime_seconds>=1500", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

tbl = mod.format_acceptance_table({
    "ok": True,
    "mode": "accept",
    "profile": "d3d11-minigame",
    "expect_negative": None,
    "negative_matched": False,
    "rounds_count": 1,
    "gpu_presents": 3,
    "failures": [],
    "minigame_frame_states": ["s1", "s2"],
    "minigame_pixel_change": True,
    "rounds": [],
})
assert "minigame_states=2" in tbl, tbl
assert "minigame_pixel_change=true" in tbl, tbl

p = mod.build_parser()
assert p.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d9-draw"]).runtime_seconds == 2100
assert p.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d11-draw"]).runtime_seconds == 2400
for wm in ("d3d9", "d3d11"):
    a = p.parse_args(["--profile", "wow64-probe", "--wow64-mode", wm])
    assert a.runtime_seconds == 1800, (wm, a.runtime_seconds)
assert p.parse_args(["--profile", "wow64-probe", "--wow64-mode", "console"]).runtime_seconds == 1500
assert p.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d11-draw", "--runtime-seconds", "1200"]).runtime_seconds == 1200
print("MINIGAME_TABLE_AND_WOW64_RUNTIME_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /MINIGAME_TABLE_AND_WOW64_RUNTIME_OK/);
});

test("run-chrome-dxvk-acceptance.py maybe_capture_live_minigame_snapshot preserves best non-zero canvas sample", () => {
  const py = `
import importlib.util, pathlib, tempfile
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class FakePage:
    def __init__(self):
        self.vals = [
            {"nonZero": 300, "sum": 5000, "uniq": 3, "hash": "a", "presents": 3},
            {"nonZero": 0, "sum": 0, "uniq": 1, "hash": "z", "presents": 4},
        ]
        self.i = 0
    def evaluate(self, _s):
        v = self.vals[self.i]
        self.i += 1
        return v

phases = set()
page = FakePage()
best = mod.maybe_capture_live_minigame_snapshot(
    profile="d3d11-minigame",
    done_count=0,
    console_lines=["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK"],
    round_console_start=0,
    captured_phases=phases,
    best_canvas_stats=None,
    page=page,
)
assert best["nonZero"] == 300, best
assert (1, "ready") in phases and (1, "input_changed") in phases
print("MINIGAME_LIVE_SNAPSHOT_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /MINIGAME_LIVE_SNAPSHOT_OK/);
});

test("run-chrome-dxvk-acceptance.py canvas selection ignores <64x64 cursor canvases across stats, capture, and input probe", () => {
  const pyExtract = `
import importlib.util, inspect, json, re
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
probe_src = inspect.getsource(mod.inspect_input_probe_canvas)
cap_src = inspect.getsource(mod.capture_canvas_png_from_page)
probe_js = re.search(r'raw = page\\.evaluate\\(\\s*"""([\\s\\S]*?)"""\\s*\\)', probe_src).group(1)
cap_js = re.search(r'res = page\\.evaluate\\(\\s*"""([\\s\\S]*?)"""\\s*\\)', cap_src).group(1)
print(json.dumps({"statsJs": mod._CANVAS_STATS_JS, "probeJs": probe_js, "capJs": cap_js}))
`;
  const { statsJs, probeJs, capJs } = JSON.parse(
    execFileSync("python3", ["-c", pyExtract], { encoding: "utf8" }),
  );

  function makeCanvas({ width, height, visible = true, tag = "c", fillRgb = [10, 20, 30] }) {
    const attrs = {};
    return {
      tag,
      width,
      height,
      tabIndex: -1,
      focused: false,
      _visible: visible,
      attrs,
      closest(sel) {
        return sel === "[hidden]" && !this._visible ? this : null;
      },
      focus() {
        this.focused = true;
      },
      setAttribute(k, v) {
        this.attrs[k] = String(v);
      },
      removeAttribute(k) {
        delete this.attrs[k];
      },
      getContext(kind) {
        if (kind !== "2d") return null;
        const data = new Uint8ClampedArray(this.width * this.height * 4);
        for (let i = 0; i < data.length; i += 4) {
          data[i] = fillRgb[0];
          data[i + 1] = fillRgb[1];
          data[i + 2] = fillRgb[2];
          data[i + 3] = 255;
        }
        return {
          getImageData: () => ({ data }),
        };
      },
      toDataURL() {
        return `data:image/png;base64,${Buffer.from(`${this.tag}:${this.width}x${this.height}`).toString("base64")}`;
      },
    };
  }

  function runEval(jsStr, main, multi) {
    globalThis.document = {
      querySelector(sel) {
        if (sel === "#fex-display") return main;
        return null;
      },
      querySelectorAll(sel) {
        if (sel === "#multi-windows canvas") return multi;
        return [];
      },
    };
    globalThis.getComputedStyle = (el) => ({
      display: el._visible ? "block" : "none",
      visibility: el._visible ? "visible" : "hidden",
    });
    try {
      // eslint-disable-next-line no-new-func
      return new Function(`return (${jsStr})();`)();
    } finally {
      delete globalThis.document;
      delete globalThis.getComputedStyle;
    }
  }

  // Case 1: hidden 0x0 #fex-display + 16x16 cursor + 800x600 game canvas -> must pick 800x600
  const mainHidden = makeCanvas({ width: 0, height: 0, visible: false, tag: "main" });
  const cursor16 = makeCanvas({ width: 16, height: 16, visible: true, tag: "cursor16", fillRgb: [255, 255, 255] });
  const game800 = makeCanvas({ width: 800, height: 600, visible: true, tag: "game800", fillRgb: [16, 32, 64] });
  const s1 = runEval(statsJs, mainHidden, [cursor16, game800]);
  assert.equal(s1.width, 800);
  assert.equal(s1.height, 600);
  const p1 = runEval(probeJs, mainHidden, [cursor16, game800]);
  assert.equal(p1.ready, true);
  assert.equal(p1.selector, '#multi-windows canvas[data-fex-cdp-target="1"]');
  assert.equal(p1.width, 800);
  assert.equal(p1.height, 600);
  assert.equal(cursor16.attrs["data-fex-cdp-target"], undefined);
  assert.equal(game800.attrs["data-fex-cdp-target"], "1");
  const c1 = runEval(capJs, mainHidden, [cursor16, game800]);
  assert.equal(c1.selector, '#multi-windows canvas[data-fex-cdp-target="1"]');
  assert.equal(
    Buffer.from(c1.dataUrl.split(",")[1], "base64").toString("utf8"),
    "game800:800x600",
  );

  // Case 2: hidden 0x0 #fex-display + ONLY 16x16 cursor canvas -> never pick cursor; fall back to #fex-display
  const s2 = runEval(statsJs, mainHidden, [cursor16]);
  assert.equal(s2.width, 0);
  assert.equal(s2.height, 0);
  const p2 = runEval(probeJs, mainHidden, [cursor16]);
  assert.equal(p2.ready, false);
  assert.equal(p2.selector, "#fex-display");
  const c2 = runEval(capJs, mainHidden, [cursor16]);
  assert.equal(c2.selector, "#fex-display");
  assert.equal(c2.dataUrl, "");

  // Case 3: visible 640x480 #fex-display + 10x16 arrow cursor -> pick #fex-display
  const main640 = makeCanvas({ width: 640, height: 480, visible: true, tag: "main640" });
  const cursor10 = makeCanvas({ width: 10, height: 16, visible: true, tag: "cursor10" });
  const s3 = runEval(statsJs, main640, [cursor10]);
  assert.equal(s3.width, 640);
  assert.equal(s3.height, 480);
  const p3 = runEval(probeJs, main640, [cursor10]);
  assert.equal(p3.ready, true);
  assert.equal(p3.selector, "#fex-display");
  const c3 = runEval(capJs, main640, [cursor10]);
  assert.equal(c3.selector, "#fex-display");
  assert.equal(
    Buffer.from(c3.dataUrl.split(",")[1], "base64").toString("utf8"),
    "main640:640x480",
  );
});

test("run-chrome-dxvk-acceptance.py evaluate_acceptance fails when minigame_frame_diff.ok is false", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-acc-framediff-"));
  try {
    const failJson = path.join(dir, "minigame-framediff-fail.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        canvas_non_zero: 512,
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
            gpu_presents_delta: 2,
            machine_closed: true,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 512 },
            minigame_frame_diff: {
              ok: false,
              differingPixels: 0,
              readyNonZero: 512,
              inputChangedNonZero: 512,
              width: 64,
              height: 64,
            },
            console_text: [
              "MINIGAME_READY_OK",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1",
              "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1",
              "MINIGAME_INPUT_CHANGED_FRAME_OK",
              "MINIGAME_EXIT_OK",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", failJson, "--profile", "d3d11-minigame"],
      { encoding: "utf8" },
    );
    assert.notEqual(res.status, 0);
    const summary = JSON.parse(res.stdout);
    assert.equal(summary.ok, false);
    assert.equal(summary.minigame_frame_diff.ok, false);
    assert.ok(summary.failures.some((f) => f.includes("minigame_frame_diff failed")));

    // Pass when canvas_non_zero > 0 and minigame_frame_diff.ok == true even if MINIGAME_PIXEL_READBACK is all-zero
    const passWithDiffJson = path.join(dir, "minigame-allzero-rb-with-diff.json");
    fs.writeFileSync(
      passWithDiffJson,
      JSON.stringify({
        result: "PASS",
        page_errors: [],
        canvas_non_zero: 512,
        rounds: [
          {
            round: 1,
            result: "PASS",
            app_exit: 0,
            markers: ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
            gpu_presents_delta: 2,
            machine_closed: true,
            page_errors: [],
            pixel_check: { ok: true, nonBgCount: 512 },
            minigame_frame_diff: {
              ok: true,
              differingPixels: 180,
              readyNonZero: 512,
              inputChangedNonZero: 512,
              width: 64,
              height: 64,
            },
            console_text: [
              "MINIGAME_READY_OK",
              "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0",
              "MINIGAME_PIXEL_READBACK=bg:0x00000000,player:0x00000000,changed:0",
              "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1",
              "MINIGAME_INPUT_CHANGED_FRAME_OK",
              "MINIGAME_EXIT_OK",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const passWithDiffRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--self-test-eval", passWithDiffJson, "--profile", "d3d11-minigame"],
      { encoding: "utf8" },
    );
    assert.equal(passWithDiffRes.status, 0, passWithDiffRes.stderr);
    const passWithDiffSummary = JSON.parse(passWithDiffRes.stdout);
    assert.equal(passWithDiffSummary.ok, true);
    assert.equal(passWithDiffSummary.readback_nonzero, false);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py surfaces gpu_status, gpu_trace_lines, minigame_diff, and gpu_errors in ACCEPTANCE_TABLE", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

lines = mod.extract_gpu_trace_lines("ok\\n[fex-gpu-trace] draw 1\\n[fex-gpu-trace] present sc=1\\n")
assert lines == ["[fex-gpu-trace] draw 1", "[fex-gpu-trace] present sc=1"], lines

tbl = mod.format_acceptance_table({
    "ok": True,
    "mode": "accept",
    "profile": "d3d11-minigame",
    "expect_negative": None,
    "negative_matched": False,
    "rounds_count": 1,
    "gpu_presents": 4,
    "failures": [],
    "minigame_frame_diff": {"ok": True, "differingPixels": 240},
    "gpu_errors": ["[fex-gpu-error] e1", "[fex-gpu-error] e2"],
    "rounds": [],
})
assert "minigame_diff=240" in tbl, tbl
assert "gpu_errors=2" in tbl, tbl
px_samples = mod.extract_gpu_present_pixel_samples('[fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":512,"centerRgba":[16,32,64,255]}\\n')
assert len(px_samples) == 1 and px_samples[0]["nonZero"] == 512, px_samples
app_c, exp_c = mod.count_startup_split_samples("[EXPLORER] [fex-sample] a\\n[APP] [fex-sample] b\\n[APP] [fex-sample] c\\n")
assert app_c == 2 and exp_c == 1, (app_c, exp_c)
print("W254_TABLE_FIELDS_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /W254_TABLE_FIELDS_OK/);
});

test("run-chrome-dxvk-acceptance.py --chrome-tmp-dir / TMPDIR resolution and explorer_stages payload fallback", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w314-chrome-tmp-"));
  try {
    const customTmp = path.join(dir, "custom-chrome-tmp");
    const envTmp = path.join(dir, "env-tmpdir");
    const py = `
import importlib.util, os, tempfile
from pathlib import Path
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

parser = mod.build_parser()
args_default = parser.parse_args([])
assert args_default.chrome_tmp_dir is None
args_custom = parser.parse_args(["--chrome-tmp-dir", ${JSON.stringify(customTmp)}])
assert args_custom.chrome_tmp_dir == Path(${JSON.stringify(customTmp)})

resolved_custom = mod.resolve_chrome_tmp_dir(args_custom.chrome_tmp_dir)
assert resolved_custom == Path(${JSON.stringify(customTmp)}).resolve() and resolved_custom.is_dir()

old_tmpdir = os.environ.get("TMPDIR")
try:
    os.environ["TMPDIR"] = ${JSON.stringify(envTmp)}
    resolved_env = mod.resolve_chrome_tmp_dir(None)
    assert resolved_env == Path(${JSON.stringify(envTmp)}).resolve() and resolved_env.is_dir()
    mod.check_temp_disk_headroom(min_mib=1, path=resolved_env)
    os.environ.pop("TMPDIR", None)
    assert mod.resolve_chrome_tmp_dir(None) == Path(tempfile.gettempdir())
finally:
    if old_tmpdir is not None:
        os.environ["TMPDIR"] = old_tmpdir
    else:
        os.environ.pop("TMPDIR", None)

es = mod.extract_explorer_stages("", payload={"explorer_stages": {"launch": 5, "ready": 1200}})
assert es == {"launch": 5, "ready": 1200}, es
print("W314_CHROME_TMP_DIR_OK")
`;
    const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
    assert.match(out, /W314_CHROME_TMP_DIR_OK/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("run-chrome-dxvk-acceptance.py run_chrome_live initializes tail_text before try block", () => {
  const src = fs.readFileSync(ACCEPTANCE_PY, "utf8");
  const fnStart = src.indexOf("def run_chrome_live(");
  assert.notEqual(fnStart, -1);
  const fnBody = src.slice(fnStart);
  const tailInitIdx = fnBody.indexOf('tail_text = ""');
  const tryIdx = fnBody.indexOf("    try:\n");
  assert.notEqual(tailInitIdx, -1, "tail_text = \"\" must be initialized in run_chrome_live");
  assert.notEqual(tryIdx, -1, "try: block must exist in run_chrome_live");
  assert.ok(tailInitIdx < tryIdx, "tail_text = \"\" must precede try: so early Chrome exit avoids UnboundLocalError");
});

test("run-chrome-dxvk-acceptance.py run_chrome_live initializes rounds_data/gpu_trace_lines before try and logs CHROME_TMP_DIR for /dev/shm", () => {
  const src = fs.readFileSync(ACCEPTANCE_PY, "utf8");
  const fnStart = src.indexOf("def run_chrome_live(");
  assert.notEqual(fnStart, -1);
  const fnBody = src.slice(fnStart);
  const tryIdx = fnBody.indexOf("    try:\n");
  assert.notEqual(tryIdx, -1);
  const roundsInitIdx = fnBody.indexOf("rounds_data: list[dict[str, Any]] = []");
  const gpuTraceInitIdx = fnBody.indexOf("gpu_trace_lines: list[str] = []");
  assert.notEqual(roundsInitIdx, -1);
  assert.notEqual(gpuTraceInitIdx, -1);
  assert.ok(roundsInitIdx < tryIdx, "rounds_data must be initialized before try:");
  assert.ok(gpuTraceInitIdx < tryIdx, "gpu_trace_lines must be initialized before try:");
  assert.equal(
    fnBody.indexOf("gpu_trace_lines: list[str] = []", tryIdx),
    -1,
    "gpu_trace_lines should not be re-initialized inside try:",
  );

  const py = `
import importlib.util
from pathlib import Path

spec = importlib.util.spec_from_file_location("run_accept_w317", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

shm = Path("/dev/shm")
if shm.is_dir():
    resolved = mod.resolve_chrome_tmp_dir(shm)
    assert resolved == shm.resolve(), resolved
    mod.check_temp_disk_headroom(min_mib=1, path=resolved)
print("W317_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /W317_OK/);
  if (fs.existsSync("/dev/shm")) {
    assert.match(out, /CHROME_TMP_DIR: \/dev\/shm free_mib=\d+\.\d+/);
  }
});

test("run-chrome-dxvk-acceptance.py polishes wineserver_ready_ms payload fallback, explorer_display_settings_ms, and packed_rebuilds", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("run_accept_w320", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

ok, failures, summary = mod.evaluate_acceptance(
    {
        "result": "PASS",
        "app_exit": 0,
        "page_errors": [],
        "wineserver_ready_ms": 512,
        "explorer_stages": {
            "round1": {"launch": 5, "first_trace": 40005, "desktop_create": 40015, "display_settings": 88015, "ready": 100000},
            "round2": {"launch": 4, "first_trace": 30004, "desktop_create": 30010, "display_settings": 70010, "ready": 80000},
        },
        "codeCacheStats": [{"hostHydrateStats": {"packedRebuilds": 2}}],
        "console_text": "STARTUP_SPLIT_OK noop_ms=40000 win_ms=100000\\n",
    },
    required_markers=["STARTUP_SPLIT_OK"],
    require_gpu_presents=0,
    mode="accept",
    profile="startup-split",
)
assert ok, failures
assert summary["wineserver_ready_ms"] == 512, summary
tbl = mod.format_acceptance_table(summary)
assert "wineserver_ready_ms=512" in tbl, tbl
assert "explorer_display_settings_ms=88015->70010" in tbl, tbl
assert "packed_rebuilds=2" in tbl, tbl
print("W320_POLISH_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /W320_POLISH_OK/);
});

test("run-chrome-dxvk-acceptance.py run_chrome_live finally cleans up user_data_dir with chmod retry and closes server socket", () => {
  const src = fs.readFileSync(ACCEPTANCE_PY, "utf8");
  const fnStart = src.indexOf("def run_chrome_live(");
  assert.notEqual(fnStart, -1);
  const fnBody = src.slice(fnStart);
  assert.match(fnBody, /shutil\.rmtree\(user_data_dir, onerror=_chmod_retry\)/);
  assert.match(fnBody, /server\.shutdown\(\)[\s\S]*?finally:\s*server\.server_close\(\)/);
  assert.match(fnBody, /flush_stage_lines_to_log\(log_f, console_lines, tail_text, rounds_data\)[\s\S]*?finally:\s*log_f\.close\(\)/);
});

test("run-chrome-dxvk-acceptance.py --custom-poke-seconds dispatches generic CDP poke with cooldown and max 2 attempts", () => {
  const py = `
import importlib.util
spec = importlib.util.spec_from_file_location("run_accept_w374", ${JSON.stringify(ACCEPTANCE_PY)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

parser = mod.build_parser()
assert parser.parse_args([]).custom_poke_seconds == 0
assert parser.parse_args(["--custom-poke-seconds", "300"]).custom_poke_seconds == 300

seq = mod.build_custom_poke_cdp_sequence({"x": 10.0, "y": 20.0, "width": 640.0, "height": 480.0})
assert seq[0][0] == "Input.dispatchMouseEvent" and seq[1][1]["type"] == "mousePressed"
assert any(m == "Input.dispatchKeyEvent" and p.get("code") == "Escape" for m, p in seq)
assert any(m == "Input.dispatchKeyEvent" and p.get("code") == "Space" for m, p in seq)
assert any(m == "Input.dispatchKeyEvent" and p.get("code") == "Enter" for m, p in seq)

sent = []
class FakeCDP:
    def send(self, m, p):
        sent.append((m, p))
class FakeLoc:
    def bounding_box(self):
        return {"x": 0.0, "y": 0.0, "width": 640.0, "height": 480.0}
class FakePage:
    def locator(self, sel):
        return FakeLoc()
    def evaluate(self, js):
        if "#fex-display" in js:
            return {"ready": True, "selector": "#fex-display"}
        return {"pushCount": 9}

c, ts = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=0, elapsed_s=400.0,
    poke_count=0, last_poke_ts=0.0, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 100.0,
)
assert (c, len(sent)) == (0, 0)

c, ts = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=300, elapsed_s=299.0,
    poke_count=0, last_poke_ts=0.0, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 100.0,
)
assert (c, len(sent)) == (0, 0)

c, ts = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=300, elapsed_s=300.0,
    poke_count=0, last_poke_ts=0.0, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 100.0,
)
assert c == 1 and ts == 100.0 and len(sent) == len(seq)

# Cooldown < 20s skips
c2, ts2 = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=300, elapsed_s=310.0,
    poke_count=c, last_poke_ts=ts, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 110.0,
)
assert c2 == 1 and len(sent) == len(seq)

# After cooldown >= 20s fires 2nd and caps at 2
c3, ts3 = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=300, elapsed_s=325.0,
    poke_count=c2, last_poke_ts=ts2, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 125.0,
)
assert c3 == 2 and len(sent) == 2 * len(seq)
c4, ts4 = mod.maybe_dispatch_custom_poke(
    profile="custom-app", custom_poke_seconds=300, elapsed_s=350.0,
    poke_count=c3, last_poke_ts=ts3, cdp_session=FakeCDP(), page=FakePage(), now_fn=lambda: 150.0,
)
assert c4 == 2 and len(sent) == 2 * len(seq)
print("W374_CUSTOM_POKE_OK")
`;
  const out = execFileSync("python3", ["-c", py], { encoding: "utf8" });
  assert.match(out, /W374_CUSTOM_POKE_OK/);
});
