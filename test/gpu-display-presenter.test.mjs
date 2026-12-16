// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { createGpuDisplayPresenter } from "@wasys-dev/web-devices/display/gpu-display-presenter.js";
import { createMultiWindowCompositor } from "@wasys-dev/web-devices/display/multi-window-compositor.js";

function makeMockWebGL2Context({ failCompile = false } = {}) {
  const calls = [];
  let nextTexId = 1;
  return {
    calls,
    VERTEX_SHADER: 0x8b31,
    FRAGMENT_SHADER: 0x8b30,
    COMPILE_STATUS: 0x8b81,
    LINK_STATUS: 0x8b82,
    TEXTURE_2D: 0x0de1,
    TEXTURE_MIN_FILTER: 0x2801,
    TEXTURE_MAG_FILTER: 0x2800,
    TEXTURE_WRAP_S: 0x2802,
    TEXTURE_WRAP_T: 0x2803,
    NEAREST: 0x2600,
    CLAMP_TO_EDGE: 0x812f,
    RGBA: 0x1908,
    UNSIGNED_BYTE: 0x1401,
    UNPACK_ALIGNMENT: 0x0cf5,
    TEXTURE0: 0x84c0,
    TRIANGLE_STRIP: 0x0005,
    createShader: (type) => ({ type }),
    shaderSource: () => {},
    compileShader: () => {},
    getShaderParameter: () => !failCompile,
    getShaderInfoLog: () => (failCompile ? "mock compile error" : ""),
    deleteShader: () => {},
    createProgram: () => ({ __prog: true }),
    attachShader: () => {},
    linkProgram: () => {},
    getProgramParameter: () => true,
    getProgramInfoLog: () => "",
    deleteProgram: (p) => calls.push(["deleteProgram", Boolean(p)]),
    getUniformLocation: () => ({ __loc: 0 }),
    createTexture: () => ({ id: nextTexId++ }),
    bindTexture: (_t, tex) => calls.push(["bindTexture", tex ? tex.id : null]),
    texParameteri: () => {},
    texImage2D: (_t, _lvl, _ifmt, w, h) => calls.push(["texImage2D", w, h]),
    pixelStorei: (pname, val) => calls.push(["pixelStorei", pname, val]),
    texSubImage2D: (_t, _lvl, x, y, w, h, fmt, type, pixels) =>
      calls.push(["texSubImage2D", x, y, w, h, fmt, type, pixels.byteLength]),
    viewport: (x, y, w, h) => calls.push(["viewport", x, y, w, h]),
    useProgram: () => calls.push(["useProgram"]),
    activeTexture: (unit) => calls.push(["activeTexture", unit]),
    uniform1i: (_loc, unit) => calls.push(["uniform1i", unit]),
    drawArrays: (mode, first, count) => calls.push(["drawArrays", mode, first, count]),
    deleteTexture: (tex) => calls.push(["deleteTexture", tex.id]),
  };
}

function makeMockCanvas2dContext() {
  const puts = [];
  let imageDataAllocs = 0;
  return {
    puts,
    getImageDataAllocs: () => imageDataAllocs,
    createImageData: (width, height) => {
      imageDataAllocs++;
      return { width, height, data: new Uint8ClampedArray(width * height * 4) };
    },
    putImageData: (img, x, y) => {
      puts.push({ x, y, width: img.width, height: img.height, first4: Array.from(img.data.subarray(0, 4)) });
    },
  };
}

test("createGpuDisplayPresenter validates canvas argument", () => {
  assert.throws(() => createGpuDisplayPresenter(), TypeError);
  assert.throws(() => createGpuDisplayPresenter({ canvas: {} }), TypeError);
});

