// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";
import zlib from "node:zlib";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const VERIFY_CUBE_PY = path.join(REPO_ROOT, "scripts", "verify-cube-pixels.py");

function makePng(width, height, pixelFn) {
  const raw = Buffer.alloc(height * (1 + width * 3));
  for (let y = 0; y < height; y++) {
    const rowOff = y * (1 + width * 3);
    raw[rowOff] = 0;
    for (let x = 0; x < width; x++) {
      const [r, g, b] = pixelFn(x, y);
      const pxOff = rowOff + 1 + x * 3;
      raw[pxOff] = r;
      raw[pxOff + 1] = g;
      raw[pxOff + 2] = b;
    }
  }
  const chunk = (type, data) => {
    const len = Buffer.alloc(4);
    len.writeUInt32BE(data.length, 0);
    const typeBuf = Buffer.from(type, "ascii");
    const crcBuf = Buffer.alloc(4);
    crcBuf.writeUInt32BE(zlib.crc32(Buffer.concat([typeBuf, data])) >>> 0, 0);
    return Buffer.concat([len, typeBuf, data, crcBuf]);
  };
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0);
  ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8;
  ihdr[9] = 2;
  const sig = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  return Buffer.concat([sig, chunk("IHDR", ihdr), chunk("IDAT", zlib.deflateSync(raw)), chunk("IEND", Buffer.alloc(0))]);
}

