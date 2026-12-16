// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import {
  attachDisplayInput,
  createWaylandCompositor,
} from "@wasys-dev/web-devices/wayland/wayland-compositor.js";
import {
  clearRgbaBuffer,
  drawTrianglesToRgbaBuffer,
} from "@wasys-dev/web-devices/gpu/software-rasterizer.js";

test("WaylandCompositor guards invalid shm pool/buffer bounds and NaN input coordinates", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const comp = createWaylandCompositor({ memory });

  assert.throws(() => comp.createShmPool(null, 64), RangeError);
  assert.throws(() => comp.createShmPool(undefined, 64), RangeError);
  assert.throws(() => comp.createShmPool("bad-ptr", 64), RangeError);
  assert.throws(() => comp.createShmPool(-1n, 64), RangeError);
  assert.throws(() => comp.createShmPool(0, 65537), RangeError);

  const poolId = comp.createShmPool(0, 4096);
  assert.throws(() => comp.createShmBuffer(poolId, 0, 10, 10, 32), RangeError);
  assert.throws(() => comp.createShmBuffer(poolId, 4000, 10, 10, 40), RangeError);

  const listeners = new Map();
  const events = [];
  const canvas = {
    width: 100,
    height: 100,
    addEventListener(type, fn) {
      listeners.set(type, fn);
    },
    removeEventListener(type) {
      listeners.delete(type);
    },
    getBoundingClientRect() {
      return { left: 0, top: 0, width: 100, height: 100 };
    },
  };
  const binding = attachDisplayInput(canvas, {
    compositor: comp,
    pushToRing: (ev) => events.push(ev),
    windowTarget: { addEventListener() {}, removeEventListener() {} },
  });

  listeners.get("mousemove")({ clientX: Number.NaN, clientY: Number.NaN });
  listeners.get("wheel")({ deltaX: Number.NaN, deltaY: Number.POSITIVE_INFINITY });
  assert.equal(events[0].x, 0);
  assert.equal(events[0].y, 0);
  assert.equal(events[1].dx, 0);
  assert.equal(events[1].dy, 0);

  binding.detach();
  comp.destroy();
});

test("SoftwareRasterizer clips out-of-bounds viewports and ignores NaN/empty inputs", () => {
  const w = 8;
  const h = 8;
  const fb = new Uint8Array(w * h * 4);
  fb.fill(0x11);

  // Viewport extending past right/bottom edges should clip cleanly to [6..8) x [7..8).
  clearRgbaBuffer(fb, w, h, { x: 6, y: 7, width: 10, height: 10 }, 1, 0, 0, 1);

  const pixel = (x, y) => {
    const off = (y * w + x) * 4;
    return [fb[off], fb[off + 1], fb[off + 2], fb[off + 3]];
  };
  assert.deepEqual(pixel(6, 7), [255, 0, 0, 255]);
  assert.deepEqual(pixel(7, 7), [255, 0, 0, 255]);
  assert.deepEqual(pixel(5, 7), [0x11, 0x11, 0x11, 0x11]);
  assert.deepEqual(pixel(6, 6), [0x11, 0x11, 0x11, 0x11]);

  // NaN vertex coordinates must not overwrite pixels or throw.
  const nanVerts = new Float32Array([Number.NaN, 0, -0.5, -0.5, 0.5, -0.5]);
  drawTrianglesToRgbaBuffer(fb, w, h, null, {
    vertexBytes: new Uint8Array(nanVerts.buffer),
    stride: 8,
    count: 3,
    color: [0, 1, 0, 1],
  });
  assert.deepEqual(pixel(2, 0), [0x11, 0x11, 0x11, 0x11]);

  // Empty/zero-length framebuffer must safely no-op.
  clearRgbaBuffer(new Uint8Array(0), 0, 0, null, 1, 1, 1, 1);
  drawTrianglesToRgbaBuffer(new Uint8Array(0), 1, 1, null, { count: 3 });
});
