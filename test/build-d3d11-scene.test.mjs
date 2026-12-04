// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-d3d11-scene.py");
const FIXTURE_C = path.join(REPO_ROOT, "test", "fixtures", "d3d11-scene-win64.c");

function assertValidPe32Plus(exePath, expectedSubsystem = 3) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  assert.equal(bytes.readUInt16LE(peOff + 4), 0x8664); // AMD64
  assert.equal(bytes.readUInt16LE(peOff + 24), 0x20b); // PE32+
  assert.equal(bytes.readUInt16LE(peOff + 24 + 68), expectedSubsystem); // WINDOWS_CUI=3, WINDOWS_GUI=2
}

test("build-d3d11-scene.py --dry-run emits manifest and rejects invalid options", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-scene-dry-"));
  try {
    const exePath = path.join(tmpDir, "d3d11_scene.exe");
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
    assert.deepEqual(mf.windowSize, [320, 320]);
    assert.equal(mf.dynamicVb, false);
    assert.equal(mf.useBcn, false);
    assert.equal(mf.useBc3, false);
    assert.equal(mf.textureFormat, "DXGI_FORMAT_R8G8B8A8_UNORM");
    assert.deepEqual(mf.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 320, D3D11_DYNAMIC_VB: 0, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0 });
    assert.deepEqual(mf.rttSize, [64, 64]);
    assert.deepEqual(mf.features, ["rtt", "directional-light", "alpha-blend", "depth-buffer", "multi-draw"]);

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
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--size", "32", "--dry-run"], { stdio: "pipe" });
    });
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", exePath], { stdio: "pipe" });
    });
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--bcn", "--bc3", "--dry-run"], { stdio: "pipe" });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("d3d11-scene-win64.c declares BlendState, RTT, directional light, and DX11_SCENE_* markers", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  assert.match(src, /CreateBlendState/);
  assert.match(src, /OMSetBlendState/);
  assert.match(src, /0x20u \| 0x08u/);
  assert.match(src, /1\.0f \/ 0\.7f/);
  assert.match(src, /max\(dot\(.*?\),\s*0\.75\)/);
  for (const marker of [
    "DX11_SCENE_CREATEWIN_OK",
    "DX11_SCENE_DEVICE_OK",
    "DX11_SCENE_SWAPCHAIN_OK",
    "DX11_SCENE_RESOURCES_OK",
    "DX11_SCENE_SHADERS_OK",
    "DX11_SCENE_FRAME0_OK",
    "DX11_SCENE_FRAMES_OK",
  ]) {
    assert.ok(src.includes(marker), `missing marker ${marker}`);
  }
});