test("verify-cube-pixels.py passes on 4-quadrant textured cube silhouette and rejects no-draw / monochrome", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-cube-px-"));
  try {
    const goodPng = path.join(tmpDir, "cube-good.png");
    const clearPng = path.join(tmpDir, "cube-nodraw.png");
    const monoPng = path.join(tmpDir, "cube-mono.png");
    const smallPng = path.join(tmpDir, "cube-small.png");
    const goodJson = path.join(tmpDir, "nested", "good.json");

    // 1. Centered 110x110 cube silhouette (12,100 nonBg px >= 6000) with 4 quadrant colors
    fs.writeFileSync(
      goodPng,
      makePng(256, 256, (x, y) => {
        if (x < 73 || x >= 183 || y < 73 || y >= 183) {
          return [16, 32, 64];
        }
        if (x < 128 && y < 128) return [240, 24, 24]; // red
        if (x >= 128 && y < 128) return [24, 240, 24]; // green
        if (x < 128 && y >= 128) return [24, 24, 240]; // blue
        return [240, 240, 24]; // yellow
      }),
    );

    const goodRes = spawnSync("python3", [VERIFY_CUBE_PY, goodPng, "--json-out", goodJson], { encoding: "utf8" });
    assert.equal(goodRes.status, 0);
    const goodReport = JSON.parse(fs.readFileSync(goodJson, "utf8"));
    assert.equal(goodReport.ok, true);
    assert.equal(goodReport.cornersOk, true);
    assert.equal(goodReport.centerOk, true);
    assert.equal(goodReport.colorsOk, true);
    assert.equal(goodReport.nonBgCount, 12100);
    assert.deepEqual(goodReport.presentColors, ["red", "green", "blue", "yellow"]);

    // 2. Clear-only (--no-draw) fails normal mode, passes --expect-negative no-draw
    fs.writeFileSync(clearPng, makePng(256, 256, () => [16, 32, 64]));
    const clearRes = spawnSync("python3", [VERIFY_CUBE_PY, clearPng], { encoding: "utf8" });
    assert.equal(clearRes.status, 1);
    const clearReport = JSON.parse(clearRes.stdout);
    assert.equal(clearReport.ok, false);
    assert.equal(clearReport.nonBgCount, 0);
    assert.ok(clearReport.failureReasons.includes("insufficient-non-bg-pixels"));
    assert.ok(clearReport.failureReasons.includes("insufficient-cube-colors"));

    const negRes = spawnSync("python3", [VERIFY_CUBE_PY, clearPng, "--expect-negative", "no-draw"], {
      encoding: "utf8",
    });
    assert.equal(negRes.status, 0);
    assert.equal(JSON.parse(negRes.stdout).negativeMatched, true);

    // 3. Monochrome red rectangle (>= 6000 px) fails insufficient-cube-colors
    fs.writeFileSync(
      monoPng,
      makePng(256, 256, (x, y) => (x >= 73 && x < 183 && y >= 73 && y < 183 ? [255, 20, 20] : [16, 32, 64])),
    );
    const monoRes = spawnSync("python3", [VERIFY_CUBE_PY, monoPng], { encoding: "utf8" });
    assert.equal(monoRes.status, 1);
    const monoReport = JSON.parse(monoRes.stdout);
    assert.equal(monoReport.ok, false);
    assert.equal(monoReport.colorsOk, false);
    assert.deepEqual(monoReport.presentColors, ["red"]);
    assert.deepEqual(monoReport.failureReasons, ["insufficient-cube-colors"]);

    // 4. Tiny multi-color patch (< 6000 px) fails insufficient-non-bg-pixels
    fs.writeFileSync(
      smallPng,
      makePng(256, 256, (x, y) => {
        if (x < 108 || x >= 148 || y < 108 || y >= 148) return [16, 32, 64];
        if (x < 128 && y < 128) return [240, 20, 20];
        if (x >= 128 && y < 128) return [20, 240, 20];
        return [20, 20, 240];
      }),
    );
    const smallRes = spawnSync("python3", [VERIFY_CUBE_PY, smallPng], { encoding: "utf8" });
    assert.equal(smallRes.status, 1);
    const smallReport = JSON.parse(smallRes.stdout);
    assert.equal(smallReport.ok, false);
    assert.equal(smallReport.colorsOk, true);
    assert.deepEqual(smallReport.failureReasons, ["insufficient-non-bg-pixels"]);

    // 5. Alpha-blended + shaded BC3/d3d11-scene cube faces (channels ~120..145) pass
    const shadedPng = path.join(tmpDir, "cube-shaded-bc3.png");
    fs.writeFileSync(
      shadedPng,
      makePng(256, 256, (x, y) => {
        if (x < 73 || x >= 183 || y < 73 || y >= 183) {
          return [16, 32, 64];
        }
        if (x < 128 && y < 128) return [124, 22, 32]; // shaded/alpha-blended red
        if (x >= 128 && y < 128) return [18, 128, 32]; // shaded/alpha-blended green
        if (x < 128 && y >= 128) return [18, 28, 138]; // shaded/alpha-blended blue
        return [124, 128, 32]; // shaded/alpha-blended yellow
      }),
    );
    const shadedRes = spawnSync("python3", [VERIFY_CUBE_PY, shadedPng], { encoding: "utf8" });
    assert.equal(shadedRes.status, 0);
    const shadedReport = JSON.parse(shadedRes.stdout);
    assert.equal(shadedReport.ok, true);
    assert.equal(shadedReport.colorsOk, true);
    assert.deepEqual(shadedReport.presentColors, ["red", "green", "blue", "yellow"]);

    // 6. Missing file exits 2 cleanly; 1x1 image fails invalid-image-dimensions even with --expect-negative no-draw
    const missingRes = spawnSync("python3", [VERIFY_CUBE_PY, path.join(tmpDir, "missing.png")], { encoding: "utf8" });
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /verify-cube-pixels:/);

    const tinyPng = path.join(tmpDir, "cube-1x1.png");
    fs.writeFileSync(tinyPng, makePng(1, 1, () => [16, 32, 64]));
    const tinyNegRes = spawnSync("python3", [VERIFY_CUBE_PY, tinyPng, "--expect-negative", "no-draw"], {
      encoding: "utf8",
    });
    assert.equal(tinyNegRes.status, 1);
    const tinyReport = JSON.parse(tinyNegRes.stdout);
    assert.equal(tinyReport.ok, false);
    assert.deepEqual(tinyReport.failureReasons, ["invalid-image-dimensions"]);
    assert.equal(tinyReport.negativeMatched, false);

    // 7. Solid non-bg color image and cropped cube touching corner both fail
    const solidRedPng = path.join(tmpDir, "cube-solid-red.png");
    fs.writeFileSync(solidRedPng, makePng(256, 256, () => [240, 24, 24]));
    const solidRes = spawnSync("python3", [VERIFY_CUBE_PY, solidRedPng], { encoding: "utf8" });
    assert.equal(solidRes.status, 1);
    const solidReport = JSON.parse(solidRes.stdout);
    assert.equal(solidReport.ok, false);
    assert.equal(solidReport.cornersOk, false);
    assert.ok(solidReport.failureReasons.includes("corners-not-bg"));
    assert.ok(solidReport.failureReasons.includes("insufficient-cube-colors"));

    const croppedPng = path.join(tmpDir, "cube-cropped.png");
    fs.writeFileSync(
      croppedPng,
      makePng(256, 256, (x, y) => {
        if (x < 128 && y < 128) return [240, 24, 24];
        if (x >= 128 && y < 128) return [24, 240, 24];
        if (x < 128 && y >= 128) return [24, 24, 240];
        return [240, 240, 24];
      }),
    );
    const croppedRes = spawnSync("python3", [VERIFY_CUBE_PY, croppedPng], { encoding: "utf8" });
    assert.equal(croppedRes.status, 1);
    const croppedReport = JSON.parse(croppedRes.stdout);
    assert.equal(croppedReport.ok, false);
    assert.equal(croppedReport.cornersOk, false);
    assert.deepEqual(croppedReport.failureReasons, ["corners-not-bg"]);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
