// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const PREPARE_SCRIPT = path.join(REPO_ROOT, "scripts", "prepare-acceptance-variant.py");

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
