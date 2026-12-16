// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import {
  createDisplayImports,
  WasmDispPixelFormat,
  WasmDispPresentFlags,
} from "@wasys-dev/web-devices/display/display-imports.js";
import { createMultiWindowCompositor } from "@wasys-dev/web-devices/display/multi-window-compositor.js";

test("DisplayImports validates surface_create bounds, clips surface_present, and cleans up on retire", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const presents = [];
  const destroyed = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presents.push(ev),
    onSurfaceDestroy: (ev) => destroyed.push(ev.handle),
  });
  const api = disp.imports.wasm_display;

  // Reject invalid width, height, stride < width*4, and out-of-bounds shm pointer.
  assert.equal(api.surface_create(0, 4, WasmDispPixelFormat.ARGB8888, 0n, 16) < 0, true);
  assert.equal(api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, 0n, 12) < 0, true);
  assert.equal(api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, 0x100000n, 16) < 0, true);

  const handle = api.surface_create(4, 4, WasmDispPixelFormat.RGBA8888, 0n, 16);
  assert.ok(handle > 0);
  // Clip negative/oversized rect cleanly without throwing.
  assert.equal(api.surface_present(handle, -2, -2, 4, 4, WasmDispPresentFlags.NONE), 0);
  assert.equal(presents.length, 1);
  assert.equal(presents[0].x, 0);
  assert.equal(presents[0].y, 0);
  assert.equal(presents[0].width, 2);
  assert.equal(presents[0].height, 2);

  disp.retire();
  assert.deepEqual(destroyed, [handle]);
  assert.equal(api.surface_present(handle, 0, 0, 4, 4, WasmDispPresentFlags.FULL) < 0, true);
});

test("MultiWindowCompositor rejects overflowing surface sizes without leaking container nodes", () => {
  const children = [];
  const container = {
    appendChild(node) {
      children.push(node);
      return node;
    },
  };
  const compositor = createMultiWindowCompositor({
    container,
    createPresenter: () => ({
      disp_surface_create() {
        return true;
      },
      disp_surface_present() {
        return true;
      },
      disp_surface_destroy() {
        return true;
      },
      destroy() {},
    }),
  });

  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 0x40000000, height: 0x40000000 }), false);
  assert.equal(children.length, 0);
  assert.equal(compositor.getWindowCount(), 0);

  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 4, height: 4, title: "ok" }), true);
  assert.equal(compositor.getWindowCount(), 1);
  assert.equal(
    compositor.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 4, height: 4, pixels: new Uint8Array(8) }),
    false,
  );
  compositor.destroy();
  assert.equal(compositor.getWindowCount(), 0);
});

test("DisplayImports writeSurfaceRgba handles unaligned XRGB8888 without swapping to RGBA8888", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const presents = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presents.push(ev),
  });
  const api = disp.imports.wasm_display;
  // Use unaligned shmGuestPtr (2n) so writeSurfaceRgba hits the byte-by-byte fallback.
  const handle = api.surface_create(2, 1, WasmDispPixelFormat.XRGB8888, 2n, 8);
  assert.ok(handle > 0);
  const rgba = new Uint8Array([10, 20, 30, 0, 40, 50, 60, 128]);
  assert.equal(disp.writeSurfaceRgba(handle, rgba), 0);
  assert.equal(api.surface_present(handle, 0, 0, 2, 1, WasmDispPresentFlags.FULL), 0);
  assert.equal(presents.length, 1);
  assert.deepEqual(Array.from(presents[0].pixels), [10, 20, 30, 255, 40, 50, 60, 255]);
  disp.retire();
});