test("GpuDisplayPresenter WebGL2 upload, resize, state caching, and destroy", () => {
  const gl = makeMockWebGL2Context();
  const canvas = {
    width: 0,
    height: 0,
    getContext: (kind) => (kind === "webgl2" ? gl : null),
  };
  const presenter = createGpuDisplayPresenter({ canvas });
  assert.equal(presenter.backend, "webgl2");
  assert.equal(presenter.getStats().lastRect, null);

  // Invalid create / present inputs
  assert.equal(presenter.disp_surface_create(0, 64, 64), false);
  assert.equal(presenter.disp_surface_create(1, 0, 64), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, new Uint8Array(64)), false);

  // Create 8x6 surface and present twice
  assert.equal(presenter.onSurfaceCreate({ handle: 1, width: 8, height: 6 }), true);
  assert.equal(canvas.width, 8);
  assert.equal(canvas.height, 6);

  const px1 = new Uint8Array(4 * 3 * 4).fill(0xaa);
  const px2 = new Uint8Array(4 * 3 * 4).fill(0x55);
  assert.equal(presenter.onPresent({ handle: 1, x: 2, y: 1, width: 4, height: 3, pixels: px1 }), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 3, px2), true);

  // Verify UNPACK_ALIGNMENT, viewport, useProgram, activeTexture, and bindTexture cached across presents
  assert.equal(gl.calls.filter((c) => c[0] === "pixelStorei").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "viewport").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "useProgram").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "activeTexture").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "bindTexture").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "drawArrays").length, 2);

  // Re-creating handle 1 with new dimensions resizes canvas and deletes previous texture
  assert.equal(presenter.disp_surface_create(1, 16, 12), true);
  assert.equal(canvas.width, 16);
  assert.equal(canvas.height, 12);
  assert.equal(gl.calls.filter((c) => c[0] === "deleteTexture").length, 1);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 16, 12, new Uint8Array(16 * 12 * 4)), true);
  assert.equal(gl.calls.filter((c) => c[0] === "viewport").length, 2);

  const stats = presenter.getStats();
  assert.equal(stats.presentCount, 3);
  assert.equal(stats.surfaceCount, 1);
  assert.deepEqual(stats.lastRect, { x: 0, y: 0, width: 16, height: 12 });
  stats.lastRect.width = 999;
  assert.equal(presenter.getStats().lastRect.width, 16);

  assert.equal(presenter.onSurfaceDestroy({ handle: 999 }), false);
  presenter.destroy();
  assert.equal(presenter.getStats().surfaceCount, 0);
  assert.equal(gl.calls.filter((c) => c[0] === "deleteProgram").length, 1);
});

test("GpuDisplayPresenter falls back from WebGL2 error to Canvas2D and caches ImageData", () => {
  const failingGl = makeMockWebGL2Context({ failCompile: true });
  const ctx2d = makeMockCanvas2dContext();
  const errors = [];
  const canvas = {
    width: 0,
    height: 0,
    getContext: (kind) => (kind === "webgl2" ? failingGl : kind === "2d" ? ctx2d : null),
  };

  const presenter = createGpuDisplayPresenter({
    canvas,
    onError: (err) => errors.push(err),
  });
  assert.equal(errors.length, 1);
  assert.match(errors[0].message, /compile failed/);
  assert.equal(presenter.backend, "canvas2d");

  assert.equal(presenter.disp_surface_create(2, 10, 10), true);
  const r1 = new Uint8Array(2 * 2 * 4).fill(0x11);
  const r2 = new Uint8Array(2 * 2 * 4).fill(0x22);
  const r3 = new Uint8Array(3 * 2 * 4).fill(0x33);

  assert.equal(presenter.disp_surface_present(2, 1, 1, 2, 2, r1), true);
  assert.equal(presenter.disp_surface_present(2, 2, 2, 2, 2, r2), true);
  // Same rect size reuses cached ImageData (if ImageData global is absent, createImageData called once)
  if (typeof ImageData === "undefined") {
    assert.equal(ctx2d.getImageDataAllocs(), 1);
  }
  // Changing rect size reallocates ImageData
  assert.equal(presenter.disp_surface_present(2, 0, 0, 3, 2, r3), true);
  if (typeof ImageData === "undefined") {
    assert.equal(ctx2d.getImageDataAllocs(), 2);
  }
  assert.equal(ctx2d.puts.length, 3);
  assert.deepEqual(ctx2d.puts[0].first4, [0x11, 0x11, 0x11, 0x11]);
  assert.deepEqual(ctx2d.puts[1].first4, [0x22, 0x22, 0x22, 0x22]);

  // Invalid present returns false without counting
  assert.equal(presenter.disp_surface_present(2, 0, 0, 0, 2, r1), false);
  assert.equal(presenter.disp_surface_present(2, 0, 0, 2, 2, null), false);
  assert.equal(presenter.getStats().presentCount, 3);

  assert.equal(presenter.disp_surface_destroy(2), true);
  assert.equal(presenter.disp_surface_destroy(2), false);
  presenter.destroy();
});

test("GpuDisplayPresenter degrades safely to backend='none' when no context is available", () => {
  const presenter = createGpuDisplayPresenter({
    canvas: { width: 0, height: 0, getContext: () => null },
    preferWebGL2: false,
  });
  assert.equal(presenter.backend, "none");
  assert.equal(presenter.disp_surface_create(1, 32, 32), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 32, 32, new Uint8Array(32 * 32 * 4)), false);
  assert.equal(presenter.getStats().presentCount, 0);
  presenter.destroy();
});

