import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..");
const BUILDER = path.join(REPO_ROOT, "scripts", "build-startup-split-probe.py");

function assertPe32PlusAmd64(exePath, expectedSubsystem = 3) {
  const buf = fs.readFileSync(exePath);
  assert.equal(buf.subarray(0, 2).toString("ascii"), "MZ");
  const peOff = buf.readUInt32LE(0x3c);
  assert.equal(buf.subarray(peOff, peOff + 4).toString("ascii"), "PE\0\0");
  const machine = buf.readUInt16LE(peOff + 4);
  assert.equal(machine, 0x8664);
  const optMagic = buf.readUInt16LE(peOff + 24);
  assert.equal(optMagic, 0x20b);
  const subsystem = buf.readUInt16LE(peOff + 24 + 68);
  assert.equal(subsystem, expectedSubsystem);
  return buf;
}

test("build-startup-split-probe.py builds valid PE32+ pe_noop.exe and pe_win.exe with expected markers", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "startup-split-probe-test-"));
  const outDir = path.join(dir, "out");
  const manifestPath = path.join(dir, "manifest.json");
  try {
    execFileSync("python3", [BUILDER, "--output-dir", outDir, "--manifest-out", manifestPath], {
      cwd: REPO_ROOT,
      encoding: "utf8",
    });

    const noopPath = path.join(outDir, "pe_noop.exe");
    const winPath = path.join(outDir, "pe_win.exe");
    assert.ok(fs.existsSync(noopPath), "pe_noop.exe missing");
    assert.ok(fs.existsSync(winPath), "pe_win.exe missing");

    const noopBuf = assertPe32PlusAmd64(noopPath);
    const winBuf = assertPe32PlusAmd64(winPath);

    assert.ok(noopBuf.includes(Buffer.from("SPLIT_NOOP_ENTRY", "ascii")));
    assert.ok(noopBuf.includes(Buffer.from("KERNEL32.dll", "ascii")));
    assert.ok(!noopBuf.includes(Buffer.from("USER32.dll", "ascii")));

    assert.ok(winBuf.includes(Buffer.from("SPLIT_WIN_ENTRY", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("SPLIT_WIN_CREATEWIN_OK", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("SPLIT_WIN_FIRST_MSG_OK", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("USER32.dll", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("RegisterClassExA", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("CreateWindowExA", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("PeekMessageA", "ascii")));

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.format, "PE32+");
    assert.equal(manifest.machine, "AMD64");
    assert.equal(manifest.dryRun, false);
    assert.equal(manifest.executables.pe_noop.sizeBytes, noopBuf.length);
    assert.equal(manifest.executables.pe_win.sizeBytes, winBuf.length);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("build-startup-split-probe.py --dry-run emits manifest without writing executables", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "startup-split-dry-"));
  const outDir = path.join(dir, "out");
  const manifestPath = path.join(dir, "manifest.json");
  try {
    execFileSync("python3", [BUILDER, "--output-dir", outDir, "--dry-run", "--manifest-out", manifestPath], {
      cwd: REPO_ROOT,
      encoding: "utf8",
    });
    assert.ok(!fs.existsSync(path.join(outDir, "pe_noop.exe")));
    assert.ok(!fs.existsSync(path.join(outDir, "pe_win.exe")));
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.dryRun, true);
    assert.equal(manifest.executables.pe_noop.sizeBytes, null);
    assert.equal(manifest.executables.pe_win.sizeBytes, null);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("build-startup-split-probe.py --win-subsystem windows emits Subsystem=2 for pe_win.exe while keeping pe_noop.exe Subsystem=3", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "startup-split-win-gui-"));
  const outDir = path.join(dir, "out");
  const manifestPath = path.join(dir, "manifest.json");
  try {
    execFileSync("python3", [BUILDER, "--output-dir", outDir, "--win-subsystem", "windows", "--manifest-out", manifestPath], {
      cwd: REPO_ROOT,
      encoding: "utf8",
    });
    const noopBuf = assertPe32PlusAmd64(path.join(outDir, "pe_noop.exe"), 3);
    const winBuf = assertPe32PlusAmd64(path.join(outDir, "pe_win.exe"), 2);
    assert.ok(noopBuf.includes(Buffer.from("GetStdHandle", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("GetStdHandle", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("WriteFile", "ascii")));
    assert.ok(winBuf.includes(Buffer.from("FlushFileBuffers", "ascii")));

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.winSubsystem, "windows");
    assert.equal(manifest.subsystem, "WINDOWS_GUI");
    assert.equal(manifest.executables.pe_noop.subsystem, "WINDOWS_CUI");
    assert.equal(manifest.executables.pe_win.subsystem, "WINDOWS_GUI");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
