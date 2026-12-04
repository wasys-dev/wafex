// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";
import zlib from "node:zlib";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

function makePng(width, height, pixelFn) {
  const raw = Buffer.alloc(height * (1 + width * 3));
  for (let y = 0; y < height; y++) {
    const rowOff = y * (1 + width * 3);
    raw[rowOff] = 0; // filter None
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
  ihdr[8] = 8; // bit depth
  ihdr[9] = 2; // RGB
  const sig = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  return Buffer.concat([
    sig,
    chunk("IHDR", ihdr),
    chunk("IDAT", zlib.deflateSync(raw)),
    chunk("IEND", Buffer.alloc(0)),
  ]);
}

function pointInTri(px, py, ax, ay, bx, by, cx, cy) {
  const s1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
  const s2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
  const s3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
  const hasNeg = s1 < 0 || s2 < 0 || s3 < 0;
  const hasPos = s1 > 0 || s2 > 0 || s3 > 0;
  return !(hasNeg && hasPos);
}

function runVerify(pngPath, jsonPath) {
  let exitCode = 0;
  try {
    execFileSync(
      "python3",
      [path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py"), pngPath, "--json-out", jsonPath],
      { encoding: "utf8" },
    );
  } catch (err) {
    exitCode = err.status ?? 1;
  }
  return {
    exitCode,
    report: JSON.parse(fs.readFileSync(jsonPath, "utf8")),
  };
}

test("verify-triangle-pixels.py passes on synthetic RGB triangle and fails on clear-only background", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-px-"));
  const goodPng = path.join(tmpDir, "good.png");
  const clearOnlyPng = path.join(tmpDir, "clear-only.png");
  const goodJson = path.join(tmpDir, "good.json");
  const badJson = path.join(tmpDir, "bad.json");
  try {
    // 1. Synthetic valid triangle: background (16,32,64) + RGB barycentric triangle
    fs.writeFileSync(
      goodPng,
      makePng(256, 256, (x, y) => {
        if (!pointInTri(x, y, 128, 40, 216, 216, 40, 216)) {
          return [16, 32, 64];
        }
        const denom = (216 - 216) * (128 - 40) + (40 - 216) * (40 - 216);
        const w0 = ((216 - 216) * (x - 40) + (40 - 216) * (y - 216)) / denom;
        const w1 = ((216 - 40) * (x - 40) + (128 - 40) * (y - 216)) / denom;
        const w2 = 1 - w0 - w1;
        return [
          Math.max(0, Math.min(255, Math.round(w0 * 255))),
          Math.max(0, Math.min(255, Math.round(w1 * 255))),
          Math.max(0, Math.min(255, Math.round(w2 * 255))),
        ];
      }),
    );

    const { exitCode: goodExit, report: goodReport } = runVerify(goodPng, goodJson);
    assert.equal(goodExit, 0);
    assert.equal(goodReport.ok, true);
    assert.equal(goodReport.cornersOk, true);
    assert.equal(goodReport.centerOk, true);
    assert.equal(goodReport.verticesOk, true);
    assert.ok(goodReport.nonBgCount > 10000);
    assert.deepEqual(goodReport.nonBgBBox, [40, 40, 216, 216]);

    // 2. Clear-only background (--no-draw) must fail with zero non-bg pixels
    fs.writeFileSync(clearOnlyPng, makePng(256, 256, () => [16, 32, 64]));
    const { exitCode: badExit, report: badReport } = runVerify(clearOnlyPng, badJson);
    assert.equal(badExit, 1);
    assert.equal(badReport.ok, false);
    assert.equal(badReport.cornersOk, true);
    assert.equal(badReport.centerOk, false);
    assert.equal(badReport.verticesOk, false);
    assert.equal(badReport.nonBgCount, 0);
    assert.equal(badReport.nonBgBBox, null);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py reports exact nonBgCount/nonBgBBox for --no-draw edge cases", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-nodraw-"));
  try {
    // 1. Near-background clear within +/-20 tolerance still counts as 0 non-bg pixels
    const nearBgPng = path.join(tmpDir, "near-bg.png");
    const nearBgJson = path.join(tmpDir, "near-bg.json");
    fs.writeFileSync(nearBgPng, makePng(256, 256, () => [26, 42, 74]));
    const { exitCode: nearExit, report: nearReport } = runVerify(nearBgPng, nearBgJson);
    assert.equal(nearExit, 1);
    assert.equal(nearReport.ok, false);
    assert.equal(nearReport.nonBgCount, 0);
    assert.equal(nearReport.nonBgBBox, null);

    // 2. Single-pixel artifact on clear background reports nonBgCount=1 and tight bbox
    const singlePxPng = path.join(tmpDir, "single-px.png");
    const singlePxJson = path.join(tmpDir, "single-px.json");
    fs.writeFileSync(
      singlePxPng,
      makePng(256, 256, (x, y) => (x === 10 && y === 20 ? [255, 255, 255] : [16, 32, 64])),
    );
    const { exitCode: pxExit, report: pxReport } = runVerify(singlePxPng, singlePxJson);
    assert.equal(pxExit, 1);
    assert.equal(pxReport.ok, false);
    assert.equal(pxReport.cornersOk, true);
    assert.equal(pxReport.centerOk, false);
    assert.equal(pxReport.verticesOk, false);
    assert.equal(pxReport.nonBgCount, 1);
    assert.deepEqual(pxReport.nonBgBBox, [10, 20, 10, 20]);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py rejects non-triangle shapes and checks nonBgCount/nonBgBBox", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-reject-"));
  try {
    // 1. Full-frame solid red fill fails cornersOk and verticesOk
    const fullRedPng = path.join(tmpDir, "full-red.png");
    const fullRedJson = path.join(tmpDir, "full-red.json");
    fs.writeFileSync(fullRedPng, makePng(256, 256, () => [255, 0, 0]));
    const { exitCode: fullExit, report: fullReport } = runVerify(fullRedPng, fullRedJson);
    assert.equal(fullExit, 1);
    assert.equal(fullReport.ok, false);
    assert.equal(fullReport.cornersOk, false);
    assert.equal(fullReport.centerOk, true);
    assert.equal(fullReport.verticesOk, false);
    assert.equal(fullReport.nonBgCount, 256 * 256);
    assert.deepEqual(fullReport.nonBgBBox, [0, 0, 255, 255]);

    // 2. Centered white rectangle keeps cornersOk/centerOk true but fails verticesOk
    const rectPng = path.join(tmpDir, "rect.png");
    const rectJson = path.join(tmpDir, "rect.json");
    fs.writeFileSync(
      rectPng,
      makePng(256, 256, (x, y) =>
        x >= 40 && x <= 216 && y >= 40 && y <= 216 ? [255, 255, 255] : [16, 32, 64],
      ),
    );
    const { exitCode: rectExit, report: rectReport } = runVerify(rectPng, rectJson);
    assert.equal(rectExit, 1);
    assert.equal(rectReport.ok, false);
    assert.equal(rectReport.cornersOk, true);
    assert.equal(rectReport.centerOk, true);
    assert.equal(rectReport.verticesOk, false);
    assert.equal(rectReport.nonBgCount, 177 * 177);
    assert.deepEqual(rectReport.nonBgBBox, [40, 40, 216, 216]);

    // 3. Monochrome yellow triangle has valid geometry/bbox but fails RGB vertex check
    const monoTriPng = path.join(tmpDir, "mono-tri.png");
    const monoTriJson = path.join(tmpDir, "mono-tri.json");
    fs.writeFileSync(
      monoTriPng,
      makePng(256, 256, (x, y) =>
        pointInTri(x, y, 128, 40, 216, 216, 40, 216) ? [255, 255, 0] : [16, 32, 64],
      ),
    );
    const { exitCode: monoExit, report: monoReport } = runVerify(monoTriPng, monoTriJson);
    assert.equal(monoExit, 1);
    assert.equal(monoReport.ok, false);
    assert.equal(monoReport.cornersOk, true);
    assert.equal(monoReport.centerOk, true);
    assert.equal(monoReport.verticesOk, false);
    assert.ok(monoReport.nonBgCount > 10000);
    assert.deepEqual(monoReport.nonBgBBox, [40, 40, 216, 216]);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py handles missing/corrupt PNGs with exit 2 and scaled 512x512 D3D11 triangle with --json-out", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-edge-"));
  const verifyPy = path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py");
  try {
    const missingRes = spawnSync("python3", [verifyPy, path.join(tmpDir, "missing.png")], { encoding: "utf8" });
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /^verify-triangle-pixels:/);
    assert.doesNotMatch(missingRes.stderr, /Traceback/);

    const corruptPng = path.join(tmpDir, "corrupt.png");
    fs.writeFileSync(corruptPng, "not a png", "utf8");
    const corruptRes = spawnSync("python3", [verifyPy, corruptPng], { encoding: "utf8" });
    assert.equal(corruptRes.status, 2);
    assert.match(corruptRes.stderr, /^verify-triangle-pixels: (invalid PNG signature|truncated XWD header)/);
    assert.doesNotMatch(corruptRes.stderr, /Traceback/);

    // 512x512 scaled triangle + nested --json-out directory creation
    const scaledPng = path.join(tmpDir, "scaled-512.png");
    const nestedJson = path.join(tmpDir, "nested", "dir", "scaled.json");
    fs.writeFileSync(
      scaledPng,
      makePng(512, 512, (x, y) => {
        if (!pointInTri(x, y, 256, 80, 432, 432, 80, 432)) {
          return [16, 32, 64];
        }
        const denom = (432 - 432) * (256 - 80) + (80 - 432) * (80 - 432);
        const w0 = ((432 - 432) * (x - 80) + (80 - 432) * (y - 432)) / denom;
        const w1 = ((432 - 80) * (x - 80) + (256 - 80) * (y - 432)) / denom;
        const w2 = 1 - w0 - w1;
        return [
          Math.max(0, Math.min(255, Math.round(w0 * 255))),
          Math.max(0, Math.min(255, Math.round(w1 * 255))),
          Math.max(0, Math.min(255, Math.round(w2 * 255))),
        ];
      }),
    );
    const { exitCode, report } = runVerify(scaledPng, nestedJson);
    assert.equal(exitCode, 0);
    assert.equal(report.ok, true);
    assert.equal(report.width, 512);
    assert.equal(report.height, 512);
    assert.deepEqual(report.nonBgBBox, [80, 80, 432, 432]);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py supports --profile, --clear-rgb, centroid, and vertex-region diagnostics", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-diag-"));
  const verifyPy = path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py");
  try {
    const customPng = path.join(tmpDir, "custom-clear.png");
    fs.writeFileSync(
      customPng,
      makePng(256, 256, (x, y) => {
        if (!pointInTri(x, y, 128, 40, 216, 216, 40, 216)) {
          return [0, 0, 0];
        }
        const denom = (216 - 216) * (128 - 40) + (40 - 216) * (40 - 216);
        const w0 = ((216 - 216) * (x - 40) + (40 - 216) * (y - 216)) / denom;
        const w1 = ((216 - 40) * (x - 40) + (128 - 40) * (y - 216)) / denom;
        const w2 = 1 - w0 - w1;
        return [
          Math.max(0, Math.min(255, Math.round(w0 * 255))),
          Math.max(0, Math.min(255, Math.round(w1 * 255))),
          Math.max(0, Math.min(255, Math.round(w2 * 255))),
        ];
      }),
    );

    const d9Res = spawnSync(
      "python3",
      [verifyPy, customPng, "--profile", "d3d9-triangle", "--clear-rgb", "0,0,0"],
      { encoding: "utf8" },
    );
    assert.equal(d9Res.status, 0);
    const report = JSON.parse(d9Res.stdout);
    assert.equal(report.ok, true);
    assert.equal(report.profile, "d3d9-triangle");
    assert.deepEqual(report.clearRgb, [0, 0, 0]);
    assert.ok(Array.isArray(report.centroid) && report.centroid.length === 2);
    assert.ok(Math.abs(report.centroid[0] - 128) < 1.5);
    assert.ok(Math.abs(report.centroid[1] - 157) < 3.0);
    assert.deepEqual(report.vertices[0].target, [128, 40]);
    assert.ok(Array.isArray(report.vertices[0].bestOffset));

    const badRgbRes = spawnSync("python3", [verifyPy, customPng, "--clear-rgb", "300,0,0"], { encoding: "utf8" });
    assert.equal(badRgbRes.status, 2);
    assert.match(badRgbRes.stderr, /--clear-rgb values must be in 0\.\.255/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py supports --expect-negative no-draw, targetRgb/searchRadius diagnostics, and --json-out guards", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-neg-"));
  const verifyPy = path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py");
  try {
    const clearPng = path.join(tmpDir, "clear.png");
    const triPng = path.join(tmpDir, "tri.png");
    const negJson = path.join(tmpDir, "neg.json");
    fs.writeFileSync(clearPng, makePng(256, 256, () => [16, 32, 64]));
    fs.writeFileSync(
      triPng,
      makePng(256, 256, (x, y) => {
        if (!pointInTri(x, y, 128, 40, 216, 216, 40, 216)) {
          return [16, 32, 64];
        }
        const denom = (216 - 216) * (128 - 40) + (40 - 216) * (40 - 216);
        const w0 = ((216 - 216) * (x - 40) + (40 - 216) * (y - 216)) / denom;
        const w1 = ((216 - 40) * (x - 40) + (128 - 40) * (y - 216)) / denom;
        const w2 = 1 - w0 - w1;
        return [
          Math.max(0, Math.min(255, Math.round(w0 * 255))),
          Math.max(0, Math.min(255, Math.round(w1 * 255))),
          Math.max(0, Math.min(255, Math.round(w2 * 255))),
        ];
      }),
    );

    // 1. Clear-only PNG passes --expect-negative no-draw and writes --json-out
    const negPassRes = spawnSync(
      "python3",
      [verifyPy, clearPng, "--expect-negative", "no-draw", "--json-out", negJson],
      { encoding: "utf8" },
    );
    assert.equal(negPassRes.status, 0);
    const negReport = JSON.parse(fs.readFileSync(negJson, "utf8"));
    assert.equal(negReport.ok, false);
    assert.equal(negReport.expectNegative, "no-draw");
    assert.equal(negReport.negativeMatched, true);
    assert.deepEqual(negReport.vertices[0].targetRgb, [16, 32, 64]);
    assert.equal(negReport.vertices[0].searchRadius, 24);

    // 2. Drawn triangle fails --expect-negative no-draw
    const negFailRes = spawnSync(
      "python3",
      [verifyPy, triPng, "--expect-negative", "no-draw"],
      { encoding: "utf8" },
    );
    assert.equal(negFailRes.status, 1);
    const negFailReport = JSON.parse(negFailRes.stdout);
    assert.equal(negFailReport.ok, true);
    assert.equal(negFailReport.negativeMatched, false);

    // 3. Rejects --json-out pointing to directory or input image
    const dirRes = spawnSync("python3", [verifyPy, clearPng, "--json-out", tmpDir], { encoding: "utf8" });
    assert.equal(dirRes.status, 2);
    assert.match(dirRes.stderr, /--json-out points to a directory/);

    const sameRes = spawnSync("python3", [verifyPy, clearPng, "--json-out", clearPng], { encoding: "utf8" });
    assert.equal(sameRes.status, 2);
    assert.match(sameRes.stderr, /--json-out must not point to the input image/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

function makePngWithColorType(width, height, colorType, pixelBytesFn) {
  const bpp = colorType === 6 ? 4 : colorType === 0 ? 1 : 3;
  const raw = Buffer.alloc(height * (1 + width * bpp));
  for (let y = 0; y < height; y++) {
    const rowOff = y * (1 + width * bpp);
    raw[rowOff] = 0;
    for (let x = 0; x < width; x++) {
      const px = pixelBytesFn(x, y);
      const pxOff = rowOff + 1 + x * bpp;
      for (let c = 0; c < bpp; c++) {
        raw[pxOff + c] = px[c];
      }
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
  ihdr[9] = colorType;
  const sig = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  return Buffer.concat([sig, chunk("IHDR", ihdr), chunk("IDAT", zlib.deflateSync(raw)), chunk("IEND", Buffer.alloc(0))]);
}

test("verify-triangle-pixels.py handles RGBA PNG, grayscale PNG, portrait 256x512 aspect ratio, and truncated IDAT", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-fmt-"));
  const verifyPy = path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py");
  try {
    const triColor = (x, y, w, h) => {
      const ax = Math.round((128 * w) / 256);
      const ay = Math.round((40 * h) / 256);
      const bx = Math.round((216 * w) / 256);
      const by = Math.round((216 * h) / 256);
      const cx = Math.round((40 * w) / 256);
      const cy = Math.round((216 * h) / 256);
      if (!pointInTri(x, y, ax, ay, bx, by, cx, cy)) {
        return [16, 32, 64];
      }
      const denom = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
      const w0 = ((by - cy) * (x - cx) + (cx - bx) * (y - cy)) / denom;
      const w1 = ((cy - ay) * (x - cx) + (ax - cx) * (y - cy)) / denom;
      const w2 = 1 - w0 - w1;
      return [
        Math.max(0, Math.min(255, Math.round(w0 * 255))),
        Math.max(0, Math.min(255, Math.round(w1 * 255))),
        Math.max(0, Math.min(255, Math.round(w2 * 255))),
      ];
    };

    // 1. RGBA PNG (color_type=6)
    const rgbaPng = path.join(tmpDir, "rgba.png");
    fs.writeFileSync(
      rgbaPng,
      makePngWithColorType(256, 256, 6, (x, y) => [...triColor(x, y, 256, 256), 255]),
    );
    const rgbaRes = spawnSync("python3", [verifyPy, rgbaPng], { encoding: "utf8" });
    assert.equal(rgbaRes.status, 0);
    assert.equal(JSON.parse(rgbaRes.stdout).ok, true);

    // 2. Portrait 256x512 RGB PNG
    const portraitPng = path.join(tmpDir, "portrait.png");
    fs.writeFileSync(
      portraitPng,
      makePngWithColorType(256, 512, 2, (x, y) => triColor(x, y, 256, 512)),
    );
    const portraitRes = spawnSync("python3", [verifyPy, portraitPng], { encoding: "utf8" });
    assert.equal(portraitRes.status, 0);
    const portraitReport = JSON.parse(portraitRes.stdout);
    assert.equal(portraitReport.ok, true);
    assert.deepEqual(portraitReport.nonBgBBox, [40, 80, 216, 432]);

    // 3. Grayscale PNG (color_type=0) fails vertex color check cleanly
    const grayPng = path.join(tmpDir, "gray.png");
    fs.writeFileSync(
      grayPng,
      makePngWithColorType(256, 256, 0, (x, y) => [pointInTri(x, y, 128, 40, 216, 216, 40, 216) ? 200 : 32]),
    );
    const grayRes = spawnSync("python3", [verifyPy, grayPng], { encoding: "utf8" });
    assert.equal(grayRes.status, 1);
    const grayReport = JSON.parse(grayRes.stdout);
    assert.equal(grayReport.ok, false);
    assert.equal(grayReport.verticesOk, false);

    // 4. Truncated IDAT PNG exits 2 cleanly without traceback
    const truncPng = path.join(tmpDir, "trunc.png");
    const ihdr = Buffer.alloc(13);
    ihdr.writeUInt32BE(256, 0);
    ihdr.writeUInt32BE(256, 4);
    ihdr[8] = 8;
    ihdr[9] = 2;
    const mkChunk = (t, d) => {
      const l = Buffer.alloc(4);
      l.writeUInt32BE(d.length, 0);
      const tb = Buffer.from(t, "ascii");
      const c = Buffer.alloc(4);
      c.writeUInt32BE(zlib.crc32(Buffer.concat([tb, d])) >>> 0, 0);
      return Buffer.concat([l, tb, d, c]);
    };
    fs.writeFileSync(
      truncPng,
      Buffer.concat([
        Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
        mkChunk("IHDR", ihdr),
        mkChunk("IDAT", zlib.deflateSync(Buffer.from([0, 1, 2, 3]))),
        mkChunk("IEND", Buffer.alloc(0)),
      ]),
    );
    const truncRes = spawnSync("python3", [verifyPy, truncPng], { encoding: "utf8" });
    assert.equal(truncRes.status, 2);
    assert.match(truncRes.stderr, /^verify-triangle-pixels: truncated PNG pixel data/);
    assert.doesNotMatch(truncRes.stderr, /Traceback/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("verify-triangle-pixels.py handles XWD, indexed PLTE bounds, and truncated PNG chunk cleanly", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "verify-tri-xwd-"));
  const verifyPy = path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py");
  try {
    // 1. Valid 256x256 LSBFirst 32bpp XWD triangle
    const w = 256;
    const h = 256;
    const header = Buffer.alloc(100);
    header.writeUInt32BE(100, 0); // header_size
    header.writeUInt32BE(7, 4); // file_version
    header.writeUInt32BE(w, 16); // pixmap_width
    header.writeUInt32BE(h, 20); // pixmap_height
    header.writeUInt32BE(0, 28); // byte_order LSBFirst
    header.writeUInt32BE(32, 44); // bits_per_pixel
    header.writeUInt32BE(w * 4, 48); // bytes_per_line
    const pix = Buffer.alloc(w * h * 4);
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        let r = 16;
        let g = 32;
        let b = 64;
        if (pointInTri(x, y, 128, 40, 216, 216, 40, 216)) {
          const denom = (216 - 216) * (128 - 40) + (40 - 216) * (40 - 216);
          const w0 = ((216 - 216) * (x - 40) + (40 - 216) * (y - 216)) / denom;
          const w1 = ((216 - 40) * (x - 40) + (128 - 40) * (y - 216)) / denom;
          const w2 = 1 - w0 - w1;
          r = Math.max(0, Math.min(255, Math.round(w0 * 255)));
          g = Math.max(0, Math.min(255, Math.round(w1 * 255)));
          b = Math.max(0, Math.min(255, Math.round(w2 * 255)));
        }
        const off = (y * w + x) * 4;
        pix[off] = b;
        pix[off + 1] = g;
        pix[off + 2] = r;
        pix[off + 3] = 255;
      }
    }
    const xwdPath = path.join(tmpDir, "tri.xwd");
    fs.writeFileSync(xwdPath, Buffer.concat([header, pix]));
    const xwdRes = spawnSync("python3", [verifyPy, xwdPath], { encoding: "utf8" });
    assert.equal(xwdRes.status, 0);
    assert.equal(JSON.parse(xwdRes.stdout).ok, true);

    // 2. Truncated XWD exits 2 cleanly without traceback
    const truncXwd = path.join(tmpDir, "trunc.xwd");
    fs.writeFileSync(truncXwd, Buffer.concat([header, pix.subarray(0, 128)]));
    const truncXwdRes = spawnSync("python3", [verifyPy, truncXwd], { encoding: "utf8" });
    assert.equal(truncXwdRes.status, 2);
    assert.match(truncXwdRes.stderr, /^verify-triangle-pixels: truncated XWD pixel data/);
    assert.doesNotMatch(truncXwdRes.stderr, /Traceback/);

    // 3. Indexed PNG with out-of-range palette index exits 2 cleanly without traceback
    const mkChunk = (t, d) => {
      const l = Buffer.alloc(4);
      l.writeUInt32BE(d.length, 0);
      const tb = Buffer.from(t, "ascii");
      const c = Buffer.alloc(4);
      c.writeUInt32BE(zlib.crc32(Buffer.concat([tb, d])) >>> 0, 0);
      return Buffer.concat([l, tb, d, c]);
    };
    const ihdr = Buffer.alloc(13);
    ihdr.writeUInt32BE(2, 0);
    ihdr.writeUInt32BE(2, 4);
    ihdr[8] = 8;
    ihdr[9] = 3; // indexed
    const rawIdx = Buffer.from([0, 0, 5, 0, 0, 0]); // index 5 >= palette len 1
    const badPltePng = path.join(tmpDir, "bad-plte.png");
    fs.writeFileSync(
      badPltePng,
      Buffer.concat([
        Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
        mkChunk("IHDR", ihdr),
        mkChunk("PLTE", Buffer.from([16, 32, 64])),
        mkChunk("IDAT", zlib.deflateSync(rawIdx)),
        mkChunk("IEND", Buffer.alloc(0)),
      ]),
    );
    const badPlteRes = spawnSync("python3", [verifyPy, badPltePng], { encoding: "utf8" });
    assert.equal(badPlteRes.status, 2);
    assert.match(badPlteRes.stderr, /^verify-triangle-pixels: PNG palette index out of range/);
    assert.doesNotMatch(badPlteRes.stderr, /Traceback/);

    // 4. Truncated PNG chunk length exits 2 cleanly
    const truncChunkPng = path.join(tmpDir, "trunc-chunk.png");
    const badLen = Buffer.alloc(8);
    badLen.writeUInt32BE(9999, 0);
    badLen.write("IHDR", 4, "ascii");
    fs.writeFileSync(
      truncChunkPng,
      Buffer.concat([Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]), badLen]),
    );
    const truncChunkRes = spawnSync("python3", [verifyPy, truncChunkPng], { encoding: "utf8" });
    assert.equal(truncChunkRes.status, 2);
    assert.match(truncChunkRes.stderr, /^verify-triangle-pixels: truncated PNG chunk/);
    assert.doesNotMatch(truncChunkRes.stderr, /Traceback/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