test("GpuDisplayPresenter handles WebGL2 context loss/restore, multi-round resize, bounds checks, and idempotent post-destroy guards", () => {
  const gl = makeMockWebGL2Context();
  let lost = false;
  gl.isContextLost = () => lost;
  const listeners = new Map();
  const canvas = {
    width: 0,
    height: 0,
    getContext: (kind) => (kind === "webgl2" ? gl : null),
    addEventListener: (ev, fn) => listeners.set(ev, fn),
    removeEventListener: (ev, fn) => {
      if (listeners.get(ev) === fn) listeners.delete(ev);
    },
  };

  const presenter = createGpuDisplayPresenter({ canvas });
  assert.equal(presenter.disp_surface_create(1, 16, 16), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 16, 16, new Uint8Array(16 * 16 * 4)), true);

  // Out-of-bounds or undersized pixels rejected without presenting
  assert.equal(presenter.disp_surface_present(1, -1, 0, 4, 4, new Uint8Array(64)), false);
  assert.equal(presenter.disp_surface_present(1, 14, 0, 4, 4, new Uint8Array(64)), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, new Uint8Array(12)), false);
  assert.equal(presenter.getStats().presentCount, 1);

  // Simulate WebGL2 context loss -> preventDefault called, presents return false
  let prevented = false;
  lost = true;
  listeners.get("webglcontextlost")({
    preventDefault: () => {
      prevented = true;
    },
  });
  assert.equal(prevented, true);
  assert.equal(presenter.getStats().contextLost, true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 16, 16, new Uint8Array(16 * 16 * 4)), false);
  assert.equal(presenter.disp_surface_create(2, 8, 8), false);

  // Simulate WebGL2 context restore -> reallocates texture/program and resumes presents + multi-round resize
  lost = false;
  listeners.get("webglcontextrestored")();
  assert.equal(presenter.getStats().contextLost, false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 16, 16, new Uint8Array(16 * 16 * 4)), true);
  assert.equal(presenter.disp_surface_create(1, 32, 24), true);
  assert.equal(canvas.width, 32);
  assert.equal(canvas.height, 24);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 32, 24, new Uint8Array(32 * 24 * 4)), true);
  assert.equal(presenter.getStats().presentCount, 3);

  // Idempotent destroy removes listeners and blocks subsequent creates/presents
  presenter.destroy();
  presenter.destroy();
  assert.equal(listeners.size, 0);
  assert.equal(presenter.getStats().destroyed, true);
  assert.equal(gl.calls.filter((c) => c[0] === "deleteProgram").length, 1);
  assert.equal(presenter.disp_surface_create(3, 8, 8), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 32, 24, new Uint8Array(32 * 24 * 4)), false);
});

test("GpuDisplayPresenter + MultiWindowCompositor reject null/0x0/NaN resizes and clean up across multi-round resets", () => {
  const created = [];
  const destroyed = [];
  const compositor = createMultiWindowCompositor({
    createPresenter: ({ canvas, handle }) => {
      created.push(handle);
      const p = createGpuDisplayPresenter({ canvas });
      const origDestroy = p.destroy;
      return {
        ...p,
        destroy() {
          destroyed.push(handle);
          origDestroy();
        },
      };
    },
  });

  // Null / 0x0 / NaN / negative create must be rejected cleanly
  assert.equal(compositor.onSurfaceCreate(null), false);
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 0, height: 0 }), false);
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: Number.NaN, height: 10 }), false);
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: -4, height: 16 }), false);
  assert.equal(compositor.getWindowCount(), 0);

  // Round 1: create, reject undersized/0x0 presents, accept valid present, then destroy
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 16, height: 16 }), true);
  assert.equal(compositor.onSurfacePresent(null), false);
  assert.equal(compositor.onSurfacePresent({ handle: 1, width: 0, height: 0, pixels: new Uint8Array(0) }), false);
  assert.equal(compositor.onSurfacePresent({ handle: 1, width: 16, height: 16, pixels: new Uint8Array(8) }), false);
  assert.equal(compositor.onSurfacePresent({ handle: 1, width: 16, height: 16, pixels: new Uint8Array(16 * 16 * 4).fill(7) }), true);
  compositor.onSurfaceDestroy({ handle: 1 });
  assert.equal(compositor.getWindowCount(), 0);
  assert.deepEqual(destroyed, [1]);

  // Round 2: recreate same handle with new size and destroy cleanly
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 32, height: 32 }), true);
  assert.equal(compositor.readPixels(1).byteLength, 32 * 32 * 4);
  compositor.destroy();
  assert.deepEqual(created, [1, 1]);
  assert.deepEqual(destroyed, [1, 1]);
  assert.equal(compositor.getWindowCount(), 0);
});

