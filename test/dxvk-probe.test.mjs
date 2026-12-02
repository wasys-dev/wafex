// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("build-dxvk-probe.py default probe mode emits valid Win64 PE32+ executable", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-probe-default-"));
  try {
    const exePath = path.join(tmpDir, "dxvk-probe.exe");
    const manifestPath = path.join(tmpDir, "dxvk-probe.json");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.mode, "probe");
    assert.deepEqual(manifest.probes, ["d3d11.dll:D3D11CreateDevice", "d3d9.dll:Direct3DCreate9"]);
    const pe = fs.readFileSync(exePath);
    assert.equal(pe.readUInt16LE(0), 0x5a4d);
    const text = pe.toString("latin1");
    for (const marker of ["DXVK_D3D11_LOADED", "DXVK_D3D11_DEVICE_OK", "DXVK_D3D9_OK"]) {
      assert.ok(text.includes(marker), `missing marker ${marker}`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py --mode d3d11-present emits Win64 PE32+ with USER32 + D3D11CreateDeviceAndSwapChain + Present", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-present-"));
  try {
    const exePath = path.join(tmpDir, "dxvk-present.exe");
    const manifestPath = path.join(tmpDir, "dxvk-present.json");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--mode",
        "d3d11-present",
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.schemaVersion, 1);
    assert.equal(manifest.mode, "d3d11-present");
    assert.equal(manifest.machine, "AMD64");
    assert.equal(manifest.subsystem, "WINDOWS_CUI");
    for (const imp of ["CreateWindowExA", "ShowWindow", "GetModuleHandleA", "GetLastError", "Sleep", "GetTickCount64", "FlushFileBuffers"]) {
      assert.ok(manifest.imports.includes(imp), `missing import ${imp}`);
    }

    const pe = fs.readFileSync(exePath);
    assert.equal(pe.byteLength, manifest.sizeBytes);
    assert.equal(pe.readUInt16LE(0), 0x5a4d);
    const peOff = pe.readUInt32LE(0x3c);
    assert.equal(pe.subarray(peOff, peOff + 4).toString("ascii"), "PE\0\0");
    assert.equal(pe.readUInt16LE(peOff + 4), 0x8664);
    assert.equal(pe.readUInt16LE(peOff + 24), 0x020b);

    const text = pe.toString("latin1");
    for (const marker of [
      "KERNEL32.dll",
      "USER32.dll",
      "STATIC",
      "CreateWindowExA",
      "ShowWindow",
      "d3d11.dll",
      "D3D11CreateDeviceAndSwapChain",
      "D3D11CreateDevice",
      "DXVK_PRESENT_STEP0_START",
      "DXVK_CREATEWIN_OK",
      "DXVK_CREATEWIN_ERR=0x",
      "DXVK_PRESENT_HWND_OK",
      "DXVK_PRESENT_STEP2_D3D11_DLL",
      "DXVK_D3D11_LOAD_OK",
      "DXVK_SWAPCHAIN_CALL",
      "DXVK_D3D11_DEVICE_OK",
      "DXVK_D3D11_SWAPCHAIN_OK",
      "DXVK_D3D11_SWAPCHAIN_ERR=0x",
      "DXVK_D3D11_HEADLESS_OK",
      "DXVK_D3D11_HEADLESS_ERR=0x",
      "DXVK_PRESENT_STEP4_GETBUF_OK",
      "DXVK_PRESENT_STEP5_RTV_OK",
      "DXVK_PRESENT_FRAME0_OK",
      "DXVK_PRESENT_FRAMES_OK",
      "DXVK_PRESENT_FPS=",
      "DXVK_D3D9_CALL",
      "DXVK_D3D9_OK",
      "GetLastError",
      "Sleep",
      "GetTickCount64",
      "FlushFileBuffers",
    ]) {
      assert.ok(text.includes(marker), `missing marker ${marker}`);
    }

    const textSection = pe.subarray(0x200, 0xa00);
    // Dual stdout (-11) + stderr (-12 -> [rsp+0x100]) logging helper
    assert.ok(textSection.includes(Buffer.from([0xb9, 0xf4, 0xff, 0xff, 0xff])));
    assert.ok(textSection.includes(Buffer.from([0x48, 0x89, 0x84, 0x24, 0x00, 0x01, 0x00, 0x00])));
    // CreateWindowExA visible style (0x10CF0000) and position (64, 64)
    assert.ok(textSection.includes(Buffer.from([0x41, 0xb9, 0x00, 0x00, 0xcf, 0x10])));
    assert.ok(textSection.includes(Buffer.from([0x48, 0xc7, 0x44, 0x24, 0x20, 0x40, 0x00, 0x00, 0x00])));
    assert.ok(textSection.includes(Buffer.from([0x48, 0xc7, 0x44, 0x24, 0x28, 0x40, 0x00, 0x00, 0x00])));
    // Sleep(2000) retry guard: mov esi, 3 ... mov edi, eax; dec esi ... mov ecx, 2000
    assert.ok(textSection.includes(Buffer.from([0xbe, 0x03, 0x00, 0x00, 0x00])));
    assert.ok(textSection.includes(Buffer.from([0x89, 0xc7, 0xff, 0xce])));
    assert.ok(textSection.includes(Buffer.from([0xb9, 0xd0, 0x07, 0x00, 0x00])));
    // Direct3DCreate9(32): mov ecx, 32; call rdi
    assert.ok(textSection.includes(Buffer.from([0xb9, 0x20, 0x00, 0x00, 0x00, 0xff, 0xd7])));
    // ClearRenderTargetView vtable call [rax+0x190]
    assert.ok(textSection.includes(Buffer.from([0x48, 0x8b, 0x01, 0xff, 0x90, 0x90, 0x01, 0x00, 0x00])));
    // Present vtable call [rax+0x40]
    assert.ok(textSection.includes(Buffer.from([0x48, 0x8b, 0x01, 0xff, 0x50, 0x40])));
    // Sleep(25), loop count 24 (cmp esi, 24), and final Sleep(2000)
    assert.ok(textSection.includes(Buffer.from([0xb9, 0x19, 0x00, 0x00, 0x00])));
    assert.ok(textSection.includes(Buffer.from([0xff, 0xc6, 0x83, 0xfe, 0x18])));
    assert.ok(textSection.includes(Buffer.from([0xb9, 0xd0, 0x07, 0x00, 0x00])));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py --mode pe32-console emits valid 32-bit x86 PE32 executable", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-pe32-console-"));
  try {
    const exePath = path.join(tmpDir, "pe32-console.exe");
    const manifestPath = path.join(tmpDir, "pe32-console.json");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--mode",
        "pe32-console",
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.schemaVersion, 1);
    assert.equal(manifest.mode, "pe32-console");
    assert.equal(manifest.machine, "I386");
    assert.equal(manifest.subsystem, "WINDOWS_CUI");
    assert.deepEqual(manifest.imports, ["GetStdHandle", "WriteFile", "ExitProcess"]);

    const pe = fs.readFileSync(exePath);
    assert.equal(pe.byteLength, manifest.sizeBytes);
    assert.equal(pe.readUInt16LE(0), 0x5a4d);
    const peOff = pe.readUInt32LE(0x3c);
    assert.equal(pe.subarray(peOff, peOff + 4).toString("ascii"), "PE\0\0");
    assert.equal(pe.readUInt16LE(peOff + 4), 0x014c); // IMAGE_FILE_MACHINE_I386
    assert.equal(pe.readUInt16LE(peOff + 20), 224); // SizeOfOptionalHeader
    const optOff = peOff + 24;
    assert.equal(pe.readUInt16LE(optOff), 0x010b); // PE32 OptionalHeader magic
    assert.equal(pe.readUInt32LE(optOff + 32), 0x1000); // SectionAlignment
    assert.equal(pe.readUInt32LE(optOff + 36), 0x0200); // FileAlignment
    assert.equal(pe.readUInt16LE(optOff + 40), 6); // MajorOperatingSystemVersion
    assert.equal(pe.readUInt32LE(optOff + 60), 0x0200); // SizeOfHeaders
    assert.equal(pe.readUInt16LE(optOff + 68), 3); // WINDOWS_CUI
    assert.equal(pe.readUInt16LE(optOff + 70), 0); // DllCharacteristics
    assert.equal(pe.readUInt32LE(optOff + 92), 16); // NumberOfRvaAndSizes
    const rdataSecOff = optOff + 224 + 40;
    assert.equal(pe.readUInt32LE(rdataSecOff + 36), 0xc0000040); // .rdata MEM_WRITE for IAT patching

    const text = pe.toString("latin1");
    for (const marker of ["KERNEL32.dll", "GetStdHandle", "WriteFile", "ExitProcess", "W41_PE32_WOW64_OK\n"]) {
      assert.ok(text.includes(marker), `missing marker ${marker}`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py --mode d3d11-present --subsystem gui emits WINDOWS_GUI PE32+ executable", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-gui-"));
  try {
    const exePath = path.join(tmpDir, "dxvk-present-gui.exe");
    const manifestPath = path.join(tmpDir, "dxvk-present-gui.json");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--mode",
        "d3d11-present",
        "--subsystem",
        "gui",
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.subsystem, "WINDOWS_GUI");

    const pe = fs.readFileSync(exePath);
    const peOff = pe.readUInt32LE(0x3c);
    const optOff = peOff + 24;
    assert.equal(pe.readUInt16LE(optOff), 0x020b); // PE32+
    assert.equal(pe.readUInt16LE(optOff + 68), 2); // IMAGE_SUBSYSTEM_WINDOWS_GUI

    const text = pe.toString("latin1");
    for (const marker of [
      "DXVK_PRESENT_STEP0_START",
      "DXVK_CREATEWIN_OK",
      "DXVK_D3D11_LOAD_OK",
      "DXVK_SWAPCHAIN_CALL",
      "DXVK_D3D11_SWAPCHAIN_OK",
      "DXVK_D3D11_DEVICE_OK",
      "DXVK_PRESENT_FRAME0_OK",
      "DXVK_PRESENT_FRAMES_OK",
      "DXVK_PRESENT_FPS=",
      "DXVK_D3D9_CALL",
      "DXVK_D3D9_OK",
    ]) {
      assert.ok(text.includes(marker), `missing marker ${marker}`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py --dry-run validates PE32+ stack reserve/commit without writing exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-dryrun-"));
  try {
    const exePath = path.join(tmpDir, "dxvk-dry.exe");
    const manifestPath = path.join(tmpDir, "dxvk-dry.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--mode",
        "d3d11-present",
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
        "--dry-run",
      ],
      { encoding: "utf8" },
    );
    assert.equal(fs.existsSync(exePath), false);
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.dryRun, true);
    assert.equal(manifest.machine, "AMD64");
    assert.ok(manifest.sizeBytes > 0x400);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