test("build-d3d11-scene.py compiles positive and --no-draw Win64 PE32+ executables", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-scene-build-"));
  try {
    const posExe = path.join(tmpDir, "d3d11_scene.exe");
    const posMf = path.join(tmpDir, "pos.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", posExe, "--manifest-out", posMf], { stdio: "pipe" });
    assertValidPe32Plus(posExe);
    const mfPos = JSON.parse(fs.readFileSync(posMf, "utf8"));
    assert.equal(mfPos.noDraw, false);
    assert.ok(mfPos.sizeBytes > 0);

    const negExe = path.join(tmpDir, "d3d11_scene_nodraw.exe");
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
    assert.deepEqual(mfNeg.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 50, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 0, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0 });
    assert.notEqual(mfPos.sha256, mfNeg.sha256);

    const dynExe = path.join(tmpDir, "d3d11_scene_dynvb.exe");
    const dynMf = path.join(tmpDir, "dyn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dynExe, "--dynamic-vb", "--manifest-out", dynMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(dynExe);
    const mfDyn = JSON.parse(fs.readFileSync(dynMf, "utf8"));
    assert.equal(mfDyn.dynamicVb, true);
    assert.deepEqual(mfDyn.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 1, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0 });
    assert.notEqual(mfPos.sha256, mfDyn.sha256);

    const dynNoDrawExe = path.join(tmpDir, "d3d11_scene_dynvb_nodraw.exe");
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
    assert.deepEqual(mfDynNoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 1, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0 });
    assert.notEqual(mfDynNoDraw.sha256, mfDyn.sha256);
    assert.notEqual(mfDynNoDraw.sha256, mfNeg.sha256);

    const bcnExe = path.join(tmpDir, "d3d11_scene_bcn.exe");
    const bcnMf = path.join(tmpDir, "bcn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bcnExe, "--bcn", "--manifest-out", bcnMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bcnExe);
    const mfBcn = JSON.parse(fs.readFileSync(bcnMf, "utf8"));
    assert.equal(mfBcn.useBcn, true);
    assert.equal(mfBcn.useBc3, false);
    assert.equal(mfBcn.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.deepEqual(mfBcn.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 0, D3D11_USE_BCN: 1, D3D11_USE_BC3: 0 });
    assert.notEqual(mfBcn.sha256, mfPos.sha256);

    const bc3Exe = path.join(tmpDir, "d3d11_scene_bc3.exe");
    const bc3Mf = path.join(tmpDir, "bc3.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bc3Exe, "--bc3", "--dynamic-vb", "--manifest-out", bc3Mf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bc3Exe);
    const mfBc3 = JSON.parse(fs.readFileSync(bc3Mf, "utf8"));
    assert.equal(mfBc3.useBcn, false);
    assert.equal(mfBc3.useBc3, true);
    assert.equal(mfBc3.dynamicVb, true);
    assert.equal(mfBc3.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.deepEqual(mfBc3.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 1, D3D11_USE_BCN: 0, D3D11_USE_BC3: 1 });
    assert.notEqual(mfBc3.sha256, mfBcn.sha256);

    const bcnNoDrawExe = path.join(tmpDir, "d3d11_scene_bcn_nodraw.exe");
    const bcnNoDrawMf = path.join(tmpDir, "bcn_nodraw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bcnNoDrawExe, "--bcn", "--no-draw", "--manifest-out", bcnNoDrawMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bcnNoDrawExe);
    const mfBcnNoDraw = JSON.parse(fs.readFileSync(bcnNoDrawMf, "utf8"));
    assert.equal(mfBcnNoDraw.noDraw, true);
    assert.equal(mfBcnNoDraw.useBcn, true);
    assert.equal(mfBcnNoDraw.useBc3, false);
    assert.equal(mfBcnNoDraw.dynamicVb, false);
    assert.equal(mfBcnNoDraw.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.deepEqual(mfBcnNoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 0, D3D11_USE_BCN: 1, D3D11_USE_BC3: 0 });
    assert.notEqual(mfBcnNoDraw.sha256, mfBcn.sha256);

    const bc3DynNoDrawExe = path.join(tmpDir, "d3d11_scene_bc3_dyn_nodraw.exe");
    const bc3DynNoDrawMf = path.join(tmpDir, "bc3_dyn_nodraw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bc3DynNoDrawExe, "--bc3", "--dynamic-vb", "--no-draw", "--manifest-out", bc3DynNoDrawMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bc3DynNoDrawExe);
    const mfBc3DynNoDraw = JSON.parse(fs.readFileSync(bc3DynNoDrawMf, "utf8"));
    assert.equal(mfBc3DynNoDraw.noDraw, true);
    assert.equal(mfBc3DynNoDraw.useBcn, false);
    assert.equal(mfBc3DynNoDraw.useBc3, true);
    assert.equal(mfBc3DynNoDraw.dynamicVb, true);
    assert.equal(mfBc3DynNoDraw.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.deepEqual(mfBc3DynNoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_DYNAMIC_VB: 1, D3D11_USE_BCN: 0, D3D11_USE_BC3: 1 });
    assert.notEqual(mfBc3DynNoDraw.sha256, mfBc3.sha256);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d11-scene.py consecutive --bcn and --bc3 --dynamic-vb builds are deterministic with distinct sha256 per combo", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-scene-det-"));
  try {
    const combos = [
      { name: "bcn", flags: ["--bcn"], tex: "DXGI_FORMAT_BC1_UNORM" },
      { name: "bcn_hold2000", flags: ["--bcn", "--hold-ms", "2000"], tex: "DXGI_FORMAT_BC1_UNORM", holdMs: 2000 },
      { name: "bcn_dyn", flags: ["--bcn", "--dynamic-vb"], tex: "DXGI_FORMAT_BC1_UNORM" },
      { name: "bc3", flags: ["--bc3"], tex: "DXGI_FORMAT_BC3_UNORM" },
      { name: "bc3_dyn", flags: ["--bc3", "--dynamic-vb"], tex: "DXGI_FORMAT_BC3_UNORM" },
      { name: "bc3_dyn_hold2000", flags: ["--bc3", "--dynamic-vb", "--hold-ms", "2000"], tex: "DXGI_FORMAT_BC3_UNORM", holdMs: 2000 },
      { name: "bcn_nodraw", flags: ["--bcn", "--no-draw"], tex: "DXGI_FORMAT_BC1_UNORM" },
      { name: "bc3_dyn_nodraw", flags: ["--bc3", "--dynamic-vb", "--no-draw"], tex: "DXGI_FORMAT_BC3_UNORM" },
    ];
    const seenHashes = new Set();
    for (const combo of combos) {
      const exeA = path.join(tmpDir, `${combo.name}_a.exe`);
      const exeB = path.join(tmpDir, `${combo.name}_b.exe`);
      const mfA = path.join(tmpDir, `${combo.name}_a.json`);
      const mfB = path.join(tmpDir, `${combo.name}_b.json`);
      execFileSync("python3", [BUILD_SCRIPT, "--output", exeA, ...combo.flags, "--manifest-out", mfA], { stdio: "pipe" });
      execFileSync("python3", [BUILD_SCRIPT, "--output", exeB, ...combo.flags, "--manifest-out", mfB], { stdio: "pipe" });
      assertValidPe32Plus(exeA);
      assert.equal(
        fs.readFileSync(exeA).equals(fs.readFileSync(exeB)),
        true,
        `consecutive ${combo.name} builds should be byte-for-byte deterministic`,
      );
      const a = JSON.parse(fs.readFileSync(mfA, "utf8"));
      const b = JSON.parse(fs.readFileSync(mfB, "utf8"));
      assert.equal(a.textureFormat, combo.tex);
      assert.equal(a.holdMs, combo.holdMs ?? 0);
      assert.equal(a.defines.D3D11_HOLD_MS, combo.holdMs ?? 0);
      assert.equal(a.sha256, b.sha256);
      assert.equal(seenHashes.has(a.sha256), false, `expected distinct sha256 for ${combo.name}`);
      seenHashes.add(a.sha256);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d11-scene.py --interactive builds deterministic PE32+ with input-driven color/pose markers", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-scene-interactive-"));
  try {
    const dryExe = path.join(tmpDir, "dry.exe");
    const dryMf = path.join(tmpDir, "dry.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dryExe, "--interactive", "--interactive-wait-ms", "12000", "--dry-run", "--manifest-out", dryMf],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(dryExe), false);
    const dm = JSON.parse(fs.readFileSync(dryMf, "utf8"));
    assert.equal(dm.interactive, true);
    assert.equal(dm.interactiveWaitMs, 12000);
    assert.equal(dm.defines.D3D11_INTERACTIVE, 1);
    assert.equal(dm.defines.D3D11_INTERACTIVE_WAIT_MS, 12000);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", dryExe, "--interactive", "--interactive-wait-ms", "-1", "--dry-run"], {
        stdio: "pipe",
      });
    });

    const baseExe = path.join(tmpDir, "base.exe");
    const intExeA = path.join(tmpDir, "interactive_a.exe");
    const intExeB = path.join(tmpDir, "interactive_b.exe");
    const intMf = path.join(tmpDir, "interactive.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", baseExe], { stdio: "pipe" });
    execFileSync("python3", [BUILD_SCRIPT, "--output", intExeA, "--interactive", "--manifest-out", intMf], { stdio: "pipe" });
    execFileSync("python3", [BUILD_SCRIPT, "--output", intExeB, "--interactive"], { stdio: "pipe" });

    assertValidPe32Plus(intExeA);
    assert.equal(fs.readFileSync(intExeA).equals(fs.readFileSync(intExeB)), true);
    assert.equal(fs.readFileSync(intExeA).equals(fs.readFileSync(baseExe)), false);

    const bytes = fs.readFileSync(intExeA);
    for (const marker of [
      "DX11_SCENE_INTERACTIVE_READY",
      "DX11_SCENE_INTERACTIVE_INPUT_OK",
      "DX11_SCENE_INTERACTIVE_FAIL=timeout",
      "SetForegroundWindow",
      "SetFocus",
    ]) {
      assert.ok(bytes.includes(Buffer.from(marker, "ascii")), `expected ${marker} in interactive PE`);
    }
    const im = JSON.parse(fs.readFileSync(intMf, "utf8"));
    assert.equal(im.interactive, true);
    assert.equal(im.interactiveWaitMs, 45000);

    // Combined --interactive --bc3 --dynamic-vb build for Wave 185 live acceptance
    const comboExeA = path.join(tmpDir, "interactive_bc3_dyn_a.exe");
    const comboExeB = path.join(tmpDir, "interactive_bc3_dyn_b.exe");
    const comboMf = path.join(tmpDir, "interactive_bc3_dyn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", comboExeA, "--interactive", "--bc3", "--dynamic-vb", "--manifest-out", comboMf],
      { stdio: "pipe" },
    );
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", comboExeB, "--interactive", "--bc3", "--dynamic-vb"],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(comboExeA);
    assert.equal(fs.readFileSync(comboExeA).equals(fs.readFileSync(comboExeB)), true);
    const cm = JSON.parse(fs.readFileSync(comboMf, "utf8"));
    assert.equal(cm.interactive, true);
    assert.equal(cm.interactiveWaitMs, 45000);
    assert.equal(cm.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.equal(cm.dynamicVb, true);
    assert.equal(cm.defines.D3D11_INTERACTIVE, 1);
    assert.equal(cm.defines.D3D11_INTERACTIVE_WAIT_MS, 45000);
    assert.equal(cm.defines.D3D11_USE_BC3, 1);
    assert.equal(cm.defines.D3D11_DYNAMIC_VB, 1);
    const comboBytes = fs.readFileSync(comboExeA);
    assert.ok(comboBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_READY", "ascii")));
    assert.ok(comboBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_INPUT_OK", "ascii")));

    const sceneSrc = fs.readFileSync(path.join(REPO_ROOT, "test", "fixtures", "d3d11-scene-win64.c"), "utf8");
    assert.match(
      sceneSrc,
      /#if D3D11_INTERACTIVE\s+HWND hwnd = CreateWindowExA\(\s*0x00000008u \/\* WS_EX_TOPMOST \*\/,[\s\S]*?0, 0, 640, 480,/,
    );
    assert.match(sceneSrc, /SetForegroundWindow\(hwnd\);\s*SetFocus\(hwnd\);/);
    assert.match(sceneSrc, /PeekMessageA\(&msg,\s*NULL,\s*0,\s*0,\s*1\)/);
    assert.match(sceneSrc, /0x0104u/);
    assert.match(sceneSrc, /0x0202u/);
    assert.match(sceneSrc, /g_interactive_key_count > 0 \|\| g_interactive_click_count > 0/);
    assert.match(sceneSrc, /GetTickCount\(\) - first_move_ms\) >= 250u/);
    // Verify offscreen Render-to-Texture (RTV + SRV) Pass 1 -> Pass 2 sampling
    assert.match(sceneSrc, /rtt_desc\.BindFlags = 0x20u \| 0x08u;/);
    assert.match(sceneSrc, /CreateRenderTargetView\(dev,\s*rtt_tex,\s*NULL,\s*&rtt_rtv\)/);
    assert.match(sceneSrc, /CreateShaderResourceView\(dev,\s*rtt_tex,\s*NULL,\s*&rtt_srv\)/);
    assert.match(sceneSrc, /OMSetRenderTargets\(ctx,\s*1,\s*&rtt_rtv,\s*NULL\)/);
    assert.match(sceneSrc, /PSSetShaderResources\(ctx,\s*0,\s*1,\s*&rtt_srv\)/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d11-scene supports --subsystem windows (WINDOWS_GUI)", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-scene-gui-"));
  const guiExe = path.join(tmpDir, "scene-gui.exe");
  const guiMf = path.join(tmpDir, "scene-gui.json");
  try {
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", guiExe, "--subsystem", "windows", "--manifest-out", guiMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(guiExe, 2);
    const mf = JSON.parse(fs.readFileSync(guiMf, "utf8"));
    assert.equal(mf.subsystem, "WINDOWS_GUI");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