test("GpuDisplayPresenter + MultiWindowCompositor guard null events, NaN coords, non-buffer pixels, and stale close callbacks", () => {
  const gl = makeMockWebGL2Context();
  const presenter = createGpuDisplayPresenter({
    canvas: { width: 0, height: 0, getContext: (k) => (k === "webgl2" ? gl : null) },
  });

  // Null event wrappers must return false without throwing
  assert.equal(presenter.onSurfaceCreate(null), false);
  assert.equal(presenter.onPresent(null), false);
  assert.equal(presenter.onSurfaceDestroy(null), false);

  assert.equal(presenter.disp_surface_create(1, 8, 8), true);
  const validPx = new Uint8Array(4 * 4 * 4).fill(1);
  // NaN / non-integer coords & sizes and non-TypedArray pixels must be rejected
  assert.equal(presenter.disp_surface_present(1, Number.NaN, 0, 4, 4, validPx), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, Number.NaN, 4, validPx), false);
  assert.equal(presenter.disp_surface_present(1, 0.5, 0, 4, 4, validPx), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, {}), false);
  assert.equal(presenter.getStats().presentCount, 0);

  // Stale surface after disp_surface_destroy returns false
  assert.equal(presenter.disp_surface_destroy(1), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, validPx), false);
  presenter.destroy();

  const closeEvents = [];
  const compositor = createMultiWindowCompositor({
    onClose: (ev) => closeEvents.push(ev.handle),
  });
  assert.equal(compositor.onSurfaceCreate({ handle: 10, width: 8, height: 8 }), true);
  assert.equal(compositor.onSurfaceCreate({ handle: 20, width: 8, height: 8 }), true);
  assert.equal(compositor.getActiveHandle(), 20);

  // NaN / non-integer coords & non-buffer pixels rejected without incrementing presents
  assert.equal(compositor.onSurfacePresent({ handle: 20, x: Number.NaN, y: 0, width: 4, height: 4, pixels: validPx }), false);
  assert.equal(compositor.onSurfacePresent({ handle: 20, x: 0, y: 0, width: 4, height: 4, pixels: {} }), false);
  assert.equal(compositor.getWindow(20).presents, 0);

  // Grab close button listener for handle 20, destroy 20, then fire stale click
  const win20 = compositor.getWindow(20);
  const closeBtn20 = win20.titleBar.children[1];
  assert.equal(compositor.onSurfaceDestroy({ handle: 20 }), true);
  assert.equal(compositor.getActiveHandle(), 10);
  assert.equal(compositor.readPixels(20), null);
  assert.equal(compositor.onSurfaceTitle(20, "stale"), false);

  closeBtn20.listeners.click({});
  assert.deepEqual(closeEvents, []);

  // Idempotent destroy cleans remaining window
  compositor.destroy();
  compositor.destroy();
  assert.equal(compositor.getWindowCount(), 0);
  assert.equal(compositor.getActiveHandle(), null);
});

test("GpuDisplayPresenter preserves surface on resize during contextLost, completes destroy() on GL throw, and MultiWindowCompositor survives throwing presenter.destroy()", () => {
  const gl = makeMockWebGL2Context();
  let lost = false;
  gl.isContextLost = () => lost;
  gl.deleteTexture = () => {
    throw new Error("deleteTexture boom");
  };
  gl.deleteProgram = () => {
    throw new Error("deleteProgram boom");
  };
  const listeners = new Map();
  const canvas = {
    width: 0,
    height: 0,
    getContext: (k) => (k === "webgl2" ? gl : null),
    addEventListener: (ev, fn) => listeners.set(ev, fn),
    removeEventListener: (ev, fn) => {
      if (listeners.get(ev) === fn) listeners.delete(ev);
    },
  };

  const presenter = createGpuDisplayPresenter({ canvas });
  assert.equal(presenter.disp_surface_create(1, 8, 8), true);
  assert.equal(presenter.getStats().surfaceCount, 1);

  // Resize while contextLost=true must fail without destroying existing surface or changing canvas size
  lost = true;
  assert.equal(presenter.disp_surface_create(1, 32, 32), false);
  assert.equal(presenter.getStats().surfaceCount, 1);
  assert.equal(presenter.getStats().contextLost, true);
  assert.equal(canvas.width, 8);

  // destroy() must still mark destroyed=true and clear surfaces even when GL delete calls throw
  lost = false;
  presenter.destroy();
  assert.equal(presenter.getStats().destroyed, true);
  assert.equal(presenter.getStats().surfaceCount, 0);

  // MultiWindowCompositor.destroy() must not infinite-loop if presenter.destroy() throws
  const compositor = createMultiWindowCompositor({
    createPresenter: () => ({
      disp_surface_create: () => true,
      disp_surface_destroy: () => true,
      destroy: () => {
        throw new Error("presenter destroy boom");
      },
    }),
  });
  assert.equal(compositor.onSurfaceCreate({ handle: 1, width: 8, height: 8 }), true);
  assert.ok(Object.isFrozen(compositor.getWindowIds()));
  compositor.destroy();
  assert.equal(compositor.getWindowCount(), 0);
  assert.equal(compositor.getActiveHandle(), null);
});

