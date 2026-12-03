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
    assert.equal(mfDraw.subsystem, "WINDOWS_CUI");
    assert.equal(mfDraw.entryPoint, "mainCRTStartup");
    assert.equal(mfDraw.dryRun, true);
    assert.equal(mfDraw.noDraw, false);
    assert.equal(mfDraw.holdMs, 0);
    assert.deepEqual(mfDraw.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0 });
    assert.deepEqual(mfDraw.clearRgb, [16, 32, 64]);
    assert.deepEqual(mfDraw.vertices, [
      [0.0, 0.6875, 1.0, 0.0, 0.0, 1.0],
      [0.6875, -0.6875, 0.0, 1.0, 0.0, 1.0],
      [-0.6875, -0.6875, 0.0, 0.0, 1.0, 1.0],
    ]);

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
  assert.match(src, /0x90000000u,\s*\/\*\s*WS_POPUP \| WS_VISIBLE\s*\*\/\s*\n\s*0,\s*0,\s*256,\s*256/);
  assert.match(src, /#ifndef D3D11_NO_DRAW/);
  assert.match(src, /#if !D3D11_NO_DRAW[\s\S]*?Draw\(ctx,\s*3,\s*0\)/);
  assert.match(src, /#ifndef D3D11_HOLD_MS/);
  assert.match(src, /#if D3D11_HOLD_MS > 0[\s\S]*?Sleep\(\(DWORD\)D3D11_HOLD_MS\)/);
  assert.match(src, /TerminateProcess\(GetCurrentProcess\(\),\s*0\)/);
});

test("d3d11-triangle-win64.c COM vtables declare exact D3D11/DXGI slot indices", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  const parseVtblFields = (name) => {
    const m = src.match(new RegExp(`typedef struct ${name}\\s*\\{([\\s\\S]*?)\\}\\s*${name};`));
    assert.ok(m, `missing ${name}`);
    return m[1]
      .split("\n")
      .map((l) => l.trim())
      .filter((l) => l && !l.startsWith("/*"));
  };

  const swapChain = parseVtblFields("IDXGISwapChainVtbl");
  assert.match(swapChain[8], /\(\*Present\)/);
  assert.match(swapChain[9], /\(\*GetBuffer\)/);

  const device = parseVtblFields("ID3D11DeviceVtbl");
  assert.match(device[3], /\(\*CreateBuffer\)/);
  assert.match(device[9], /\(\*CreateRenderTargetView\)/);
  assert.match(device[11], /\(\*CreateInputLayout\)/);
  assert.match(device[12], /\(\*CreateVertexShader\)/);
  assert.match(device[15], /\(\*CreatePixelShader\)/);

  const ctx = parseVtblFields("ID3D11DeviceContextVtbl");
  assert.match(ctx[9], /\(\*PSSetShader\)/);
  assert.match(ctx[11], /\(\*VSSetShader\)/);
  assert.match(ctx[13], /\(\*Draw\)/);
  assert.match(ctx[17], /\(\*IASetInputLayout\)/);
  assert.match(ctx[18], /\(\*IASetVertexBuffers\)/);
  assert.match(ctx[24], /\(\*IASetPrimitiveTopology\)/);
  assert.match(ctx[33], /\(\*OMSetRenderTargets\)/);
  assert.match(ctx[44], /\(\*RSSetViewports\)/);
  assert.match(ctx[50], /\(\*ClearRenderTargetView\)/);
});

test("build-d3d11-triangle.py rejects --output == --manifest-out collisions and directory targets", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-tri-err-"));
  try {
    const collidePath = path.join(tmpDir, "collide.exe");

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [BUILD_SCRIPT, "--output", collidePath, "--manifest-out", collidePath],
          { stdio: "pipe" },
        );
      },
      (err) => /--manifest-out must differ from --output/.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(collidePath), false);

    assert.throws(
      () => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", tmpDir], { stdio: "pipe" });
      },
      (err) => /--output must not be a directory/.test(String(err.stderr)),
    );

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [BUILD_SCRIPT, "--output", collidePath, "--manifest-out", tmpDir, "--dry-run"],
          { stdio: "pipe" },
        );
      },
      (err) => /--manifest-out must not be a directory/.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
