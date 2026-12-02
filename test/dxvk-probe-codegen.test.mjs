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