test("GpuDisplayPresenter reuses surface/texture on same-size create and caches alternating Canvas2D ImageData rects", () => {
  // 1. WebGL2 same-dimension disp_surface_create reuses texture without delete/create
  const gl = makeMockWebGL2Context();
  const glCanvas = { width: 0, height: 0, getContext: (k) => (k === "webgl2" ? gl : null) };
  const glPresenter = createGpuDisplayPresenter({ canvas: glCanvas });
  assert.equal(glPresenter.disp_surface_create(1, 16, 16), true);
  assert.equal(gl.calls.filter((c) => c[0] === "texImage2D").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "deleteTexture").length, 0);

  assert.equal(glPresenter.disp_surface_create(1, 16, 16), true);
  assert.equal(gl.calls.filter((c) => c[0] === "texImage2D").length, 1);
  assert.equal(gl.calls.filter((c) => c[0] === "deleteTexture").length, 0);
  glPresenter.destroy();

  // 2. Canvas2D caches alternating dirty-rect and full-frame ImageData sizes
  const ctx2d = makeMockCanvas2dContext();
  const c2dCanvas = { width: 0, height: 0, getContext: (k) => (k === "2d" ? ctx2d : null) };
  const origImageData = globalThis.ImageData;
  let imageDataAllocs = 0;
  globalThis.ImageData = class MockImageData {
    constructor(w, h) {
      imageDataAllocs += 1;
      this.width = w;
      this.height = h;
      this.data = new Uint8ClampedArray(w * h * 4);
    }
  };
  try {
    const c2dPresenter = createGpuDisplayPresenter({ canvas: c2dCanvas, preferWebGL2: false });
    assert.equal(c2dPresenter.disp_surface_create(1, 16, 16), true);
    const full = new Uint8Array(16 * 16 * 4).fill(0x11);
    const dirty = new Uint8Array(4 * 4 * 4).fill(0x22);
    assert.equal(c2dPresenter.disp_surface_present(1, 0, 0, 16, 16, full), true);
    assert.equal(c2dPresenter.disp_surface_present(1, 2, 2, 4, 4, dirty), true);
    assert.equal(c2dPresenter.disp_surface_present(1, 0, 0, 16, 16, full), true);
    assert.equal(c2dPresenter.disp_surface_present(1, 4, 4, 4, 4, dirty), true);
    assert.equal(imageDataAllocs, 2);
    assert.equal(ctx2d.puts.length, 4);
    c2dPresenter.destroy();
  } finally {
    if (origImageData === undefined) delete globalThis.ImageData;
    else globalThis.ImageData = origImageData;
  }
});

test("GpuDisplayPresenter promotes hot Canvas2D ImageData rects in LRU cache without re-allocating", () => {
  const ctx2d = makeMockCanvas2dContext();
  const c2dCanvas = { width: 0, height: 0, getContext: (k) => (k === "2d" ? ctx2d : null) };
  const origImageData = globalThis.ImageData;
  let imageDataAllocs = 0;
  globalThis.ImageData = class MockImageData {
    constructor(w, h) {
      imageDataAllocs += 1;
      this.width = w;
      this.height = h;
      this.data = new Uint8ClampedArray(w * h * 4);
    }
  };
  try {
    const presenter = createGpuDisplayPresenter({ canvas: c2dCanvas, preferWebGL2: false });
    assert.equal(presenter.disp_surface_create(1, 16, 16), true);
    const px = new Uint8Array(16 * 16 * 4).fill(0x33);

    // Populate 4 distinct rect sizes: 2x2 (oldest), 3x3, 4x4, 5x5 (newest)
    assert.equal(presenter.disp_surface_present(1, 0, 0, 2, 2, px.subarray(0, 2 * 2 * 4)), true);
    assert.equal(presenter.disp_surface_present(1, 0, 0, 3, 3, px.subarray(0, 3 * 3 * 4)), true);
    assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, px.subarray(0, 4 * 4 * 4)), true);
    assert.equal(presenter.disp_surface_present(1, 0, 0, 5, 5, px.subarray(0, 5 * 5 * 4)), true);
    assert.equal(imageDataAllocs, 4);

    // Touch 2x2 again -> promotes 2x2 to MRU (3x3 is now oldest)
    assert.equal(presenter.disp_surface_present(1, 0, 0, 2, 2, px.subarray(0, 2 * 2 * 4)), true);
    assert.equal(imageDataAllocs, 4);

    // Insert 6x6 -> evicts 3x3, NOT 2x2
    assert.equal(presenter.disp_surface_present(1, 0, 0, 6, 6, px.subarray(0, 6 * 6 * 4)), true);
    assert.equal(imageDataAllocs, 5);

    // Presenting 2x2 again hits the promoted cache entry without allocating
    assert.equal(presenter.disp_surface_present(1, 1, 1, 2, 2, px.subarray(0, 2 * 2 * 4)), true);
    assert.equal(imageDataAllocs, 5);

    presenter.destroy();
  } finally {
    if (origImageData === undefined) delete globalThis.ImageData;
    else globalThis.ImageData = origImageData;
  }
});

