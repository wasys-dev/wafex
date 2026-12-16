// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  clearRgbaBuffer,
  drawTrianglesToRgbaBuffer,
} from "@wasys-dev/web-devices/gpu/software-rasterizer.js";

function makeVertices(coords) {
  const buf = new ArrayBuffer(coords.length * 4);
  const f32 = new Float32Array(buf);
  f32.set(coords);
  return new Uint8Array(buf);
}

test("clearRgbaBuffer clamps RGBA channels, clips viewports, and supports unaligned buffers", () => {
  // 1. Full-buffer clear with out-of-range floats clamped to [0, 255]
  const fb = new Uint8Array(4 * 4 * 4);
  clearRgbaBuffer(fb, 4, 4, null, -0.5, 0.5, 1.5, 2.0);
  for (let i = 0; i < 16; i++) {
    assert.deepEqual(Array.from(fb.subarray(i * 4, i * 4 + 4)), [0, 128, 255, 255]);
  }

  // 2. Partial/clamped viewport clear leaves pixels outside viewport untouched
  clearRgbaBuffer(fb, 4, 4, null, 0, 0, 0, 1);
  clearRgbaBuffer(fb, 4, 4, { x: -1, y: 1, width: 3, height: 10 }, 1, 0, 0, 1);
  // (0,0) untouched
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 0, 0, 255]);
  // (0,1) and (1,1) cleared to red; (2,1) untouched because x=-1,w=3 -> x=0..3? Wait: vx=0, vw=min(4,3)=3 -> x=0,1,2
  assert.deepEqual(Array.from(fb.subarray((1 * 4 + 0) * 4, (1 * 4 + 0) * 4 + 4)), [255, 0, 0, 255]);
  assert.deepEqual(Array.from(fb.subarray((1 * 4 + 2) * 4, (1 * 4 + 2) * 4 + 4)), [255, 0, 0, 255]);
  assert.deepEqual(Array.from(fb.subarray((1 * 4 + 3) * 4, (1 * 4 + 3) * 4 + 4)), [0, 0, 0, 255]);

  // 3. Zero-area / off-screen viewport is a clean no-op
  clearRgbaBuffer(fb, 4, 4, { x: 10, y: 0, width: 2, height: 2 }, 0, 1, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 0, 0, 255]);

  // 4. Unaligned Uint8Array view falls back to byte loop cleanly
  const backing = new Uint8Array(2 * 2 * 4 + 1);
  const unaligned = backing.subarray(1);
  clearRgbaBuffer(unaligned, 2, 2, null, 0, 1, 0, 1);
  assert.deepEqual(Array.from(unaligned.subarray(0, 8)), [0, 255, 0, 255, 0, 255, 0, 255]);
});

