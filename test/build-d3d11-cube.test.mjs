// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-d3d11-cube.py");
const FIXTURE_C = path.join(REPO_ROOT, "test", "fixtures", "d3d11-cube-win64.c");

function assertValidPe32Plus(exePath, expectedSubsystem = 3) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  const machine = bytes.readUInt16LE(peOff + 4);
  assert.equal(machine, 0x8664); // AMD64
  const optMagic = bytes.readUInt16LE(peOff + 24);
  assert.equal(optMagic, 0x20b); // PE32+
  const subsystem = bytes.readUInt16LE(peOff + 24 + 68);
  assert.equal(subsystem, expectedSubsystem);
  const dllCharacteristics = bytes.readUInt16LE(peOff + 24 + 70);
  assert.ok((dllCharacteristics & 0x0040) !== 0, "expected IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE");
  assert.ok((dllCharacteristics & 0x0100) !== 0, "expected IMAGE_DLLCHARACTERISTICS_NX_COMPAT");
}

test("build-d3d11-cube.py --dry-run emits consistent manifests and rejects invalid options", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-cube-dry-"));
  try {
    const drawExe = path.join(tmpDir, "d3d11_cube.exe");
    const drawMf = path.join(tmpDir, "draw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", drawExe, "--size", "320", "--dry-run", "--manifest-out", drawMf],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(drawExe), false);
    const mfDraw = JSON.parse(fs.readFileSync(drawMf, "utf8"));
    assert.equal(mfDraw.format, "PE32+");
    assert.equal(mfDraw.machine, "AMD64");
    assert.equal(mfDraw.entryPoint, "mainCRTStartup");
    assert.equal(mfDraw.dryRun, true);
    assert.equal(mfDraw.noDraw, false);
    assert.equal(mfDraw.vertexCount, 24);
    assert.equal(mfDraw.indexCount, 36);
    assert.deepEqual(mfDraw.windowSize, [320, 320]);
    assert.equal(mfDraw.useBcn, false);
    assert.equal(mfDraw.useBc3, false);
    assert.equal(mfDraw.dynamicVb, false);
    assert.equal(mfDraw.textureFormat, "DXGI_FORMAT_R8G8B8A8_UNORM");
    assert.deepEqual(mfDraw.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 320, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0, D3D11_DYNAMIC_VB: 0 });
    assert.deepEqual(mfDraw.textureSize, [64, 64]);
    assert.equal(mfDraw.depthFormat, "DXGI_FORMAT_D32_FLOAT");
    assert.deepEqual(mfDraw.clearRgb, [16, 32, 64]);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--hold-ms", "-1", "--dry-run"], {
        stdio: "pipe",
      });
    });
    assert.throws(
      () => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--hold-ms", "4294967296", "--dry-run"], {
          stdio: "pipe",
        });
      },
      (err) => /4294967295/.test(String(err.stderr)),
    );

    for (const badSize of ["32", "8192"]) {
      assert.throws(() => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--size", badSize, "--dry-run"], {
          stdio: "pipe",
        });
      });
    }

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--manifest-out", drawExe], {
        stdio: "pipe",
      });
    });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--manifest-out", tmpDir, "--dry-run"], {
        stdio: "pipe",
      });
    });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", tmpDir], { stdio: "pipe" });
    });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", drawExe, "--bcn", "--bc3", "--dry-run"], { stdio: "pipe" });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("d3d11-cube-win64.c declares exact COM vtable slots and D3D11_NO_DRAW / D3D11_HOLD_MS guards", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  assert.match(src, /0x90000000u,\s*\/\*\s*WS_POPUP \| WS_VISIBLE\s*\*\/\s*\n\s*0,\s*0,\s*D3D11_WINDOW_SIZE,\s*D3D11_WINDOW_SIZE/);
  assert.match(src, /samp_desc\.MaxAnisotropy\s*=\s*1;/);
  assert.match(src, /#ifndef D3D11_NO_DRAW/);
  assert.match(src, /#if !D3D11_NO_DRAW[\s\S]*?DrawIndexed\(ctx,\s*36,\s*0,\s*0\)/);
  assert.match(src, /#ifndef D3D11_HOLD_MS/);
  assert.match(src, /#if D3D11_HOLD_MS > 0[\s\S]*?Sleep\(\(DWORD\)D3D11_HOLD_MS\)/);
  assert.match(src, /#ifndef D3D11_USE_BCN/);
  assert.match(src, /DXGI_FORMAT_BC1_UNORM/);
  for (const marker of [
    "DX11_CUBE_CREATEWIN_OK",
    "DX11_CUBE_DEVICE_OK",
    "DX11_CUBE_SWAPCHAIN_OK",
    "DX11_CUBE_RESOURCES_OK",
    "DX11_CUBE_SHADERS_OK",
    "DX11_CUBE_FRAME0_OK",
    "DX11_CUBE_FRAMES_OK",
  ]) {
    assert.ok(src.includes(marker), `missing marker ${marker}`);
  }

  const parseVtblFields = (name) => {
    const m = src.match(new RegExp(`typedef struct ${name}\\s*\\{([\\s\\S]*?)\\}\\s*${name};`));
    assert.ok(m, `missing ${name}`);
    return m[1]
      .split("\n")
      .map((l) => l.trim())
      .filter((l) => l && !l.startsWith("/*"));
  };

  const device = parseVtblFields("ID3D11DeviceVtbl");
  assert.match(device[3], /\(\*CreateBuffer\)/);
  assert.match(device[5], /\(\*CreateTexture2D\)/);
  assert.match(device[7], /\(\*CreateShaderResourceView\)/);
  assert.match(device[9], /\(\*CreateRenderTargetView\)/);
  assert.match(device[10], /\(\*CreateDepthStencilView\)/);
  assert.match(device[11], /\(\*CreateInputLayout\)/);
  assert.match(device[12], /\(\*CreateVertexShader\)/);
  assert.match(device[15], /\(\*CreatePixelShader\)/);
  assert.match(device[21], /\(\*CreateDepthStencilState\)/);
  assert.match(device[23], /\(\*CreateSamplerState\)/);

  const ctx = parseVtblFields("ID3D11DeviceContextVtbl");
  assert.match(ctx[7], /\(\*VSSetConstantBuffers\)/);
  assert.match(ctx[8], /\(\*PSSetShaderResources\)/);
  assert.match(ctx[9], /\(\*PSSetShader\)/);
  assert.match(ctx[10], /\(\*PSSetSamplers\)/);
  assert.match(ctx[11], /\(\*VSSetShader\)/);
  assert.match(ctx[12], /\(\*DrawIndexed\)/);
  assert.match(ctx[19], /\(\*IASetIndexBuffer\)/);
  assert.match(ctx[33], /\(\*OMSetRenderTargets\)/);
  assert.match(ctx[36], /\(\*OMSetDepthStencilState\)/);
  assert.match(ctx[48], /\(\*UpdateSubresource\)/);
  assert.match(ctx[50], /\(\*ClearRenderTargetView\)/);
  assert.match(ctx[53], /\(\*ClearDepthStencilView\)/);
});

test("build-d3d11-cube.py compiles positive and --no-draw Win64 PE32+ executables", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-cube-build-"));
  try {
    const posExe = path.join(tmpDir, "d3d11_cube.exe");
    const posMf = path.join(tmpDir, "pos.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", posExe, "--manifest-out", posMf], {
      stdio: "pipe",
    });
    assertValidPe32Plus(posExe);
    const mfPos = JSON.parse(fs.readFileSync(posMf, "utf8"));
    assert.equal(mfPos.dryRun, false);
    assert.equal(mfPos.noDraw, false);
    assert.ok(mfPos.sizeBytes > 0);
    assert.ok(mfPos.sha256);

    const negExe = path.join(tmpDir, "d3d11_cube_nodraw.exe");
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
    assert.notEqual(mfPos.sha256, mfNeg.sha256);

    const bcnExe = path.join(tmpDir, "d3d11_cube_bcn.exe");
    const bcnMf = path.join(tmpDir, "bcn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bcnExe, "--bcn", "--manifest-out", bcnMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bcnExe);
    const mfBcn = JSON.parse(fs.readFileSync(bcnMf, "utf8"));
    assert.equal(mfBcn.useBcn, true);
    assert.equal(mfBcn.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.deepEqual(mfBcn.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 1, D3D11_USE_BC3: 0, D3D11_DYNAMIC_VB: 0 });
    assert.notEqual(mfPos.sha256, mfBcn.sha256);

    const bcnNoDrawExe = path.join(tmpDir, "d3d11_cube_bcn_nodraw.exe");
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
    assert.equal(mfBcnNoDraw.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.deepEqual(mfBcnNoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 1, D3D11_USE_BC3: 0, D3D11_DYNAMIC_VB: 0 });
    assert.notEqual(mfBcnNoDraw.sha256, mfBcn.sha256);
    assert.notEqual(mfBcnNoDraw.sha256, mfNeg.sha256);

    const dynExe = path.join(tmpDir, "d3d11_cube_dynvb.exe");
    const dynMf = path.join(tmpDir, "dyn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", dynExe, "--dynamic-vb", "--manifest-out", dynMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(dynExe);
    const mfDyn = JSON.parse(fs.readFileSync(dynMf, "utf8"));
    assert.equal(mfDyn.dynamicVb, true);
    assert.equal(mfDyn.useBcn, false);
    assert.deepEqual(mfDyn.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 0, D3D11_USE_BC3: 0, D3D11_DYNAMIC_VB: 1 });
    assert.notEqual(mfPos.sha256, mfDyn.sha256);

    const bcnDynExe = path.join(tmpDir, "d3d11_cube_bcn_dynvb.exe");
    const bcnDynMf = path.join(tmpDir, "bcn_dyn.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bcnDynExe, "--bcn", "--dynamic-vb", "--manifest-out", bcnDynMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bcnDynExe);
    const mfBcnDyn = JSON.parse(fs.readFileSync(bcnDynMf, "utf8"));
    assert.equal(mfBcnDyn.dynamicVb, true);
    assert.equal(mfBcnDyn.useBcn, true);
    assert.equal(mfBcnDyn.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.deepEqual(mfBcnDyn.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 1, D3D11_USE_BC3: 0, D3D11_DYNAMIC_VB: 1 });
    assert.notEqual(mfBcnDyn.sha256, mfBcn.sha256);
    assert.notEqual(mfBcnDyn.sha256, mfDyn.sha256);

    const bc3Exe = path.join(tmpDir, "d3d11_cube_bc3.exe");
    const bc3Mf = path.join(tmpDir, "bc3.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bc3Exe, "--bc3", "--dynamic-vb", "--manifest-out", bc3Mf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bc3Exe);
    const mfBc3 = JSON.parse(fs.readFileSync(bc3Mf, "utf8"));
    assert.equal(mfBc3.useBc3, true);
    assert.equal(mfBc3.useBcn, false);
    assert.equal(mfBc3.dynamicVb, true);
    assert.equal(mfBc3.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.deepEqual(mfBc3.defines, { D3D11_NO_DRAW: 0, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 0, D3D11_USE_BC3: 1, D3D11_DYNAMIC_VB: 1 });
    assert.notEqual(mfBc3.sha256, mfBcnDyn.sha256);

    const bc3NoDrawExe = path.join(tmpDir, "d3d11_cube_bc3_nodraw.exe");
    const bc3NoDrawMf = path.join(tmpDir, "bc3_nodraw.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", bc3NoDrawExe, "--bc3", "--no-draw", "--manifest-out", bc3NoDrawMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(bc3NoDrawExe);
    const mfBc3NoDraw = JSON.parse(fs.readFileSync(bc3NoDrawMf, "utf8"));
    assert.equal(mfBc3NoDraw.useBc3, true);
    assert.equal(mfBc3NoDraw.noDraw, true);
    assert.equal(mfBc3NoDraw.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.deepEqual(mfBc3NoDraw.defines, { D3D11_NO_DRAW: 1, D3D11_HOLD_MS: 0, D3D11_WINDOW_SIZE: 256, D3D11_USE_BCN: 0, D3D11_USE_BC3: 1, D3D11_DYNAMIC_VB: 0 });
    assert.notEqual(mfBc3NoDraw.sha256, mfBc3.sha256);
    assert.notEqual(mfBc3NoDraw.sha256, mfBcnNoDraw.sha256);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d11-cube.py --subsystem windows builds WINDOWS_GUI PE32+ (subsystem 2) and defaults to console (3)", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d11-cube-sub-"));
  try {
    const readSubsystem = (exePath) => {
      const buf = fs.readFileSync(exePath);
      const peOff = buf.readUInt32LE(0x3c);
      return buf.readUInt16LE(peOff + 92);
    };

    const cuiExe = path.join(tmpDir, "d3d11_cube_cui.exe");
    const cuiMf = path.join(tmpDir, "cui.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", cuiExe, "--manifest-out", cuiMf], { stdio: "pipe" });
    assertValidPe32Plus(cuiExe);
    assert.equal(readSubsystem(cuiExe), 3);
    assert.equal(JSON.parse(fs.readFileSync(cuiMf, "utf8")).subsystem, "WINDOWS_CUI");

    const guiExe = path.join(tmpDir, "d3d11_cube_gui.exe");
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