test("GpuDisplayPresenter reuses Canvas2D ImageData cache across resize and cleans up surface on deleteTexture throw", () => {
  const ctx2d = makeMockCanvas2dContext();
  const c2dCanvas = { width: 0, height: 0, getContext: (k) => (k === "2d" ? ctx2d : null) };
  const origImageData = globalThis.ImageData;
  let imageDataAllocs = 0;
  globalThis.ImageData = class MockImageData {
    constructor(w, h) {
      imageDataAllocs += 1;
      this.width = w;
      this.height = h;
      this.data = new Uint8ClampedArray(w * h * 4);
    }
  };
  try {
    const presenter = createGpuDisplayPresenter({ canvas: c2dCanvas, preferWebGL2: false });
    assert.equal(presenter.disp_surface_create(1, 16, 16), true);
    const dirty = new Uint8Array(4 * 4 * 4).fill(0x55);
    assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, dirty), true);
    assert.equal(imageDataAllocs, 1);

    // Resize surface in Canvas2D mode: reuses existing surface and cached 4x4 ImageData
    assert.equal(presenter.disp_surface_create(1, 32, 24), true);
    assert.equal(c2dCanvas.width, 32);
    assert.equal(c2dCanvas.height, 24);
    assert.equal(presenter.disp_surface_present(1, 8, 8, 4, 4, dirty), true);
    assert.equal(imageDataAllocs, 1);
    presenter.destroy();
  } finally {
    if (origImageData === undefined) delete globalThis.ImageData;
    else globalThis.ImageData = origImageData;
  }

  // disp_surface_destroy removes surface even if gl.deleteTexture throws
  const gl = makeMockWebGL2Context();
  const glCanvas = { width: 0, height: 0, getContext: (k) => (k === "webgl2" ? gl : null) };
  const glPresenter = createGpuDisplayPresenter({ canvas: glCanvas });
  assert.equal(glPresenter.disp_surface_create(1, 16, 16), true);
  gl.deleteTexture = () => {
    throw new Error("deleteTexture boom");
  };
  assert.throws(() => glPresenter.disp_surface_destroy(1), /deleteTexture boom/);
  assert.equal(glPresenter.getStats().surfaceCount, 0);
  glPresenter.destroy();
});

test("GpuDisplayPresenter deletes vertex shader on fragment compile failure, skips deleteTexture on lost context, and supports Uint32Array pixels", () => {
  const gl = makeMockWebGL2Context();
  let shaderIndex = 0;
  const deletedShaders = [];
  gl.createShader = () => ({ id: ++shaderIndex });
  gl.getShaderParameter = (shader) => shader.id === 1; // VS ok, FS fails
  gl.deleteShader = (shader) => deletedShaders.push(shader.id);
  const glCanvas = { width: 0, height: 0, getContext: (k) => (k === "webgl2" ? gl : null) };
  const errors = [];
  const presenter = createGpuDisplayPresenter({
    canvas: glCanvas,
    onError: (e) => errors.push(e),
  });
  assert.equal(presenter.backend, "none");
  assert.equal(errors.length, 1);
  assert.deepEqual(deletedShaders, [2, 1]);
  presenter.destroy();

  // Uint32Array pixels slice cleanly to expectedBytes in Canvas2D without RangeError
  const ctx2d = makeMockCanvas2dContext();
  const c2dCanvas = { width: 0, height: 0, getContext: (k) => (k === "2d" ? ctx2d : null) };
  const c2dPresenter = createGpuDisplayPresenter({ canvas: c2dCanvas, preferWebGL2: false });
  assert.equal(c2dPresenter.disp_surface_create(1, 4, 4), true);
  const u32Pixels = new Uint32Array(4 * 4).fill(0xff00ff00);
  assert.equal(c2dPresenter.disp_surface_present(1, 0, 0, 2, 2, u32Pixels), true);
  assert.equal(ctx2d.puts.length, 1);
  c2dPresenter.destroy();
});

