// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { createMultiWindowCompositor } from "@wasys-dev/web-devices/display/multi-window-compositor.js";

function makeMockPresenterLog() {
  const calls = [];
  const createPresenter = ({ canvas, handle }) => ({
    canvas,
    handle,
    disp_surface_create(h, w, h2) {
      calls.push(["create", h, w, h2]);
    },
    disp_surface_present(h, x, y, w, h2, pixels) {
      calls.push(["present", h, x, y, w, h2, pixels.byteLength]);
    },
    disp_surface_destroy(h) {
      calls.push(["destroy_surface", h]);
    },
    destroy() {
      calls.push(["destroy_presenter", handle]);
    },
  });
  return { calls, createPresenter };
}

test("MultiWindowCompositor window lifecycle, invalid inputs, recreate/resize, and destroy()", () => {
  const { calls, createPresenter } = makeMockPresenterLog();
  const containerChildren = [];
  const closes = [];
  const comp = createMultiWindowCompositor({
    container: { appendChild: (el) => containerChildren.push(el) },
    createPresenter,
    onClose: (ev) => closes.push(ev.handle),
  });

  // Invalid geometry/handle rejected cleanly
  assert.equal(comp.onSurfaceCreate(null), false);
  assert.equal(comp.onSurfaceCreate({ handle: 0, width: 10, height: 10 }), false);
  assert.equal(comp.onSurfaceCreate({ handle: -1, width: 10, height: 10 }), false);
  assert.equal(comp.onSurfaceCreate({ handle: 1.5, width: 10, height: 10 }), false);
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 0, height: 10 }), false);
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 10, height: -2 }), false);
  assert.equal(comp.getWindowCount(), 0);
  assert.equal(comp.getActiveHandle(), null);

  // Create and recreate (resize) same handle destroys old presenter first
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4, title: "First" }), true);
  assert.equal(comp.getWindowCount(), 1);
  assert.equal(containerChildren.length, 1);
  assert.equal(comp.getWindow(1).title, "First");

  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 8, height: 6, title: "Resized" }), true);
  assert.equal(comp.getWindowCount(), 1);
  assert.equal(comp.getWindow(1).width, 8);
  assert.equal(comp.getWindow(1).height, 6);
  assert.equal(comp.getWindow(1).title, "Resized");
  assert.ok(calls.some((c) => c[0] === "destroy_surface" && c[1] === 1));
  assert.ok(calls.some((c) => c[0] === "destroy_presenter" && c[1] === 1));

  // Title update and unknown handle guard
  assert.equal(comp.onSurfaceTitle(1, "Updated"), true);
  assert.equal(comp.getWindow(1).titleEl.textContent, "Updated");
  assert.equal(comp.onSurfaceTitle(999, "Nope"), false);

  // Close button triggers onClose + onSurfaceDestroy
  const closeBtn = comp.getWindow(1).titleBar.children[1];
  let stopped = false;
  closeBtn.listeners.click({ stopPropagation: () => { stopped = true; } });
  assert.equal(stopped, true);
  assert.deepEqual(closes, [1]);
  assert.equal(comp.getWindowCount(), 0);
  assert.equal(comp.getActiveHandle(), null);

  // destroy() cleans up all remaining windows
  assert.equal(comp.onSurfaceCreate({ handle: 2, width: 2, height: 2 }), true);
  assert.equal(comp.onSurfaceCreate({ handle: 3, width: 2, height: 2 }), true);
  assert.deepEqual(comp.getWindowIds(), [2, 3]);
  comp.destroy();
  assert.equal(comp.getWindowCount(), 0);
  assert.deepEqual(comp.getWindowIds(), []);
  assert.equal(comp.readPixels(), null);
});

