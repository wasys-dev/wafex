// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-wow64-probe.py");

function assertValidPe32I386(exePath, expectedSubsystem = 3) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32 file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  const machine = bytes.readUInt16LE(peOff + 4);
  assert.equal(machine, 0x014c); // IMAGE_FILE_MACHINE_I386
  const optMagic = bytes.readUInt16LE(peOff + 24);
  assert.equal(optMagic, 0x10b); // PE32
  const subsystem = bytes.readUInt16LE(peOff + 24 + 68);
  assert.equal(subsystem, expectedSubsystem); // IMAGE_SUBSYSTEM_WINDOWS_CUI=3, WINDOWS_GUI=2
  assert.ok(bytes.includes(Buffer.from("WOW64_PROBE_OK\n")), "expected WOW64_PROBE_OK string");
  assert.ok(bytes.includes(Buffer.from("KERNEL32.dll")), "expected KERNEL32.dll import");
}

test("build-wow64-probe.py --dry-run emits PE32 i386 manifest and rejects path collisions", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wow64-probe-dry-"));
  try {
    const exePath = path.join(tmpDir, "wow64_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--dry-run", "--manifest-out", mfPath], {
      stdio: "pipe",
    });
    assert.equal(fs.existsSync(exePath), false);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.format, "PE32");
    assert.equal(mf.machine, "I386");
    assert.equal(mf.machineCode, "0x014c");
    assert.equal(mf.optionalMagic, "0x10b");
    assert.equal(mf.entryPoint, "mainCRTStartup");
    assert.equal(mf.gui, false);
    assert.equal(mf.holdMs, 0);
    assert.equal(mf.marker, "WOW64_PROBE_OK");
    assert.equal(mf.dryRun, true);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "-1", "--dry-run"], {
        stdio: "pipe",
      });
    });

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", exePath], {
        stdio: "pipe",
      });
    });
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", tmpDir], { stdio: "pipe" });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-wow64-probe.py compiles valid PE32 (0x014c / 0x10b) wow64_probe.exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wow64-probe-build-"));
  try {
    const exePath = path.join(tmpDir, "wow64_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", mfPath], {
      stdio: "pipe",
    });
    assertValidPe32I386(exePath);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.dryRun, false);
    assert.ok(mf.sizeBytes > 0);
    assert.ok(mf.sha256);

    const guiExe = path.join(tmpDir, "wow64_gui_probe.exe");
    const guiMf = path.join(tmpDir, "gui_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--gui", "--output", guiExe, "--manifest-out", guiMf], {
      stdio: "pipe",
    });
    const guiBytes = fs.readFileSync(guiExe);
    const peOff = guiBytes.readUInt32LE(0x3c);
    assert.equal(guiBytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
    assert.equal(guiBytes.readUInt16LE(peOff + 4), 0x014c);
    assert.equal(guiBytes.readUInt16LE(peOff + 24), 0x10b);
    assert.ok(guiBytes.includes(Buffer.from("WOW64_GUI_PROBE_OK\n")), "expected WOW64_GUI_PROBE_OK string");
    assert.ok(guiBytes.includes(Buffer.from("USER32.dll")), "expected USER32.dll import");
    assert.ok(guiBytes.includes(Buffer.from("RegisterClassExA")), "expected RegisterClassExA import");
    assert.ok(guiBytes.includes(Buffer.from("CreateWindowExA")), "expected CreateWindowExA import");
    assert.ok(guiBytes.includes(Buffer.from("WOW64_GUI_PROBE_FAIL=createwin\n")), "expected stage diagnostic");
    assert.equal(guiBytes.includes(Buffer.from("gdi32.dll")), false, "must not depend on gdi32.dll");
    const parsedGuiMf = JSON.parse(fs.readFileSync(guiMf, "utf8"));
    assert.equal(parsedGuiMf.gui, true);
    assert.equal(parsedGuiMf.d3d9, false);
    assert.equal(parsedGuiMf.marker, "WOW64_GUI_PROBE_OK");

    const d3d9Exe = path.join(tmpDir, "wow64_d3d9_probe.exe");
    const d3d9Mf = path.join(tmpDir, "d3d9_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--d3d9", "--output", d3d9Exe, "--manifest-out", d3d9Mf], {
      stdio: "pipe",
    });
    const d3d9Bytes = fs.readFileSync(d3d9Exe);
    const d3d9PeOff = d3d9Bytes.readUInt32LE(0x3c);
    assert.equal(d3d9Bytes.toString("ascii", d3d9PeOff, d3d9PeOff + 4), "PE\0\0");
    assert.equal(d3d9Bytes.readUInt16LE(d3d9PeOff + 4), 0x014c);
    assert.equal(d3d9Bytes.readUInt16LE(d3d9PeOff + 24), 0x10b);
    assert.ok(d3d9Bytes.includes(Buffer.from("WOW64_D3D9_PROBE_OK\n")), "expected WOW64_D3D9_PROBE_OK string");
    assert.ok(d3d9Bytes.includes(Buffer.from("d3d9.dll")), "expected d3d9.dll string");
    assert.ok(d3d9Bytes.includes(Buffer.from("Direct3DCreate9")), "expected Direct3DCreate9 string");
    assert.ok(d3d9Bytes.includes(Buffer.from("LoadLibraryA")), "expected LoadLibraryA import");
    assert.ok(d3d9Bytes.includes(Buffer.from("GetProcAddress")), "expected GetProcAddress import");
    assert.ok(d3d9Bytes.includes(Buffer.from("WOW64_D3D9_PROBE_FAIL=create9\n")), "expected d3d9 stage diagnostic");
    assert.ok(d3d9Bytes.includes(Buffer.from("WOW64_D3D9_STAGE=loadlib")), "expected d3d9 loadlib stage marker");
    assert.ok(d3d9Bytes.includes(Buffer.from("WOW64_D3D9_STAGE=create9")), "expected d3d9 create9 stage marker");
    assert.ok(d3d9Bytes.includes(Buffer.from("GetTickCount")), "expected GetTickCount import for stage dt_ms");
    assert.ok(d3d9Bytes.includes(Buffer.from("GetLastError")), "expected GetLastError import for hex error reporting");
    const parsedD3d9Mf = JSON.parse(fs.readFileSync(d3d9Mf, "utf8"));
    assert.equal(parsedD3d9Mf.gui, false);
    assert.equal(parsedD3d9Mf.d3d9, true);
    assert.equal(parsedD3d9Mf.d3d11, false);
    assert.equal(parsedD3d9Mf.marker, "WOW64_D3D9_PROBE_OK");

    const d3d11Exe = path.join(tmpDir, "wow64_d3d11_probe.exe");
    const d3d11Mf = path.join(tmpDir, "d3d11_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--d3d11", "--output", d3d11Exe, "--manifest-out", d3d11Mf], {
      stdio: "pipe",
    });
    const d3d11Bytes = fs.readFileSync(d3d11Exe);
    const d3d11PeOff = d3d11Bytes.readUInt32LE(0x3c);
    assert.equal(d3d11Bytes.toString("ascii", d3d11PeOff, d3d11PeOff + 4), "PE\0\0");
    assert.equal(d3d11Bytes.readUInt16LE(d3d11PeOff + 4), 0x014c);
    assert.equal(d3d11Bytes.readUInt16LE(d3d11PeOff + 24), 0x10b);
    assert.ok(d3d11Bytes.includes(Buffer.from("WOW64_D3D11_PROBE_OK\n")), "expected WOW64_D3D11_PROBE_OK string");
    assert.ok(d3d11Bytes.includes(Buffer.from("d3d11.dll")), "expected d3d11.dll string");
    assert.ok(d3d11Bytes.includes(Buffer.from("D3D11CreateDevice")), "expected D3D11CreateDevice string");
    assert.ok(d3d11Bytes.includes(Buffer.from("WOW64_D3D11_PROBE_FAIL=createdevice\n")), "expected d3d11 stage diagnostic");
    assert.ok(d3d11Bytes.includes(Buffer.from("WOW64_D3D11_STAGE=loadlib")), "expected d3d11 loadlib stage marker");
    assert.ok(d3d11Bytes.includes(Buffer.from("WOW64_D3D11_STAGE=createdev")), "expected d3d11 createdev stage marker");
    assert.ok(d3d11Bytes.includes(Buffer.from("GetTickCount")), "expected GetTickCount import for stage dt_ms");
    assert.ok(d3d11Bytes.includes(Buffer.from("GetLastError")), "expected GetLastError import for hex error reporting");
    const parsedD3d11Mf = JSON.parse(fs.readFileSync(d3d11Mf, "utf8"));
    assert.equal(parsedD3d11Mf.gui, false);
    assert.equal(parsedD3d11Mf.d3d9, false);
    assert.equal(parsedD3d11Mf.d3d9Draw, false);
    assert.equal(parsedD3d11Mf.d3d11, true);
    assert.equal(parsedD3d11Mf.marker, "WOW64_D3D11_PROBE_OK");

    const d3d9DrawExe = path.join(tmpDir, "wow64_d3d9_draw_probe.exe");
    const d3d9DrawMf = path.join(tmpDir, "d3d9_draw_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--d3d9-draw", "--output", d3d9DrawExe, "--manifest-out", d3d9DrawMf], {
      stdio: "pipe",
    });
    const d3d9DrawBytes = fs.readFileSync(d3d9DrawExe);
    const d3d9DrawPeOff = d3d9DrawBytes.readUInt32LE(0x3c);
    assert.equal(d3d9DrawBytes.toString("ascii", d3d9DrawPeOff, d3d9DrawPeOff + 4), "PE\0\0");
    assert.equal(d3d9DrawBytes.readUInt16LE(d3d9DrawPeOff + 4), 0x014c);
    assert.equal(d3d9DrawBytes.readUInt16LE(d3d9DrawPeOff + 24), 0x10b);
    assert.ok(d3d9DrawBytes.includes(Buffer.from("WOW64_D3D9_DRAW_OK\n")), "expected WOW64_D3D9_DRAW_OK string");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("USER32.dll")), "expected USER32.dll import");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("d3d9.dll")), "expected d3d9.dll string");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("Direct3DCreate9")), "expected Direct3DCreate9 string");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("WOW64_D3D9_DRAW_FAIL=pixel\n")), "expected pixel verification diagnostic");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("WOW64_D3D9_STAGE=create_window")), "expected d3d9 create_window stage marker");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("WOW64_D3D9_STAGE=create_device")), "expected d3d9 create_device stage marker");
    assert.ok(d3d9DrawBytes.includes(Buffer.from("WOW64_D3D9_STAGE=present")), "expected d3d9 present stage marker");
    const parsedD3d9DrawMf = JSON.parse(fs.readFileSync(d3d9DrawMf, "utf8"));
    assert.equal(parsedD3d9DrawMf.gui, false);
    assert.equal(parsedD3d9DrawMf.d3d9, false);
    assert.equal(parsedD3d9DrawMf.d3d9Draw, true);
    assert.equal(parsedD3d9DrawMf.d3d11, false);
    assert.equal(parsedD3d9DrawMf.d3d11Draw, false);
    assert.equal(parsedD3d9DrawMf.marker, "WOW64_D3D9_DRAW_OK");

    const buildSrc = fs.readFileSync(BUILD_SCRIPT, "utf8");
    assert.match(
      buildSrc,
      /CreateWindowExA\(0, cls_name, "FEX WoW64 D3D9 Draw", 0x90000000u, 0, 0, 640, 480/,
      "expected borderless WS_POPUP | WS_VISIBLE at (0, 0, 640, 480) for --d3d9-draw",
    );
    assert.match(
      buildSrc,
      /CreateWindowExA\(0, cls_name, "FEX WoW64 D3D11 Draw", 0x90000000u, 0, 0, 640, 480/,
      "expected borderless WS_POPUP | WS_VISIBLE at (0, 0, 640, 480) for --d3d11-draw",
    );

    const d3d11DrawExe = path.join(tmpDir, "wow64_d3d11_draw_probe.exe");
    const d3d11DrawMf = path.join(tmpDir, "d3d11_draw_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--d3d11-draw", "--hold-ms", "150", "--output", d3d11DrawExe, "--manifest-out", d3d11DrawMf], {
      stdio: "pipe",
    });
    const d3d11DrawBytes = fs.readFileSync(d3d11DrawExe);
    const d3d11DrawPeOff = d3d11DrawBytes.readUInt32LE(0x3c);
    assert.equal(d3d11DrawBytes.toString("ascii", d3d11DrawPeOff, d3d11DrawPeOff + 4), "PE\0\0");
    assert.equal(d3d11DrawBytes.readUInt16LE(d3d11DrawPeOff + 4), 0x014c);
    assert.equal(d3d11DrawBytes.readUInt16LE(d3d11DrawPeOff + 24), 0x10b);
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_OK\n")), "expected WOW64_D3D11_DRAW_OK string");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_FAIL=map\n")), "expected map fail diagnostic");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("USER32.dll")), "expected USER32.dll import");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("Sleep")), "expected Sleep import when --hold-ms > 0");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("d3d11.dll")), "expected d3d11.dll string");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("D3D11CreateDeviceAndSwapChain")), "expected D3D11CreateDeviceAndSwapChain string");
    assert.equal(d3d11DrawBytes.includes(Buffer.from("d3dcompiler_47.dll")), false, "must not depend on d3dcompiler_47.dll");
    assert.equal(d3d11DrawBytes.includes(Buffer.from("D3DCompile")), false, "must not call runtime D3DCompile");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("DXBC")), "expected embedded precompiled DXBC shaders");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_FAIL=shaders\n")), "expected shader diagnostic");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_FAIL=pixel\n")), "expected pixel verification diagnostic");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_STAGE=create_window")), "expected d3d11 create_window stage marker");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_STAGE=create_device")), "expected d3d11 create_device stage marker");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_STAGE=create_swapchain")), "expected d3d11 create_swapchain stage marker");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("D3D11CreateDevice")), "expected D3D11CreateDevice import/lookup");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_FAIL=create_device hr=")), "expected create_device failure diagnostic");
    assert.ok(d3d11DrawBytes.includes(Buffer.from("WOW64_D3D11_STAGE=present")), "expected d3d11 present stage marker");
    assert.ok(buildSrc.includes("sd.BufferDesc.Format = 87u;"), "expected DXGI_FORMAT_B8G8R8A8_UNORM (87u) swapchain format");
    assert.ok(buildSrc.includes("st_desc.Format = 87u;"), "expected DXGI_FORMAT_B8G8R8A8_UNORM (87u) staging format");
    assert.ok(buildSrc.includes('static const char mid[] = " CORNER=0x";'), "expected CORNER=0x in D3D11 draw pixel output");
    assert.equal(buildSrc.includes("char px_msg[45]"), false, "D3D9 px_msg[45] stack overflow must be fixed");
    assert.equal(buildSrc.includes("char px_msg[33]"), false, "D3D11 px_msg[33] stack overflow must be fixed");
    const parsedD3d11DrawMf = JSON.parse(fs.readFileSync(d3d11DrawMf, "utf8"));
    assert.equal(parsedD3d11DrawMf.gui, false);
    assert.equal(parsedD3d11DrawMf.d3d9, false);
    assert.equal(parsedD3d11DrawMf.d3d9Draw, false);
    assert.equal(parsedD3d11DrawMf.d3d11, false);
    assert.equal(parsedD3d11DrawMf.d3d11Draw, true);
    assert.equal(parsedD3d11DrawMf.holdMs, 150);
    assert.equal(parsedD3d11DrawMf.marker, "WOW64_D3D11_DRAW_OK");

    // --d3d9-draw --no-draw builds clear-only PE32 with noDraw=true
    const d3d9NodrawExe = path.join(tmpDir, "wow64_d3d9_nodraw.exe");
    const d3d9NodrawMf = path.join(tmpDir, "d3d9_nodraw_manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--d3d9-draw", "--no-draw", "--hold-ms", "100", "--output", d3d9NodrawExe, "--manifest-out", d3d9NodrawMf],
      { stdio: "pipe" },
    );
    const d3d9NodrawBytes = fs.readFileSync(d3d9NodrawExe);
    const d3d9NodrawPeOff = d3d9NodrawBytes.readUInt32LE(0x3c);
    assert.equal(d3d9NodrawBytes.readUInt16LE(d3d9NodrawPeOff + 4), 0x014c);
    assert.equal(d3d9NodrawBytes.readUInt16LE(d3d9NodrawPeOff + 24), 0x10b);
    assert.ok(d3d9NodrawBytes.includes(Buffer.from("WOW64_D3D9_DRAW_OK\n")));
    assert.ok(d3d9NodrawBytes.includes(Buffer.from("Sleep")));
    const parsedNodrawMf = JSON.parse(fs.readFileSync(d3d9NodrawMf, "utf8"));
    assert.equal(parsedNodrawMf.d3d9Draw, true);
    assert.equal(parsedNodrawMf.noDraw, true);
    assert.equal(parsedNodrawMf.holdMs, 100);

    // --d3d11-draw --no-draw builds clear-only PE32 with noDraw=true
    const d3d11NodrawExe = path.join(tmpDir, "wow64_d3d11_nodraw.exe");
    const d3d11NodrawMf = path.join(tmpDir, "d3d11_nodraw_manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--d3d11-draw", "--no-draw", "--hold-ms", "100", "--output", d3d11NodrawExe, "--manifest-out", d3d11NodrawMf],
      { stdio: "pipe" },
    );
    const d3d11NodrawBytes = fs.readFileSync(d3d11NodrawExe);
    const d3d11NodrawPeOff = d3d11NodrawBytes.readUInt32LE(0x3c);
    assert.equal(d3d11NodrawBytes.readUInt16LE(d3d11NodrawPeOff + 4), 0x014c);
    assert.equal(d3d11NodrawBytes.readUInt16LE(d3d11NodrawPeOff + 24), 0x10b);
    assert.ok(d3d11NodrawBytes.includes(Buffer.from("WOW64_D3D11_DRAW_OK\n")));
    assert.ok(d3d11NodrawBytes.includes(Buffer.from("Sleep")));
    const parsedD11NodrawMf = JSON.parse(fs.readFileSync(d3d11NodrawMf, "utf8"));
    assert.equal(parsedD11NodrawMf.d3d11Draw, true);
    assert.equal(parsedD11NodrawMf.noDraw, true);
    assert.equal(parsedD11NodrawMf.holdMs, 100);
    assert.notEqual(parsedD11NodrawMf.sha256, parsedD3d11DrawMf.sha256);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--no-draw", "--dry-run", "--output", path.join(tmpDir, "bad.exe")], {
        stdio: "pipe",
      });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-wow64-probe.py --gui, --d3d9-draw, and --d3d11-draw consecutive builds have deterministic sha256", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wow64-probe-det-"));
  try {
    const combos = [
      { name: "gui", flags: ["--gui"] },
      { name: "d3d9_draw", flags: ["--d3d9-draw"] },
      { name: "d3d9_draw_nodraw", flags: ["--d3d9-draw", "--no-draw"] },
      { name: "d3d11_draw", flags: ["--d3d11-draw"] },
      { name: "d3d11_draw_nodraw", flags: ["--d3d11-draw", "--no-draw"] },
    ];
    const seen = new Set();
    for (const combo of combos) {
      const exeA = path.join(tmpDir, `${combo.name}_a.exe`);
      const exeB = path.join(tmpDir, `${combo.name}_b.exe`);
      const mfA = path.join(tmpDir, `${combo.name}_a.json`);
      const mfB = path.join(tmpDir, `${combo.name}_b.json`);
      execFileSync("python3", [BUILD_SCRIPT, ...combo.flags, "--output", exeA, "--manifest-out", mfA], { stdio: "pipe" });
      execFileSync("python3", [BUILD_SCRIPT, ...combo.flags, "--output", exeB, "--manifest-out", mfB], { stdio: "pipe" });
      assert.equal(
        fs.readFileSync(exeA).equals(fs.readFileSync(exeB)),
        true,
        `consecutive ${combo.name} builds should be byte-for-byte deterministic`,
      );
      const a = JSON.parse(fs.readFileSync(mfA, "utf8"));
      const b = JSON.parse(fs.readFileSync(mfB, "utf8"));
      assert.match(a.sha256, /^[0-9a-f]{64}$/);
      assert.equal(a.sha256, b.sha256);
      assert.equal(seen.has(a.sha256), false);
      seen.add(a.sha256);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-wow64-probe.py all 6 WoW64 modes emit FlushFileBuffers + expected diagnostic markers", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wow64-probe-all-"));
  try {
    const modes = [
      { name: "console", flags: [], marker: "WOW64_PROBE_OK" },
      { name: "gui", flags: ["--gui"], marker: "WOW64_GUI_PROBE_OK" },
      { name: "d3d9", flags: ["--d3d9"], marker: "WOW64_D3D9_PROBE_OK" },
      { name: "d3d11", flags: ["--d3d11"], marker: "WOW64_D3D11_PROBE_OK" },
      { name: "d3d9_draw", flags: ["--d3d9-draw"], marker: "WOW64_D3D9_DRAW_OK" },
      { name: "d3d11_draw", flags: ["--d3d11-draw"], marker: "WOW64_D3D11_DRAW_OK" },
    ];
    for (const mode of modes) {
      const exePath = path.join(tmpDir, `${mode.name}.exe`);
      const mfPath = path.join(tmpDir, `${mode.name}.json`);
      execFileSync("python3", [BUILD_SCRIPT, ...mode.flags, "--output", exePath, "--manifest-out", mfPath], {
        stdio: "pipe",
      });
      const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
      assert.equal(mf.format, "PE32");
      assert.equal(mf.machineCode, "0x014c");
      assert.equal(mf.marker, mode.marker);
      const bin = fs.readFileSync(exePath);
      assert.ok(bin.includes(Buffer.from("FlushFileBuffers")), `${mode.name} must import FlushFileBuffers`);
      assert.ok(bin.includes(Buffer.from(`${mode.marker}\n`)), `${mode.name} must embed ${mode.marker}`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-wow64-probe.py supports --subsystem windows (WINDOWS_GUI)", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wow64-probe-gui-subsys-"));
  try {
    const exePath = path.join(tmpDir, "wow64_probe_win.exe");
    const mfPath = path.join(tmpDir, "wow64_probe_win.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--subsystem", "windows", "--manifest-out", mfPath], {
      stdio: "pipe",
    });
    assertValidPe32I386(exePath, 2);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.subsystem, "WINDOWS_GUI");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