test("GpuDisplayPresenter releases textures, program, and event listeners across context loss and multi-round destroy()", () => {
  for (let round = 0; round < 3; round++) {
    const gl = makeMockWebGL2Context();
    const listeners = new Map();
    const canvas = {
      width: 0,
      height: 0,
      getContext: (k) => (k === "webgl2" ? gl : null),
      addEventListener: (ev, fn) => listeners.set(ev, fn),
      removeEventListener: (ev, fn) => {
        if (listeners.get(ev) === fn) listeners.delete(ev);
      },
    };
    const presenter = createGpuDisplayPresenter({ canvas });
    assert.equal(presenter.disp_surface_create(1, 16, 16), true);
    assert.equal(presenter.disp_surface_present(1, 0, 0, 16, 16, new Uint8Array(16 * 16 * 4)), true);
    assert.equal(listeners.size, 2);

    // Context lost then restored recreates texture cleanly
    listeners.get("webglcontextlost")({ preventDefault() {} });
    assert.equal(presenter.getStats().contextLost, true);
    listeners.get("webglcontextrestored")();
    assert.equal(presenter.getStats().contextLost, false);

    presenter.destroy();
    assert.equal(presenter.getStats().destroyed, true);
    assert.equal(presenter.getStats().surfaceCount, 0);
    assert.equal(listeners.size, 0);
    assert.equal(gl.calls.filter((c) => c[0] === "deleteTexture").length, 1);
    assert.equal(gl.calls.filter((c) => c[0] === "deleteProgram").length, 1);
  }
});

test("GpuDisplayPresenter destroy() unbinds WebGL2 texture/program, deletes resources, detaches listeners, and is idempotent", () => {
  const gl = makeMockWebGL2Context();
  const deletedTextures = [];
  const deletedPrograms = [];
  const boundTextures = [];
  const usedPrograms = [];
  let nextTexId = 0;
  let nextProgId = 0;
  gl.createTexture = () => ({ id: ++nextTexId });
  gl.deleteTexture = (tex) => deletedTextures.push(tex.id);
  gl.bindTexture = (_target, tex) => boundTextures.push(tex ? tex.id : null);
  gl.createProgram = () => ({ id: ++nextProgId });
  gl.deleteProgram = (prog) => deletedPrograms.push(prog.id);
  gl.useProgram = (prog) => usedPrograms.push(prog ? prog.id : null);

  const listeners = new Map();
  const glCanvas = {
    width: 0,
    height: 0,
    getContext: (k) => (k === "webgl2" ? gl : null),
    addEventListener: (name, fn) => listeners.set(name, fn),
    removeEventListener: (name, fn) => {
      if (listeners.get(name) === fn) listeners.delete(name);
    },
  };

  const presenter = createGpuDisplayPresenter({ canvas: glCanvas });
  assert.equal(presenter.backend, "webgl2");
  assert.equal(listeners.size, 2);
  assert.equal(presenter.disp_surface_create(1, 8, 8), true);
  assert.equal(presenter.disp_surface_create(2, 16, 16), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 8, 8, new Uint8Array(8 * 8 * 4)), true);

  presenter.destroy();
  presenter.destroy(); // idempotent

  assert.deepEqual(deletedTextures, [1, 2]);
  assert.deepEqual(deletedPrograms, [1]);
  assert.equal(boundTextures.at(-1), null);
  assert.equal(usedPrograms.at(-1), null);
  assert.equal(listeners.size, 0);
  assert.equal(presenter.getStats().destroyed, true);
  assert.equal(presenter.getStats().surfaceCount, 0);
  assert.equal(presenter.disp_surface_create(3, 8, 8), false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 8, 8, new Uint8Array(8 * 8 * 4)), false);
});

test("GpuDisplayPresenter rolls back program on failed context restore and recovers on subsequent restore", () => {
  const gl = makeMockWebGL2Context();
  const origCreateTex = gl.createTexture;
  const deletedPrograms = [];
  let nextProgId = 0;
  let failCreateTex = false;
  gl.createProgram = () => ({ id: ++nextProgId });
  gl.deleteProgram = (p) => deletedPrograms.push(p.id);
  gl.createTexture = () => {
    if (failCreateTex) throw new Error("createTexture failed on restore");
    return origCreateTex();
  };

  const listeners = new Map();
  const errors = [];
  const canvas = {
    width: 0,
    height: 0,
    getContext: (k) => (k === "webgl2" ? gl : null),
    addEventListener: (name, fn) => listeners.set(name, fn),
    removeEventListener: (name, fn) => {
      if (listeners.get(name) === fn) listeners.delete(name);
    },
  };

  const presenter = createGpuDisplayPresenter({ canvas, onError: (e) => errors.push(e) });
  assert.equal(presenter.disp_surface_create(1, 8, 8), true);

  // Lose context, then fail first restore inside initGlTexture -> program 2 must be deleted and contextLost stays true
  listeners.get("webglcontextlost")({ preventDefault() {} });
  failCreateTex = true;
  listeners.get("webglcontextrestored")();
  assert.equal(presenter.getStats().contextLost, true);
  assert.equal(errors.length, 1);
  assert.deepEqual(deletedPrograms, [2]);

  // Second restore succeeds -> contextLost=false and present succeeds
  failCreateTex = false;
  listeners.get("webglcontextrestored")();
  assert.equal(presenter.getStats().contextLost, false);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 8, 8, new Uint8Array(8 * 8 * 4)), true);

  presenter.destroy();
  assert.deepEqual(deletedPrograms, [2, 3]);
});

