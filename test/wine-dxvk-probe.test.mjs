// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import crypto from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("build-dxvk-probe.py emits valid Win64 PE32+ DXVK probe executable and manifest", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-probe-test-"));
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
    assert.equal(manifest.schemaVersion, 1);
    assert.equal(manifest.machine, "AMD64");
    assert.equal(manifest.subsystem, "WINDOWS_CUI");
    assert.deepEqual(manifest.probes, ["d3d11.dll:D3D11CreateDevice", "d3d9.dll:Direct3DCreate9"]);

    const pe = fs.readFileSync(exePath);
    assert.equal(pe.byteLength, manifest.sizeBytes);
    assert.equal(pe.readUInt16LE(0), 0x5a4d); // MZ
    const peOff = pe.readUInt32LE(0x3c);
    assert.equal(pe.subarray(peOff, peOff + 4).toString("ascii"), "PE\0\0");
    assert.equal(pe.readUInt16LE(peOff + 4), 0x8664); // IMAGE_FILE_MACHINE_AMD64
    assert.equal(pe.readUInt16LE(peOff + 6), 2); // NumberOfSections
    assert.equal(pe.readUInt16LE(peOff + 24), 0x020b); // PE32+
    assert.equal(pe.readUInt32LE(peOff + 40), 0x1000); // AddressOfEntryPoint
    assert.equal(pe.readUInt16LE(peOff + 92), 3); // WINDOWS_CUI
    const optOff = peOff + 24;
    assert.equal(pe.readBigUInt64LE(optOff + 72), 0x400000n); // SizeOfStackReserve
    assert.equal(pe.readBigUInt64LE(optOff + 80), 0x40000n); // SizeOfStackCommit

    const text = pe.toString("latin1");
    for (const marker of [
      "KERNEL32.dll",
      "LoadLibraryA",
      "GetProcAddress",
      "d3d11.dll",
      "D3D11CreateDevice",
      "d3d9.dll",
      "Direct3DCreate9",
      "DXVK_D3D11_DEVICE_OK",
      "DXVK_D3D11_DEVICE_ERR",
      "DXVK_D3D11_LOADED",
      "DXVK_D3D9_OK",
      "DXVK_D3D9_NULL",
      "DXVK_D3D9_LOADED",
    ]) {
      assert.ok(text.includes(marker), `missing marker ${marker} in PE`);
    }

    const textSection = pe.subarray(0x200, 0x400);
    // D3D11CreateDevice: lea rax,[rsp+0x58]; mov [rsp+0x48],rax; call rdi (not call rax)
    assert.ok(
      textSection.includes(Buffer.from([0x48, 0x8d, 0x44, 0x24, 0x58, 0x48, 0x89, 0x44, 0x24, 0x48, 0xff, 0xd7])),
      "expected D3D11CreateDevice call via rdi",
    );
    // D3D11CreateDevice passes &fl ([rsp+0x68]) at [rsp+0x40]
    assert.ok(
      textSection.includes(Buffer.from([0x48, 0x8d, 0x44, 0x24, 0x68, 0x48, 0x89, 0x44, 0x24, 0x40])),
      "expected D3D11CreateDevice &fl argument",
    );
    // COM IUnknown::Release() vtable call [rax+0x10]
    assert.ok(
      textSection.includes(Buffer.from([0x48, 0x8b, 0x01, 0xff, 0x50, 0x10])),
      "expected COM Release() vtable call",
    );
    // Direct3DCreate9(32): mov ecx, 32; call rdi
    assert.ok(
      textSection.includes(Buffer.from([0xb9, 0x20, 0x00, 0x00, 0x00, 0xff, 0xd7])),
      "expected Direct3DCreate9 call via rdi",
    );
    // mov rdi, rax emitted before both calls
    const firstMovRdi = textSection.indexOf(Buffer.from([0x48, 0x89, 0xc7]));
    assert.ok(firstMovRdi >= 0);
    assert.ok(textSection.indexOf(Buffer.from([0x48, 0x89, 0xc7]), firstMovRdi + 3) > firstMovRdi);
    assert.equal(manifest.format, "PE32+");
    assert.equal(manifest.dryRun, false);
    assert.equal(manifest.sha256, crypto.createHash("sha256").update(pe).digest("hex"));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py --dry-run validates PE and emits consistent manifest across modes without writing .exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-probe-dry-"));
  try {
    const script = path.join(REPO_ROOT, "scripts/build-dxvk-probe.py");
    for (const [mode, expectedFormat, expectedMachine] of [
      ["probe", "PE32+", "AMD64"],
      ["d3d11-present", "PE32+", "AMD64"],
      ["pe32-console", "PE32", "I386"],
    ]) {
      const dryExe = path.join(tmpDir, `${mode}-dry.exe`);
      const dryMf = path.join(tmpDir, `${mode}-dry.json`);
      const stdout = execFileSync(
        "python3",
        [script, "--mode", mode, "--output", dryExe, "--manifest-out", dryMf, "--dry-run"],
        { encoding: "utf8" },
      );
      assert.equal(fs.existsSync(dryExe), false, `--dry-run must not write ${mode} .exe`);
      const mfDry = JSON.parse(fs.readFileSync(dryMf, "utf8"));
      const stdoutMf = JSON.parse(stdout);
      assert.equal(mfDry.mode, mode);
      assert.equal(mfDry.format, expectedFormat);
      assert.equal(mfDry.machine, expectedMachine);
      assert.equal(mfDry.dryRun, true);
      assert.ok(mfDry.sizeBytes > 0);
      assert.match(mfDry.sha256, /^[0-9a-f]{64}$/);
      assert.equal(stdoutMf.sha256, mfDry.sha256);

      // Verify --dry-run sha256 matches actual written PE bytes
      const realExe = path.join(tmpDir, `${mode}-real.exe`);
      execFileSync("python3", [script, "--mode", mode, "--output", realExe], { stdio: "pipe" });
      const realPe = fs.readFileSync(realExe);
      assert.equal(realPe.byteLength, mfDry.sizeBytes);
      assert.equal(crypto.createHash("sha256").update(realPe).digest("hex"), mfDry.sha256);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py rejects --output == --manifest-out collisions and directory targets", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-probe-err-"));
  try {
    const script = path.join(REPO_ROOT, "scripts/build-dxvk-probe.py");
    const collidePath = path.join(tmpDir, "collide.exe");

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [script, "--output", collidePath, "--manifest-out", collidePath],
          { stdio: "pipe" },
        );
      },
      (err) => /--manifest-out must differ from --output/.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(collidePath), false);

    assert.throws(
      () => {
        execFileSync("python3", [script, "--output", tmpDir], { stdio: "pipe" });
      },
      (err) => /--output must not be a directory/.test(String(err.stderr)),
    );

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [script, "--output", collidePath, "--manifest-out", tmpDir, "--dry-run"],
          { stdio: "pipe" },
        );
      },
      (err) => /--manifest-out must not be a directory/.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