test("MultiWindowCompositor routes z-order/focus across mousedown and destroy", () => {
  const focusEvents = [];
  const comp = createMultiWindowCompositor({
    createPresenter: () => null,
    onFocus: (ev) => focusEvents.push(ev.handle),
  });

  assert.equal(comp.onSurfaceCreate({ handle: 10, width: 4, height: 4 }), true);
  assert.equal(comp.onSurfaceCreate({ handle: 20, width: 4, height: 4 }), true);
  assert.equal(comp.onSurfaceCreate({ handle: 30, width: 4, height: 4 }), true);
  assert.equal(comp.getActiveHandle(), 30);
  assert.ok(comp.getWindow(30).zIndex > comp.getWindow(20).zIndex);
  assert.ok(comp.getWindow(20).zIndex > comp.getWindow(10).zIndex);

  // Clicking window 10 via mousedown raises its zIndex and focuses it
  comp.getWindow(10).wrapper.listeners.mousedown();
  assert.equal(comp.getActiveHandle(), 10);
  assert.ok(comp.getWindow(10).zIndex > comp.getWindow(30).zIndex);
  assert.equal(comp.getWindow(10).wrapper.style.zIndex, String(comp.getWindow(10).zIndex));

  // Unknown focus returns false
  assert.equal(comp.focusWindow(999), false);

  // Destroying active window 10 falls back to highest zIndex remaining window (30)
  assert.equal(comp.onSurfaceDestroy({ handle: 10 }), true);
  assert.equal(comp.getActiveHandle(), 30);

  // Destroying non-active window 20 keeps activeHandle=30
  assert.equal(comp.onSurfaceDestroy({ handle: 20 }), true);
  assert.equal(comp.getActiveHandle(), 30);
  assert.equal(comp.onSurfaceDestroy({ handle: 999 }), false);
  assert.deepEqual(focusEvents, [10, 20, 30, 10]);

  comp.destroy();
});

test("MultiWindowCompositor composites dirty rects and clips out-of-bounds presents safely", () => {
  const { calls, createPresenter } = makeMockPresenterLog();
  const comp = createMultiWindowCompositor({ createPresenter });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4 }), true);

  // Invalid present inputs
  assert.equal(comp.onSurfacePresent(null), false);
  assert.equal(comp.onSurfacePresent({ handle: 99, width: 2, height: 2, pixels: new Uint8Array(16) }), false);
  assert.equal(comp.onSurfacePresent({ handle: 1, width: 2, height: 2, pixels: null }), false);
  assert.equal(comp.onSurfacePresent({ handle: 1, width: 0, height: 2, pixels: new Uint8Array(16) }), false);
  assert.equal(comp.onSurfacePresent({ handle: 1, width: 2, height: 0, pixels: new Uint8Array(16) }), false);

  // 1. Full-frame fast path
  const full = new Uint8Array(4 * 4 * 4).fill(0x10);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 4, height: 4, pixels: full }), true);

  // 2. Partial dirty rect at (1, 1, 2, 2)
  const dirty = new Uint8Array(2 * 2 * 4).fill(0xaa);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 1, y: 1, width: 2, height: 2, pixels: dirty }), true);
  const pxAfterDirty = comp.readPixels(1);
  // Pixel (0,0) unchanged, (1,1) and (2,2) updated to 0xaa, (3,3) unchanged
  assert.equal(pxAfterDirty[0], 0x10);
  assert.equal(pxAfterDirty[(1 * 4 + 1) * 4], 0xaa);
  assert.equal(pxAfterDirty[(2 * 4 + 2) * 4], 0xaa);
  assert.equal(pxAfterDirty[(3 * 4 + 3) * 4], 0x10);

  // 3. Right/bottom overhanging dirty rect at (3, 3, 4, 4) clips to (3, 3, 1, 1) without throwing
  const overhang = new Uint8Array(4 * 4 * 4).fill(0x77);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 3, y: 3, width: 4, height: 4, pixels: overhang }), true);
  assert.equal(comp.readPixels(1)[(3 * 4 + 3) * 4], 0x77);

  // 4. Negative X or completely off-bottom Y is safely ignored without corrupting buffer
  const off = new Uint8Array(2 * 2 * 4).fill(0xff);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: -1, y: 0, width: 2, height: 2, pixels: off }), true);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 10, width: 4, height: 2, pixels: new Uint8Array(32).fill(0xff) }), true);
  assert.equal(comp.readPixels(1)[0], 0x10);

  // 5. Full-width negative Y (-2) clips top 2 rows and writes remaining 2 rows at y=0..1
  const clippedFullWidth = new Uint8Array(4 * 4 * 4);
  clippedFullWidth.fill(0x22, 0, 2 * 4 * 4);
  clippedFullWidth.fill(0x55, 2 * 4 * 4, 4 * 4 * 4);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: -2, width: 4, height: 4, pixels: clippedFullWidth }), true);
  const pxClipped = comp.readPixels(1);
  assert.equal(pxClipped[0], 0x55);
  assert.equal(pxClipped[(1 * 4 + 3) * 4], 0x55);

  assert.equal(calls.filter((c) => c[0] === "present").length, 6);
  assert.equal(comp.getWindow(1).presents, 6);
  comp.destroy();
});