test("drawTrianglesToRgbaBuffer clips triangles, skips degenerate/empty, and handles CW/CCW + overdraw", () => {
  const fb = new Uint8Array(8 * 8 * 4);
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);

  // 1. Empty / count < 3 / zero viewport early-outs
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, { count: 2 });
  drawTrianglesToRgbaBuffer(fb, 8, 8, { x: 8, y: 0, width: 4, height: 4 }, { count: 3 });
  assert.equal(fb[0], 0);

  // 2. Degenerate collinear triangle produces zero rasterized pixels
  const degenerate = makeVertices([-1, -1, 0, 0, 1, 1]);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, { vertexBytes: degenerate, count: 3 });
  for (let i = 0; i < 64; i++) {
    assert.equal(fb[i * 4], 0);
  }

  // 3. Off-screen triangle is clipped out completely
  const offscreen = makeVertices([2.0, 2.0, 3.0, 2.0, 2.0, 3.0]);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, { vertexBytes: offscreen, count: 3 });
  for (let i = 0; i < 64; i++) {
    assert.equal(fb[i * 4], 0);
  }

  // 4. Partially overhanging triangle clips cleanly to viewport [2..5, 2..5] without OOB writes
  const clipTri = makeVertices([-2.0, 2.0, 2.0, 2.0, 0.0, -2.0]);
  drawTrianglesToRgbaBuffer(fb, 8, 8, { x: 2, y: 2, width: 4, height: 4 }, { vertexBytes: clipTri, count: 3 });
  // Top-left (0,0) outside viewport remains untouched
  assert.equal(fb[0], 0);
  assert.equal(fb[1], 0);
  // Center inside viewport (3,3) is shaded with alpha=255
  const centerOff = (3 * 8 + 3) * 4;
  assert.equal(fb[centerOff + 3], 255);
  assert.ok(fb[centerOff] > 0 || fb[centerOff + 1] > 0 || fb[centerOff + 2] > 0);

  // 5. Synthesized default triangle + multi-triangle stride/offset/first + CW winding
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null); // default synthesized triangle
  const midOff = (4 * 8 + 4) * 4;
  assert.ok(fb[midOff] > 0 || fb[midOff + 1] > 0 || fb[midOff + 2] > 0);

  // Stride=16 (extra 8 bytes padding per vertex), offset=4, first=1, two triangles (CW then CCW)
  const padded = new ArrayBuffer(4 + 7 * 16);
  const dv = new DataView(padded);
  const triVerts = [
    // index 0 (skipped by first=1)
    [0, 0],
    // triangle 1 (CW) covering center
    [-0.9, 0.9],
    [0.9, 0.9],
    [0.0, -0.9],
    // triangle 2 (CCW) overdrawing center with different barycentrics
    [-0.9, -0.9],
    [0.9, -0.9],
    [0.0, 0.9],
  ];
  for (let i = 0; i < triVerts.length; i++) {
    dv.setFloat32(4 + i * 16, triVerts[i][0], true);
    dv.setFloat32(4 + i * 16 + 4, triVerts[i][1], true);
  }
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: new Uint8Array(padded),
    stride: 16,
    offset: 4,
    first: 1,
    count: 6,
  });
  assert.equal(fb[(4 * 8 + 4) * 4 + 3], 255);
  assert.ok(fb[(4 * 8 + 4) * 4] > 0);
});

test("SoftwareRasterizer guards detached buffers, negative viewport/stride/offset, and NaN coordinates", () => {
  // 1. Null / undersized / zero-dimension / detached fb are clean no-ops
  clearRgbaBuffer(null, 4, 4, null, 1, 0, 0, 1);
  clearRgbaBuffer(new Uint8Array(4), 4, 4, null, 1, 0, 0, 1);
  drawTrianglesToRgbaBuffer(null, 4, 4, null, { count: 3 });
  drawTrianglesToRgbaBuffer(new Uint8Array(8), 4, 4, null, { count: 3 });

  // 2. Negative viewport width/height and NaN color channels do not corrupt framebuffer
  const fb = new Uint8Array(4 * 4 * 4);
  clearRgbaBuffer(fb, 4, 4, null, Number.NaN, 0.5, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 128, 0, 255]);
  clearRgbaBuffer(fb, 4, 4, { x: 0, y: 0, width: -4, height: 4 }, 1, 0, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 128, 0, 255]);

  // 3. Detached vertexBytes buffer returns cleanly without throwing
  const raw = new ArrayBuffer(24);
  const detachedView = new Uint8Array(raw);
  structuredClone(raw, { transfer: [raw] });
  drawTrianglesToRgbaBuffer(fb, 4, 4, null, { vertexBytes: detachedView, count: 3 });
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 128, 0, 255]);

  // 4. Negative stride/offset/first and NaN vertex coordinates do not throw or write NaN
  const nanVerts = makeVertices([Number.NaN, 0.5, -0.5, -0.5, 0.5, -0.5]);
  drawTrianglesToRgbaBuffer(fb, 4, 4, null, {
    vertexBytes: nanVerts,
    stride: -16,
    offset: -8,
    first: -1,
    count: 3,
  });
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 128, 0, 255]);
});

