// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const ASSEMBLE_SCRIPT = path.join(REPO_ROOT, "scripts", "assemble-wine-rootfs.py");

test("assemble-wine-rootfs.py preserves --dxvk-runner-profile, DXVK d3d11.dll, and --d3d11-triangle under --slim-rootfs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wine-rootfs-slim-d11-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const rootfs = path.join(workDir, "rootfs");
    const wineWin64 = path.join(rootfs, "usr/lib/x86_64-linux-gnu/wine/x86_64-windows");
    const docDir = path.join(rootfs, "usr/share/doc/fake-pkg");
    fs.mkdirSync(wineWin64, { recursive: true });
    fs.mkdirSync(docDir, { recursive: true });
    fs.writeFileSync(path.join(wineWin64, "kernel32.dll"), "WINE-KERNEL32-IDENTICAL");
    fs.writeFileSync(path.join(wineWin64, "d3d11.dll"), "WINE-BUILTIN-D3D11");
    fs.writeFileSync(path.join(docDir, "README"), "prune-me");

    const preseed = path.join(tmpDir, "preseed");
    const preseedSys32 = path.join(preseed, "drive_c/windows/system32");
    fs.mkdirSync(preseedSys32, { recursive: true });
    fs.writeFileSync(path.join(preseedSys32, "kernel32.dll"), "WINE-KERNEL32-IDENTICAL");
    fs.writeFileSync(path.join(preseedSys32, "d3d11.dll"), "WINE-BUILTIN-D3D11");

    const dxvkSrc = path.join(tmpDir, "dxvk-src");
    fs.mkdirSync(path.join(dxvkSrc, "dxvk-2.4.1/x64"), { recursive: true });
    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      fs.writeFileSync(path.join(dxvkSrc, "dxvk-2.4.1/x64", dll), `MZ-DXVK-${dll}`);
    }
    const dxvkTar = path.join(tmpDir, "dxvk.tar.gz");
    execFileSync("tar", ["-czf", dxvkTar, "-C", dxvkSrc, "dxvk-2.4.1"]);

    const d11Exe = path.join(tmpDir, "d3d11_triangle.exe");
    fs.writeFileSync(d11Exe, Buffer.from("MZ-D3D11-TRIANGLE-SLIM"));

    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        ASSEMBLE_SCRIPT,
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseed,
        "--dxvk-tarball",
        dxvkTar,
        "--d3d11-triangle",
        d11Exe,
        "--dxvk-runner-profile",
        "d3d11-triangle",
        "--slim-rootfs",
        "--manifest-out",
        manifestPath,
      ],
      { stdio: "pipe" },
    );

    const mf = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(mf.slimRootfs, true);
    assert.equal(mf.dedupedSystem32Dlls, 1);
    assert.equal(mf.dxvkRunnerProfile, "etc/dxvk-runner-profile");
    assert.equal(mf.dxvkRunnerProfileValue, "d3d11-triangle");
    assert.equal(mf.d3d11Triangle, "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe");

    // Non-runtime docs pruned
    assert.equal(fs.existsSync(path.join(rootfs, "usr/share/doc")), false);

    // Identical kernel32.dll hardlink-deduped, distinct DXVK d3d11.dll NOT hardlinked to Wine builtin
    const sysK32 = path.join(rootfs, "tmp/wineprefix/drive_c/windows/system32/kernel32.dll");
    const sysD3d11 = path.join(rootfs, "tmp/wineprefix/drive_c/windows/system32/d3d11.dll");
    assert.equal(fs.statSync(sysK32).ino, fs.statSync(path.join(wineWin64, "kernel32.dll")).ino);
    assert.notEqual(fs.statSync(sysD3d11).ino, fs.statSync(path.join(wineWin64, "d3d11.dll")).ino);
    assert.equal(fs.readFileSync(sysD3d11, "utf8"), "MZ-DXVK-d3d11.dll");

    // Profile and d3d11_triangle.exe preserved with expected modes
    assert.equal(fs.readFileSync(path.join(rootfs, mf.dxvkRunnerProfile), "utf8"), "d3d11-triangle\n");
    const stagedExe = path.join(rootfs, mf.d3d11Triangle);
    assert.equal(fs.readFileSync(stagedExe).equals(fs.readFileSync(d11Exe)), true);
    assert.equal(fs.statSync(stagedExe).mode & 0o777, 0o755);

    // --dry-run with --slim-rootfs + --dxvk-runner-profile + --d3d11-triangle
    const dryMfPath = path.join(tmpDir, "dry-manifest.json");
    execFileSync(
      "python3",
      [
        ASSEMBLE_SCRIPT,
        "--work-dir",
        path.join(tmpDir, "work-dry"),
        "--d3d11-triangle",
        d11Exe,
        "--dxvk-runner-profile",
        "d3d11-triangle",
        "--slim-rootfs",
        "--dry-run",
        "--manifest-out",
        dryMfPath,
      ],
      { stdio: "pipe" },
    );
    const dryMf = JSON.parse(fs.readFileSync(dryMfPath, "utf8"));
    assert.equal(dryMf.dryRun, true);
    assert.equal(dryMf.slimRootfs, true);
    assert.equal(dryMf.dxvkRunnerProfileValue, "d3d11-triangle");
    assert.equal(dryMf.d3d11Triangle, "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py rejects missing/empty/directory --d3d9-triangle, --dxvk-probe, and --dxvk-tarball inputs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wine-rootfs-errs-"));
  try {
    const emptyFile = path.join(tmpDir, "empty.bin");
    const missingFile = path.join(tmpDir, "does-not-exist.exe");
    fs.writeFileSync(emptyFile, Buffer.alloc(0));

    // 1. Directory or empty --d3d9-triangle rejected
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w1"), "--d3d9-triangle", tmpDir],
          { stdio: "pipe" },
        );
      },
      (err) => /--d3d9-triangle must be a regular file/i.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w2"), "--d3d9-triangle", emptyFile],
          { stdio: "pipe" },
        );
      },
      (err) => /--d3d9-triangle must not be empty/i.test(String(err.stderr)),
    );

    // 2. Directory or empty --dxvk-probe rejected
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w3"), "--dxvk-probe", tmpDir],
          { stdio: "pipe" },
        );
      },
      (err) => /--dxvk-probe must be a regular file/i.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w4"), "--dxvk-probe", emptyFile],
          { stdio: "pipe" },
        );
      },
      (err) => /--dxvk-probe must not be empty/i.test(String(err.stderr)),
    );

    // 3. Directory, empty, or missing --dxvk-tarball rejected
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w5"), "--dxvk-tarball", tmpDir],
          { stdio: "pipe" },
        );
      },
      (err) => /--dxvk-tarball must be a regular file/i.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w6"), "--dxvk-tarball", emptyFile],
          { stdio: "pipe" },
        );
      },
      (err) => /--dxvk-tarball must not be empty/i.test(String(err.stderr)),
    );
    assert.throws(() => {
      execFileSync(
        "python3",
        [ASSEMBLE_SCRIPT, "--work-dir", path.join(tmpDir, "w7"), "--dxvk-tarball", missingFile],
        { stdio: "pipe" },
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
