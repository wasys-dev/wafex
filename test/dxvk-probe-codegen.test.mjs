// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("build-dxvk-probe.py d3d11-present zeroes DXGI_SWAP_CHAIN_DESC at positive [rsp+0x60..0xa0] with zero negative disp8", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-probe-codegen-"));
  const exePath = path.join(tmpDir, "d3d11_present.exe");
  try {
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-dxvk-probe.py"),
        "--mode",
        "d3d11-present",
        "--output",
        exePath,
      ],
      { encoding: "utf8" },
    );

    const disasm = execFileSync("objdump", ["-d", exePath], { encoding: "utf8" });

    // Every zeroing store mov %rax, 0x60..0xa0(%rsp) must use positive offsets
    for (let off = 0x60; off <= 0xa0; off += 8) {
      const hex = `0x${off.toString(16)}`;
      const re = new RegExp(`mov\\s+%rax,${hex}\\(%rsp\\)`);
      assert.match(disasm, re, `expected positive store mov %rax,${hex}(%rsp) in disassembly`);
    }

    // Zero negative -0x..(%rsp) accesses anywhere in the generated PE
    assert.doesNotMatch(disasm, /-0x[0-9a-f]+\(%rsp\)/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-dxvk-probe.py produces byte-for-byte deterministic executables across modes", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-probe-det-"));
  const script = path.join(REPO_ROOT, "scripts/build-dxvk-probe.py");
  try {
    for (const mode of ["probe", "d3d11-present", "pe32-console"]) {
      const exeA = path.join(tmpDir, `${mode}-a.exe`);
      const exeB = path.join(tmpDir, `${mode}-b.exe`);
      const mfA = path.join(tmpDir, `${mode}-a.json`);
      const mfB = path.join(tmpDir, `${mode}-b.json`);
      execFileSync("python3", [script, "--mode", mode, "--output", exeA, "--manifest-out", mfA], { encoding: "utf8" });
      execFileSync("python3", [script, "--mode", mode, "--output", exeB, "--manifest-out", mfB], { encoding: "utf8" });
      assert.equal(
        fs.readFileSync(exeA).equals(fs.readFileSync(exeB)),
        true,
        `consecutive ${mode} builds should be byte-for-byte deterministic`,
      );
      const a = JSON.parse(fs.readFileSync(mfA, "utf8"));
      const b = JSON.parse(fs.readFileSync(mfB, "utf8"));
      assert.equal(a.sha256, b.sha256);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
