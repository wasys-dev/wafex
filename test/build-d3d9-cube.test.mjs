// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-d3d9-cube.py");
const FIXTURE_C = path.join(REPO_ROOT, "test", "fixtures", "d3d9-cube-win64.c");

function assertValidPe32Plus(exePath, expectedSubsystem = 3) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  assert.equal(bytes.readUInt16LE(peOff + 4), 0x8664); // AMD64
  assert.equal(bytes.readUInt16LE(peOff + 24), 0x20b); // PE32+
  assert.equal(bytes.readUInt16LE(peOff + 24 + 68), expectedSubsystem);
  const dllCharacteristics = bytes.readUInt16LE(peOff + 24 + 70);
  assert.ok((dllCharacteristics & 0x0040) !== 0, "expected IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE");
  assert.ok((dllCharacteristics & 0x0100) !== 0, "expected IMAGE_DLLCHARACTERISTICS_NX_COMPAT");
}

test("build-d3d9-cube.py --dry-run emits consistent manifests and rejects invalid options", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-cube-dry-"));
  try {
    const exePath = path.join(tmpDir, "d3d9_cube.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", exePath, "--size", "320", "--dry-run", "--manifest-out", mfPath],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(exePath), false);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.format, "PE32+");
    assert.equal(mf.machine, "AMD64");
    assert.equal(mf.depthFormat, "D3DFMT_D24S8");
    assert.deepEqual(mf.windowSize, [320, 320]);
    assert.equal(mf.dynamicVb, false);
    assert.deepEqual(mf.defines, { D3D9_NO_DRAW: 0, D3D9_HOLD_MS: 0, D3D9_WINDOW_SIZE: 320, D3D9_DYNAMIC_VB: 0 });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "-1", "--dry-run"], { stdio: "pipe" });
    });
    assert.throws(
      () => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "4294967296", "--dry-run"], {
          stdio: "pipe",
        });
      },
      (err) => /4294967295/.test(String(err.stderr)),
    );
    for (const badSize of ["32", "8192"]) {
      assert.throws(() => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--size", badSize, "--dry-run"], { stdio: "pipe" });
      });
    }
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", exePath], { stdio: "pipe" });
    });
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", tmpDir, "--dry-run"], { stdio: "pipe" });
    });
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", tmpDir], { stdio: "pipe" });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("d3d9-cube-win64.c declares D3D9_NO_DRAW guard, D3DFMT_D24S8, and DX9_CUBE_* markers", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  assert.match(src, /0x90000000u,\s*\/\*\s*WS_POPUP \| WS_VISIBLE\s*\*\/\s*\n\s*0,\s*0,\s*D3D9_WINDOW_SIZE,\s*D3D9_WINDOW_SIZE/);
  assert.match(src, /#ifndef D3D9_NO_DRAW/);
  assert.match(src, /#if !D3D9_NO_DRAW[\s\S]*?DrawIndexedPrimitive\(dev,/);
  assert.match(src, /AutoDepthStencilFormat\s*=\s*75;/);
  assert.match(src, /SetRenderState\(dev,\s*7\s*\/\*[^*]*D3DRS_ZENABLE[^*]*\*\/,\s*1\)/);
  assert.match(src, /SetTexture\(dev,\s*0,\s*tex\)/);
  for (const marker of [
    "DX9_CUBE_CREATEWIN_OK",
    "DX9_CUBE_CREATE9_OK",
    "DX9_CUBE_DEVICE_OK",
    "DX9_CUBE_RESOURCES_OK",
    "DX9_CUBE_FRAME0_OK",
    "DX9_CUBE_FRAMES_OK",
  ]) {
    assert.ok(src.includes(marker), `missing marker ${marker}`);
  }
});