test("GpuDisplayPresenter deletes partial textures on texImage2D failure, multi-surface restore failure, and program on getUniformLocation throw", () => {
  // 1. Program deleted if getUniformLocation throws during init
  const glInitFail = makeMockWebGL2Context();
  const initDeletedPrograms = [];
  let nextInitProg = 0;
  glInitFail.createProgram = () => ({ id: ++nextInitProg });
  glInitFail.deleteProgram = (p) => initDeletedPrograms.push(p.id);
  glInitFail.getUniformLocation = () => {
    throw new Error("uniform lookup failed");
  };
  const ctx2dFallback = { putImageData() {}, createImageData: (w, h) => ({ width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }) };
  const initErrors = [];
  const initCanvas = {
    width: 0,
    height: 0,
    getContext: (k) => (k === "webgl2" ? glInitFail : k === "2d" ? ctx2dFallback : null),
  };
  const fallbackPresenter = createGpuDisplayPresenter({ canvas: initCanvas, onError: (e) => initErrors.push(e) });
  assert.equal(fallbackPresenter.backend, "canvas2d");
  assert.equal(initErrors.length, 1);
  assert.deepEqual(initDeletedPrograms, [1]);
  fallbackPresenter.destroy();

  // 2. Texture deleted on texImage2D throw and partial textures rolled back on multi-surface restore throw
  const gl = makeMockWebGL2Context();
  const deletedTextures = [];
  let nextTexId = 0;
  let failTexImageOnCall = 0;
  let texImageCall = 0;
  gl.createTexture = () => ({ id: ++nextTexId });
  gl.deleteTexture = (t) => deletedTextures.push(t.id);
  gl.texImage2D = () => {
    texImageCall++;
    if (failTexImageOnCall > 0 && texImageCall === failTexImageOnCall) {
      throw new Error("texImage2D OOM");
    }
  };
  const listeners = new Map();
  const restoreErrors = [];
  const canvas = {
    width: 0,
    height: 0,
    getContext: (k) => (k === "webgl2" ? gl : null),
    addEventListener: (name, fn) => listeners.set(name, fn),
    removeEventListener: (name, fn) => {
      if (listeners.get(name) === fn) listeners.delete(name);
    },
  };
  const presenter = createGpuDisplayPresenter({ canvas, onError: (e) => restoreErrors.push(e) });
  assert.equal(presenter.disp_surface_create(1, 8, 8), true); // tex 1
  assert.equal(presenter.disp_surface_create(2, 16, 16), true); // tex 2

  // Fail texImage2D on new surface 3 -> tex 3 must be deleted immediately
  failTexImageOnCall = 3;
  assert.throws(() => presenter.disp_surface_create(3, 32, 32), /texImage2D OOM/);
  assert.deepEqual(deletedTextures, [3]);

  // Lose context, then fail texImage2D on surface 2 during restore -> tex 4 (surface 1) and tex 5 (surface 2) both deleted
  listeners.get("webglcontextlost")({ preventDefault() {} });
  failTexImageOnCall = 5;
  listeners.get("webglcontextrestored")();
  assert.equal(presenter.getStats().contextLost, true);
  assert.equal(restoreErrors.length, 1);
  assert.deepEqual(deletedTextures, [3, 5, 4]);

  // Recover on next restore
  failTexImageOnCall = 0;
  listeners.get("webglcontextrestored")();
  assert.equal(presenter.getStats().contextLost, false);
  presenter.destroy();
  assert.deepEqual(deletedTextures, [3, 5, 4, 6, 7]);
});

test("GpuDisplayPresenter reuses uploadSrcU8 view across repeated Uint32Array presents and clears on destroy", () => {
  const uploaded = [];
  const gl = makeMockWebGL2Context();
  gl.texSubImage2D = (_t, _l, _x, _y, _w, _h, _f, _type, pixels) => uploaded.push(pixels);
  const canvas = { width: 4, height: 4, getContext: (k) => (k === "webgl2" ? gl : null) };
  const presenter = createGpuDisplayPresenter({ canvas });
  assert.equal(presenter.disp_surface_create(1, 4, 4), true);

  const u32 = new Uint32Array(16);
  u32.fill(0xff112233);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, u32), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 4, 4, u32), true);
  assert.equal(uploaded.length, 2);
  // Second present with same Uint32Array buffer/offset/size reuses the exact Uint8Array view
  assert.equal(uploaded[1], uploaded[0]);

  presenter.destroy();
});
