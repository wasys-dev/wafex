// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("build-d3d9-triangle.py emits valid Win64 PE32+/AMD64 binary with D3D9 imports and clean objdump", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-tri-codegen-"));
  const exePath = path.join(tmpDir, "d3d9-triangle.exe");
  const manifestPath = path.join(tmpDir, "manifest.json");
  try {
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"),
        "--output",
        exePath,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const bytes = fs.readFileSync(exePath);
    assert.equal(bytes.readUInt16LE(0), 0x5a4d); // MZ
    const lfanew = bytes.readUInt32LE(0x3c);
    assert.equal(bytes.subarray(lfanew, lfanew + 4).toString("ascii"), "PE\0\0");
    assert.equal(bytes.readUInt16LE(lfanew + 4), 0x8664); // AMD64
    assert.equal(bytes.readUInt16LE(lfanew + 24), 0x020b); // PE32+

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.format, "PE32+");
    assert.equal(manifest.machine, "AMD64");
    assert.deepEqual(manifest.clearRgb, [16, 32, 64]);
    assert.match(manifest.sha256, /^[0-9a-f]{64}$/);
    assert.equal(manifest.vertexStride, 20);
    assert.equal(manifest.vertexBytes, 60);
    assert.equal(manifest.noDraw, false);
    assert.deepEqual(manifest.imports["d3d9.dll"], ["Direct3DCreate9"]);
    assert.ok(manifest.imports["KERNEL32.dll"].includes("TerminateProcess"));
    assert.ok(manifest.imports["USER32.dll"].includes("DestroyWindow"));

    const hdrs = execFileSync("objdump", ["-p", exePath], { encoding: "utf8" });
    assert.match(hdrs, /DLL Name:\s+KERNEL32\.dll/i);
    assert.match(hdrs, /DLL Name:\s+USER32\.dll/i);
    assert.match(hdrs, /DLL Name:\s+d3d9\.dll/i);
    assert.match(hdrs, /Direct3DCreate9/);
    assert.match(hdrs, /TerminateProcess/);
    assert.match(hdrs, /DestroyWindow/);

    const disasm = execFileSync("objdump", ["-d", exePath], { encoding: "utf8" });
    assert.doesNotMatch(disasm, /\(bad\)/);
    for (let off = 0x60; off <= 0x98; off += 8) {
      assert.match(disasm, new RegExp(`mov\\s+%rax,0x${off.toString(16)}\\(%rsp\\)`));
    }
    assert.doesNotMatch(disasm, /-0x[0-9a-f]+\(%rsp\)/);
    // Borderless WS_POPUP | WS_VISIBLE (0x90000000) window at (0, 0)
    assert.match(disasm, /mov\s+\$0x90000000,%r9d/);
    // Stride 20 (0x14) passed to DrawPrimitiveUP at [rsp+0x20]
    assert.match(disasm, /\$0x14,0x20\(%rsp\)/);

    // HRESULT failure strings present in .rdata
    assert.ok(bytes.includes(Buffer.from("DX9_CLEAR_FAIL\n")));
    assert.ok(bytes.includes(Buffer.from("DX9_BEGINSCENE_FAIL\n")));
    assert.ok(bytes.includes(Buffer.from("DX9_SETFVF_FAIL\n")));
    assert.ok(bytes.includes(Buffer.from("DX9_DRAW_FAIL\n")));
    assert.ok(bytes.includes(Buffer.from("DX9_ENDSCENE_FAIL\n")));
    assert.ok(bytes.includes(Buffer.from("DX9_PRESENT_FAIL\n")));

    // --no-draw + --hold-ms mode omits DrawPrimitiveUP stride push and preserves clean exit imports
    const noDrawExe = path.join(tmpDir, "d3d9-nodraw.exe");
    const noDrawExe2 = path.join(tmpDir, "d3d9-nodraw-2.exe");
    const noDrawManifestPath = path.join(tmpDir, "nodraw.json");
    const noDrawManifestPath2 = path.join(tmpDir, "nodraw-2.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"),
        "--output",
        noDrawExe,
        "--manifest-out",
        noDrawManifestPath,
        "--no-draw",
        "--hold-ms",
        "150",
      ],
      { encoding: "utf8" },
    );
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"),
        "--output",
        noDrawExe2,
        "--manifest-out",
        noDrawManifestPath2,
        "--no-draw",
        "--hold-ms",
        "150",
      ],
      { encoding: "utf8" },
    );
    const noDrawBytes = fs.readFileSync(noDrawExe);
    assert.equal(noDrawBytes.equals(fs.readFileSync(noDrawExe2)), true, "consecutive D3D9 --no-draw builds must be byte-for-byte deterministic");
    assert.equal(noDrawBytes.readUInt16LE(0), 0x5a4d);
    const noDrawLf = noDrawBytes.readUInt32LE(0x3c);
    assert.equal(noDrawBytes.readUInt16LE(noDrawLf + 4), 0x8664);
    assert.equal(noDrawBytes.readUInt16LE(noDrawLf + 24), 0x020b);

    const noDrawManifest = JSON.parse(fs.readFileSync(noDrawManifestPath, "utf8"));
    const noDrawManifest2 = JSON.parse(fs.readFileSync(noDrawManifestPath2, "utf8"));
    assert.equal(noDrawManifest.format, "PE32+");
    assert.equal(noDrawManifest.machine, "AMD64");
    assert.deepEqual(noDrawManifest.clearRgb, [16, 32, 64]);
    assert.match(noDrawManifest.sha256, /^[0-9a-f]{64}$/);
    assert.equal(noDrawManifest.sha256, noDrawManifest2.sha256);
    assert.equal(noDrawManifest.noDraw, true);
    assert.equal(noDrawManifest.holdMs, 150);
    assert.ok(noDrawManifest.imports["KERNEL32.dll"].includes("TerminateProcess"));
    assert.ok(noDrawManifest.imports["USER32.dll"].includes("DestroyWindow"));

    const noDrawHdrs = execFileSync("objdump", ["-p", noDrawExe], { encoding: "utf8" });
    assert.match(noDrawHdrs, /TerminateProcess/);
    assert.match(noDrawHdrs, /DestroyWindow/);

    const noDrawDisasm = execFileSync("objdump", ["-d", noDrawExe], { encoding: "utf8" });
    assert.doesNotMatch(noDrawDisasm, /\(bad\)/);
    assert.doesNotMatch(noDrawDisasm, /-0x[0-9a-f]+\(%rsp\)/);
    assert.doesNotMatch(noDrawDisasm, /\$0x14,0x20\(%rsp\)/);

    // --dry-run produces identical manifest sha256/sizeBytes without writing .exe
    const dryExe = path.join(tmpDir, "d3d9-dry.exe");
    const dryManifestPath = path.join(tmpDir, "dry.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"),
        "--output",
        dryExe,
        "--manifest-out",
        dryManifestPath,
        "--no-draw",
        "--hold-ms",
        "150",
        "--dry-run",
      ],
      { encoding: "utf8" },
    );
    assert.equal(fs.existsSync(dryExe), false, "--dry-run must not write output .exe");
    const dryManifest = JSON.parse(fs.readFileSync(dryManifestPath, "utf8"));
    assert.equal(dryManifest.dryRun, true);
    assert.equal(dryManifest.noDraw, true);
    assert.equal(dryManifest.holdMs, 150);
    assert.equal(dryManifest.sizeBytes, dryManifest.bytes);
    assert.equal(dryManifest.sha256, noDrawManifest.sha256);

    assert.throws(() => {
      execFileSync(
        "python3",
        [path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"), "--output", dryExe, "--hold-ms", "-1", "--dry-run"],
        { stdio: "pipe" },
      );
    });

    // Edge cases: >32-bit --hold-ms, directory --output/--manifest-out, and --output == --manifest-out collision
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"), "--output", dryExe, "--hold-ms", "4294967296", "--dry-run"],
          { stdio: "pipe" },
        );
      },
      (err) => /4294967295/.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"), "--output", dryExe, "--manifest-out", dryExe, "--no-draw"],
          { stdio: "pipe" },
        );
      },
      (err) => /--manifest-out must differ from --output/.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py"), "--output", tmpDir, "--no-draw"],
          { stdio: "pipe" },
        );
      },
      (err) => /--output must not be a directory/.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-d3d9-triangle.py positive and --no-draw consecutive builds are byte-for-byte deterministic", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "d3d9-tri-det-"));
  const script = path.join(REPO_ROOT, "scripts/build-d3d9-triangle.py");
  try {
    const posA = path.join(tmpDir, "pos-a.exe");
    const posB = path.join(tmpDir, "pos-b.exe");
    const posMfA = path.join(tmpDir, "pos-a.json");
    const posMfB = path.join(tmpDir, "pos-b.json");
    execFileSync("python3", [script, "--output", posA, "--manifest-out", posMfA], { encoding: "utf8" });
    execFileSync("python3", [script, "--output", posB, "--manifest-out", posMfB], { encoding: "utf8" });
    assert.equal(fs.readFileSync(posA).equals(fs.readFileSync(posB)), true);
    const mfPosA = JSON.parse(fs.readFileSync(posMfA, "utf8"));
    const mfPosB = JSON.parse(fs.readFileSync(posMfB, "utf8"));
    assert.equal(mfPosA.noDraw, false);
    assert.equal(mfPosA.sha256, mfPosB.sha256);

    const negA = path.join(tmpDir, "neg-a.exe");
    const negB = path.join(tmpDir, "neg-b.exe");
    const negMfA = path.join(tmpDir, "neg-a.json");
    const negMfB = path.join(tmpDir, "neg-b.json");
    execFileSync("python3", [script, "--output", negA, "--no-draw", "--manifest-out", negMfA], { encoding: "utf8" });
    execFileSync("python3", [script, "--output", negB, "--no-draw", "--manifest-out", negMfB], { encoding: "utf8" });
    assert.equal(fs.readFileSync(negA).equals(fs.readFileSync(negB)), true);
    const mfNegA = JSON.parse(fs.readFileSync(negMfA, "utf8"));
    const mfNegB = JSON.parse(fs.readFileSync(negMfB, "utf8"));
    assert.equal(mfNegA.noDraw, true);
    assert.equal(mfNegA.sha256, mfNegB.sha256);
    assert.notEqual(mfPosA.sha256, mfNegA.sha256);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