test("SoftwareRasterizer reuses cached Uint32Array and DataView across repeated clear/draw calls and guards NaN dimensions", () => {
  const fb = new Uint8Array(8 * 8 * 4);
  const verts = makeVertices([-0.8, 0.8, 0.8, 0.8, 0.0, -0.8]);

  // NaN width/height/count are clean no-ops
  clearRgbaBuffer(fb, Number.NaN, 8, null, 1, 0, 0, 1);
  drawTrianglesToRgbaBuffer(fb, 8, Number.NaN, null, { vertexBytes: verts, count: 3 });
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, { vertexBytes: verts, count: Number.NaN });
  assert.equal(fb[0], 0);

  // Warm MRU caches
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, { vertexBytes: verts, count: 3 });

  const OrigUint32Array = globalThis.Uint32Array;
  const OrigDataView = globalThis.DataView;
  let u32Allocs = 0;
  let dvAllocs = 0;
  globalThis.Uint32Array = class CountingUint32Array extends OrigUint32Array {
    constructor(...args) {
      u32Allocs += 1;
      super(...args);
    }
  };
  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dvAllocs += 1;
      super(...args);
    }
  };

  try {
    clearRgbaBuffer(fb, 8, 8, null, 0.2, 0.4, 0.6, 1.0);
    drawTrianglesToRgbaBuffer(fb, 8, 8, null, { vertexBytes: verts, count: 3 });
    clearRgbaBuffer(fb, 8, 8, { x: 1, y: 1, width: 4, height: 4 }, 1, 0, 0, 1);
    drawTrianglesToRgbaBuffer(fb, 8, 8, { x: 1, y: 1, width: 4, height: 4 }, { vertexBytes: verts, count: 3 });
  } finally {
    globalThis.Uint32Array = OrigUint32Array;
    globalThis.DataView = OrigDataView;
  }

  assert.equal(u32Allocs, 0);
  assert.equal(dvAllocs, 0);
  assert.equal(fb[(4 * 8 + 4) * 4 + 3], 255);
});

test("SoftwareRasterizer guards Infinity count/stride/width and huge viewport coordinates without 32-bit wraparound", () => {
  const fb = new Uint8Array(4 * 4 * 4).fill(9);
  const verts = makeVertices([-0.8, 0.8, 0.8, 0.8, 0.0, -0.8]);

  // Infinity count/width/stride are safe no-ops (must not hang)
  clearRgbaBuffer(fb, Infinity, 4, null, 1, 0, 0, 1);
  drawTrianglesToRgbaBuffer(fb, 4, 4, null, { vertexBytes: verts, count: Infinity });
  assert.equal(fb[0], 9);

  // Huge viewport x (1e12) does not wrap via `| 0` into negative coordinates
  clearRgbaBuffer(fb, 4, 4, { x: 1e12, y: 0, width: 4, height: 4 }, 1, 0, 0, 1);
  assert.equal(fb[0], 9);

  // Huge viewport width (1e12) clamps cleanly to framebuffer width
  clearRgbaBuffer(fb, 4, 4, { x: 0, y: 0, width: 1e12, height: 4 }, 1, 0, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [255, 0, 0, 255]);
});

