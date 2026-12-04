// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-audio-probe.py");
const FIXTURE_C = path.join(REPO_ROOT, "test", "fixtures", "audio-probe-win64.c");

function assertValidPe32Plus(exePath, { expectedSubsystem = 3 } = {}) {
  const bytes = fs.readFileSync(exePath);
  assert.ok(bytes.byteLength >= 512, "PE32+ file too small");
  assert.equal(bytes[0], 0x4d); // 'M'
  assert.equal(bytes[1], 0x5a); // 'Z'
  const peOff = bytes.readUInt32LE(0x3c);
  assert.equal(bytes.toString("ascii", peOff, peOff + 4), "PE\0\0");
  assert.equal(bytes.readUInt16LE(peOff + 4), 0x8664); // AMD64
  assert.equal(bytes.readUInt16LE(peOff + 24), 0x20b); // PE32+
  assert.equal(bytes.readUInt16LE(peOff + 24 + 68), expectedSubsystem);
  assert.ok(bytes.includes(Buffer.from("WINMM.dll")), "expected WINMM.dll import");
  assert.ok(bytes.includes(Buffer.from("waveOutOpen")), "expected waveOutOpen import");
  assert.ok(bytes.includes(Buffer.from("waveOutWrite")), "expected waveOutWrite import");
  assert.ok(bytes.includes(Buffer.from("waveOutReset")), "expected waveOutReset import");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_OPEN_OK\n")), "expected AUDIO_PROBE_OPEN_OK");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_WRITE_OK\n")), "expected AUDIO_PROBE_WRITE_OK");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_WHDR_DONE=1\n")), "expected AUDIO_PROBE_WHDR_DONE=1 diagnostic");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_WHDR_DONE=0\n")), "expected AUDIO_PROBE_WHDR_DONE=0 diagnostic");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_WAIT_MS=")), "expected AUDIO_PROBE_WAIT_MS= diagnostic");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_")), "expected AUDIO_PROBE_ failure prefix");
  assert.ok(bytes.includes(Buffer.from("OPEN")), "expected OPEN stage string");
  assert.ok(bytes.includes(Buffer.from("PREPARE")), "expected PREPARE stage string");
  assert.ok(bytes.includes(Buffer.from("WRITE")), "expected WRITE stage string");
  assert.ok(bytes.includes(Buffer.from("UNPREPARE")), "expected UNPREPARE stage string");
  assert.ok(bytes.includes(Buffer.from("CLOSE")), "expected CLOSE stage string");
  assert.ok(bytes.includes(Buffer.from("_FAIL=0x")), "expected _FAIL=0x diagnostic");
  assert.ok(bytes.includes(Buffer.from("AUDIO_PROBE_OK\n")), "expected AUDIO_PROBE_OK");
}