test("MultiWindowCompositor sets canvas tabIndex=0 and focuses canvas on create and mousedown", () => {
  const focusCalls = [];
  const comp = createMultiWindowCompositor({ createPresenter: () => null });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 16, height: 16 }), true);
  const w1 = comp.getWindow(1);
  assert.equal(w1.canvas.tabIndex, 0);
  w1.canvas.focus = () => focusCalls.push(1);
  assert.equal(comp.focusWindow(1), true);
  assert.equal(comp.onSurfaceCreate({ handle: 2, width: 16, height: 16 }), true);
  const w2 = comp.getWindow(2);
  assert.equal(w2.canvas.tabIndex, 0);
  w2.canvas.focus = () => focusCalls.push(2);
  w1.wrapper.listeners.mousedown();
  assert.deepEqual(focusCalls, [1, 1]);

  // Destroying active window 1 moves canvas focus to fallback window 2
  assert.equal(comp.onSurfaceDestroy({ handle: 1 }), true);
  assert.equal(comp.getActiveHandle(), 2);
  assert.deepEqual(focusCalls, [1, 1, 2]);
  comp.destroy();
});

test("MultiWindowCompositor skips redundant DOM/zIndex/onFocus work on unchanged title or active focus", () => {
  const focusEvents = [];
  const comp = createMultiWindowCompositor({
    createPresenter: () => null,
    onFocus: (ev) => focusEvents.push(ev.handle),
  });

  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 8, height: 8, title: "Main" }), true);
  const win = comp.getWindow(1);
  const initialZ = win.zIndex;

  let titleWrites = 0;
  let storedTitle = win.titleEl.textContent;
  Object.defineProperty(win.titleEl, "textContent", {
    get: () => storedTitle,
    set: (v) => {
      titleWrites += 1;
      storedTitle = v;
    },
  });

  // Unchanged title skips DOM textContent write
  assert.equal(comp.onSurfaceTitle(1, "Main"), true);
  assert.equal(titleWrites, 0);
  // Changed title updates once
  assert.equal(comp.onSurfaceTitle(1, "Next"), true);
  assert.equal(titleWrites, 1);
  assert.equal(comp.onSurfaceTitle(1, "Next"), true);
  assert.equal(titleWrites, 1);

  // Focusing already-active window does not bump zIndex or re-fire onFocus
  assert.equal(comp.focusWindow(1), true);
  assert.equal(win.zIndex, initialZ);
  assert.deepEqual(focusEvents, [1]);

  comp.destroy();
});

test("MultiWindowCompositor dirty-rect onSurfacePresent avoids per-row Uint8Array.subarray allocations", () => {
  const comp = createMultiWindowCompositor({ createPresenter: () => null });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 8, height: 8 }), true);

  const dirty = new Uint8Array(4 * 3 * 4);
  for (let i = 0; i < 4 * 3; i++) {
    dirty[i * 4 + 0] = 0x11;
    dirty[i * 4 + 1] = 0x22;
    dirty[i * 4 + 2] = 0x33;
    dirty[i * 4 + 3] = 0xff;
  }

  const origSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls += 1;
    return origSubarray.apply(this, args);
  };
  try {
    assert.equal(
      comp.onSurfacePresent({ handle: 1, x: 2, y: 3, width: 4, height: 3, pixels: dirty }),
      true,
    );
    assert.equal(subarrayCalls, 0);
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
  }

  const snap = comp.readPixels(1);
  // Pixel at (2, 3) is updated; pixel at (0, 0) remains 0
  const off23 = (3 * 8 + 2) * 4;
  assert.deepEqual(Array.from(snap.slice(off23, off23 + 4)), [0x11, 0x22, 0x33, 0xff]);
  assert.deepEqual(Array.from(snap.slice(0, 4)), [0, 0, 0, 0]);

  comp.destroy();
});

test("MultiWindowCompositor clips negative y without subarray allocations and clears window refs on destroy", () => {
  const comp = createMultiWindowCompositor({ createPresenter: () => ({ destroy() {} }) });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4 }), true);
  const win = comp.getWindow(1);

  const frame = new Uint8Array(4 * 4 * 4);
  for (let i = 0; i < 16; i++) {
    frame[i * 4 + 0] = i + 1;
    frame[i * 4 + 3] = 0xff;
  }

  const origSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls += 1;
    return origSubarray.apply(this, args);
  };
  try {
    // Clipped at y=-1 (full width) -> 0 subarray allocations
    assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: -1, width: 4, height: 4, pixels: frame }), true);
    assert.equal(subarrayCalls, 0);
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
  }

  // Row 0 in window comes from row 1 of frame -> index 4 -> red=5
  const snap = comp.readPixels(1);
  assert.equal(snap[0], 5);

  assert.equal(comp.onSurfaceDestroy({ handle: 1 }), true);
  assert.equal(win.pixels, null);
  assert.equal(win.presenter, null);
  assert.equal(win.canvas, null);
  assert.equal(win.wrapper, null);

  comp.destroy();
});

