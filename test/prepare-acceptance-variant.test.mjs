// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const PREPARE_SCRIPT = path.join(REPO_ROOT, "scripts", "prepare-acceptance-variant.py");
const BUILD_D3D11_SCRIPT = path.join(REPO_ROOT, "scripts", "build-d3d11-triangle.py");
const ASSEMBLE_SCRIPT = path.join(REPO_ROOT, "scripts", "assemble-wine-rootfs.py");

function debugfsCat(imagePath, ext4Path) {
  return execFileSync("debugfs", ["-R", `cat "${ext4Path}"`, imagePath]);
}

function debugfsStat(imagePath, ext4Path) {
  return execFileSync("debugfs", ["-R", `stat "${ext4Path}"`, imagePath], { encoding: "utf8" });
}

function createBaseExt4(tmpDir) {
  const seedDir = path.join(tmpDir, "seed");
  const sys32 = path.join(seedDir, "tmp", "wineprefix", "drive_c", "windows", "system32");
  const etcDir = path.join(seedDir, "etc");
  fs.mkdirSync(sys32, { recursive: true });
  fs.mkdirSync(etcDir, { recursive: true });
  fs.writeFileSync(path.join(sys32, "d3d9_triangle.exe"), Buffer.from("MZ-ORIGINAL-D3D9-DRAW"));
  fs.writeFileSync(path.join(etcDir, "dxvk-runner-profile"), "d3d9-triangle\n");

  const baseImg = path.join(tmpDir, "base.ext4");
  execFileSync(
    "mke2fs",
    ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "4M"],
    { stdio: "pipe" },
  );
  return baseImg;
}

