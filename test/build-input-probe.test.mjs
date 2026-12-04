// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-input-probe.py");

function assertValidPe32Plus(exePath, { expectPostMessage = true } = {}) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  assert.equal(bytes.readUInt16LE(peOff + 4), 0x8664); // AMD64
  assert.ok(bytes.readUInt16LE(peOff + 20) >= 0xf0, "expected PE32+ SizeOfOptionalHeader >= 0xf0");
  assert.equal(bytes.readUInt16LE(peOff + 24), 0x20b); // PE32+
  assert.ok(bytes.readUInt32LE(peOff + 24 + 16) > 0, "expected non-zero AddressOfEntryPoint");
  assert.equal(bytes.readUInt16LE(peOff + 24 + 68), 3); // WINDOWS_CUI
  assert.ok(bytes.includes(Buffer.from("INPUT_PROBE_OK\n")), "expected INPUT_PROBE_OK string");
  assert.ok(bytes.includes(Buffer.from("KERNEL32.dll")), "expected KERNEL32.dll import");
  assert.ok(bytes.includes(Buffer.from("USER32.dll")), "expected USER32.dll import");
  assert.ok(bytes.includes(Buffer.from("RegisterClassExA")), "expected RegisterClassExA import");
  assert.ok(bytes.includes(Buffer.from("CreateWindowExA")), "expected CreateWindowExA import");
  if (expectPostMessage) {
    assert.ok(bytes.includes(Buffer.from("PostMessageA")), "expected PostMessageA import");
  } else {
    assert.equal(bytes.includes(Buffer.from("PostMessageA")), false, "expected no PostMessageA import in --external mode");
  }
  assert.ok(bytes.includes(Buffer.from("PeekMessageA")), "expected PeekMessageA import");
  assert.ok(bytes.includes(Buffer.from("TranslateMessage")), "expected TranslateMessage import");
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
    assert.deepEqual(mf.markers, ["INPUT_KEY_OK", "INPUT_MOUSE_MOVE_OK", "INPUT_MOUSE_CLICK_OK", "INPUT_PROBE_OK"]);
    assert.equal(mf.external, false);
    assert.equal(mf.holdMs, 50);
    assert.deepEqual(mf.defines, { INPUT_PROBE_HOLD_MS: 50, INPUT_PROBE_SELF_POST: 1, INPUT_PROBE_TIMEOUT_MS: 15000 });
    assert.deepEqual(mf.events, ["WM_KEYDOWN", "WM_MOUSEMOVE", "WM_LBUTTONDOWN"]);
    assert.equal(mf.dryRun, true);

    const extMfPath = path.join(tmpDir, "ext_manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--external", "--timeout-ms", "8000", "--dry-run", "--manifest-out", extMfPath], {
      stdio: "pipe",
    });
    const extMf = JSON.parse(fs.readFileSync(extMfPath, "utf8"));
    assert.equal(extMf.external, true);
    assert.equal(extMf.timeoutMs, 8000);
    assert.equal(extMf.defines.INPUT_PROBE_SELF_POST, 0);

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--timeout-ms", "50", "--dry-run"], { stdio: "pipe" });
    });
    assert.throws(
      () => {
        execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--timeout-ms", "4294967296", "--dry-run"], {
          stdio: "pipe",
        });
      },
      (err) => /4294967295/.test(String(err.stderr)),
    );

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
  assert.match(src, /0x00000008u,\s*\/\*\s*WS_EX_TOPMOST\s*\*\/\s*\n\s*cls_name,\s*"FEX Input Probe",\s*\n\s*0x90000000u,\s*\/\*\s*WS_POPUP \| WS_VISIBLE\s*\*\/\s*\n\s*0,\s*0,\s*640,\s*480/);
  assert.match(src, /0x0201u\s*\/\*\s*WM_LBUTTONDOWN\s*\*\//);
  assert.match(src, /#if INPUT_PROBE_HOLD_MS > 0[\s\S]*?Sleep\(\(DWORD\)INPUT_PROBE_HOLD_MS\)/);
  assert.match(src, /SetForegroundWindow\(hwnd\)/);
  assert.match(src, /SetFocus\(hwnd\)/);
  assert.match(src, /INPUT_KEY_OK/);
  assert.match(src, /INPUT_MOUSE_MOVE_OK/);
  assert.match(src, /INPUT_MOUSE_CLICK_OK/);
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

    const extExe = path.join(tmpDir, "input_probe_ext.exe");
    const extBuildMf = path.join(tmpDir, "ext_build_manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--external", "--timeout-ms", "5000", "--output", extExe, "--manifest-out", extBuildMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(extExe, { expectPostMessage: false });
    const extBytes = fs.readFileSync(extExe);
    assert.ok(extBytes.includes(Buffer.from("INPUT_PROBE_READY\n")), "expected INPUT_PROBE_READY string");
    assert.ok(extBytes.includes(Buffer.from("INPUT_PROBE_FAIL=timeout\n")), "expected INPUT_PROBE_FAIL=timeout string");
    assert.ok(extBytes.includes(Buffer.from("INPUT_PROBE_STATE=key:0,move:0,click:0\n")), "expected INPUT_PROBE_STATE diagnostic");
    assert.ok(extBytes.includes(Buffer.from("GetTickCount64")), "expected GetTickCount64 import in --external build");
    const parsedExtMf = JSON.parse(fs.readFileSync(extBuildMf, "utf8"));
    assert.equal(parsedExtMf.external, true);
    assert.equal(parsedExtMf.timeoutMs, 5000);
    assert.equal(parsedExtMf.defines.INPUT_PROBE_SELF_POST, 0);

    const extExe2 = path.join(tmpDir, "input_probe_ext_2.exe");
    const extBuildMf2 = path.join(tmpDir, "ext_build_manifest_2.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--external", "--timeout-ms", "5000", "--output", extExe2, "--manifest-out", extBuildMf2],
      { stdio: "pipe" },
    );
    assert.equal(extBytes.equals(fs.readFileSync(extExe2)), true, "consecutive --external builds must be deterministic");
    assert.equal(JSON.parse(fs.readFileSync(extBuildMf2, "utf8")).sha256, parsedExtMf.sha256);

    const defExtMf = path.join(tmpDir, "ext_default_manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--external", "--dry-run", "--output", path.join(tmpDir, "unused.exe"), "--manifest-out", defExtMf],
      { stdio: "pipe" },
    );
    const defExt = JSON.parse(fs.readFileSync(defExtMf, "utf8"));
    assert.equal(defExt.timeoutMs, 45000);
    assert.equal(defExt.defines.INPUT_PROBE_TIMEOUT_MS, 45000);
    assert.match(
      src,
      /if \(g_got_keydown && g_got_mousemove && g_got_lbuttondown\) break;[\s\S]*?INPUT_PROBE_OK\\n[\s\S]*?TerminateProcess\(GetCurrentProcess\(\), 0\);/,
    );

    const holdExe = path.join(tmpDir, "input_probe_hold.exe");
    const holdMf = path.join(tmpDir, "hold_manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--hold-ms", "25", "--output", holdExe, "--manifest-out", holdMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(holdExe, { expectPostMessage: true });
    const parsedHoldMf = JSON.parse(fs.readFileSync(holdMf, "utf8"));
    assert.equal(parsedHoldMf.holdMs, 25);
    assert.equal(parsedHoldMf.defines.INPUT_PROBE_HOLD_MS, 25);
    assert.equal(parsedHoldMf.defines.INPUT_PROBE_SELF_POST, 1);

    execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, pathlib
spec = importlib.util.spec_from_file_location("bip", ${JSON.stringify(BUILD_SCRIPT)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
for bad in (b"", b"NOPE", b"MZ" + b"\\x00" * 62):
    try:
        mod.verify_pe64_header(bad)
        raise AssertionError("expected RuntimeError")
    except RuntimeError:
        pass
`,
      ],
      { stdio: "pipe" },
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