test("MultiWindowCompositor supports Uint32Array pixels in full-frame and dirty-rect onSurfacePresent", () => {
  const comp = createMultiWindowCompositor({ createPresenter: () => null });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4 }), true);

  const fullU32 = new Uint32Array(4 * 4).fill(0xff332211);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 4, height: 4, pixels: fullU32 }), true);
  let px = comp.readPixels(1);
  assert.deepEqual(Array.from(px.subarray(0, 4)), [0x11, 0x22, 0x33, 0xff]);

  const dirtyU32 = new Uint32Array(2 * 2).fill(0xff776655);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 1, y: 1, width: 2, height: 2, pixels: dirtyU32 }), true);
  px = comp.readPixels(1);
  assert.deepEqual(Array.from(px.subarray(0, 4)), [0x11, 0x22, 0x33, 0xff]);
  assert.deepEqual(Array.from(px.subarray((1 * 4 + 1) * 4, (1 * 4 + 1) * 4 + 4)), [0x55, 0x66, 0x77, 0xff]);

  comp.destroy();
});

test("MultiWindowCompositor ignores negative x dirty rects and handles resize + title + getWindowIds edge cases", () => {
  const comp = createMultiWindowCompositor({ createPresenter: () => null });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4, title: "Main" }), true);
  assert.deepEqual(Array.from(comp.getWindowIds()), [1]);

  // Negative x dirty rect leaves pixels untouched
  const rect = new Uint8Array(3 * 2 * 4).fill(0x32);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: -1, y: 0, width: 3, height: 2, pixels: rect }), true);
  assert.equal(comp.readPixels(1)[0], 0);

  // Title edge cases: null -> "", unknown handle -> false
  assert.equal(comp.onSurfaceTitle(1, null), true);
  assert.equal(comp.getWindow(1).title, "");
  assert.equal(comp.onSurfaceTitle(999, "Ghost"), false);

  // Recreate/resize existing handle 1 to 6x5 and verify getWindowIds cache refresh
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 6, height: 5, title: "Resized" }), true);
  assert.equal(comp.getWindowCount(), 1);
  assert.deepEqual(Array.from(comp.getWindowIds()), [1]);
  assert.equal(comp.getWindow(1).width, 6);
  assert.equal(comp.getWindow(1).height, 5);
  assert.equal(comp.readPixels(1).byteLength, 6 * 5 * 4);

  comp.destroy();
  assert.equal(comp.getWindowCount(), 0);
  assert.deepEqual(Array.from(comp.getWindowIds()), []);
});

test("MultiWindowCompositor rejects operations after idempotent destroy()", () => {
  const focusEvents = [];
  const comp = createMultiWindowCompositor({
    createPresenter: () => ({ destroy() {} }),
    onFocus: (ev) => focusEvents.push(ev.handle),
  });

  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4 }), true);
  assert.equal(comp.onSurfaceCreate({ handle: 2, width: 4, height: 4 }), true);
  assert.deepEqual(focusEvents, [1, 2]);

  // Destroying active window 2 promotes window 1
  assert.equal(comp.onSurfaceDestroy({ handle: 2 }), true);
  assert.equal(comp.getActiveHandle(), 1);

  // destroy() is idempotent and blocks post-destroy operations
  comp.destroy();
  comp.destroy();
  assert.deepEqual(focusEvents, [1, 2]);
  assert.equal(comp.onSurfaceCreate({ handle: 3, width: 4, height: 4 }), false);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 4, height: 4, pixels: new Uint8Array(64) }), false);
  assert.equal(comp.onSurfaceTitle(1, "After"), false);
  assert.equal(comp.focusWindow(1), false);
  assert.equal(comp.getWindowCount(), 0);
});

test("MultiWindowCompositor caches Uint8Array view for repeated Uint32Array presents and cleans up on destroy", () => {
  const comp = createMultiWindowCompositor({
    createPresenter: () => ({
      disp_surface_create() {},
      disp_surface_present() {},
      disp_surface_destroy() {},
      destroy() {},
    }),
  });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 2, height: 2 }), true);
  const u32 = new Uint32Array([0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00]);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 2, height: 2, pixels: u32 }), true);
  u32[0] = 0xabcdef01;
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 2, height: 2, pixels: u32 }), true);
  const px = comp.readPixels(1);
  assert.deepEqual(Array.from(px.subarray(0, 4)), [0x01, 0xef, 0xcd, 0xab]);
  assert.equal(comp.onSurfaceDestroy({ handle: 1 }), true);
  comp.destroy();
});