test("build-d3d9-cube.py compiles positive and --no-draw Win64 PE32+ executables", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-cube-build-"));
  try {
    const posExe = path.join(tmpDir, "d3d9_cube.exe");
    const posMf = path.join(tmpDir, "pos.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", posExe, "--manifest-out", posMf], { stdio: "pipe" });
    assertValidPe32Plus(posExe);
    const mfPos = JSON.parse(fs.readFileSync(posMf, "utf8"));
    assert.equal(mfPos.noDraw, false);
    assert.ok(mfPos.sizeBytes > 0);

    const negExe = path.join(tmpDir, "d3d9_cube_nodraw.exe");
    const negMf = path.join(tmpDir, "neg.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", negExe, "--no-draw", "--hold-ms", "50", "--manifest-out", negMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(negExe);
    const mfNeg = JSON.parse(fs.readFileSync(negMf, "utf8"));
    assert.equal(mfNeg.noDraw, true);
    assert.equal(mfNeg.holdMs, 50);
    assert.deepEqual(mfNeg.defines, { D3D9_NO_DRAW: 1, D3D9_HOLD_MS: 50, D3D9_WINDOW_SIZE: 256, D3D9_DYNAMIC_VB: 0 });
    assert.notEqual(mfPos.sha256, mfNeg.sha256);

    const dynExe = path.join(tmpDir, "d3d9_cube_dynvb.exe");
    const dynMf = path.join(tmpDir, "dyn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dynExe, "--dynamic-vb", "--manifest-out", dynMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(dynExe);
    const mfDyn = JSON.parse(fs.readFileSync(dynMf, "utf8"));
    assert.equal(mfDyn.dynamicVb, true);
    assert.deepEqual(mfDyn.defines, { D3D9_NO_DRAW: 0, D3D9_HOLD_MS: 0, D3D9_WINDOW_SIZE: 256, D3D9_DYNAMIC_VB: 1 });
    assert.notEqual(mfPos.sha256, mfDyn.sha256);

    const dynNoDrawExe = path.join(tmpDir, "d3d9_cube_dynvb_nodraw.exe");
    const dynNoDrawMf = path.join(tmpDir, "dyn_nodraw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dynNoDrawExe, "--dynamic-vb", "--no-draw", "--manifest-out", dynNoDrawMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(dynNoDrawExe);
    const mfDynNoDraw = JSON.parse(fs.readFileSync(dynNoDrawMf, "utf8"));
    assert.equal(mfDynNoDraw.dynamicVb, true);
    assert.equal(mfDynNoDraw.noDraw, true);
    assert.deepEqual(mfDynNoDraw.defines, { D3D9_NO_DRAW: 1, D3D9_HOLD_MS: 0, D3D9_WINDOW_SIZE: 256, D3D9_DYNAMIC_VB: 1 });
    assert.notEqual(mfDynNoDraw.sha256, mfDyn.sha256);
    assert.notEqual(mfDynNoDraw.sha256, mfNeg.sha256);

    const dynNoDrawExe2 = path.join(tmpDir, "d3d9_cube_dynvb_nodraw_2.exe");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dynNoDrawExe2, "--dynamic-vb", "--no-draw"],
      { stdio: "pipe" },
    );
    assert.equal(
      fs.readFileSync(dynNoDrawExe).equals(fs.readFileSync(dynNoDrawExe2)),
      true,
      "consecutive --dynamic-vb --no-draw builds should be byte-for-byte deterministic",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d9-cube.py consecutive --dynamic-vb and --dynamic-vb --no-draw --hold-ms 2000 builds have deterministic sha256", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-cube-det-"));
  try {
    const combos = [
      { name: "dyn", flags: ["--dynamic-vb"], noDraw: false, holdMs: 0 },
      { name: "dyn_nodraw_2000", flags: ["--dynamic-vb", "--no-draw", "--hold-ms", "2000"], noDraw: true, holdMs: 2000 },
    ];
    const seen = new Set();
    for (const combo of combos) {
      const exeA = path.join(tmpDir, `${combo.name}_a.exe`);
      const exeB = path.join(tmpDir, `${combo.name}_b.exe`);
      const mfA = path.join(tmpDir, `${combo.name}_a.json`);
      const mfB = path.join(tmpDir, `${combo.name}_b.json`);
      execFileSync("python3", [BUILD_SCRIPT, "--output", exeA, ...combo.flags, "--manifest-out", mfA], { stdio: "pipe" });
      execFileSync("python3", [BUILD_SCRIPT, "--output", exeB, ...combo.flags, "--manifest-out", mfB], { stdio: "pipe" });
      assertValidPe32Plus(exeA);
      assert.equal(fs.readFileSync(exeA).equals(fs.readFileSync(exeB)), true);
      const a = JSON.parse(fs.readFileSync(mfA, "utf8"));
      const b = JSON.parse(fs.readFileSync(mfB, "utf8"));
      assert.equal(a.dynamicVb, true);
      assert.equal(a.noDraw, combo.noDraw);
      assert.equal(a.holdMs, combo.holdMs);
      assert.equal(a.sha256, b.sha256);
      assert.equal(seen.has(a.sha256), false);
      seen.add(a.sha256);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d9-cube.py --subsystem windows builds WINDOWS_GUI PE32+ (subsystem 2) and defaults to console (3)", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-cube-sub-"));
  try {
    const readSubsystem = (exePath) => {
      const buf = fs.readFileSync(exePath);
      const peOff = buf.readUInt32LE(0x3c);
      return buf.readUInt16LE(peOff + 92);
    };

    const cuiExe = path.join(tmpDir, "d3d9_cube_cui.exe");
    const cuiMf = path.join(tmpDir, "cui.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", cuiExe, "--manifest-out", cuiMf], { stdio: "pipe" });
    assertValidPe32Plus(cuiExe);
    assert.equal(readSubsystem(cuiExe), 3);
    assert.equal(JSON.parse(fs.readFileSync(cuiMf, "utf8")).subsystem, "WINDOWS_CUI");

    const guiExe = path.join(tmpDir, "d3d9_cube_gui.exe");
    const guiMf = path.join(tmpDir, "gui.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", guiExe, "--subsystem", "windows", "--manifest-out", guiMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(guiExe, 2);
    assert.equal(readSubsystem(guiExe), 2);
    assert.equal(JSON.parse(fs.readFileSync(guiMf, "utf8")).subsystem, "WINDOWS_GUI");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