test("build-audio-probe.py --dry-run emits manifest and rejects invalid options", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "audio-probe-dry-"));
  try {
    const exePath = path.join(tmpDir, "audio_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "25", "--dry-run", "--manifest-out", mfPath],
      { stdio: "pipe" },
    );
    assert.equal(fs.existsSync(exePath), false);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.format, "PE32+");
    assert.equal(mf.machine, "AMD64");
    assert.deepEqual(mf.markers, ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"]);
    assert.deepEqual(mf.whdrDoneMarkers, ["AUDIO_PROBE_WHDR_DONE=1", "AUDIO_PROBE_WHDR_DONE=0"]);
    assert.deepEqual(mf.failureStages, ["OPEN", "PREPARE", "WRITE", "UNPREPARE", "CLOSE"]);
    assert.equal(mf.sampleRate, 44100);
    assert.equal(mf.channels, 1);
    assert.equal(mf.bitsPerSample, 16);
    assert.equal(mf.holdMs, 25);
    assert.equal(mf.dryRun, true);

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

test("audio-probe-win64.c uses packed WAVEFORMATEX and waveOut* lifecycle", () => {
  const src = fs.readFileSync(FIXTURE_C, "utf8");
  assert.match(src, /__attribute__\(\(packed\)\)/);
  assert.match(src, /wfx\.wFormatTag\s*=\s*1;/);
  assert.match(src, /wfx\.nChannels\s*=\s*1;/);
  assert.match(src, /wfx\.nSamplesPerSec\s*=\s*44100;/);
  assert.match(src, /wfx\.wBitsPerSample\s*=\s*16;/);
  assert.match(src, /wfx\.nBlockAlign\s*=\s*2;/);
  assert.match(src, /wfx\.nAvgBytesPerSec\s*=\s*88200;/);
  assert.match(src, /int16_t pcm\[4410\];/);
  assert.match(src, /AUDIO_PROBE_WHDR_DONE=1\\n/);
  assert.match(src, /AUDIO_PROBE_WHDR_DONE=0\\n/);
  assert.match(src, /AUDIO_PROBE_WAIT_MS=/);
  assert.match(src, /90000u/);
  assert.match(src, /AUDIO_PROBE_OK\\n/);
  assert.match(src, /waveOutOpen\(/);
  assert.match(src, /waveOutPrepareHeader\(/);
  assert.match(src, /waveOutWrite\(/);
  assert.match(src, /volatile const DWORD\*\)&wh1\.dwFlags/);
  assert.match(src, /waveOutReset\(/);
  assert.match(src, /waveOutUnprepareHeader\(/);
  assert.match(src, /waveOutClose\(/);
});

test("build-audio-probe.py compiles valid PE32+ audio_probe.exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "audio-probe-build-"));
  try {
    const exePath = path.join(tmpDir, "audio_probe.exe");
    const mfPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath, "--hold-ms", "250", "--manifest-out", mfPath], {
      stdio: "pipe",
    });
    assertValidPe32Plus(exePath);
    const mf = JSON.parse(fs.readFileSync(mfPath, "utf8"));
    assert.equal(mf.dryRun, false);
    assert.equal(mf.holdMs, 250);
    assert.ok(mf.sizeBytes > 0);
    assert.ok(mf.sha256);

    const exePath2 = path.join(tmpDir, "audio_probe_2.exe");
    const mfPath2 = path.join(tmpDir, "manifest_2.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exePath2, "--hold-ms", "250", "--manifest-out", mfPath2], {
      stdio: "pipe",
    });
    assert.equal(
      fs.readFileSync(exePath).equals(fs.readFileSync(exePath2)),
      true,
      "consecutive audio-probe builds should be byte-for-byte deterministic",
    );
    assert.equal(JSON.parse(fs.readFileSync(mfPath2, "utf8")).sha256, mf.sha256);

    const exeZero = path.join(tmpDir, "audio_probe_0.exe");
    const mfZero = path.join(tmpDir, "manifest_0.json");
    execFileSync("python3", [BUILD_SCRIPT, "--output", exeZero, "--hold-ms", "0", "--manifest-out", mfZero], {
      stdio: "pipe",
    });
    assertValidPe32Plus(exeZero);
    const mf0 = JSON.parse(fs.readFileSync(mfZero, "utf8"));
    assert.deepEqual(mf0.defines, { AUDIO_PROBE_HOLD_MS: 0 });
    assert.notEqual(mf0.sha256, mf.sha256);

    const guiExe = path.join(tmpDir, "audio_probe_gui.exe");
    const guiMf = path.join(tmpDir, "manifest_gui.json");
    execFileSync(
      "python3",
      [BUILD_SCRIPT, "--output", guiExe, "--subsystem", "windows", "--manifest-out", guiMf],
      { stdio: "pipe" },
    );
    assertValidPe32Plus(guiExe, { expectedSubsystem: 2 });
    const parsedGuiMf = JSON.parse(fs.readFileSync(guiMf, "utf8"));
    assert.equal(parsedGuiMf.subsystem, "WINDOWS_GUI");

    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--output", path.join(tmpDir, "missing_clang.exe")], {
        stdio: "pipe",
        env: { ...process.env, CLANG: path.join(tmpDir, "nonexistent-clang") },
      });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
