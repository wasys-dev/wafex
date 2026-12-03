// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-input-probe.py");

function assertValidPe32Plus(exePath) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  assert.equal(bytes.readUInt16LE(peOff + 4), 0x8664); // AMD64
  assert.equal(bytes.readUInt16LE(peOff + 24), 0x20b); // PE32+
  assert.equal(bytes.readUInt16LE(peOff + 24 + 68), 3); // WINDOWS_CUI
  assert.ok(bytes.includes(Buffer.from("INPUT_PROBE_OK\n")), "expected INPUT_PROBE_OK string");
  assert.ok(bytes.includes(Buffer.from("USER32.dll")), "expected USER32.dll import");
  assert.ok(bytes.includes(Buffer.from("PostMessageA")), "expected PostMessageA import");
  assert.ok(bytes.includes(Buffer.from("PeekMessageA")), "expected PeekMessageA import");
  assert.ok(bytes.includes(Buffer.from("DispatchMessageA")), "expected DispatchMessageA import");
}

test("build-input-probe.py --dry-run emits manifest and rejects path collisions", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "input-probe-dry-"));
  try {
    const exePath = path.join(tmpDir, "input_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "50", "--dry-run", "--manifest-out", mfPath], {
      stdio: "pipe",
    });
    assert.equal(fs.existsSync(exePath), false);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.format, "PE32+");
    assert.equal(mf.machine, "AMD64");
    assert.equal(mf.marker, "INPUT_PROBE_OK");
    assert.equal(mf.holdMs, 50);
    assert.deepEqual(mf.defines, { INPUT_PROBE_HOLD_MS: 50 });
    assert.deepEqual(mf.events, ["WM_KEYDOWN", "WM_MOUSEMOVE", "WM_LBUTTONDOWN"]);
    assert.equal(mf.dryRun, true);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "-1", "--dry-run"], { stdio: "pipe" });
    });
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

test("build-input-probe.py compiles valid PE32+ input_probe.exe with WM_KEYDOWN/WM_MOUSEMOVE loop", () => {
  const src = fs.readFileSync(BUILD_SCRIPT, "utf8");
  assert.match(src, /0x0201u\s*\/\*\s*WM_LBUTTONDOWN\s*\*\//);
  assert.match(src, /#if INPUT_PROBE_HOLD_MS > 0[\s\S]*?Sleep\(\(DWORD\)INPUT_PROBE_HOLD_MS\)/);
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "input-probe-build-"));
  try {
    const exePath = path.join(tmpDir, "input_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--manifest-out", mfPath], { stdio: "pipe" });
    assertValidPe32Plus(exePath);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.dryRun, false);
    assert.ok(mf.sizeBytes > 0);
    assert.ok(mf.sha256);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
