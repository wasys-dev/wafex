// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-d3d11-triangle.py");
const FIXTURE_C = path.join(REPO_ROOT, "test", "fixtures", "d3d11-triangle-win64.c");

test("build-d3d11-triangle.py --dry-run emits consistent noDraw and holdMs manifests without writing .exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-tri-dry-"));
  try {
    const drawExe = path.join(tmpDir, "d3d11-triangle.exe");
    const drawMf = path.join(tmpDir, "draw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", drawExe, "--dry-run", "--manifest-out", drawMf],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(drawExe), false);
    const mfDraw = JSON.parse(fs.readFileSync(drawMf, "utf8"));
    assert.equal(mfDraw.format, "PE32+");
    assert.equal(mfDraw.machine, "AMD64");
    assert.equal(mfDraw.dryRun, true);
    assert.equal(mfDraw.noDraw, false);
    assert.equal(mfDraw.holdMs, 0);
    assert.deepEqual(mfDraw.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0 });
    assert.deepEqual(mfDraw.clearRgb, [16, 32, 64]);
    assert.equal(mfDraw.vertices.length, 3);

    const noDrawExe = path.join(tmpDir, "d3d11-triangle-nodraw.exe");
    const noDrawMf = path.join(tmpDir, "nodraw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", noDrawExe, "--no-draw", "--hold-ms", "250", "--dry-run", "--manifest-out", noDrawMf],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(noDrawExe), false);
    const mfNoDraw = JSON.parse(fs.readFileSync(noDrawMf, "utf8"));
    assert.equal(mfNoDraw.dryRun, true);
    assert.equal(mfNoDraw.noDraw, true);
    assert.equal(mfNoDraw.holdMs, 250);
    assert.deepEqual(mfNoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 250 });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--hold-ms", "-1", "--dry-run"], {
        stdio: "pipe",
      });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("d3d11-triangle-win64.c gates Draw(3, 0) with D3D11_NO_DRAW and Sleep with D3D11_HOLD_MS", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  assert.match(src, /#ifndef D3D11_NO_DRAW/);
  assert.match(src, /#if !D3D11_NO_DRAW[\s\S]*?Draw\(ctx,\s*3,\s*0\)/);
  assert.match(src, /#ifndef D3D11_HOLD_MS/);
  assert.match(src, /#if D3D11_HOLD_MS > 0[\s\S]*?Sleep\(\(DWORD\)D3D11_HOLD_MS\)/);
  assert.match(src, /TerminateProcess\(GetCurrentProcess\(\),\s*0\)/);
});