test("prepare-acceptance-variant.py clones base ext4, overwrites d3d9_triangle.exe with no-draw PE, and leaves base untouched", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-test-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const baseBytesBefore = fs.readFileSync(baseImg);
    const noDrawPe = path.join(tmpDir, "d3d9-triangle-nodraw.exe");
    const noDrawPayload = Buffer.from("MZ-NODRAW-PE-PAYLOAD-1234567890");
    fs.writeFileSync(noDrawPe, noDrawPayload);

    const outImg = path.join(tmpDir, "w119-wine-d3d9-nodraw.ext4");
    const jsonOut = path.join(tmpDir, "summary.json");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d9-triangle",
        "--inject-pe",
        noDrawPe,
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );

    const summary = JSON.parse(stdout);
    assert.equal(summary.profile, "d3d9-triangle");
    assert.equal(summary.verifiedFiles.length, 2);
    assert.equal(fs.readFileSync(jsonOut, "utf8").includes("d3d9_triangle.exe"), true);

    // Base image must be completely untouched
    assert.equal(fs.readFileSync(baseImg).equals(baseBytesBefore), true);
    assert.equal(
      debugfsCat(baseImg, "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe").toString("utf8"),
      "MZ-ORIGINAL-D3D9-DRAW",
    );

    // Output image has overwritten PE, mode 0100755, and verified profile
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe").equals(noDrawPayload),
      true,
    );
    assert.match(debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe"), /Mode:\s*0755/);
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "d3d9-triangle\n");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py prepares d3d11-triangle variant and enforces safety guards", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-d11-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const d11Pe = path.join(tmpDir, "d3d11-triangle.exe");
    const d11Payload = Buffer.from("MZ-D3D11-TRIANGLE-PE-XYZ");
    fs.writeFileSync(d11Pe, d11Payload);

    const outImg = path.join(tmpDir, "w119-wine-d11.ext4");
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-triangle",
        "--inject-pe",
        d11Pe,
      ],
      { stdio: "pipe" },
    );

    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe").equals(d11Payload),
      true,
    );
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-triangle\n");

    // Guard: refusing in-place mutation when --base == --output
    assert.throws(() => {
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", baseImg, "--profile", "d3d11-triangle"],
        { stdio: "pipe" },
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --remove deletes stale files idempotently and verifies absence", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-remove-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "w119-removed.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--remove",
        "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe",
        "--remove",
        "/tmp/wineprefix/drive_c/windows/system32/nonexistent.exe",
      ],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.removedFiles.length, 2);
    assert.deepEqual(summary.removedFiles[0], {
      ext4Path: "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe",
      removed: true,
      verifiedAbsent: true,
    });
    assert.deepEqual(summary.removedFiles[1], {
      ext4Path: "/tmp/wineprefix/drive_c/windows/system32/nonexistent.exe",
      removed: false,
      verifiedAbsent: true,
    });

    // Removed file is absent in outImg (debugfs stat does not report Inode:)
    const statOut = debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe");
    assert.equal(statOut.includes("Inode:"), false);

    // Base image still retains original file
    assert.equal(
      debugfsCat(baseImg, "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe").toString("utf8"),
      "MZ-ORIGINAL-D3D9-DRAW",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports D3D11 negative test via --profile d3d11-triangle --inject <nodraw-pe> --negative", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-d11-neg-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    // Inject a stale hyphenated d3d11-triangle.exe into a seeded base image
    const staleImg = path.join(tmpDir, "base-with-stale-d11.ext4");
    const stalePe = path.join(tmpDir, "stale-d11.exe");
    fs.writeFileSync(stalePe, Buffer.from("MZ-STALE-HYPHEN-D3D11"));
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        staleImg,
        "--inject",
        `${stalePe}:/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe`,
      ],
      { stdio: "pipe" },
    );

    const noDrawD11Pe = path.join(tmpDir, "d3d11-triangle-nodraw.exe");
    const noDrawD11Payload = Buffer.from("MZ-D3D11-NODRAW-PE-PAYLOAD");
    fs.writeFileSync(noDrawD11Pe, noDrawD11Payload);

    const outImg = path.join(tmpDir, "w119-wine-d11-nodraw.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        staleImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-triangle",
        "--inject",
        noDrawD11Pe,
        "--negative",
      ],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.profile, "d3d11-triangle");
    assert.equal(summary.negative, true);
    assert.deepEqual(summary.removedFiles, [
      {
        ext4Path: "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe",
        removed: true,
        verifiedAbsent: true,
      },
    ]);

    // Stale hyphenated PE is gone, underscore d3d11_triangle.exe has nodraw payload, profile is d3d11-triangle
    const staleStat = debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe");
    assert.equal(staleStat.includes("Inode:"), false);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe").equals(noDrawD11Payload),
      true,
    );
    assert.match(debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe"), /Mode:\s*0755/);
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-triangle\n");

    // Seeded base still retains stale hyphenated PE untouched
    assert.equal(
      debugfsCat(staleImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe").toString("utf8"),
      "MZ-STALE-HYPHEN-D3D11",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py and build-d3d11-triangle.py reject missing tools and empty/corrupted PE inputs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-err-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const emptyPe = path.join(tmpDir, "empty.exe");
    const badPe = path.join(tmpDir, "corrupt.exe");
    const validPe = path.join(tmpDir, "valid.exe");
    fs.writeFileSync(emptyPe, Buffer.alloc(0));
    fs.writeFileSync(badPe, Buffer.from("NOT-A-PE-HEADER"));
    fs.writeFileSync(validPe, Buffer.from("MZ-VALID-PE"));

    // 1. Empty PE rejected before cloning
    const outEmpty = path.join(tmpDir, "out-empty.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outEmpty, "--profile", "d3d11-triangle", "--inject", emptyPe],
          { stdio: "pipe" },
        );
      },
      (err) => /empty/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outEmpty), false);

    // 2. Non-MZ PE rejected before cloning
    const outBad = path.join(tmpDir, "out-bad.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outBad, "--profile", "d3d11-triangle", "--inject-pe", badPe],
          { stdio: "pipe" },
        );
      },
      (err) => /missing MZ header/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outBad), false);

    // 3. Missing debugfs fails fast before cloning
    const outNoDebugfs = path.join(tmpDir, "out-nodebugfs.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outNoDebugfs, "--profile", "d3d11-triangle", "--inject", validPe],
          { stdio: "pipe", env: { ...process.env, DEBUGFS: "/nonexistent/debugfs" } },
        );
      },
      (err) => /debugfs not found/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outNoDebugfs), false);

    // 4. Missing clang / lld-link fails fast in build-d3d11-triangle.py
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [BUILD_D3D11_SCRIPT, "--output", path.join(tmpDir, "a.exe")],
          { stdio: "pipe", env: { ...process.env, CLANG: "/nonexistent/clang" } },
        );
      },
      (err) => /clang not found/i.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [BUILD_D3D11_SCRIPT, "--output", path.join(tmpDir, "b.exe")],
          { stdio: "pipe", env: { ...process.env, LLD_LINK: "/nonexistent/lld-link" } },
        );
      },
      (err) => /lld-link not found/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py enforces d3d11.dll/dxgi.dll/d3d9.dll DXVK staging and /etc/dxvk-runner-profile invariants", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-rootfs-inv-"));
  try {
    const preseed = path.join(tmpDir, "preseed");
    fs.mkdirSync(path.join(preseed, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseed, "drive_c/windows/system32/kernel32.dll"), "MZ-K32");

    // 1. Valid DXVK tarball + --dxvk-runner-profile stages all DLLs and profile
    const dxvkSrc = path.join(tmpDir, "dxvk-full");
    fs.mkdirSync(path.join(dxvkSrc, "dxvk-2.4.1/x64"), { recursive: true });
    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      fs.writeFileSync(path.join(dxvkSrc, "dxvk-2.4.1/x64", dll), `MZ-${dll}`);
    }
    const fullTar = path.join(tmpDir, "dxvk-full.tar.gz");
    execFileSync("tar", ["-czf", fullTar, "-C", dxvkSrc, "dxvk-2.4.1"]);

    const workDir = path.join(tmpDir, "work-full");
    const manifestPath = path.join(tmpDir, "manifest-full.json");
    execFileSync(
      "python3",
      [
        ASSEMBLE_SCRIPT,
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseed,
        "--dxvk-tarball",
        fullTar,
        "--dxvk-runner-profile",
        "d3d11-triangle",
        "--manifest-out",
        manifestPath,
      ],
      { stdio: "pipe" },
    );

    const mf = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(mf.dxvkRunnerProfile, "d3d11-triangle\n".trim() ? "etc/dxvk-runner-profile" : "");
    assert.equal(mf.dxvkRunnerProfileValue, "d3d11-triangle");
    assert.equal(
      fs.readFileSync(path.join(workDir, "rootfs/etc/dxvk-runner-profile"), "utf8"),
      "d3d11-triangle\n",
    );
    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      assert.equal(
        fs.readFileSync(path.join(workDir, "rootfs/usr/share/dxvk/x64", dll), "utf8"),
        `MZ-${dll}`,
      );
      assert.equal(
        fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/drive_c/windows/system32", dll), "utf8"),
        `MZ-${dll}`,
      );
    }
    const userReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(userReg, /"d3d11"="native,builtin"/);
    assert.match(userReg, /"dxgi"="native,builtin"/);
    assert.match(userReg, /"d3d9"="native,builtin"/);

    // 2. Incomplete DXVK tarball missing d3d11.dll/dxgi.dll fails cleanly
    const dxvkPartial = path.join(tmpDir, "dxvk-partial");
    fs.mkdirSync(path.join(dxvkPartial, "dxvk-2.4.1/x64"), { recursive: true });
    fs.writeFileSync(path.join(dxvkPartial, "dxvk-2.4.1/x64/d3d9.dll"), "MZ-d3d9.dll");
    const partialTar = path.join(tmpDir, "dxvk-partial.tar.gz");
    execFileSync("tar", ["-czf", partialTar, "-C", dxvkPartial, "dxvk-2.4.1"]);

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            ASSEMBLE_SCRIPT,
            "--work-dir",
            path.join(tmpDir, "work-partial"),
            "--preseed-prefix",
            preseed,
            "--dxvk-tarball",
            partialTar,
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /missing required DLL\(s\).*d3d11\.dll.*dxgi\.dll/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile d3d11-triangle --negative no-draw auto-builds and verifies noDraw manifest", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-d11-autobuild-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const staleImg = path.join(tmpDir, "stale-d11.ext4");
    const stalePe = path.join(tmpDir, "stale.exe");
    fs.writeFileSync(stalePe, Buffer.from("MZ-STALE-D3D11"));
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        staleImg,
        "--inject",
        `${stalePe}:/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe`,
      ],
      { stdio: "pipe" },
    );

    const mockBuilder = path.join(tmpDir, "mock-build-d3d11.py");
    fs.writeFileSync(
      mockBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "pathlib.Path(a.output).write_bytes(b'MZ-MOCK-D3D11-NODRAW')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'noDraw': bool(a.no_draw), 'format': 'PE32+'}))",
      ].join("\n") + "\n",
    );

    const outImg = path.join(tmpDir, "w121-d11-nodraw.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        staleImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-triangle",
        "--negative",
        "no-draw",
      ],
      { encoding: "utf8", env: { ...process.env, BUILD_D3D11_SCRIPT: mockBuilder } },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.profile, "d3d11-triangle");
    assert.equal(summary.negative, true);
    assert.equal(summary.negativeMode, "no-draw");
    assert.equal(summary.builtNegativeManifest.noDraw, true);
    assert.equal(summary.removedFiles[0].removed, true);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe").toString("utf8"),
      "MZ-MOCK-D3D11-NODRAW",
    );
    assert.equal(
      debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe").includes("Inode:"),
      false,
    );

    // Builder returning noDraw=false is rejected before cloning
    const badBuilder = path.join(tmpDir, "bad-build-d3d11.py");
    fs.writeFileSync(
      badBuilder,
      fs.readFileSync(mockBuilder, "utf8").replace("bool(a.no_draw)", "False"),
    );
    const badOut = path.join(tmpDir, "bad-out.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            staleImg,
            "--output",
            badOut,
            "--profile",
            "d3d11-triangle",
            "--negative",
            "no-draw",
          ],
          { stdio: "pipe", env: { ...process.env, BUILD_D3D11_SCRIPT: badBuilder } },
        );
      },
      (err) => /noDraw=true/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(badOut), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py and assemble-wine-rootfs.py reject path collisions and low disk space cleanly", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-collide-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "out.ext4");

    // 1. --output pointing to an existing directory is rejected cleanly
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", tmpDir, "--profile", "d3d11-triangle"],
          { stdio: "pipe" },
        );
      },
      (err) => /--output must not be a directory/i.test(String(err.stderr)),
    );

    // 2. --json-out colliding with --base or --output is rejected cleanly
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--profile", "d3d11-triangle", "--json-out", outImg],
          { stdio: "pipe" },
        );
      },
      (err) => /--json-out must not collide/i.test(String(err.stderr)),
    );

    // 3. Low disk space fails fast before cloning
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--profile", "d3d11-triangle"],
          { stdio: "pipe", env: { ...process.env, PREPARE_VARIANT_MIN_FREE_BYTES: String(1024 ** 5) } },
        );
      },
      (err) => /Insufficient disk space/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outImg), false);

    // 4. assemble-wine-rootfs.py rejects --output-ext4 colliding with --manifest-out or low disk space
    const workDir = path.join(tmpDir, "assemble-work");
    const collideManifest = path.join(tmpDir, "collide.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            ASSEMBLE_SCRIPT,
            "--work-dir",
            workDir,
            "--output-ext4",
            collideManifest,
            "--manifest-out",
            collideManifest,
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /--output-ext4 collides/i.test(String(err.stderr)),
    );
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            ASSEMBLE_SCRIPT,
            "--work-dir",
            workDir,
            "--output-ext4",
            path.join(tmpDir, "lowspace.ext4"),
          ],
          { stdio: "pipe", env: { ...process.env, ASSEMBLE_ROOTFS_MIN_FREE_BYTES: String(1024 ** 5) } },
        );
      },
      (err) => /Insufficient disk space/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py keeps --d3d11-triangle + --dxvk-runner-profile + --dxvk-config manifests consistent between dry-run and real staging", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "assemble-d11-manifest-"));
  try {
    const triPe = path.join(tmpDir, "d3d11_triangle.exe");
    const cfgFile = path.join(tmpDir, "dxvk.conf");
    fs.writeFileSync(triPe, Buffer.from("MZ-D3D11-MANIFEST-TEST"));
    fs.writeFileSync(cfgFile, "dxvk.enableStateCache = False\n");

    const dryWork = path.join(tmpDir, "work-dry");
    const dryMfPath = path.join(tmpDir, "dry.json");
    execFileSync(
      "python3",
      [
        ASSEMBLE_SCRIPT,
        "--work-dir",
        dryWork,
        "--d3d11-triangle",
        triPe,
        "--dxvk-runner-profile",
        "d3d11-triangle",
        "--dxvk-config",
        cfgFile,
        "--manifest-out",
        dryMfPath,
        "--dry-run",
      ],
      { stdio: "pipe" },
    );

    const realWork = path.join(tmpDir, "work-real");
    const realMfPath = path.join(tmpDir, "real.json");
    execFileSync(
      "python3",
      [
        ASSEMBLE_SCRIPT,
        "--work-dir",
        realWork,
        "--d3d11-triangle",
        triPe,
        "--dxvk-runner-profile",
        "d3d11-triangle",
        "--dxvk-config",
        cfgFile,
        "--manifest-out",
        realMfPath,
      ],
      { stdio: "pipe" },
    );

    const dryMf = JSON.parse(fs.readFileSync(dryMfPath, "utf8"));
    const realMf = JSON.parse(fs.readFileSync(realMfPath, "utf8"));
    assert.equal(dryMf.dryRun, true);
    assert.equal(realMf.dryRun, false);
    for (const key of ["d3d11Triangle", "dxvkRunnerProfile", "dxvkRunnerProfileValue", "dxvkConfig"]) {
      assert.equal(dryMf[key], realMf[key], `dry-run and real manifest mismatch for ${key}`);
    }
    assert.equal(realMf.d3d11Triangle, "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe");
    assert.equal(realMf.dxvkRunnerProfile, "etc/dxvk-runner-profile");
    assert.equal(realMf.dxvkRunnerProfileValue, "d3d11-triangle");
    assert.equal(realMf.dxvkConfig, "etc/dxvk.conf");

    const stagedPe = path.join(realWork, "rootfs", realMf.d3d11Triangle);
    const stagedProf = path.join(realWork, "rootfs", realMf.dxvkRunnerProfile);
    const stagedCfg = path.join(realWork, "rootfs", realMf.dxvkConfig);
    assert.equal(fs.readFileSync(stagedPe).equals(fs.readFileSync(triPe)), true);
    assert.equal(fs.readFileSync(stagedProf, "utf8"), "d3d11-triangle\n");
    assert.equal(fs.readFileSync(stagedCfg, "utf8"), "dxvk.enableStateCache = False\n");
    assert.equal(fs.statSync(stagedPe).mode & 0o777, 0o755);
    assert.equal(fs.statSync(stagedProf).mode & 0o777, 0o644);
    assert.equal(fs.statSync(stagedCfg).mode & 0o777, 0o644);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports --profile d3d11-triangle --no-draw --dry-run without writing output image", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-nodraw-dry-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "w123-d11-nodraw-dry.ext4");
    const jsonOut = path.join(tmpDir, "dry-summary.json");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-triangle",
        "--no-draw",
        "--dry-run",
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );

    assert.equal(fs.existsSync(outImg), false, "--dry-run must not write output ext4");
    const summary = JSON.parse(stdout);
    assert.equal(summary.dryRun, true);
    assert.equal(summary.profile, "d3d11-triangle");
    assert.equal(summary.negative, true);
    assert.equal(summary.negativeMode, "no-draw");
    assert.equal(summary.builtNegativeManifest.dryRun, true);
    assert.equal(summary.builtNegativeManifest.noDraw, true);
    assert.deepEqual(summary.plannedRemovals, [
      "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe",
    ]);
    assert.deepEqual(summary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe",
    ]);
    assert.deepEqual(summary.removedFiles, []);
    assert.deepEqual(summary.verifiedFiles, []);
    assert.equal(JSON.parse(fs.readFileSync(jsonOut, "utf8")).dryRun, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py rejects --inject non-existent, directory, empty, and non-MZ PE/DLL inputs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-inject-err-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "out.ext4");
    const missingSrc = path.join(tmpDir, "missing.exe");
    const emptyExe = path.join(tmpDir, "empty.exe");
    const badDll = path.join(tmpDir, "bad.dll");
    fs.writeFileSync(emptyExe, Buffer.alloc(0));
    fs.writeFileSync(badDll, Buffer.from("NOT-MZ-DLL"));

    // 1. Non-existent --inject source
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--inject", `${missingSrc}:/tmp/a.exe`],
          { stdio: "pipe" },
        );
      },
      (err) => /--inject source not found/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outImg), false);

    // 2. Directory --inject source
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--inject", `${tmpDir}:/tmp/a.exe`],
          { stdio: "pipe" },
        );
      },
      (err) => /--inject source must be a regular file/i.test(String(err.stderr)),
    );

    // 3. Empty 0-byte --inject .exe target
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--inject", `${emptyExe}:/tmp/a.exe`],
          { stdio: "pipe" },
        );
      },
      (err) => /empty \(0 bytes\)/i.test(String(err.stderr)),
    );

    // 4. Non-MZ --inject .dll target
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--inject", `${badDll}:/tmp/d3d11.dll`],
          { stdio: "pipe" },
        );
      },
      (err) => /missing MZ header/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outImg), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports d3d11-cube, --fast-fontconfig, and --wineserver-wasm64 backup/injection", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w125-"));
  try {
    // Seed base ext4 with an existing /usr/lib/wine/wineserver64 and stale d3d11-cube.exe
    const seedDir = path.join(tmpDir, "seed");
    const sys32 = path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32");
    const wineBinDir = path.join(seedDir, "usr/lib/wine");
    fs.mkdirSync(sys32, { recursive: true });
    fs.mkdirSync(wineBinDir, { recursive: true });
    fs.writeFileSync(path.join(sys32, "d3d11-cube.exe"), Buffer.from("MZ-STALE-CUBE"));
    const origWineserver = Buffer.from("\x7fELF-ORIGINAL-X86_64-WINESERVER");
    fs.writeFileSync(path.join(wineBinDir, "wineserver64"), origWineserver);

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "4M"],
      { stdio: "pipe" },
    );

    const cubePe = path.join(tmpDir, "d3d11_cube.exe");
    const cubePayload = Buffer.from("MZ-D3D11-CUBE-PE");
    fs.writeFileSync(cubePe, cubePayload);

    const wasmServer = path.join(tmpDir, "wineserver-wasm64");
    const wasmPayload = Buffer.from("\x00asm\x01\x00\x00\x00WASM-WINESERVER");
    fs.writeFileSync(wasmServer, wasmPayload);

    const outImg = path.join(tmpDir, "w125-cube-fast.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-cube",
        "--inject",
        cubePe,
        "--negative",
        "--fast-fontconfig",
        "--wineserver-wasm64",
        wasmServer,
      ],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.profile, "d3d11-cube");
    assert.equal(summary.fastFontconfig, true);
    assert.equal(summary.wineserverWasm64, fs.realpathSync(wasmServer));

    // d3d11-cube PE & profile & stale removal
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe").equals(cubePayload),
      true,
    );
    assert.equal(
      debugfsStat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11-cube.exe").includes("Inode:"),
      false,
    );
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-cube\n");

    // --fast-fontconfig
    const fontsConf = debugfsCat(outImg, "/etc/fonts/fonts.conf").toString("utf8");
    assert.match(fontsConf, /<fontconfig>/);
    assert.match(fontsConf, /<cachedir>\/tmp\/fontconfig-cache<\/cachedir>/);
    assert.match(debugfsStat(outImg, "/etc/fonts/fonts.conf"), /Mode:\s*0644/);
    const fcCacheStat = debugfsStat(outImg, "/tmp/fontconfig-cache");
    assert.match(fcCacheStat, /Type:\s*directory/);
    assert.match(fcCacheStat, /Mode:\s*01777/);

    // --wineserver-wasm64 backup + /usr/local/bin/wineserver-wasm64 + /usr/lib/wine/wineserver64 -f wrapper
    assert.equal(debugfsCat(outImg, "/usr/lib/wine/wineserver64.x86_64.bak").equals(origWineserver), true);
    assert.match(debugfsStat(outImg, "/usr/lib/wine/wineserver64.x86_64.bak"), /Mode:\s*0755/);
    assert.equal(debugfsCat(outImg, "/usr/local/bin/wineserver-wasm64").equals(wasmPayload), true);
    assert.match(debugfsStat(outImg, "/usr/local/bin/wineserver-wasm64"), /Mode:\s*0755/);
    const wsWrapperText = debugfsCat(outImg, "/usr/lib/wine/wineserver64").toString("utf8");
    assert.match(debugfsStat(outImg, "/usr/lib/wine/wineserver64"), /Mode:\s*0755/);
    assert.match(wsWrapperText, /^#!\/bin\/sh$/m);
    assert.match(wsWrapperText, /\/usr\/local\/bin\/wineserver-wasm64/);
    assert.match(wsWrapperText, /expected_srv="server-\$\{dev_hex\}-\$\{ino_hex\}"/);
    assert.match(wsWrapperText, /chmod 0700 "\$expected_wine_dir" "\$expected_wine_dir\/\$expected_srv"/);
    assert.match(wsWrapperText, /ln -f "\$sock" "\$expected_wine_dir\/\$expected_srv\/socket"/);

    // Verify wrapper appends -f when absent and avoids duplicate -f when already present
    const testWrapper = path.join(tmpDir, "wineserver64-wrap-test");
    const mockPrintArgs = path.join(tmpDir, "mock-print-args");
    fs.writeFileSync(mockPrintArgs, "#!/bin/sh\nprintf '%s\\n' \"$@\"\n", { mode: 0o755 });
    fs.writeFileSync(testWrapper, wsWrapperText, { mode: 0o755 });
    assert.equal(
      execFileSync("/bin/sh", [testWrapper, "-p"], {
        encoding: "utf8",
        env: {
          PATH: process.env.PATH,
          WINESERVER_WASM64_BIN: mockPrintArgs,
          WINEPREFIX: path.join(tmpDir, "nonexistent-prefix"),
        },
      }),
      "-f\n-p\n",
    );
    assert.equal(
      execFileSync("/bin/sh", [testWrapper, "-f", "-p"], {
        encoding: "utf8",
        env: {
          PATH: process.env.PATH,
          WINESERVER_WASM64_BIN: mockPrintArgs,
          WINEPREFIX: path.join(tmpDir, "nonexistent-prefix"),
        },
      }),
      "-f\n-p\n",
    );

    // Verify wrapper bridges mismatched server-<dev>-<ino> (e.g. /tmp/wine-MISMATCH/server-1-999/socket)
    // to expected /tmp/.wine-<uid>/server-<dev>-<ino>/socket with 0700 permissions
    const bridgeTmp = path.join(tmpDir, "bridge-tmp");
    const bridgePrefix = path.join(tmpDir, "bridge-prefix");
    fs.mkdirSync(bridgeTmp, { recursive: true });
    fs.mkdirSync(bridgePrefix, { recursive: true });
    const mockWsMismatch = path.join(tmpDir, "mock-ws-mismatch");
    fs.writeFileSync(
      mockWsMismatch,
      `#!/bin/sh\nmkdir -p "${bridgeTmp}/wine-MISMATCH/server-1-999"\ntouch "${bridgeTmp}/wine-MISMATCH/server-1-999/socket" "${bridgeTmp}/wine-MISMATCH/server-1-999/lock"\nexit 0\n`,
      { mode: 0o755 },
    );
    execFileSync("/bin/sh", [testWrapper, "-f", "-p"], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINESERVER_WASM64_BIN: mockWsMismatch,
        WINEPREFIX: bridgePrefix,
        WINESERVER_TMP_ROOT: bridgeTmp,
      },
    });
    const uidStr = String(process.getuid());
    const expectedWineDir = path.join(bridgeTmp, `.wine-${uidStr}`);
    assert.equal(fs.statSync(expectedWineDir).mode & 0o777, 0o700);
    const devHex = execFileSync("stat", ["-c", "%D", bridgePrefix], { encoding: "utf8" }).trim();
    const inoHex = Number(execFileSync("stat", ["-c", "%i", bridgePrefix], { encoding: "utf8" }).trim()).toString(16);
    const expectedSrvDir = path.join(expectedWineDir, `server-${devHex}-${inoHex}`);
    assert.equal(fs.lstatSync(expectedSrvDir).isDirectory(), true);
    assert.equal(fs.statSync(expectedSrvDir).mode & 0o777, 0o700);
    const bridgedSock = path.join(expectedSrvDir, "socket");
    const bridgedLock = path.join(expectedSrvDir, "lock");
    assert.equal(fs.existsSync(bridgedSock), true);
    assert.equal(fs.existsSync(bridgedLock), true);
    assert.equal(fs.statSync(bridgedSock).ino, fs.statSync(path.join(bridgeTmp, "wine-MISMATCH/server-1-999/socket")).ino);
    assert.equal(fs.statSync(bridgedLock).ino, fs.statSync(path.join(bridgeTmp, "wine-MISMATCH/server-1-999/lock")).ino);

    // Re-running on outImg preserves existing .x86_64.bak instead of overwriting it with wrapper/wasmPayload
    const wasmServer2 = path.join(tmpDir, "wineserver-wasm64-v2");
    const wasmPayload2 = Buffer.from("\x00asm\x01\x00\x00\x00WASM-WINESERVER-V2");
    fs.writeFileSync(wasmServer2, wasmPayload2);
    const outImg2 = path.join(tmpDir, "w125-cube-fast-v2.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", outImg, "--output", outImg2, "--wineserver-wasm64", wasmServer2],
      { stdio: "pipe" },
    );
    assert.equal(debugfsCat(outImg2, "/usr/lib/wine/wineserver64.x86_64.bak").equals(origWineserver), true);
    assert.equal(debugfsCat(outImg2, "/usr/local/bin/wineserver-wasm64").equals(wasmPayload2), true);

    // Invalid wineserver magic rejected before cloning
    const badWs = path.join(tmpDir, "bad-ws");
    fs.writeFileSync(badWs, Buffer.from("NOT-WASM-OR-ELF"));
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", path.join(tmpDir, "bad-ws.ext4"), "--wineserver-wasm64", badWs],
          { stdio: "pipe" },
        );
      },
      (err) => /valid Wasm.*or ELF/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --fast-boot injects fast wine-x11-run, fonts.conf, and pre-sets Graphics=x11 in user.reg", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-fast-boot-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const prefixDir = path.join(seedDir, "tmp/wineprefix");
    fs.mkdirSync(prefixDir, { recursive: true });
    fs.writeFileSync(
      path.join(prefixDir, "user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n',
    );

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "4M"],
      { stdio: "pipe" },
    );

    const outImg = path.join(tmpDir, "fast-boot.ext4");
    const stdout = execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--fast-boot"],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.fastFontconfig, true);
    assert.equal(summary.fastWineX11, true);

    const fontsConf = debugfsCat(outImg, "/etc/fonts/fonts.conf").toString("utf8");
    assert.match(fontsConf, /<fontconfig>/);

    const x11Run = debugfsCat(outImg, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.match(debugfsStat(outImg, "/usr/local/bin/wine-x11-run"), /Mode:\s*0755/);
    assert.match(x11Run, /command -v grep >\/dev\/null 2>&1 && grep -qx/);
    assert.match(x11Run, /command -v awk >\/dev\/null 2>&1/);
    assert.doesNotMatch(x11Run, /while\s+IFS=\s*read\b/);

    const userReg = debugfsCat(outImg, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(userReg, /^"Graphics"="x11"$/m);
    assert.doesNotMatch(userReg, /wayland,x11/);
    assert.match(debugfsStat(outImg, "/tmp/wineprefix/user.reg"), /Mode:\s*0644/);

    // --fast-boot --dry-run plans fonts.conf and wine-x11-run without creating output
    const dryOut = path.join(tmpDir, "dry-fast-boot.ext4");
    const dryJson = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--fast-boot", "--dry-run"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(dryJson.dryRun, true);
    assert.equal(dryJson.fastBoot, true);
    assert.deepEqual(dryJson.plannedWrites, ["/etc/fonts/fonts.conf", "/usr/local/bin/wine-x11-run"]);
    assert.equal(fs.existsSync(dryOut), false);

    // When [Software\\Wine\\Drivers] is missing in user.reg, --fast-wine-x11 appends it cleanly
    const seedMissingDrv = path.join(tmpDir, "seed-missing-drv");
    fs.mkdirSync(path.join(seedMissingDrv, "tmp/wineprefix"), { recursive: true });
    fs.writeFileSync(path.join(seedMissingDrv, "tmp/wineprefix/user.reg"), "WINE REGISTRY Version 2\n\n");
    const missingDrvBase = path.join(tmpDir, "missing-drv-base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedMissingDrv, "-m", "0", "-F", missingDrvBase, "4M"],
      { stdio: "pipe" },
    );
    const missingDrvOut = path.join(tmpDir, "missing-drv-out.ext4");
    execFileSync("python3", [PREPARE_SCRIPT, "--base", missingDrvBase, "--output", missingDrvOut, "--fast-wine-x11"], {
      stdio: "pipe",
    });
    const appendedReg = debugfsCat(missingDrvOut, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(appendedReg, /\[Software\\\\Wine\\\\Drivers\]\n"Graphics"="x11"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --fast-boot --wineserver-wasm64 --profile d3d11-cube --inject is idempotent across re-runs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-combo-idempotent-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const sys32 = path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32");
    const wineBinDir = path.join(seedDir, "usr/lib/wine");
    const preFcCache = path.join(seedDir, "tmp/fontconfig-cache");
    fs.mkdirSync(sys32, { recursive: true });
    fs.mkdirSync(wineBinDir, { recursive: true });
    fs.mkdirSync(preFcCache, { recursive: true, mode: 0o755 });
    const origWineserver = Buffer.from("\x7fELF-ORIGINAL-X86_64-WINESERVER");
    fs.writeFileSync(path.join(wineBinDir, "wineserver64"), origWineserver);
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n',
    );

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "4M"],
      { stdio: "pipe" },
    );

    const cubeV1 = path.join(tmpDir, "cube_v1.exe");
    const cubeV1Bytes = Buffer.from("MZ-CUBE-V1");
    fs.writeFileSync(cubeV1, cubeV1Bytes);
    const wsV1 = path.join(tmpDir, "ws_v1.wasm");
    const wsV1Bytes = Buffer.from("\x00asm\x01\x00\x00\x00WS-V1");
    fs.writeFileSync(wsV1, wsV1Bytes);

    const out1 = path.join(tmpDir, "out1.ext4");
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        out1,
        "--fast-boot",
        "--wineserver-wasm64",
        wsV1,
        "--profile",
        "d3d11-cube",
        "--inject",
        cubeV1,
      ],
      { stdio: "pipe" },
    );

    // Second pass on out1 with updated PE & wineserver-wasm64
    const cubeV2 = path.join(tmpDir, "cube_v2.exe");
    const cubeV2Bytes = Buffer.from("MZ-CUBE-V2");
    fs.writeFileSync(cubeV2, cubeV2Bytes);
    const wsV2 = path.join(tmpDir, "ws_v2.wasm");
    const wsV2Bytes = Buffer.from("\x00asm\x01\x00\x00\x00WS-V2");
    fs.writeFileSync(wsV2, wsV2Bytes);

    const out2 = path.join(tmpDir, "out2.ext4");
    const stdout2 = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        out1,
        "--output",
        out2,
        "--fast-boot",
        "--wineserver-wasm64",
        wsV2,
        "--profile",
        "d3d11-cube",
        "--inject",
        cubeV2,
      ],
      { encoding: "utf8" },
    );
    const summary2 = JSON.parse(stdout2);
    assert.equal(summary2.fastBoot, true);
    assert.equal(summary2.profile, "d3d11-cube");

    // Verify all invariants survive second pass cleanly
    assert.equal(debugfsCat(out2, "/usr/lib/wine/wineserver64.x86_64.bak").equals(origWineserver), true);
    assert.equal(debugfsCat(out2, "/usr/local/bin/wineserver-wasm64").equals(wsV2Bytes), true);
    assert.match(debugfsCat(out2, "/usr/lib/wine/wineserver64").toString("utf8"), /\/usr\/local\/bin\/wineserver-wasm64/);
    assert.equal(debugfsCat(out2, "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe").equals(cubeV2Bytes), true);
    assert.equal(debugfsCat(out2, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-cube\n");
    assert.match(debugfsCat(out2, "/etc/fonts/fonts.conf").toString("utf8"), /<cachedir>\/tmp\/fontconfig-cache<\/cachedir>/);
    const fcCacheStat2 = debugfsStat(out2, "/tmp/fontconfig-cache");
    assert.match(fcCacheStat2, /Type:\s*directory/);
    assert.match(fcCacheStat2, /Mode:\s*01777/);
    const userReg2 = debugfsCat(out2, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(userReg2, /^"Graphics"="x11"$/m);
    assert.doesNotMatch(userReg2, /wayland,x11/);
    assert.equal(userReg2, debugfsCat(out1, "/tmp/wineprefix/user.reg").toString("utf8"));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports --profile d3d9-cube --negative no-draw --dry-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-d9-cube-dry-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "d9-cube-dry.ext4");
    const mockBuilder = path.join(tmpDir, "mock-build-d3d9-cube.py");
    fs.writeFileSync(
      mockBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'noDraw': bool(a.no_draw), 'format': 'PE32+'}))",
      ].join("\n") + "\n",
    );

    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d9-cube",
        "--negative",
        "no-draw",
        "--dry-run",
      ],
      { encoding: "utf8", env: { ...process.env, BUILD_D3D9_CUBE_SCRIPT: mockBuilder } },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.dryRun, true);
    assert.equal(summary.profile, "d3d9-cube");
    assert.equal(summary.negative, true);
    assert.equal(summary.negativeMode, "no-draw");
    assert.equal(summary.builtNegativeManifest.noDraw, true);
    assert.deepEqual(summary.plannedRemovals, ["/tmp/wineprefix/drive_c/windows/system32/d3d9-cube.exe"]);
    assert.deepEqual(summary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/tmp/wineprefix/drive_c/windows/system32/d3d9_cube.exe",
    ]);
    assert.equal(fs.existsSync(outImg), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports --profile wow64-probe and --profile input-probe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-probes-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    for (const [profile, exeName] of [
      ["wow64-probe", "wow64_probe.exe"],
      ["input-probe", "input_probe.exe"],
    ]) {
      const pePath = path.join(tmpDir, exeName);
      const peBytes = Buffer.from(`MZ-${profile}`);
      fs.writeFileSync(pePath, peBytes);
      const outImg = path.join(tmpDir, `${profile}.ext4`);
      const stdout = execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          profile,
          "--inject",
          pePath,
        ],
        { encoding: "utf8" },
      );
      const summary = JSON.parse(stdout);
      assert.equal(summary.profile, profile);
      assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), `${profile}\n`);
      assert.equal(
        debugfsCat(outImg, `/tmp/wineprefix/drive_c/windows/system32/${exeName}`).equals(peBytes),
        true,
      );
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --pre-check validates ext4 free blocks/inodes with --profile d3d11-scene --fast-boot", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-precheck-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const scenePe = path.join(tmpDir, "d3d11_scene.exe");
    const sceneBytes = Buffer.from("MZ-D3D11-SCENE-PE");
    fs.writeFileSync(scenePe, sceneBytes);

    const outImg = path.join(tmpDir, "scene-fast.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--profile",
        "d3d11-scene",
        "--inject",
        scenePe,
        "--fast-boot",
        "--pre-check",
      ],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.profile, "d3d11-scene");
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.preCheck.ok, true);
    assert.ok(summary.preCheck.freeBlocks > 0);
    assert.ok(summary.preCheck.freeInodes > 0);
    assert.ok(summary.preCheck.freeBytesInsideImage >= sceneBytes.length);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe").equals(sceneBytes),
      true,
    );
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-scene\n");

    // Oversized injection fails fast in --pre-check before cloning output image
    const hugePe = path.join(tmpDir, "huge.exe");
    fs.writeFileSync(hugePe, Buffer.concat([Buffer.from("MZ"), Buffer.alloc(10 * 1024 * 1024)]));
    const hugeOut = path.join(tmpDir, "huge-out.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            hugeOut,
            "--profile",
            "d3d11-scene",
            "--inject",
            hugePe,
            "--pre-check",
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /Insufficient free space inside ext4 image/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(hugeOut), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --wow64-deb --dxvk-tarball --include-wow64 --pre-check stages i386-windows and syswow64 DLLs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-deb-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });

    // Build a minimal .deb containing usr/lib/i386-linux-gnu/wine/i386-windows/{ntdll.dll,d3d9.dll}
    const debPkgRoot = path.join(tmpDir, "deb-pkg");
    const i386WinDir = path.join(debPkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkgRoot, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386WinDir, { recursive: true });
    fs.writeFileSync(
      path.join(debPkgRoot, "DEBIAN/control"),
      "Package: libwine-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    const ntdllBytes = Buffer.from("MZ-WINE32-NTDLL");
    const builtinD3d9Bytes = Buffer.from("MZ-WINE32-BUILTIN-D3D9");
    fs.writeFileSync(path.join(i386WinDir, "ntdll.dll"), ntdllBytes);
    fs.writeFileSync(path.join(i386WinDir, "d3d9.dll"), builtinD3d9Bytes);
    const debPath = path.join(tmpDir, "libwine_test_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkgRoot, debPath], { stdio: "pipe" });

    // Build a minimal dxvk .tar.gz containing dxvk-2.4.1/x32/{d3d9.dll,d3d11.dll}
    const tarSrc = path.join(tmpDir, "tar-src");
    const x32Dir = path.join(tarSrc, "dxvk-2.4.1/x32");
    fs.mkdirSync(x32Dir, { recursive: true });
    const dxvkD3d9Bytes = Buffer.from("MZ-DXVK-X32-D3D9");
    const dxvkD3d11Bytes = Buffer.from("MZ-DXVK-X32-D3D11");
    fs.writeFileSync(path.join(x32Dir, "d3d9.dll"), dxvkD3d9Bytes);
    fs.writeFileSync(path.join(x32Dir, "d3d11.dll"), dxvkD3d11Bytes);
    const tarballPath = path.join(tmpDir, "dxvk-2.4.1.tar.gz");
    execFileSync("tar", ["-czf", tarballPath, "-C", tarSrc, "dxvk-2.4.1"], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "wow64-out.ext4");
    const stdout = execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--include-wow64",
        "--wow64-deb",
        debPath,
        "--dxvk-tarball",
        tarballPath,
        "--pre-check",
      ],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.wow64StagedCount, 4);
    assert.deepEqual(summary.dxvkX32Staged.sort(), ["d3d11.dll", "d3d9.dll"]);
    assert.equal(summary.preCheck.ok, true);

    assert.equal(
      debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll").equals(ntdllBytes),
      true,
    );
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll").equals(ntdllBytes),
      true,
    );
    // DXVK x32 d3d9.dll overrides Wine builtin d3d9.dll in syswow64
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/d3d9.dll").equals(dxvkD3d9Bytes),
      true,
    );
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/d3d11.dll").equals(dxvkD3d11Bytes),
      true,
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --input-probe-external and --profile wow64-probe --include-wow64 --fast-boot", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w133-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });

    // 1. --input-probe-external builds and injects external input_probe.exe
    const mockInputBuilder = path.join(tmpDir, "mock-build-input-probe.py");
    fs.writeFileSync(
      mockInputBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--external', action='store_true')",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-INPUT-PROBE-EXT')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'external': bool(a.external), 'format': 'PE32+'}))",
      ].join("\n") + "\n",
    );

    const inputOut = path.join(tmpDir, "input-ext.ext4");
    const inputSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", inputOut, "--input-probe-external"],
        { encoding: "utf8", env: { ...process.env, BUILD_INPUT_PROBE_SCRIPT: mockInputBuilder } },
      ),
    );
    assert.equal(inputSummary.profile, "input-probe");
    assert.equal(inputSummary.inputProbeExternal, true);
    assert.equal(inputSummary.builtInputProbeManifest.external, true);
    assert.equal(debugfsCat(inputOut, "/etc/dxvk-runner-profile").toString("utf8"), "input-probe\n");
    assert.equal(
      debugfsCat(inputOut, "/tmp/wineprefix/drive_c/windows/system32/input_probe.exe").toString("utf8"),
      "MZ-MOCK-INPUT-PROBE-EXT",
    );

    // Reject --input-probe-external with mismatched --profile
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            path.join(tmpDir, "bad-combo.ext4"),
            "--profile",
            "d3d11-cube",
            "--input-probe-external",
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /--input-probe-external requires --profile input-probe/i.test(String(err.stderr)),
    );

    // 2. --profile wow64-probe + --include-wow64 + --wow64-deb + --dxvk-tarball + --fast-boot + --pre-check
    const debPkgRoot = path.join(tmpDir, "deb-pkg");
    const i386WinDir = path.join(debPkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkgRoot, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386WinDir, { recursive: true });
    fs.writeFileSync(
      path.join(debPkgRoot, "DEBIAN/control"),
      "Package: libwine-w133\nVersion: 1.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    fs.writeFileSync(path.join(i386WinDir, "ntdll.dll"), Buffer.from("MZ-WINE32-NTDLL"));
    const debPath = path.join(tmpDir, "libwine_w133_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkgRoot, debPath], { stdio: "pipe" });

    const tarSrc = path.join(tmpDir, "tar-src");
    fs.mkdirSync(path.join(tarSrc, "dxvk-2.4.1/x32"), { recursive: true });
    fs.writeFileSync(path.join(tarSrc, "dxvk-2.4.1/x32/d3d9.dll"), Buffer.from("MZ-DXVK-X32-D3D9"));
    const tarballPath = path.join(tmpDir, "dxvk-2.4.1.tar.gz");
    execFileSync("tar", ["-czf", tarballPath, "-C", tarSrc, "dxvk-2.4.1"], { stdio: "pipe" });

    const wow64Pe = path.join(tmpDir, "wow64_probe.exe");
    fs.writeFileSync(wow64Pe, Buffer.from("MZ-WOW64-PROBE"));
    const wowOut = path.join(tmpDir, "wow64-fast.ext4");
    const wowSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          wowOut,
          "--profile",
          "wow64-probe",
          "--inject",
          wow64Pe,
          "--include-wow64",
          "--wow64-deb",
          debPath,
          "--dxvk-tarball",
          tarballPath,
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(wowSummary.profile, "wow64-probe");
    assert.equal(wowSummary.fastBoot, true);
    assert.equal(wowSummary.includeWow64, true);
    assert.equal(wowSummary.preCheck.ok, true);
    assert.equal(debugfsCat(wowOut, "/etc/dxvk-runner-profile").toString("utf8"), "wow64-probe\n");
    assert.equal(
      debugfsCat(wowOut, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe").toString("utf8"),
      "MZ-WOW64-PROBE",
    );
    assert.equal(
      debugfsCat(wowOut, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll").toString("utf8"),
      "MZ-WINE32-NTDLL",
    );
    assert.equal(
      debugfsCat(wowOut, "/tmp/wineprefix/drive_c/windows/syswow64/d3d9.dll").toString("utf8"),
      "MZ-DXVK-X32-D3D9",
    );
    assert.match(debugfsCat(wowOut, "/etc/fonts/fonts.conf").toString("utf8"), /<cachedir>\/tmp\/fontconfig-cache<\/cachedir>/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports --profile audio-probe with --dry-run and --pre-check", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-audio-probe-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockAudioBuilder = path.join(tmpDir, "mock-build-audio-probe.py");
    fs.writeFileSync(
      mockAudioBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-AUDIO-PROBE')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'profile': 'audio-probe', 'format': 'PE32+'}))",
      ].join("\n") + "\n",
    );

    const dryOut = path.join(tmpDir, "audio-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--profile", "audio-probe", "--dry-run", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_AUDIO_PROBE_SCRIPT: mockAudioBuilder } },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "audio-probe");
    assert.equal(drySummary.preCheck.ok, true);
    assert.equal(drySummary.builtAudioProbeManifest.profile, "audio-probe");
    assert.deepEqual(drySummary.plannedRemovals, ["/tmp/wineprefix/drive_c/windows/system32/audio-probe.exe"]);
    assert.deepEqual(drySummary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/etc/asound.conf",
      "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe",
    ]);
    assert.equal(fs.existsSync(dryOut), false);

    // Seed user.reg so we also verify --profile audio-probe injects "Audio"="alsa"
    const seedAudioDir = path.join(tmpDir, "seed-audio");
    fs.mkdirSync(path.join(seedAudioDir, "tmp/wineprefix"), { recursive: true });
    fs.writeFileSync(
      path.join(seedAudioDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="x11"\n',
    );
    const audioBaseImg = path.join(tmpDir, "audio-base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedAudioDir, "-m", "0", "-F", audioBaseImg, "4M"],
      { stdio: "pipe" },
    );

    const outImg = path.join(tmpDir, "audio-real.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", audioBaseImg, "--output", outImg, "--profile", "audio-probe", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_AUDIO_PROBE_SCRIPT: mockAudioBuilder } },
      ),
    );
    assert.equal(summary.profile, "audio-probe");
    assert.equal(summary.preCheck.ok, true);
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "audio-probe\n");
    const asoundConf = debugfsCat(outImg, "/etc/asound.conf").toString("utf8");
    assert.match(asoundConf, /pcm\.!default\s*\{\s*type hw\s+card 0\s*\}/);
    assert.match(asoundConf, /ctl\.!default\s*\{\s*type hw\s+card 0\s*\}/);
    const userReg = debugfsCat(outImg, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(userReg, /^"Graphics"="x11"$/m);
    assert.match(userReg, /^"Audio"="alsa"$/m);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe").toString("utf8"),
      "MZ-MOCK-AUDIO-PROBE",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py auto-builds --profile wow64-probe --wow64-mode d3d9 with --dry-run and --pre-check", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-autobuild-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockWow64Builder = path.join(tmpDir, "mock-build-wow64-probe.py");
    fs.writeFileSync(
      mockWow64Builder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--gui', action='store_true')",
        "p.add_argument('--d3d9', action='store_true')",
        "p.add_argument('--d3d11', action='store_true')",
        "p.add_argument('--d3d9-draw', action='store_true')",
        "p.add_argument('--d3d11-draw', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-WOW64-D3D9')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'d3d9': bool(a.d3d9), 'd3d9Draw': bool(a.d3d9_draw), 'd3d11Draw': bool(a.d3d11_draw), 'format': 'PE32'}))",
      ].join("\n") + "\n",
    );

    const dryOut = path.join(tmpDir, "wow64-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          dryOut,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "d3d9",
          "--dry-run",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_WOW64_PROBE_SCRIPT: mockWow64Builder } },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "wow64-probe");
    assert.equal(drySummary.wow64Mode, "d3d9");
    assert.equal(drySummary.preCheck.ok, true);
    assert.equal(drySummary.builtWow64ProbeManifest.d3d9, true);
    assert.deepEqual(drySummary.plannedRemovals, ["/tmp/wineprefix/drive_c/windows/system32/wow64-probe.exe"]);
    assert.deepEqual(drySummary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/etc/dxvk.conf",
      "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe",
    ]);
    assert.equal(fs.existsSync(dryOut), false);

    const outImg = path.join(tmpDir, "wow64-real.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--profile", "wow64-probe", "--wow64-mode", "d3d9", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_WOW64_PROBE_SCRIPT: mockWow64Builder } },
      ),
    );
    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.wow64Mode, "d3d9");
    assert.equal(debugfsCat(outImg, "/etc/dxvk-runner-profile").toString("utf8"), "wow64-probe\n");
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe").toString("utf8"),
      "MZ-MOCK-WOW64-D3D9",
    );

    const d11DrawSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "wow64-d11draw-dry.ext4"),
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "d3d11-draw",
          "--dry-run",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_WOW64_PROBE_SCRIPT: mockWow64Builder } },
      ),
    );
    assert.equal(d11DrawSummary.wow64Mode, "d3d11-draw");
    assert.equal(d11DrawSummary.builtWow64ProbeManifest.d3d11Draw, true);
    assert.equal(d11DrawSummary.preCheck.ok, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py auto-builds --profile d3d11-scene and --profile d3d9-cube with --dry-run and --pre-check", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-scene-cube-autobuild-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockSceneBuilder = path.join(tmpDir, "mock-build-d3d11-scene.py");
    fs.writeFileSync(
      mockSceneBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-D3D11-SCENE' + (b'-NODRAW' if a.no_draw else b''))",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'noDraw': bool(a.no_draw), 'format': 'PE32+'}))",
      ].join("\n") + "\n",
    );

    const dryOut = path.join(tmpDir, "scene-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--profile", "d3d11-scene", "--dry-run", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_SCENE_SCRIPT: mockSceneBuilder } },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "d3d11-scene");
    assert.equal(drySummary.preCheck.ok, true);
    assert.equal(drySummary.builtProfileManifest.noDraw, false);
    assert.deepEqual(drySummary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe",
    ]);
    assert.equal(fs.existsSync(dryOut), false);

    const sceneOut = path.join(tmpDir, "scene-real.ext4");
    const sceneSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", sceneOut, "--profile", "d3d11-scene", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_SCENE_SCRIPT: mockSceneBuilder } },
      ),
    );
    assert.equal(sceneSummary.builtProfileManifest.noDraw, false);
    assert.equal(
      debugfsCat(sceneOut, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe").toString("utf8"),
      "MZ-MOCK-D3D11-SCENE",
    );

    const sceneNodrawDry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "scene-nodraw-dry.ext4"),
          "--profile",
          "d3d11-scene",
          "--negative",
          "no-draw",
          "--dry-run",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_SCENE_SCRIPT: mockSceneBuilder } },
      ),
    );
    assert.equal(sceneNodrawDry.builtNegativeManifest.noDraw, true);

    const d9CubeOut = path.join(tmpDir, "d9-cube-real.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", d9CubeOut, "--profile", "d3d9-cube"],
      { stdio: "pipe", env: { ...process.env, BUILD_D3D9_CUBE_SCRIPT: mockSceneBuilder } },
    );
    assert.equal(
      debugfsCat(d9CubeOut, "/tmp/wineprefix/drive_c/windows/system32/d3d9_cube.exe").toString("utf8"),
      "MZ-MOCK-D3D11-SCENE",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile d3d11-cube --bcn forwards --bcn with --dry-run, --pre-check, and --no-draw", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-cube-bcn-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockCubeBuilder = path.join(tmpDir, "mock-build-d3d11-cube.py");
    fs.writeFileSync(
      mockCubeBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--bcn', action='store_true')",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-CUBE' + (b'-BCN' if a.bcn else b'') + (b'-NODRAW' if a.no_draw else b''))",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'useBcn': bool(a.bcn), 'noDraw': bool(a.no_draw), 'textureFormat': 'DXGI_FORMAT_BC1_UNORM' if a.bcn else 'DXGI_FORMAT_R8G8B8A8_UNORM'}))",
      ].join("\n") + "\n",
    );

    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "cube-bcn-dry.ext4"),
          "--profile",
          "d3d11-cube",
          "--bcn",
          "--dry-run",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_CUBE_SCRIPT: mockCubeBuilder } },
      ),
    );
    assert.equal(drySummary.bcn, true);
    assert.equal(drySummary.builtProfileManifest.useBcn, true);
    assert.equal(drySummary.builtProfileManifest.textureFormat, "DXGI_FORMAT_BC1_UNORM");
    assert.equal(drySummary.preCheck.ok, true);

    const outImg = path.join(tmpDir, "cube-bcn.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--profile", "d3d11-cube", "--bcn", "--pre-check"],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_CUBE_SCRIPT: mockCubeBuilder } },
      ),
    );
    assert.equal(realSummary.bcn, true);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe").toString("utf8"),
      "MZ-MOCK-CUBE-BCN",
    );

    const nodrawSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "cube-bcn-nodraw-dry.ext4"),
          "--profile",
          "d3d11-cube",
          "--bcn",
          "--no-draw",
          "--dry-run",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_CUBE_SCRIPT: mockCubeBuilder } },
      ),
    );
    assert.equal(nodrawSummary.bcn, true);
    assert.equal(nodrawSummary.builtNegativeManifest.useBcn, true);
    assert.equal(nodrawSummary.builtNegativeManifest.noDraw, true);

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            path.join(tmpDir, "bad-bcn.ext4"),
            "--profile",
            "d3d9-triangle",
            "--bcn",
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /--bcn requires --profile d3d11-cube or d3d11-scene/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --dynamic-vb forwards --dynamic-vb for d3d11-scene and d3d9-cube with --dry-run and --pre-check", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-dynamic-vb-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockDynamicBuilder = path.join(tmpDir, "mock-build-dynamic-vb.py");
    fs.writeFileSync(
      mockDynamicBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dynamic-vb', action='store_true')",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK' + (b'-DYNVB' if a.dynamic_vb else b'') + (b'-NODRAW' if a.no_draw else b''))",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'dynamicVb': bool(a.dynamic_vb), 'noDraw': bool(a.no_draw)}))",
      ].join("\n") + "\n",
    );

    const sceneDry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "scene-dynvb-dry.ext4"),
          "--profile",
          "d3d11-scene",
          "--dynamic-vb",
          "--dry-run",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D11_SCENE_SCRIPT: mockDynamicBuilder } },
      ),
    );
    assert.equal(sceneDry.dynamicVb, true);
    assert.equal(sceneDry.builtProfileManifest.dynamicVb, true);
    assert.equal(sceneDry.preCheck.ok, true);

    const d9Out = path.join(tmpDir, "d9-dynvb.ext4");
    const d9Summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          d9Out,
          "--profile",
          "d3d9-cube",
          "--dynamic-vb",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D9_CUBE_SCRIPT: mockDynamicBuilder } },
      ),
    );
    assert.equal(d9Summary.dynamicVb, true);
    assert.equal(d9Summary.builtProfileManifest.dynamicVb, true);
    assert.equal(
      debugfsCat(d9Out, "/tmp/wineprefix/drive_c/windows/system32/d3d9_cube.exe").toString("utf8"),
      "MZ-MOCK-DYNVB",
    );

    // Default without --dynamic-vb records dynamicVb: false
    const defaultSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "d9-default-dry.ext4"),
          "--profile",
          "d3d9-cube",
          "--dry-run",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_D3D9_CUBE_SCRIPT: mockDynamicBuilder } },
      ),
    );
    assert.equal(defaultSummary.dynamicVb, false);
    assert.equal(defaultSummary.builtProfileManifest.dynamicVb, false);

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            path.join(tmpDir, "bad-dynvb.ext4"),
            "--profile",
            "d3d11-cube",
            "--dynamic-vb",
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /--dynamic-vb requires --profile d3d11-scene or d3d9-cube/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py cleans prep-variant-* tmpdirs in finally across all profiles with --wineserver-wasm64, --pre-check, and --dry-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w138-cleanup-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const isolatedTmp = path.join(tmpDir, "isolated-tmp");
    fs.mkdirSync(isolatedTmp, { recursive: true });

    const wasmServer = path.join(tmpDir, "wineserver-wasm64");
    const wasmPayload = Buffer.from("\x00asm\x01\x00\x00\x00WASM-WINESERVER-W138");
    fs.writeFileSync(wasmServer, wasmPayload);

    const mockBuilder = path.join(tmpDir, "mock-profile-builder.py");
    fs.writeFileSync(
      mockBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--bcn', action='store_true')",
        "p.add_argument('--dynamic-vb', action='store_true')",
        "p.add_argument('--external', action='store_true')",
        "p.add_argument('--d3d11', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a, _ = p.parse_known_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-W138')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'useBcn': bool(a.bcn), 'dynamicVb': bool(a.dynamic_vb), 'external': bool(a.external)}))",
      ].join("\n") + "\n",
    );

    const env = {
      ...process.env,
      TMPDIR: isolatedTmp,
      BUILD_D3D11_CUBE_SCRIPT: mockBuilder,
      BUILD_D3D11_SCENE_SCRIPT: mockBuilder,
      BUILD_WOW64_PROBE_SCRIPT: mockBuilder,
      BUILD_INPUT_PROBE_SCRIPT: mockBuilder,
      BUILD_AUDIO_PROBE_SCRIPT: mockBuilder,
    };

    const cases = [
      ["d3d11-cube", ["--bcn"], "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe"],
      ["d3d11-scene", ["--dynamic-vb"], "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe"],
      ["wow64-probe", ["--wow64-mode", "d3d11"], "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe"],
      ["input-probe", ["--input-probe-external"], "/tmp/wineprefix/drive_c/windows/system32/input_probe.exe"],
      ["audio-probe", [], "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe"],
    ];

    for (const [profile, extraFlags, expectedPe] of cases) {
      const cli = [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        path.join(tmpDir, `${profile}-dry.ext4`),
        "--profile",
        profile,
        ...extraFlags,
        "--wineserver-wasm64",
        wasmServer,
        "--pre-check",
        "--dry-run",
      ];
      const summary = JSON.parse(execFileSync("python3", cli, { encoding: "utf8", env }));
      assert.equal(summary.dryRun, true);
      assert.equal(summary.profile, profile);
      assert.equal(summary.wineserverWasm64, fs.realpathSync(wasmServer));
      assert.equal(summary.preCheck.ok, true);
      assert.ok(summary.plannedWrites.includes("/usr/local/bin/wineserver-wasm64"));
      assert.ok(summary.plannedWrites.includes("/usr/lib/wine/wineserver64"));
      assert.ok(summary.plannedWrites.includes(expectedPe));
      assert.deepEqual(fs.readdirSync(isolatedTmp), []);
    }

    // Real write with --profile audio-probe --wineserver-wasm64 --pre-check also leaves no prep-variant-* dirs
    const realOut = path.join(tmpDir, "audio-ws-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          realOut,
          "--profile",
          "audio-probe",
          "--wineserver-wasm64",
          wasmServer,
          "--pre-check",
        ],
        { encoding: "utf8", env },
      ),
    );
    assert.equal(realSummary.preCheck.ok, true);
    assert.equal(debugfsCat(realOut, "/usr/local/bin/wineserver-wasm64").equals(wasmPayload), true);
    assert.equal(debugfsCat(realOut, "/etc/dxvk-runner-profile").toString("utf8"), "audio-probe\n");
    assert.deepEqual(fs.readdirSync(isolatedTmp), []);

    // Failure path during --pre-check (oversized wineserver) still cleans up prep-variant-* in finally
    const hugeWs = path.join(tmpDir, "huge-ws");
    fs.writeFileSync(hugeWs, Buffer.concat([Buffer.from("\x00asm\x01\x00\x00\x00"), Buffer.alloc(8 * 1024 * 1024)]));
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            path.join(tmpDir, "fail-precheck.ext4"),
            "--profile",
            "d3d11-scene",
            "--dynamic-vb",
            "--wineserver-wasm64",
            hugeWs,
            "--pre-check",
            "--dry-run",
          ],
          { stdio: "pipe", env },
        );
      },
      (err) => /Insufficient free space inside ext4 image/i.test(String(err.stderr)),
    );
    assert.deepEqual(fs.readdirSync(isolatedTmp), []);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py supports --bc3 and d3d11-scene --bcn/--bc3/--dynamic-vb forwarding", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-scene-bc3-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const mockBuilder = path.join(tmpDir, "mock-build-scene-bcn.py");
    fs.writeFileSync(
      mockBuilder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--dry-run', action='store_true')",
        "p.add_argument('--no-draw', action='store_true')",
        "p.add_argument('--bcn', action='store_true')",
        "p.add_argument('--bc3', action='store_true')",
        "p.add_argument('--dynamic-vb', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-SCENE' + (b'-BCN' if a.bcn else b'') + (b'-BC3' if a.bc3 else b'') + (b'-DYNVB' if a.dynamic_vb else b''))",
        "fmt = 'DXGI_FORMAT_BC3_UNORM' if a.bc3 else ('DXGI_FORMAT_BC1_UNORM' if a.bcn else 'DXGI_FORMAT_R8G8B8A8_UNORM')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'useBcn': bool(a.bcn), 'useBc3': bool(a.bc3), 'dynamicVb': bool(a.dynamic_vb), 'textureFormat': fmt}))",
      ].join("\n"),
      "utf8",
    );
    const env = {
      ...process.env,
      BUILD_D3D11_SCENE_SCRIPT: mockBuilder,
      BUILD_D3D11_CUBE_SCRIPT: mockBuilder,
    };

    const sceneBcnDry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "scene-bcn-dry.ext4"),
          "--profile",
          "d3d11-scene",
          "--bcn",
          "--dynamic-vb",
          "--pre-check",
          "--dry-run",
        ],
        { env, encoding: "utf8" },
      ),
    );
    assert.equal(sceneBcnDry.bcn, true);
    assert.equal(sceneBcnDry.bc3, false);
    assert.equal(sceneBcnDry.dynamicVb, true);
    assert.equal(sceneBcnDry.builtProfileManifest.useBcn, true);
    assert.equal(sceneBcnDry.builtProfileManifest.dynamicVb, true);
    assert.equal(sceneBcnDry.builtProfileManifest.textureFormat, "DXGI_FORMAT_BC1_UNORM");

    const sceneBc3Img = path.join(tmpDir, "scene-bc3.ext4");
    const sceneBc3 = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          sceneBc3Img,
          "--profile",
          "d3d11-scene",
          "--bc3",
          "--dynamic-vb",
          "--pre-check",
        ],
        { env, encoding: "utf8" },
      ),
    );
    assert.equal(sceneBc3.bcn, false);
    assert.equal(sceneBc3.bc3, true);
    assert.equal(sceneBc3.dynamicVb, true);
    assert.equal(sceneBc3.builtProfileManifest.useBc3, true);
    assert.equal(sceneBc3.builtProfileManifest.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    const injectedBytes = debugfsCat(sceneBc3Img, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe");
    assert.equal(injectedBytes.toString("ascii"), "MZ-MOCK-SCENE-BC3-DYNVB");

    const sceneBc3FastDry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "scene-bc3-fast-dry.ext4"),
          "--profile",
          "d3d11-scene",
          "--bc3",
          "--dynamic-vb",
          "--fast-boot",
          "--dry-run",
        ],
        { env, encoding: "utf8" },
      ),
    );
    assert.equal(sceneBc3FastDry.dryRun, true);
    assert.equal(sceneBc3FastDry.bc3, true);
    assert.equal(sceneBc3FastDry.dynamicVb, true);
    assert.equal(sceneBc3FastDry.fastBoot, true);
    assert.equal(sceneBc3FastDry.fastFontconfig, true);
    assert.equal(sceneBc3FastDry.fastWineX11, true);
    assert.equal(sceneBc3FastDry.builtProfileManifest.useBc3, true);
    assert.equal(sceneBc3FastDry.builtProfileManifest.dynamicVb, true);
    assert.equal(sceneBc3FastDry.builtProfileManifest.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.ok(sceneBc3FastDry.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe"));
    assert.ok(sceneBc3FastDry.plannedWrites.includes("/etc/fonts/fonts.conf"));
    assert.ok(sceneBc3FastDry.plannedWrites.includes("/usr/local/bin/wine-x11-run"));

    const cubeBc3Dry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          path.join(tmpDir, "cube-bc3-dry.ext4"),
          "--profile",
          "d3d11-cube",
          "--bc3",
          "--dry-run",
        ],
        { env, encoding: "utf8" },
      ),
    );
    assert.equal(cubeBc3Dry.bc3, true);
    assert.equal(cubeBc3Dry.builtProfileManifest.useBc3, true);

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            path.join(tmpDir, "bad-both.ext4"),
            "--profile",
            "d3d11-scene",
            "--bcn",
            "--bc3",
            "--dry-run",
          ],
          { stdio: "pipe" },
        );
      },
      (err) => /--bcn and --bc3 are mutually exclusive/i.test(String(err.stderr)),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py combines --wineserver-wasm64, --include-wow64 --wow64-mode d3d9-draw, and --fast-boot", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-ws-wow64-fast-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/lib/wine"), { recursive: true });
    fs.writeFileSync(path.join(seedDir, "usr/lib/wine/wineserver64"), "ELF-ORIG-WS");
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n',
    );
    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "8M"],
      { stdio: "pipe" },
    );

    const wasmWs = path.join(tmpDir, "wineserver-wasm64");
    const wasmPayload = Buffer.from("\x00asm\x01\x00\x00\x00WASM-WS-COMBO");
    fs.writeFileSync(wasmWs, wasmPayload);

    const debPkg = path.join(tmpDir, "pkg-i386");
    const i386Win = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(i386Win, { recursive: true });
    fs.writeFileSync(path.join(i386Win, "d3d9.dll"), "MZ-I386-D3D9");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(debPkg, "DEBIAN/control"),
      "Package: libwine-i386-combo\nVersion: 9.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const dxvkRoot = path.join(tmpDir, "dxvk-2.4");
    fs.mkdirSync(path.join(dxvkRoot, "x32"), { recursive: true });
    fs.writeFileSync(path.join(dxvkRoot, "x32/d3d9.dll"), "MZ-DXVK-X32-D3D9");
    const dxvkTar = path.join(tmpDir, "dxvk-2.4.tar.gz");
    execFileSync("tar", ["-czf", dxvkTar, "-C", tmpDir, "dxvk-2.4"], { stdio: "pipe" });

    const mockWow64Builder = path.join(tmpDir, "mock-build-wow64-probe.py");
    fs.writeFileSync(
      mockWow64Builder,
      [
        "import argparse, json, pathlib",
        "p = argparse.ArgumentParser()",
        "p.add_argument('--output', required=True)",
        "p.add_argument('--manifest-out', required=True)",
        "p.add_argument('--d3d9-draw', action='store_true')",
        "p.add_argument('--dry-run', action='store_true')",
        "a = p.parse_args()",
        "if not a.dry_run: pathlib.Path(a.output).write_bytes(b'MZ-MOCK-WOW64-D3D9-DRAW')",
        "pathlib.Path(a.manifest_out).write_text(json.dumps({'d3d9Draw': bool(a.d3d9_draw), 'marker': 'WOW64_D3D9_DRAW_OK'}))",
      ].join("\n") + "\n",
    );

    const outImg = path.join(tmpDir, "combo.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "d3d9-draw",
          "--include-wow64",
          "--wow64-deb",
          wow64Deb,
          "--dxvk-tarball",
          dxvkTar,
          "--wineserver-wasm64",
          wasmWs,
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8", env: { ...process.env, BUILD_WOW64_PROBE_SCRIPT: mockWow64Builder } },
      ),
    );

    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.wow64Mode, "d3d9-draw");
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.wow64StagedCount, 2);
    assert.deepEqual(summary.dxvkX32Staged, ["d3d9.dll"]);
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.fastFontconfig, true);
    assert.equal(summary.fastWineX11, true);
    assert.equal(summary.wineserverWasm64, fs.realpathSync(wasmWs));
    assert.equal(summary.builtWow64ProbeManifest.d3d9Draw, true);
    assert.equal(summary.preCheck.ok, true);
    assert.equal(debugfsCat(outImg, "/usr/local/bin/wineserver-wasm64").equals(wasmPayload), true);
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe").toString("ascii"),
      "MZ-MOCK-WOW64-D3D9-DRAW",
    );
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/d3d9.dll").toString("ascii"),
      "MZ-DXVK-X32-D3D9",
    );
    assert.equal(
      debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/d3d9.dll").toString("ascii"),
      "MZ-I386-D3D9",
    );
    const wineX11Run = debugfsCat(outImg, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.ok(
      wineX11Run.includes('WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"'),
    );
    assert.equal(wineX11Run.includes("/x86_64-windows"), false);
    assert.match(debugfsCat(outImg, "/tmp/wineprefix/user.reg").toString("utf8"), /^"Graphics"="x11"$/m);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py Wave 151-153 image combos pass --pre-check with --fast-boot", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w151-153-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    for (const rel of [
      "etc",
      "usr/local/bin",
      "usr/lib/wine",
      "tmp/wineprefix/drive_c/windows/system32",
      "tmp/wineprefix/drive_c/windows/syswow64",
    ]) {
      fs.mkdirSync(path.join(seedDir, rel), { recursive: true });
    }
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Audio"="pulse"\n"Graphics"="wayland"\n',
      "utf8",
    );
    const seededBase = path.join(tmpDir, "seeded.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", seededBase, "8M"],
      { stdio: "pipe" },
    );

    // 1. Wave 151: input-probe --input-probe-external --fast-boot --pre-check
    const inputOut = path.join(tmpDir, "w151-input.ext4");
    const inputSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          seededBase,
          "--output",
          inputOut,
          "--profile",
          "input-probe",
          "--input-probe-external",
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(inputSummary.profile, "input-probe");
    assert.equal(inputSummary.inputProbeExternal, true);
    assert.equal(inputSummary.fastBoot, true);
    assert.equal(inputSummary.preCheck.ok, true);
    assert.equal(debugfsCat(inputOut, "/etc/dxvk-runner-profile").toString("utf8"), "input-probe\n");
    assert.match(debugfsCat(inputOut, "/tmp/wineprefix/user.reg").toString("utf8"), /^"Graphics"="x11"$/m);

    // 2. Wave 152: audio-probe --fast-boot --pre-check (/etc/asound.conf + "Audio"="alsa" + "Graphics"="x11")
    const audioOut = path.join(tmpDir, "w152-audio.ext4");
    const audioSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          seededBase,
          "--output",
          audioOut,
          "--profile",
          "audio-probe",
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(audioSummary.profile, "audio-probe");
    assert.equal(audioSummary.fastBoot, true);
    assert.equal(audioSummary.preCheck.ok, true);
    const asound = debugfsCat(audioOut, "/etc/asound.conf").toString("utf8");
    assert.match(asound, /pcm\.!default\s*\{\s*type hw\s+card 0\s*\}/);
    const audioReg = debugfsCat(audioOut, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(audioReg, /^"Audio"="alsa"$/m);
    assert.match(audioReg, /^"Graphics"="x11"$/m);

    // 3. Wave 153: wow64-probe --include-wow64 --wow64-mode d3d9-draw --fast-boot --pre-check --dry-run
    const debPkg = path.join(tmpDir, "pkg-i386");
    const i386Win = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(i386Win, { recursive: true });
    fs.writeFileSync(path.join(i386Win, "d3d9.dll"), "MZ-I386-D3D9");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(debPkg, "DEBIAN/control"),
      "Package: libwine-i386-w153\nVersion: 9.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const dxvkRoot = path.join(tmpDir, "dxvk-2.4");
    fs.mkdirSync(path.join(dxvkRoot, "x32"), { recursive: true });
    fs.writeFileSync(path.join(dxvkRoot, "x32/d3d9.dll"), "MZ-DXVK-X32-D3D9");
    const dxvkTar = path.join(tmpDir, "dxvk-2.4.tar.gz");
    execFileSync("tar", ["-czf", dxvkTar, "-C", tmpDir, "dxvk-2.4"], { stdio: "pipe" });

    const wow64Dry = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          seededBase,
          "--output",
          path.join(tmpDir, "w153-wow64.ext4"),
          "--profile",
          "wow64-probe",
          "--include-wow64",
          "--wow64-deb",
          wow64Deb,
          "--dxvk-tarball",
          dxvkTar,
          "--wow64-mode",
          "d3d9-draw",
          "--fast-boot",
          "--pre-check",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(wow64Dry.dryRun, true);
    assert.equal(wow64Dry.profile, "wow64-probe");
    assert.equal(wow64Dry.includeWow64, true);
    assert.equal(wow64Dry.wow64Mode, "d3d9-draw");
    assert.equal(wow64Dry.fastBoot, true);
    assert.equal(wow64Dry.preCheck.ok, true);
    assert.equal(wow64Dry.builtWow64ProbeManifest.d3d9Draw, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py auto-grows cloned ext4 and creates missing syswow64 parent for large injections", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-autogrow-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" }); // 4 MiB ext4 without syswow64
    const bigPe = path.join(tmpDir, "big_dxdiag.exe");
    fs.writeFileSync(bigPe, Buffer.concat([Buffer.from("MZ"), Buffer.alloc(6 * 1024 * 1024 - 2, 0x41)]));
    const outImg = path.join(tmpDir, "grown.ext4");

    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--inject",
          `${bigPe}:/tmp/wineprefix/drive_c/windows/syswow64/dxdiag.exe`,
        ],
        { encoding: "utf8" },
      ),
    );
    assert.ok(fs.statSync(outImg).size > fs.statSync(baseImg).size, "expected cloned ext4 image to auto-grow");
    const entry = summary.verifiedFiles.find(
      (e) => (e.ext4Path || e.path) === "/tmp/wineprefix/drive_c/windows/syswow64/dxdiag.exe",
    );
    assert.ok(entry, "expected verified entry for dxdiag.exe");
    assert.equal(entry.sizeBytes, 6 * 1024 * 1024);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --include-wow64 --fast-boot sets parent wine dirs in WINEDLLPATH without x86_64-windows and finds worktree-parent dxvk-2.4.1.tar.gz", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-winedllpath-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "wow64-winedllpath.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--include-wow64",
          "--wow64-mode",
          "d3d9-draw",
          "--fast-boot",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.includeWow64, true);
    assert.deepEqual(summary.dxvkX32Staged.sort(), ["d3d10core.dll", "d3d11.dll", "d3d8.dll", "d3d9.dll", "dxgi.dll"]);
    assert.ok(summary.plannedWrites.includes("/usr/local/bin/wine-x11-run"));

    const outReal = path.join(tmpDir, "wow64-fastboot.ext4");
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outReal,
        "--fast-wine-x11",
      ],
      { encoding: "utf8" },
    );
    const wineX11Run = debugfsCat(outReal, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.ok(
      wineX11Run.includes('WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"'),
      "expected wine-x11-run WINEDLLPATH to use parent wine directories",
    );
    assert.ok(
      !wineX11Run.includes("/x86_64-windows") && !wineX11Run.includes("/i386-windows"),
      "expected wine-x11-run WINEDLLPATH not to include arch-specific subdirs",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --inject overwrites existing ext4 symlink with verified regular file", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-inject-symlink-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "inject-over-symlink.ext4");
    const ext4Target = "/tmp/injected_over_symlink.exe";
    execFileSync("debugfs", ["-w", "-R", `symlink "${ext4Target}" "/nonexistent/target"`, baseImg], {
      stdio: "pipe",
    });
    assert.ok(debugfsStat(baseImg, ext4Target).includes("Type: symlink"));

    const localExe = path.join(tmpDir, "injected.exe");
    const payload = Buffer.from("MZ-INJECTED-OVER-SYMLINK");
    fs.writeFileSync(localExe, payload);

    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--inject",
        `${localExe}:${ext4Target}`,
      ],
      { encoding: "utf8" },
    );

    const st = debugfsStat(outImg, ext4Target);
    assert.ok(st.includes("Type: regular"), `expected regular file after --inject, got:\n${st}`);
    assert.ok(/\bMode:\s+0755\b/.test(st), `expected Mode: 0755 after --inject, got:\n${st}`);
    assert.deepEqual(debugfsCat(outImg, ext4Target), payload);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile startup-split stages pe_noop.exe, pe_win.exe, and profile", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-startup-split-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const dryOut = path.join(tmpDir, "startup-split-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--profile", "startup-split", "--dry-run", "--pre-check"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "startup-split");
    assert.equal(drySummary.builtStartupSplitManifest.dryRun, true);
    assert.deepEqual(drySummary.plannedWrites, [
      "/etc/dxvk-runner-profile",
      "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe",
      "/tmp/wineprefix/drive_c/windows/system32/pe_win.exe",
    ]);

    const realOut = path.join(tmpDir, "startup-split-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", realOut, "--profile", "startup-split"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.profile, "startup-split");
    assert.equal(realSummary.winSubsystem, "console");
    assert.equal(realSummary.builtStartupSplitManifest.format, "PE32+");
    assert.equal(debugfsCat(realOut, "/etc/dxvk-runner-profile").toString("utf8"), "startup-split\n");
    const noopBytes = debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe");
    const winBytes = debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/pe_win.exe");
    assert.equal(noopBytes.subarray(0, 2).toString("ascii"), "MZ");
    assert.equal(winBytes.subarray(0, 2).toString("ascii"), "MZ");
    assert.ok(noopBytes.includes(Buffer.from("SPLIT_NOOP_ENTRY", "ascii")));
    assert.ok(winBytes.includes(Buffer.from("SPLIT_WIN_FIRST_MSG_OK", "ascii")));

    const winGuiOut = path.join(tmpDir, "startup-split-win-gui.ext4");
    const winGuiDrySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          winGuiOut,
          "--profile",
          "startup-split",
          "--win-subsystem",
          "windows",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(winGuiDrySummary.winSubsystem, "windows");
    assert.equal(winGuiDrySummary.builtStartupSplitManifest.winSubsystem, "windows");
    assert.equal(winGuiDrySummary.builtStartupSplitManifest.subsystem, "WINDOWS_GUI");

    const winGuiSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          winGuiOut,
          "--profile",
          "startup-split",
          "--win-subsystem",
          "windows",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(winGuiSummary.winSubsystem, "windows");
    assert.equal(winGuiSummary.builtStartupSplitManifest.winSubsystem, "windows");
    assert.equal(winGuiSummary.builtStartupSplitManifest.subsystem, "WINDOWS_GUI");
    const guiNoopBytes = debugfsCat(winGuiOut, "/tmp/wineprefix/drive_c/windows/system32/pe_noop.exe");
    const guiWinBytes = debugfsCat(winGuiOut, "/tmp/wineprefix/drive_c/windows/system32/pe_win.exe");
    const readPeSubsystem = (buf) => {
      const peOff = buf.readUInt32LE(0x3c);
      return buf.readUInt16LE(peOff + 24 + 68);
    };
    assert.equal(readPeSubsystem(guiNoopBytes), 3); // IMAGE_SUBSYSTEM_WINDOWS_CUI
    assert.equal(readPeSubsystem(guiWinBytes), 2); // IMAGE_SUBSYSTEM_WINDOWS_GUI
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile wow64-probe --include-wow64 --wow64-mode console --fast-boot --dry-run plans console PE32 and wine-x11-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-console-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "wow64-console.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--include-wow64",
          "--wow64-mode",
          "console",
          "--fast-boot",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.dryRun, true);
    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.wow64Mode, "console");
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.builtWow64ProbeManifest.machine, "I386");
    assert.equal(summary.builtWow64ProbeManifest.subsystem, "WINDOWS_CUI");
    assert.equal(summary.builtWow64ProbeManifest.marker, "WOW64_PROBE_OK");
    assert.ok(summary.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe"));
    assert.ok(summary.plannedWrites.includes("/usr/local/bin/wine-x11-run"));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile wow64-probe --wow64-mode gui --include-wow64 --fast-boot --pre-check stages PE32 GUI, i386-windows, and WINEDLLPATH", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-gui-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const sys32 = path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32");
    const etcDir = path.join(seedDir, "etc");
    fs.mkdirSync(sys32, { recursive: true });
    fs.mkdirSync(etcDir, { recursive: true });
    fs.writeFileSync(path.join(etcDir, "dxvk-runner-profile"), "d3d9-triangle\n");
    const baseImg = path.join(tmpDir, "base-32m.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "32M"],
      { stdio: "pipe" },
    );

    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(path.join(debPkg, "DEBIAN/control"), "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n");
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), "MZ-WINE-I386-NTDLL");
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "wow64-gui.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "gui",
          "--include-wow64",
          "--wow64-deb",
          wow64Deb,
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.wow64Mode, "gui");
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.preCheck.ok, true);
    assert.equal(summary.builtWow64ProbeManifest.machine, "I386");
    assert.equal(summary.builtWow64ProbeManifest.gui, true);
    assert.equal(summary.builtWow64ProbeManifest.marker, "WOW64_GUI_PROBE_OK");

    const guiPe = debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe");
    const peOff = guiPe.readUInt32LE(0x3c);
    assert.equal(guiPe.readUInt16LE(peOff + 4), 0x014c);
    assert.equal(guiPe.readUInt16LE(peOff + 24), 0x10b);
    assert.ok(guiPe.includes(Buffer.from("WOW64_GUI_PROBE_OK\n")));
    assert.equal(debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll").toString("ascii"), "MZ-WINE-I386-NTDLL");
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll").toString("ascii"), "MZ-WINE-I386-NTDLL");
    const wineX11Run = debugfsCat(outImg, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.ok(
      wineX11Run.includes('WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"'),
    );
    assert.equal(wineX11Run.includes("/x86_64-windows"), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --include-wow64 fails fast if libwine_*_i386.deb is missing and base lacks i386-windows/ntdll.dll", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-missing-deb-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const emptyDebDir = path.join(tmpDir, "empty-debs");
    fs.mkdirSync(emptyDebDir, { recursive: true });
    const outImg = path.join(tmpDir, "wow64-missing.ext4");
    assert.throws(
      () => {
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            outImg,
            "--profile",
            "wow64-probe",
            "--include-wow64",
            "--wow64-mode",
            "console",
          ],
          {
            stdio: "pipe",
            env: { ...process.env, PREPARE_VARIANT_WOW64_DEB_DIR: emptyDebDir },
          },
        );
      },
      (err) => /No libwine_\*_i386\.deb found for --include-wow64/i.test(String(err.stderr)),
    );
    assert.equal(fs.existsSync(outImg), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --fast-fontconfig pre-generates binary fontconfig cache when dejavu TTFs exist", () => {
  const hostDejaVu = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
  if (!fs.existsSync(hostDejaVu)) {
    return;
  }
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-fc-cache-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const fontDir = path.join(seedDir, "usr/share/fonts/truetype/dejavu");
    fs.mkdirSync(fontDir, { recursive: true });
    fs.copyFileSync(hostDejaVu, path.join(fontDir, "DejaVuSans.ttf"));
    const fixedTime = new Date("2023-08-11T01:39:05Z");
    fs.utimesSync(fontDir, fixedTime, fixedTime);

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "8M"],
      { stdio: "pipe" },
    );

    const outImg = path.join(tmpDir, "out.ext4");
    const stdout = execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--fast-fontconfig"],
      { encoding: "utf8" },
    );
    const summary = JSON.parse(stdout);
    assert.equal(summary.fastFontconfig, true);
    assert.ok(Array.isArray(summary.fontconfigCacheFiles));
    const cacheEntries = summary.fontconfigCacheFiles.filter((p) => /-le64\.cache-/.test(p));
    assert.ok(cacheEntries.length >= 1, `expected binary fontconfig cache file, got ${JSON.stringify(summary.fontconfigCacheFiles)}`);
    for (const cachePath of summary.fontconfigCacheFiles) {
      const data = debugfsCat(outImg, cachePath);
      assert.ok(data.byteLength > 0, `expected non-empty ${cachePath}`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --interactive forwards --interactive to d3d11-scene and rejects non-d3d11-scene profiles", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-interactive-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const dryOut = path.join(tmpDir, "interactive-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--interactive", "--dry-run"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "d3d11-scene");
    assert.equal(drySummary.interactive, true);
    assert.equal(drySummary.builtProfileManifest.interactive, true);
    assert.equal(drySummary.builtProfileManifest.defines.D3D11_INTERACTIVE, 1);

    assert.throws(
      () => {
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--profile", "d3d9-triangle", "--interactive", "--dry-run"],
          { stdio: "pipe" },
        );
      },
      (err) => /--interactive requires --profile d3d11-scene/i.test(String(err.stderr)),
    );

    const realOut = path.join(tmpDir, "interactive-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", realOut, "--profile", "d3d11-scene", "--interactive"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.profile, "d3d11-scene");
    assert.equal(realSummary.interactive, true);
    assert.equal(realSummary.builtProfileManifest.interactive, true);
    const peBytes = debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe");
    assert.equal(peBytes.subarray(0, 2).toString("ascii"), "MZ");
    assert.ok(peBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_READY", "ascii")));
    assert.ok(peBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_INPUT_OK", "ascii")));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --pre-check with --include-wow64 reports autoGrowRequired and succeeds when auto-grow fits host free space", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-precheck-autogrow-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" }); // 4 MiB ext4
    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(path.join(debPkg, "DEBIAN/control"), "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n");
    const bigDll = Buffer.concat([Buffer.from("MZ"), Buffer.alloc(4 * 1024 * 1024, 0x41)]);
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), bigDll);
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const dryOut = path.join(tmpDir, "wow64-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          dryOut,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "console",
          "--include-wow64",
          "--wow64-deb",
          wow64Deb,
          "--pre-check",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.preCheck.ok, true);
    assert.equal(drySummary.preCheck.autoGrowRequired, true);
    assert.ok(drySummary.preCheck.autoGrowBytes > 0);
    assert.ok(drySummary.preCheck.requiredInjectionBytes > drySummary.preCheck.freeBytesInsideImage);

    const realOut = path.join(tmpDir, "wow64-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          realOut,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "console",
          "--include-wow64",
          "--wow64-deb",
          wow64Deb,
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.preCheck.ok, true);
    assert.equal(realSummary.preCheck.autoGrowRequired, true);
    assert.ok(fs.statSync(realOut).size > fs.statSync(baseImg).size);
    const st = debugfsStat(realOut, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll");
    assert.ok(st.includes(`Size: ${bigDll.byteLength}`), `expected Size: ${bigDll.byteLength}, got:\n${st}`);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile d3d11-scene --interactive --fast-boot --pre-check stages PE32+ and wine-x11-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-scene-int-fast-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const dryOut = path.join(tmpDir, "scene-int-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          dryOut,
          "--profile",
          "d3d11-scene",
          "--interactive",
          "--fast-boot",
          "--pre-check",
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "d3d11-scene");
    assert.equal(drySummary.interactive, true);
    assert.equal(drySummary.fastBoot, true);
    assert.equal(drySummary.preCheck.ok, true);
    assert.equal(drySummary.builtProfileManifest.interactive, true);
    assert.ok(drySummary.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe"));
    assert.ok(drySummary.plannedWrites.includes("/usr/local/bin/wine-x11-run"));

    const realOut = path.join(tmpDir, "scene-int-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          realOut,
          "--profile",
          "d3d11-scene",
          "--interactive",
          "--fast-boot",
          "--pre-check",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.interactive, true);
    assert.equal(realSummary.fastBoot, true);
    assert.equal(realSummary.preCheck.ok, true);
    const peBytes = debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe");
    assert.ok(peBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_READY", "ascii")));
    assert.ok(debugfsCat(realOut, "/usr/local/bin/wine-x11-run").toString("utf8").includes("WINEDLLPATH"));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile d3d11-scene --bc3 --dynamic-vb --interactive --fast-boot --wineserver-wasm64 verifies dry-run, manifest, and dxvk-runner-profile", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-scene-full-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const dummyWasm = path.join(tmpDir, "wineserver-wasm64.wasm");
    fs.writeFileSync(dummyWasm, Buffer.from([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]));
    const dryOut = path.join(tmpDir, "scene-full-dry.ext4");
    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          dryOut,
          "--profile",
          "d3d11-scene",
          "--bc3",
          "--dynamic-vb",
          "--interactive",
          "--fast-boot",
          "--wineserver-wasm64",
          dummyWasm,
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.profile, "d3d11-scene");
    assert.equal(drySummary.bc3, true);
    assert.equal(drySummary.bcn, false);
    assert.equal(drySummary.dynamicVb, true);
    assert.equal(drySummary.interactive, true);
    assert.equal(drySummary.fastBoot, true);
    assert.equal(drySummary.fastFontconfig, true);
    assert.equal(drySummary.fastWineX11, true);
    assert.equal(drySummary.wineserverWasm64, fs.realpathSync(dummyWasm));
    assert.equal(drySummary.builtProfileManifest.textureFormat, "DXGI_FORMAT_BC3_UNORM");
    assert.equal(drySummary.builtProfileManifest.dynamicVb, true);
    assert.equal(drySummary.builtProfileManifest.interactive, true);
    assert.equal(drySummary.builtProfileManifest.interactiveWaitMs, 45000);
    assert.ok(drySummary.plannedWrites.includes("/etc/dxvk-runner-profile"));
    assert.ok(drySummary.plannedWrites.includes("/etc/fonts/fonts.conf"));
    assert.ok(drySummary.plannedWrites.includes("/usr/local/bin/wine-x11-run"));
    assert.ok(drySummary.plannedWrites.includes("/usr/local/bin/wineserver-wasm64"));
    assert.ok(drySummary.plannedWrites.includes("/usr/lib/wine/wineserver64"));
    assert.ok(drySummary.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe"));
    assert.ok(drySummary.plannedRemovals.includes("/tmp/wineprefix/drive_c/windows/system32/d3d11-scene.exe"));

    const realOut = path.join(tmpDir, "scene-full-real.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          realOut,
          "--profile",
          "d3d11-scene",
          "--bc3",
          "--dynamic-vb",
          "--interactive",
          "--fast-boot",
          "--wineserver-wasm64",
          dummyWasm,
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.dryRun, false);
    assert.equal(realSummary.bc3, true);
    assert.equal(realSummary.dynamicVb, true);
    assert.equal(realSummary.interactive, true);
    assert.equal(debugfsCat(realOut, "/etc/dxvk-runner-profile").toString("utf8"), "d3d11-scene\n");
    const peBytes = debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/d3d11_scene.exe");
    assert.ok(peBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_READY", "ascii")));
    assert.ok(peBytes.includes(Buffer.from("DX11_SCENE_INTERACTIVE_INPUT_OK", "ascii")));
    assert.deepEqual(debugfsCat(realOut, "/usr/local/bin/wineserver-wasm64"), fs.readFileSync(dummyWasm));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --fast-boot disables heavy autostart services, audio probing, winemenubuilder, and grep spin in wine-x11-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-fast-trim-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/local/bin"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "etc/fonts"), { recursive: true });
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n\n[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Run] 1700000000\n"winemenubuilder"="C:\\\\windows\\\\system32\\\\winemenubuilder.exe -a -r"\n',
    );
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/system.reg"),
      'WINE REGISTRY Version 2\n\n[System\\\\CurrentControlSet\\\\Services\\\\Spooler] 1700000000\n"Start"=dword:00000002\n\n[System\\\\CurrentControlSet\\\\Services\\\\WineBus] 1700000000\n"Start"=dword:00000003\n',
    );
    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync("mke2fs", ["-q", "-t", "ext4", "-d", seedDir, baseImg, "16M"], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "trimmed.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--fast-boot"],
      { encoding: "utf8" },
    );

    const x11Run = debugfsCat(outImg, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.match(x11Run, /\[ ! -f "\$WINEPREFIX\/\.fex-x11-ready" \]/);
    assert.match(x11Run, /export FONTCONFIG_FILE="\$\{FONTCONFIG_FILE:-\/etc\/fonts\/fonts\.conf\}"/);
    assert.match(x11Run, /export WINEDEBUG="\$\{WINEDEBUG:--all\}"/);
    assert.match(x11Run, /export WINE_DISABLE_BOOT="\$\{WINE_DISABLE_BOOT:-1\}"/);

    const userReg = debugfsCat(outImg, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(userReg, /^"Graphics"="x11"$/m);
    assert.match(userReg, /^"Audio"=""$/m);
    assert.match(userReg, /\[Software\\\\Wine\\\\X11 Driver\]\n"UseXIM"="N"/);
    assert.match(userReg, /\[Control Panel\\\\Desktop\]\n"FontSmoothing"="0"\n"DragFullWindows"="0"\n"MenuShowDelay"="0"\n"Wallpaper"=""/);
    assert.match(userReg, /\[Software\\\\Wine\\\\DllOverrides\]\n"winemenubuilder\.exe"=""/);
    const runSection = userReg.split("[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Run]")[1]?.split("\n[")[0] ?? "";
    assert.doesNotMatch(runSection, /winemenubuilder/i);

    const sysReg = debugfsCat(outImg, "/tmp/wineprefix/system.reg").toString("utf8");
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\Spooler\][\s\S]*"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\WineBus\][\s\S]*"Start"=dword:00000003/);

    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/.fex-x11-ready").toString("utf8"), "x11\n");
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/.update-timestamp").toString("utf8"), "disable\n");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py prebuild_fontconfig_cache preserves nanosecond mtime_extra from debugfs stat", () => {
  const src = fs.readFileSync(PREPARE_SCRIPT, "utf8");
  assert.match(src, /mtime:\\s\*0x\(\[0-9a-fA-F\]\+\)\(\?::\(\[0-9a-fA-F\]\+\)\)\?/);
  assert.match(src, /nsec = \(extra >> 2\) & 0x3FFFFFFF/);
  assert.match(src, /os\.utime\(sysroot_fonts, ns=\(dir_mtime_ns, dir_mtime_ns\)\)/);
});

test("prepare-acceptance-variant.py --wayland-guest-thunk replaces libwayland-client.so.0 with mode 0755 and records manifest", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wayland-thunk-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const libDir = path.join(seedDir, "usr/lib/x86_64-linux-gnu");
    fs.mkdirSync(libDir, { recursive: true });
    fs.writeFileSync(path.join(libDir, "libwayland-client.so.0.22.0"), Buffer.from("\x7fELF-old-upstream-lib"));
    fs.symlinkSync("libwayland-client.so.0.22.0", path.join(libDir, "libwayland-client.so.0"));

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync("mke2fs", ["-q", "-t", "ext4", "-d", seedDir, baseImg, "16M"], { stdio: "pipe" });

    const badThunk = path.join(tmpDir, "bad.so");
    fs.writeFileSync(badThunk, "not-an-elf");
    const badOut = path.join(tmpDir, "bad.ext4");
    assert.throws(() => {
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", badOut, "--wayland-guest-thunk", badThunk],
        { stdio: "pipe" },
      );
    });

    const thunkBytes = Buffer.from("\x7fELF\x02\x01\x01\x00wayland-guest-thunk-v1");
    const thunkPath = path.join(tmpDir, "libwayland-client-guest-thunk.so");
    fs.writeFileSync(thunkPath, thunkBytes);

    const outImg = path.join(tmpDir, "out.ext4");
    const jsonOut = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        PREPARE_SCRIPT,
        "--base",
        baseImg,
        "--output",
        outImg,
        "--wayland-guest-thunk",
        thunkPath,
        "--json-out",
        jsonOut,
      ],
      { encoding: "utf8" },
    );

    const injected = debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0");
    assert.deepEqual(injected, thunkBytes);

    const manifest = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(manifest.waylandGuestThunk, fs.realpathSync(thunkPath));
    assert.ok(manifest.plannedWrites.includes("/usr/lib/x86_64-linux-gnu/libwayland-client.so.0"));
    const verified = manifest.verifiedFiles.find(
      (entry) => entry.ext4Path === "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0",
    );
    assert.ok(verified);
    assert.equal(verified.mode, "0755");
    assert.equal(verified.sizeBytes, thunkBytes.length);
    assert.equal(verified.verified, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --wow64-deb --profile wow64-probe --wow64-mode console stages core i386-windows DLLs to both i386-windows and syswow64", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-console-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(path.join(debPkg, "DEBIAN/control"), "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n");
    for (const dll of ["ntdll.dll", "kernel32.dll", "user32.dll"]) {
      fs.writeFileSync(path.join(i386Dir, dll), `MZ-${dll}`);
    }
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "wow64-console.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "console",
          "--wow64-deb",
          wow64Deb,
          "--dry-run",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.wow64Mode, "console");
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.wow64StagedCount, 6);
    assert.equal(summary.builtWow64ProbeManifest.machine, "I386");
    assert.equal(summary.builtWow64ProbeManifest.gui, false);
    for (const dll of ["ntdll.dll", "kernel32.dll", "user32.dll"]) {
      assert.ok(summary.plannedWrites.includes(`/usr/lib/x86_64-linux-gnu/wine/i386-windows/${dll}`));
      assert.ok(summary.plannedWrites.includes(`/tmp/wineprefix/drive_c/windows/syswow64/${dll}`));
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --include-wow64 --fast-boot --wayland-guest-thunk --profile wow64-probe works across modes without clobbering syswow64/i386-windows", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-thunk-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const sys32 = path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32");
    const etcDir = path.join(seedDir, "etc");
    const libDir = path.join(seedDir, "usr/lib/x86_64-linux-gnu");
    fs.mkdirSync(sys32, { recursive: true });
    fs.mkdirSync(etcDir, { recursive: true });
    fs.mkdirSync(libDir, { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/local/bin"), { recursive: true });
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers]\n"Graphics"="wayland,x11"\n',
    );
    fs.writeFileSync(path.join(seedDir, "tmp/wineprefix/system.reg"), "WINE REGISTRY Version 2\n");
    fs.writeFileSync(path.join(libDir, "libwayland-client.so.0"), Buffer.from("\x7fELF-old-wayland"));

    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debPkg, "DEBIAN/control"),
      "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n",
    );
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), "MZ-WINE-I386-NTDLL");
    fs.writeFileSync(path.join(i386Dir, "d3d11.dll"), "MZ-WINE-I386-D3D11");
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const thunkBytes = Buffer.from("\x7fELF\x02\x01\x01\x00wow64-wayland-thunk");
    const thunkPath = path.join(tmpDir, "libwayland-client-guest-thunk.so");
    fs.writeFileSync(thunkPath, thunkBytes);

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync("mke2fs", ["-q", "-t", "ext4", "-d", seedDir, baseImg, "32M"], { stdio: "pipe" });

    // Dry-run check across console, gui, d3d9, d3d11
    for (const mode of ["console", "gui", "d3d9", "d3d11"]) {
      const dryOut = path.join(tmpDir, `dry-${mode}.ext4`);
      const drySummary = JSON.parse(
        execFileSync(
          "python3",
          [
            PREPARE_SCRIPT,
            "--base",
            baseImg,
            "--output",
            dryOut,
            "--profile",
            "wow64-probe",
            "--wow64-mode",
            mode,
            "--wow64-deb",
            wow64Deb,
            "--fast-boot",
            "--wayland-guest-thunk",
            thunkPath,
            "--dry-run",
          ],
          { encoding: "utf8" },
        ),
      );
      assert.equal(drySummary.profile, "wow64-probe");
      assert.equal(drySummary.wow64Mode, mode);
      assert.equal(drySummary.includeWow64, true);
      assert.equal(drySummary.fastBoot, true);
      assert.equal(drySummary.waylandGuestThunk, fs.realpathSync(thunkPath));
      assert.ok(drySummary.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe"));
      assert.ok(drySummary.plannedWrites.includes("/usr/lib/x86_64-linux-gnu/libwayland-client.so.0"));
      assert.ok(drySummary.plannedWrites.includes("/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll"));
      assert.ok(drySummary.plannedWrites.includes("/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll"));
    }

    // Real ext4 build for d3d11 with --fast-boot --wayland-guest-thunk --wow64-deb
    const realOut = path.join(tmpDir, "real-d3d11.ext4");
    const realSummary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          realOut,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "d3d11",
          "--wow64-deb",
          wow64Deb,
          "--fast-boot",
          "--wayland-guest-thunk",
          thunkPath,
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(realSummary.profile, "wow64-probe");
    assert.equal(debugfsCat(realOut, "/etc/dxvk-runner-profile").toString("utf8"), "wow64-probe\n");
    assert.ok(
      debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe").includes(
        Buffer.from("WOW64_D3D11_PROBE_OK\n"),
      ),
    );
    assert.deepEqual(debugfsCat(realOut, "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0"), thunkBytes);
    assert.equal(
      debugfsCat(realOut, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll").toString("ascii"),
      "MZ-WINE-I386-NTDLL",
    );
    assert.equal(
      debugfsCat(realOut, "/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll").toString("ascii"),
      "MZ-WINE-I386-NTDLL",
    );
    const wineX11Run = debugfsCat(realOut, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.ok(
      wineX11Run.includes('WINEDLLPATH="${WINEDLLPATH:-/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine}"'),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --profile wow64-probe --wow64-mode gui --include-wow64 --fast-boot --wayland-guest-thunk stages thunk and i386-windows without conflict", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-wow64-gui-thunk-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "etc"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/lib/x86_64-linux-gnu"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/local/bin"), { recursive: true });
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers]\n"Graphics"="wayland,x11"\n',
    );
    fs.writeFileSync(path.join(seedDir, "tmp/wineprefix/system.reg"), "WINE REGISTRY Version 2\n");
    fs.writeFileSync(path.join(seedDir, "usr/lib/x86_64-linux-gnu/libwayland-client.so.0"), Buffer.from("\x7fELF-old"));

    const debDir = path.join(tmpDir, "debs");
    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(debDir, { recursive: true });
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debPkg, "DEBIAN/control"),
      "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n",
    );
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), "MZ-GUI-I386-NTDLL");
    fs.writeFileSync(path.join(i386Dir, "user32.dll"), "MZ-GUI-I386-USER32");
    execFileSync("dpkg-deb", ["--build", debPkg, path.join(debDir, "libwine_9.0_i386.deb")], { stdio: "pipe" });

    const thunkBytes = Buffer.from("\x7fELF\x02\x01\x01\x00gui-wayland-thunk-stub");
    const thunkPath = path.join(tmpDir, "stub-wayland-thunk.so");
    fs.writeFileSync(thunkPath, thunkBytes);

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync("mke2fs", ["-q", "-t", "ext4", "-d", seedDir, baseImg, "32M"], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "out-gui.ext4");

    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--profile",
          "wow64-probe",
          "--wow64-mode",
          "gui",
          "--include-wow64",
          "--fast-boot",
          "--wayland-guest-thunk",
          thunkPath,
        ],
        {
          encoding: "utf8",
          env: { ...process.env, PREPARE_VARIANT_WOW64_DEB_DIR: debDir },
        },
      ),
    );

    assert.equal(summary.profile, "wow64-probe");
    assert.equal(summary.wow64Mode, "gui");
    assert.equal(summary.includeWow64, true);
    assert.equal(summary.fastBoot, true);
    assert.equal(summary.waylandGuestThunk, fs.realpathSync(thunkPath));
    assert.ok(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe").includes(
        Buffer.from("WOW64_GUI_PROBE_OK\n"),
      ),
    );
    assert.deepEqual(debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0"), thunkBytes);
    assert.equal(
      debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll").toString("ascii"),
      "MZ-GUI-I386-NTDLL",
    );
    assert.equal(
      debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/user32.dll").toString("ascii"),
      "MZ-GUI-I386-USER32",
    );
    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/user32.dll").toString("ascii"),
      "MZ-GUI-I386-USER32",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --app-winedebug overrides only WINEDEBUG=-all and --include-wow64 hardlinks syswow64 + symlinks /usr/lib/wine/i386-windows", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w201-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const syswow64 = path.join(seedDir, "tmp/wineprefix/drive_c/windows/syswow64");
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32"), { recursive: true });
    fs.mkdirSync(syswow64, { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/local/bin"), { recursive: true });
    fs.writeFileSync(path.join(syswow64, "ntdll.dll"), "OLD-STALE-NTDLL");
    fs.writeFileSync(
      path.join(seedDir, "tmp/wineprefix/user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers]\n"Graphics"="wayland,x11"\n',
    );
    fs.writeFileSync(path.join(seedDir, "tmp/wineprefix/system.reg"), "WINE REGISTRY Version 2\n");

    const debPkg = path.join(tmpDir, "deb-pkg");
    const i386Dir = path.join(debPkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debPkg, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debPkg, "DEBIAN/control"),
      "Package: libwine\nVersion: 9.0\nArchitecture: i386\nDescription: test\n",
    );
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), "MZ-HL-NTDLL");
    fs.writeFileSync(path.join(i386Dir, "kernel32.dll"), "MZ-HL-KERNEL32");
    const wow64Deb = path.join(tmpDir, "libwine_9.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debPkg, wow64Deb], { stdio: "pipe" });

    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync("mke2fs", ["-q", "-t", "ext4", "-d", seedDir, baseImg, "32M"], { stdio: "pipe" });
    const outImg = path.join(tmpDir, "out.ext4");

    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--wow64-deb",
          wow64Deb,
          "--fast-boot",
          "--app-winedebug",
          "+loaddll,+seh",
        ],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.appWinedebug, "+loaddll,+seh");

    // Verify wine-x11-run overrides WINEDEBUG=-all but preserves explorer's -all,trace+explorer
    const x11Run = debugfsCat(outImg, "/usr/local/bin/wine-x11-run").toString("utf8");
    assert.match(x11Run, /if \[ "\$WINEDEBUG" = "-all" \]; then\n\s+export WINEDEBUG='\+loaddll,\+seh'\nfi/);

    // Verify hardlink: same inode for i386-windows/ntdll.dll and syswow64/ntdll.dll (replacing stale file)
    const statI386 = execFileSync("debugfs", ["-R", "stat /usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll", outImg], {
      encoding: "utf8",
    });
    const statSyswow = execFileSync("debugfs", ["-R", "stat /tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll", outImg], {
      encoding: "utf8",
    });
    const ino1 = statI386.match(/Inode:\s*(\d+)/)?.[1];
    const ino2 = statSyswow.match(/Inode:\s*(\d+)/)?.[1];
    assert.ok(ino1 && ino2);
    assert.equal(ino1, ino2);
    assert.match(statI386, /Links:\s*2\b/);
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll").toString("ascii"), "MZ-HL-NTDLL");

    // Verify /usr/lib/wine/i386-windows symlink -> /usr/lib/x86_64-linux-gnu/wine/i386-windows
    const statLink = execFileSync("debugfs", ["-R", "stat /usr/lib/wine/i386-windows", outImg], {
      encoding: "utf8",
    });
    assert.match(statLink, /Type:\s*symlink/);
    assert.match(statLink, /\/usr\/lib\/x86_64-linux-gnu\/wine\/i386-windows/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --minimal-fonts keeps only DejaVuSans.ttf, mirrors /var/cache/fontconfig, and supports --dry-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-minimal-fonts-test-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    const dejavuDir = path.join(seedDir, "usr/share/fonts/truetype/dejavu");
    fs.mkdirSync(dejavuDir, { recursive: true });
    const hostDejaVu = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
    const fontPayload = fs.existsSync(hostDejaVu) ? fs.readFileSync(hostDejaVu) : Buffer.from("TTF-DUMMY");
    fs.writeFileSync(path.join(dejavuDir, "DejaVuSans.ttf"), fontPayload);
    for (const extra of ["DejaVuSans-Bold.ttf", "DejaVuSerif.ttf", "DejaVuSansMono.ttf"]) {
      fs.writeFileSync(path.join(dejavuDir, extra), fontPayload);
    }

    const baseImg = path.join(tmpDir, "base.ext4");
    const outImg = path.join(tmpDir, "out.ext4");
    execFileSync("mke2fs", ["-t", "ext4", "-d", seedDir, "-b", "4096", baseImg, "16M"], { stdio: "ignore" });

    const drySummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--minimal-fonts", "--dry-run"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(drySummary.dryRun, true);
    assert.equal(drySummary.minimalFonts, true);
    assert.equal(fs.existsSync(outImg), false);

    const summary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--fast-fontconfig", "--minimal-fonts"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(summary.minimalFonts, true);
    assert.equal(summary.fastFontconfig, true);

    const lsOut = execFileSync("debugfs", ["-R", "ls -l /usr/share/fonts/truetype/dejavu", outImg], {
      encoding: "utf8",
    });
    assert.match(lsOut, /DejaVuSans\.ttf/);
    assert.doesNotMatch(lsOut, /DejaVuSans-Bold\.ttf/);
    assert.doesNotMatch(lsOut, /DejaVuSerif\.ttf/);
    assert.doesNotMatch(lsOut, /DejaVuSansMono\.ttf/);

    const fontsConf = debugfsCat(outImg, "/etc/fonts/fonts.conf").toString("utf8");
    assert.match(fontsConf, /<cachedir>\/tmp\/fontconfig-cache<\/cachedir>/);
    assert.match(fontsConf, /<cachedir>\/var\/cache\/fontconfig<\/cachedir>/);

    if (fs.existsSync(hostDejaVu)) {
      const tmpCaches = summary.fontconfigCacheFiles.filter((p) => p.startsWith("/tmp/fontconfig-cache/"));
      const varCaches = summary.fontconfigCacheFiles.filter((p) => p.startsWith("/var/cache/fontconfig/"));
      assert.ok(tmpCaches.length >= 1, `expected /tmp/fontconfig-cache entry, got ${JSON.stringify(summary.fontconfigCacheFiles)}`);
      assert.equal(varCaches.length, tmpCaches.length);
      for (const p of varCaches) {
        const st = debugfsStat(outImg, p);
        assert.match(st, /Type:\s*regular/);
      }
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --app-subsystem forwards --subsystem to cube, scene, audio-probe, and wow64-probe builders and records appSubsystem", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-app-sub-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const readPeSubsystem = (buf) => {
      const peOff = buf.readUInt32LE(0x3c);
      return buf.readUInt16LE(peOff + 24 + 68);
    };

    // 1. Dry-run across d3d9-cube, d3d11-cube, d3d11-scene, audio-probe, and wow64-probe
    for (const [profile, manifestKey] of [
      ["d3d9-cube", "builtProfileManifest"],
      ["d3d11-cube", "builtProfileManifest"],
      ["d3d11-scene", "builtProfileManifest"],
      ["audio-probe", "builtAudioProbeManifest"],
      ["wow64-probe", "builtWow64ProbeManifest"],
    ]) {
      const dryOut = path.join(tmpDir, `${profile}-dry.ext4`);
      const summary = JSON.parse(
        execFileSync(
          "python3",
          [PREPARE_SCRIPT, "--base", baseImg, "--output", dryOut, "--profile", profile, "--app-subsystem", "windows", "--dry-run"],
          { encoding: "utf8" },
        ),
      );
      assert.equal(summary.appSubsystem, "windows");
      assert.equal(summary[manifestKey].subsystem, "WINDOWS_GUI");
    }

    // 2. d3d9-triangle forwards --app-subsystem windows as gui; non-applicable profile records appSubsystem: null
    const triDryOut = path.join(tmpDir, "d3d9-tri-dry.ext4");
    const triSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", triDryOut, "--profile", "d3d9-triangle", "--app-subsystem", "windows", "--dry-run"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(triSummary.appSubsystem, "windows");
    assert.equal(triSummary.builtProfileManifest.subsystem, "gui");

    const vkDryOut = path.join(tmpDir, "vk-dry.ext4");
    const vkSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", vkDryOut, "--profile", "vulkan-readback", "--app-subsystem", "windows", "--dry-run"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(vkSummary.appSubsystem, null);

    // 3. Real build for d3d11-cube and audio-probe produces PE32+ subsystem 2 (WINDOWS_GUI)
    const d11Out = path.join(tmpDir, "d3d11-cube-gui.ext4");
    const d11Summary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", d11Out, "--profile", "d3d11-cube", "--app-subsystem", "windows"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(d11Summary.appSubsystem, "windows");
    assert.equal(d11Summary.builtProfileManifest.subsystem, "WINDOWS_GUI");
    assert.equal(readPeSubsystem(debugfsCat(d11Out, "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe")), 2);

    const audioOut = path.join(tmpDir, "audio-probe-gui.ext4");
    const audioSummary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", audioOut, "--profile", "audio-probe", "--app-subsystem", "windows"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(audioSummary.appSubsystem, "windows");
    assert.equal(audioSummary.builtAudioProbeManifest.subsystem, "WINDOWS_GUI");
    assert.equal(readPeSubsystem(debugfsCat(audioOut, "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe")), 2);

    const wow64Out = path.join(tmpDir, "wow64-probe-gui.ext4");
    const wow64Summary = JSON.parse(
      execFileSync(
        "python3",
        [PREPARE_SCRIPT, "--base", baseImg, "--output", wow64Out, "--profile", "wow64-probe", "--app-subsystem", "windows"],
        { encoding: "utf8" },
      ),
    );
    assert.equal(wow64Summary.appSubsystem, "windows");
    assert.equal(wow64Summary.builtWow64ProbeManifest.subsystem, "WINDOWS_GUI");
    assert.equal(readPeSubsystem(debugfsCat(wow64Out, "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe")), 2);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --include-wow64 creates readable syswow64 hardlinks and i386-windows symlinks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-wow64-hl-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    fs.mkdirSync(path.join(seedDir, "etc"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix/drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(seedDir, "etc/dxvk-runner-profile"), "d3d9-triangle\n", "utf8");
    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "16M"],
      { stdio: "pipe" },
    );

    const debRoot = path.join(tmpDir, "deb-root");
    fs.mkdirSync(path.join(debRoot, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(debRoot, "DEBIAN/control"),
      "Package: libwine-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <t@example.com>\nDescription: test\n",
      "utf8",
    );
    const i386Win = path.join(debRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(i386Win, { recursive: true });
    for (const dll of ["kernel32.dll", "kernelbase.dll", "ntdll.dll"]) {
      fs.writeFileSync(path.join(i386Win, dll), Buffer.from(`MZ_${dll}_PAYLOAD`));
    }
    const debPath = path.join(tmpDir, "libwine_test_i386.deb");
    execFileSync("dpkg-deb", ["-b", debRoot, debPath], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "wow64.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--include-wow64", "--wow64-deb", debPath],
      { stdio: "pipe" },
    );

    for (const dll of ["kernel32.dll", "kernelbase.dll", "ntdll.dll"]) {
      const syswowPath = `/tmp/wineprefix/drive_c/windows/syswow64/${dll}`;
      const statOut = execFileSync("debugfs", ["-R", `stat "${syswowPath}"`, outImg], { encoding: "utf8" });
      assert.match(statOut, /Type:\s+regular\s+Mode:\s+0755/);
      assert.match(statOut, /Links:\s+2/);
      const content = debugfsCat(outImg, syswowPath);
      assert.equal(content.toString("utf8"), `MZ_${dll}_PAYLOAD`);
    }
    for (const linkPath of ["/usr/lib/wine/i386-windows", "/usr/lib/i386-linux-gnu/wine/i386-windows"]) {
      const statOut = execFileSync("debugfs", ["-R", `stat "${linkPath}"`, outImg], { encoding: "utf8" });
      assert.match(statOut, /Type:\s+symlink/);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --wow64-deb resolves intra-package symlinks and skips escaping symlinks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-wow64-sym-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const debRoot = path.join(tmpDir, "deb-root");
    const i386Dir = path.join(debRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debRoot, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debRoot, "DEBIAN/control"),
      "Package: libwine-sym-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <test@example.com>\nDescription: test\n",
      "utf8",
    );
    fs.writeFileSync(path.join(i386Dir, "kernel32.dll"), "MZ_K32_TARGET", "utf8");
    fs.symlinkSync("kernel32.dll", path.join(i386Dir, "k32alias.dll"));
    fs.symlinkSync("/etc/passwd", path.join(i386Dir, "escape.dll"));
    const debPath = path.join(tmpDir, "libwine-sym.deb");
    execFileSync("dpkg-deb", ["--build", debRoot, debPath], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "out.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--include-wow64", "--wow64-deb", debPath],
      { stdio: "pipe" },
    );

    assert.equal(
      debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/k32alias.dll").toString("utf8"),
      "MZ_K32_TARGET",
    );
    const syswowLs = execFileSync(
      "debugfs",
      ["-R", 'ls -l "/tmp/wineprefix/drive_c/windows/syswow64"', outImg],
      { encoding: "utf8" },
    );
    assert.ok(syswowLs.includes("k32alias.dll"));
    assert.equal(syswowLs.includes("escape.dll"), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py expands syswow64 dir for >200 DLLs and replaces empty i386-windows dir with symlink", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-wow64-expand-"));
  try {
    const seedDir = path.join(tmpDir, "seed");
    fs.mkdirSync(path.join(seedDir, "tmp/wineprefix/drive_c/windows/syswow64"), { recursive: true });
    fs.mkdirSync(path.join(seedDir, "usr/lib/i386-linux-gnu/wine/i386-windows"), { recursive: true });
    const baseImg = path.join(tmpDir, "base.ext4");
    execFileSync(
      "mke2fs",
      ["-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", seedDir, "-m", "0", "-F", baseImg, "8M"],
      { stdio: "pipe" },
    );

    const debRoot = path.join(tmpDir, "deb-root");
    const i386Dir = path.join(debRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debRoot, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debRoot, "DEBIAN/control"),
      "Package: libwine-expand-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <test@example.com>\nDescription: test\n",
      "utf8",
    );
    fs.writeFileSync(path.join(i386Dir, "kernel32.dll"), "MZ_K32_220", "utf8");
    fs.writeFileSync(path.join(i386Dir, "ntdll.dll"), "MZ_NTDLL_220", "utf8");
    for (let i = 0; i < 218; i++) {
      fs.writeFileSync(path.join(i386Dir, `zz_mod_${String(i).padStart(3, "0")}.dll`), `MZ_${i}`, "utf8");
    }
    const debPath = path.join(tmpDir, "libwine-220.deb");
    execFileSync("dpkg-deb", ["--build", debRoot, debPath], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "out.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--include-wow64", "--wow64-deb", debPath],
      { stdio: "pipe" },
    );

    const k32Stat = execFileSync(
      "debugfs",
      ["-R", 'stat "/tmp/wineprefix/drive_c/windows/syswow64/kernel32.dll"', outImg],
      { encoding: "utf8" },
    );
    assert.match(k32Stat, /Links:\s+2\b/);
    const lastStat = execFileSync(
      "debugfs",
      ["-R", 'stat "/tmp/wineprefix/drive_c/windows/syswow64/zz_mod_217.dll"', outImg],
      { encoding: "utf8" },
    );
    assert.match(lastStat, /Links:\s+2\b/);
    const symStat = execFileSync(
      "debugfs",
      ["-R", 'stat "/usr/lib/i386-linux-gnu/wine/i386-windows"', outImg],
      { encoding: "utf8" },
    );
    assert.match(symStat, /Type:\s+symlink\b/);
    assert.match(symStat, /\/usr\/lib\/x86_64-linux-gnu\/wine\/i386-windows/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py DXVK x32 syswow64 DLLs are not clobbered by wow64_hardlinks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-wow64-dxvk-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });
    const debRoot = path.join(tmpDir, "deb-root");
    const i386Dir = path.join(debRoot, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(path.join(debRoot, "DEBIAN"), { recursive: true });
    fs.mkdirSync(i386Dir, { recursive: true });
    fs.writeFileSync(
      path.join(debRoot, "DEBIAN/control"),
      "Package: libwine-dxvk-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <test@example.com>\nDescription: test\n",
      "utf8",
    );
    fs.writeFileSync(path.join(i386Dir, "kernel32.dll"), "WINE_K32_PE", "utf8");
    fs.writeFileSync(path.join(i386Dir, "d3d11.dll"), "WINE_D3D11_PE", "utf8");
    fs.writeFileSync(path.join(i386Dir, "dxgi.dll"), "WINE_DXGI_PE", "utf8");
    const debPath = path.join(tmpDir, "libwine-dxvk.deb");
    execFileSync("dpkg-deb", ["--build", debRoot, debPath], { stdio: "pipe" });

    const dxvkRoot = path.join(tmpDir, "dxvk-src");
    const dxvkX32 = path.join(dxvkRoot, "dxvk-2.4.1/x32");
    fs.mkdirSync(dxvkX32, { recursive: true });
    fs.writeFileSync(path.join(dxvkX32, "d3d11.dll"), "DXVK_X32_D3D11_PE", "utf8");
    fs.writeFileSync(path.join(dxvkX32, "dxgi.dll"), "DXVK_X32_DXGI_PE", "utf8");
    const dxvkTar = path.join(tmpDir, "dxvk-2.4.1.tar.gz");
    execFileSync("tar", ["-czf", dxvkTar, "-C", dxvkRoot, "dxvk-2.4.1"], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "out.ext4");
    const summary = JSON.parse(
      execFileSync(
        "python3",
        [
          PREPARE_SCRIPT,
          "--base",
          baseImg,
          "--output",
          outImg,
          "--include-wow64",
          "--wow64-deb",
          debPath,
          "--dxvk-tarball",
          dxvkTar,
        ],
        { encoding: "utf8" },
      ),
    );

    assert.deepEqual(summary.dxvkX32Staged.sort(), ["d3d11.dll", "dxgi.dll"]);
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/d3d11.dll").toString("utf8"), "DXVK_X32_D3D11_PE");
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/dxgi.dll").toString("utf8"), "DXVK_X32_DXGI_PE");
    assert.equal(debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/kernel32.dll").toString("utf8"), "WINE_K32_PE");
    assert.equal(debugfsCat(outImg, "/usr/lib/x86_64-linux-gnu/wine/i386-windows/d3d11.dll").toString("utf8"), "WINE_D3D11_PE");
    assert.match(
      execFileSync("debugfs", ["-R", 'stat "/tmp/wineprefix/drive_c/windows/syswow64/d3d11.dll"', outImg], { encoding: "utf8" }),
      /Links:\s+1\b/,
    );
    assert.match(
      execFileSync("debugfs", ["-R", 'stat "/tmp/wineprefix/drive_c/windows/syswow64/kernel32.dll"', outImg], { encoding: "utf8" }),
      /Links:\s+2\b/,
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --include-wow64 stages syswow64/winevulkan.json and Wow6432Node Vulkan Drivers", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-vk-wow64-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const sysRegSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(sysRegSeed, "WINE REGISTRY Version 2\n", "utf8");
    execFileSync("debugfs", ["-w", "-R", `write ${sysRegSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });

    const debRoot = path.join(tmpDir, "deb-root");
    const debI386Dir = path.join(debRoot, "usr/lib/x86_64-linux-gnu/wine/i386-windows");
    fs.mkdirSync(debI386Dir, { recursive: true });
    fs.writeFileSync(path.join(debI386Dir, "kernel32.dll"), "WINE_K32_PE", "utf8");
    fs.mkdirSync(path.join(debRoot, "DEBIAN"), { recursive: true });
    fs.writeFileSync(path.join(debRoot, "DEBIAN/control"), "Package: libwine\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <test@example.com>\nDescription: test\n", "utf8");
    const debPath = path.join(tmpDir, "libwine_1.0_i386.deb");
    execFileSync("dpkg-deb", ["--build", debRoot, debPath], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "out.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--include-wow64", "--wow64-deb", debPath],
      { encoding: "utf8" },
    );

    const vkJson = debugfsCat(outImg, "/tmp/wineprefix/drive_c/windows/syswow64/winevulkan.json").toString("utf8");
    assert.match(vkJson, /winevulkan\.dll/);
    const sysReg = debugfsCat(outImg, "/tmp/wineprefix/system.reg").toString("utf8");
    assert.match(sysReg, /\[Software\\\\Wow6432Node\\\\Khronos\\\\Vulkan\\\\Drivers\]/);
    assert.match(sysReg, /"C:\\\\windows\\\\syswow64\\\\winevulkan\.json"=dword:00000000/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("prepare-acceptance-variant.py --fast-boot disables winebrowser.exe and nlasvc/wevtsvc while preserving winebus and omitting UseTakeFocus", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "prep-variant-w324-"));
  try {
    const baseImg = createBaseExt4(tmpDir);
    const userSeed = path.join(tmpDir, "user.reg.seed");
    const sysSeed = path.join(tmpDir, "system.reg.seed");
    fs.writeFileSync(userSeed, "WINE REGISTRY Version 2\n", "utf8");
    fs.writeFileSync(
      sysSeed,
      [
        "WINE REGISTRY Version 2",
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\nlasvc] 1796350525",
        '"Start"=dword:00000002',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\wevtsvc] 1796350525",
        '"Start"=dword:00000002',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525",
        '"Start"=dword:00000003',
        "",
      ].join("\n"),
      "utf8",
    );
    execFileSync("debugfs", ["-w", "-R", `write ${userSeed} /tmp/wineprefix/user.reg`, baseImg], { stdio: "pipe" });
    execFileSync("debugfs", ["-w", "-R", `write ${sysSeed} /tmp/wineprefix/system.reg`, baseImg], { stdio: "pipe" });

    const outImg = path.join(tmpDir, "out.ext4");
    execFileSync(
      "python3",
      [PREPARE_SCRIPT, "--base", baseImg, "--output", outImg, "--fast-boot"],
      { encoding: "utf8" },
    );

    const userReg = debugfsCat(outImg, "/tmp/wineprefix/user.reg").toString("utf8");
    assert.match(userReg, /"winemenubuilder\.exe"=""/);
    assert.match(userReg, /"winedbg\.exe"=""/);
    assert.match(userReg, /"winebrowser\.exe"=""/);
    assert.doesNotMatch(userReg, /"UseTakeFocus"="N"/);

    const sysReg = debugfsCat(outImg, "/tmp/wineprefix/system.reg").toString("utf8");
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\nlasvc\] 1796350525\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\wevtsvc\] 1796350525\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\winebus\] 1796350525\n"Start"=dword:00000003/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
