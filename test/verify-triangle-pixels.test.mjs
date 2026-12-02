// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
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

    execFileSync(
      "python3",
      [path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py"), goodPng, "--json-out", goodJson],
      { encoding: "utf8" },
    );
    const goodReport = JSON.parse(fs.readFileSync(goodJson, "utf8"));
    assert.equal(goodReport.ok, true);
    assert.equal(goodReport.cornersOk, true);
    assert.equal(goodReport.centerOk, true);
    assert.equal(goodReport.verticesOk, true);

    // 2. Clear-only background (no Draw) must fail
    fs.writeFileSync(clearOnlyPng, makePng(256, 256, () => [16, 32, 64]));
    assert.throws(() => {
      execFileSync(
        "python3",
        [path.join(REPO_ROOT, "scripts/verify-triangle-pixels.py"), clearOnlyPng, "--json-out", badJson],
        { encoding: "utf8" },
      );
    });
    const badReport = JSON.parse(fs.readFileSync(badJson, "utf8"));
    assert.equal(badReport.ok, false);
    assert.equal(badReport.cornersOk, true);
    assert.equal(badReport.centerOk, false);
    assert.equal(badReport.verticesOk, false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