test("SoftwareRasterizer supports indexed uint16/uint32 draws, triangle-strip, color/alpha blend, and fractional width", () => {
  const fbFrac = new Uint8Array(9 * 8 * 4);
  clearRgbaBuffer(fbFrac, 8.7, 8, null, 0, 0, 1, 1);
  const quadVerts = makeVertices([-1, -1, 1, -1, -1, 1, 1, 1]);
  drawTrianglesToRgbaBuffer(fbFrac, 8.7, 8, null, {
    vertexBytes: quadVerts,
    count: 4,
    topology: "triangle-strip",
    color: [1, 0, 0, 0.5],
    blend: true,
  });
  // Pixel (6, 1) is strictly inside one triangle of the strip (off the diagonal)
  const stripOff = (1 * 8 + 6) * 4;
  assert.ok(fbFrac[stripOff] >= 127 && fbFrac[stripOff] <= 129);
  assert.equal(fbFrac[stripOff + 1], 0);
  assert.ok(fbFrac[stripOff + 2] >= 127 && fbFrac[stripOff + 2] <= 128);
  assert.equal(fbFrac[stripOff + 3], 255);

  const fb = new Uint8Array(8 * 8 * 4);
  const midOff = (4 * 8 + 4) * 4;

  // 2. Indexed uint16 draw with indexOffset and baseVertex=1
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  const vertsWithPad = makeVertices([0, 0, -0.9, 0.9, 0.9, 0.9, 0.0, -0.9]);
  const u16Indices = new Uint8Array(new Uint16Array([99, 0, 1, 2]).buffer);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: vertsWithPad,
    indexBytes: u16Indices,
    indexFormat: "uint16",
    indexOffset: 2,
    baseVertex: 1,
    count: 3,
    color: [0, 1, 0, 1],
  });
  assert.deepEqual(Array.from(fb.subarray(midOff, midOff + 4)), [0, 255, 0, 255]);

  // 3. Indexed uint32 draw + detached indexBytes guard
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  const u32Indices = new Uint8Array(new Uint32Array([1, 2, 3]).buffer);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: vertsWithPad,
    indexBytes: u32Indices,
    indexFormat: "uint32",
    count: 3,
    color: [1, 1, 0, 1],
  });
  assert.deepEqual(Array.from(fb.subarray(midOff, midOff + 4)), [255, 255, 0, 255]);

  const rawIdx = new ArrayBuffer(12);
  const detachedIdx = new Uint8Array(rawIdx);
  structuredClone(rawIdx, { transfer: [rawIdx] });
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: vertsWithPad,
    indexBytes: detachedIdx,
    count: 3,
    color: [1, 0, 0, 1],
  });
  assert.deepEqual(Array.from(fb.subarray(midOff, midOff + 4)), [255, 255, 0, 255]);
});

test("SoftwareRasterizer guards fractional <1 dims, NaN triangles, and alpha blend over background", () => {
  const fb = new Uint8Array(8 * 8 * 4);
  clearRgbaBuffer(fb, 8, 8, null, 0, 1, 0, 1);

  // Sub-1 fractional dimensions early-out safely without touching fb
  clearRgbaBuffer(fb, 0.5, 0.5, null, 1, 0, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 255, 0, 255]);

  // NaN vertex coordinate triangle is skipped without corrupting framebuffer
  const nanVerts = new Uint8Array(
    new Float32Array([Number.NaN, 0, -0.5, -0.5, 0.5, -0.5]).buffer,
  );
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: nanVerts,
    count: 3,
    color: [1, 0, 0, 1],
  });
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 255, 0, 255]);

  // Alpha-blended triangle over green background
  const fullTri = new Uint8Array(new Float32Array([-1, -1, 3, -1, -1, 3]).buffer);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: fullTri,
    count: 3,
    color: [1, 0, 0, 128 / 255],
    blend: true,
  });
  const off = (5 * 8 + 5) * 4;
  assert.ok(fb[off] >= 127 && fb[off] <= 129);
  assert.ok(fb[off + 1] >= 126 && fb[off + 1] <= 128);
});

test("SoftwareRasterizer solid-color fb32 fast path and uint32 indexed draw", () => {
  const fb = new Uint8Array(8 * 8 * 4);
  clearRgbaBuffer(fb, 8, 8, null, 0, 0, 0, 1);
  const verts = new Uint8Array(new Float32Array([-1, -1, 3, -1, -1, 3]).buffer);
  const indices = new Uint8Array(new Uint32Array([0, 1, 2]).buffer);
  drawTrianglesToRgbaBuffer(fb, 8, 8, null, {
    vertexBytes: verts,
    indexBytes: indices,
    indexFormat: "uint32",
    count: 3,
    color: [0.2, 0.4, 0.8, 1],
  });
  const off = (4 * 8 + 4) * 4;
  assert.deepEqual(Array.from(fb.subarray(off, off + 4)), [51, 102, 204, 255]);
});
