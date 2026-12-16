// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";
import { fileURLToPath } from "node:url";

const GPU_SERVICE_WORKER_URL = import.meta.resolve("@wasys-dev/web-devices/gpu/gpu-service-worker.js");

import {
  WASM_DISP_EVENT_BYTES,
  WASM_DISP_EVENT_RING_HEADER_BYTES,
  WASM_DISP_CLIPBOARD_BUFFER_BYTES,
  WasmDispEventType,
  WasmDispPixelFormat,
  WasmDispPresentFlags,
  createDisplayImports,
  createSharedInputRing,
  registerSharedInputRing,
  createSharedClipboardBuffer,
  writeClipboardToSharedBuffer,
  readClipboardFromSharedBuffer,
  pushEventToSharedRing,
} from "@wasys-dev/web-devices/display/display-imports.js";
import { createGpuDisplayPresenter } from "@wasys-dev/web-devices/display/gpu-display-presenter.js";
import { createMultiWindowCompositor } from "@wasys-dev/web-devices/display/multi-window-compositor.js";

function makeRingInMemory(memory, offset, capacity) {
  const view = new DataView(memory.buffer, offset);
  view.setUint32(0, 0, true); // head
  view.setUint32(4, 0, true); // tail
  view.setUint32(8, capacity, true);
  view.setUint32(12, 0, true); // reserved
}

function readEventFromMemory(memory, ringOffset, index) {
  const view = new DataView(memory.buffer);
  const off = ringOffset + WASM_DISP_EVENT_RING_HEADER_BYTES + index * WASM_DISP_EVENT_BYTES;
  return {
    type: view.getUint32(off + 0, true),
    timestampMs: view.getUint32(off + 4, true),
    keyOrButton: view.getInt32(off + 8, true),
    modifiers: view.getUint32(off + 12, true),
    x: view.getInt32(off + 16, true),
    y: view.getInt32(off + 20, true),
    dx: view.getInt32(off + 24, true),
    dy: view.getInt32(off + 28, true),
  };
}

test("surface create, dirty-rect present with ARGB8888->RGBA swizzle, and destroy", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const created = [];
  const presented = [];
  const destroyed = [];

  const disp = createDisplayImports({
    memory,
    onSurfaceCreate: (ev) => created.push(ev),
    onPresent: (ev) => presented.push(ev),
    onSurfaceDestroy: (ev) => destroyed.push(ev),
  });
  const api = disp.imports.wasm_display;

  assert.equal(api.surface_create(0, 10, WasmDispPixelFormat.ARGB8888, 0n, 40), -22);
  assert.equal(api.surface_create(4, 4, 99, 0n, 16), -22);
  assert.equal(api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, 0n, 8), -22);
  assert.equal(api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, 65536n, 16), -22);

  // Create 4x4 ARGB8888 surface at offset 1024, stride 16
  // Little-endian ARGB8888 ((a<<24)|(r<<16)|(g<<8)|b) -> bytes [b, g, r, a]
  const shmOffset = 1024;
  const handle = api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, BigInt(shmOffset), 16);
  assert.equal(handle, 1);
  assert.equal(created.length, 1);

  const memBytes = new Uint8Array(memory.buffer);
  const pxOffset = shmOffset + 2 * 16 + 1 * 4;
  memBytes[pxOffset + 0] = 0x11; // B
  memBytes[pxOffset + 1] = 0x22; // G
  memBytes[pxOffset + 2] = 0x33; // R
  memBytes[pxOffset + 3] = 0x44; // A

  assert.equal(api.surface_present(handle, 1, 2, 1, 1, WasmDispPresentFlags.VSYNC), 0);
  assert.equal(presented.length, 1);
  assert.deepEqual(Array.from(presented[0].pixels), [0x33, 0x22, 0x11, 0x44]);

  assert.equal(api.surface_present(handle, 0, 0, 0, 0, WasmDispPresentFlags.FULL), 0);
  assert.equal(presented.length, 2);
  assert.equal(presented[1].width, 4);
  assert.equal(presented[1].height, 4);
  assert.equal(presented[1].pixels.byteLength, 4 * 4 * 4);

  assert.equal(api.surface_destroy(handle), 0);
  assert.equal(destroyed.length, 1);
  assert.equal(api.surface_destroy(handle), -9);
  disp.close();
});

test("poll_events drains both sharedInputRing and pushEvent into FexDispEventRing", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const sharedRing = createSharedInputRing(8);
  const disp = createDisplayImports({ memory, sharedInputRing: sharedRing });
  const api = disp.imports.wasm_display;

  const guestRingOffset = 4096;
  makeRingInMemory(memory, guestRingOffset, 64);

  assert.equal(
    disp.pushEvent({
      type: WasmDispEventType.MOUSE_MOTION,
      timestampMs: 23456,
      keyOrButton: 0,
      modifiers: 0,
      x: 120,
      y: 240,
      dx: 3,
      dy: -4,
    }),
    true,
  );
  assert.equal(
    pushEventToSharedRing(sharedRing, {
      type: WasmDispEventType.KEY_DOWN,
      timestampMs: 12345,
      keyOrButton: 65,
      modifiers: 1,
      x: 0,
      y: 0,
      dx: 0,
      dy: 0,
    }),
    true,
  );

  const count = api.poll_events(0, BigInt(guestRingOffset), 8);
  assert.equal(count, 2);

  const view = new DataView(memory.buffer, guestRingOffset);
  assert.equal(view.getUint32(0, true), 0); // head = 0
  assert.equal(view.getUint32(4, true), 2); // tail = 2

  const ev0 = readEventFromMemory(memory, guestRingOffset, 0);
  assert.equal(ev0.type, WasmDispEventType.MOUSE_MOTION);
  assert.equal(ev0.x, 120);
  assert.equal(ev0.y, 240);
  assert.equal(ev0.dx, 3);
  assert.equal(ev0.dy, -4);

  const ev1 = readEventFromMemory(memory, guestRingOffset, 1);
  assert.equal(ev1.type, WasmDispEventType.KEY_DOWN);
  assert.equal(ev1.keyOrButton, 65);
  assert.equal(ev1.timestampMs, 12345);

  disp.close();
});

test("GpuDisplayPresenter uses WebGL2 texSubImage2D quad and falls back to Canvas2D", () => {
  const glCalls = [];
  const mockGl = {
    VERTEX_SHADER: 0x8b31,
    FRAGMENT_SHADER: 0x8b30,
    COMPILE_STATUS: 0x8b81,
    LINK_STATUS: 0x8b82,
    TEXTURE_2D: 0x0de1,
    TEXTURE0: 0x84c0,
    TEXTURE_MIN_FILTER: 0x2801,
    TEXTURE_MAG_FILTER: 0x2800,
    TEXTURE_WRAP_S: 0x2802,
    TEXTURE_WRAP_T: 0x2803,
    NEAREST: 0x2600,
    CLAMP_TO_EDGE: 0x812f,
    RGBA: 0x1908,
    UNSIGNED_BYTE: 0x1401,
    UNPACK_ALIGNMENT: 0x0cf5,
    TRIANGLE_STRIP: 0x0005,
    createShader: (t) => ({ t }),
    shaderSource: () => {},
    compileShader: () => {},
    getShaderParameter: () => true,
    getShaderInfoLog: () => "",
    deleteShader: () => {},
    createProgram: () => ({ id: 1 }),
    attachShader: () => {},
    linkProgram: () => {},
    getProgramParameter: () => true,
    getProgramInfoLog: () => "",
    deleteProgram: () => glCalls.push(["deleteProgram"]),
    getUniformLocation: () => ({ loc: 0 }),
    createTexture: () => ({ tex: 1 }),
    bindTexture: (t, tex) => glCalls.push(["bindTexture", t, Boolean(tex)]),
    texParameteri: () => {},
    texImage2D: (t, lvl, intFmt, w, h) => glCalls.push(["texImage2D", w, h]),
    pixelStorei: (p, v) => glCalls.push(["pixelStorei", p, v]),
    texSubImage2D: (t, lvl, x, y, w, h, fmt, type, px) =>
      glCalls.push(["texSubImage2D", x, y, w, h, px.byteLength]),
    viewport: (x, y, w, h) => glCalls.push(["viewport", w, h]),
    useProgram: () => glCalls.push(["useProgram"]),
    activeTexture: () => {},
    uniform1i: () => {},
    drawArrays: (mode, first, count) => glCalls.push(["drawArrays", mode, first, count]),
    deleteTexture: () => glCalls.push(["deleteTexture"]),
  };
  const glCanvas = {
    width: 0,
    height: 0,
    getContext: (id) => (id === "webgl2" ? mockGl : null),
  };

  const glPresenter = createGpuDisplayPresenter({ canvas: glCanvas });
  assert.equal(glPresenter.backend, "webgl2");
  assert.equal(glPresenter.disp_surface_create(1, 16, 12), true);
  assert.equal(glCanvas.width, 16);
  assert.equal(glCanvas.height, 12);
  const patch = new Uint8Array(2 * 3 * 4).fill(0xaa);
  assert.equal(glPresenter.disp_surface_present(1, 4, 5, 2, 3, patch), true);
  assert.ok(glCalls.some((c) => c[0] === "texSubImage2D" && c[1] === 4 && c[2] === 5 && c[3] === 2 && c[4] === 3));
  assert.ok(glCalls.some((c) => c[0] === "drawArrays" && c[3] === 4));
  assert.equal(glPresenter.getStats().presentCount, 1);
  assert.equal(glPresenter.disp_surface_destroy(1), true);
  glPresenter.destroy();

  const putCalls = [];
  let createImageDataCount = 0;
  const mock2d = {
    createImageData: (w, h) => {
      createImageDataCount += 1;
      return { width: w, height: h, data: new Uint8ClampedArray(w * h * 4) };
    },
    putImageData: (img, x, y) => putCalls.push({ x, y, w: img.width, h: img.height, len: img.data.length }),
  };
  const canvas2d = {
    width: 0,
    height: 0,
    getContext: (id) => (id === "2d" ? mock2d : null),
  };
  const c2dPresenter = createGpuDisplayPresenter({ canvas: canvas2d });
  assert.equal(c2dPresenter.backend, "canvas2d");
  assert.equal(c2dPresenter.disp_surface_create(2, 8, 8), true);
  assert.equal(c2dPresenter.disp_surface_present(2, 1, 2, 2, 2, new Uint8Array(16).fill(0x11)), true);
  assert.equal(c2dPresenter.disp_surface_present(2, 1, 2, 2, 2, new Uint8Array(16).fill(0x22)), true);
  assert.equal(putCalls.length, 2);
  assert.equal(createImageDataCount, 1);
  assert.deepEqual(putCalls[0], { x: 1, y: 2, w: 2, h: 2, len: 16 });
  c2dPresenter.destroy();
});

test("MultiWindowCompositor manages concurrent windows, titles, focus, and readPixels", () => {
  const appended = [];
  const focuses = [];
  const comp = createMultiWindowCompositor({
    container: { appendChild: (el) => appended.push(el) },
    onFocus: (ev) => focuses.push(ev.handle),
  });

  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 4, height: 4, title: "Win A" }), true);
  assert.equal(comp.onSurfaceCreate({ handle: 2, width: 2, height: 2, title: "Win B" }), true);
  assert.equal(appended.length, 2);
  assert.equal(comp.getWindowCount(), 2);
  assert.deepEqual(comp.getWindowIds(), [1, 2]);
  assert.equal(comp.getActiveHandle(), 2);

  assert.equal(comp.onSurfaceTitle(1, "Renamed A"), true);
  assert.equal(comp.getWindow(1).title, "Renamed A");
  assert.equal(comp.focusWindow(1), true);
  assert.equal(comp.getActiveHandle(), 1);
  assert.equal(focuses[focuses.length - 1], 1);

  const patch = new Uint8Array([0x10, 0x20, 0x30, 0xff]);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 1, y: 2, width: 1, height: 1, pixels: patch }), true);
  const snap = comp.readPixels(1);
  assert.equal(snap.byteLength, 4 * 4 * 4);
  const off = (2 * 4 + 1) * 4;
  assert.deepEqual(Array.from(snap.subarray(off, off + 4)), [0x10, 0x20, 0x30, 0xff]);

  // Full-frame contiguous present fast-path on window 1
  const fullFrame = new Uint8Array(4 * 4 * 4).fill(0x5a);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: 0, width: 4, height: 4, pixels: fullFrame }), true);
  assert.equal(comp.readPixels(1)[0], 0x5a);
  assert.equal(comp.readPixels(1)[63], 0x5a);

  assert.equal(comp.onSurfaceDestroy({ handle: 1 }), true);
  assert.equal(comp.getWindowCount(), 1);
  assert.equal(comp.getActiveHandle(), 2);
  comp.destroy();
  assert.equal(comp.getWindowCount(), 0);
});

test("DisplayImports clipboard_set/clipboard_get supports UTF-8 multi-byte, truncation, and SharedArrayBuffer sync", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const sab = createSharedClipboardBuffer();
  assert.equal(sab.byteLength, WASM_DISP_CLIPBOARD_BUFFER_BYTES);

  const events = [];
  const disp = createDisplayImports({
    memory,
    sharedClipboardBuffer: sab,
    onClipboardSet: (text) => events.push(text),
  });
  const api = disp.imports.wasm_display;

  // Guest -> Host UTF-8 multi-byte clipboard_set
  const text1 = "Hello 🌍 剪贴板!";
  const enc1 = new TextEncoder().encode(text1);
  new Uint8Array(memory.buffer, 1024, enc1.byteLength).set(enc1);
  assert.equal(api.clipboard_set(1024n, enc1.byteLength), 0);
  assert.deepEqual(events, [text1]);
  assert.equal(readClipboardFromSharedBuffer(sab), text1);

  // Host -> Guest clipboard_get (full & truncated)
  const text2 = "Host→Guest: αβγδ";
  writeClipboardToSharedBuffer(sab, text2);
  const enc2 = new TextEncoder().encode(text2);
  assert.equal(api.clipboard_get(2048n, 0), enc2.byteLength);
  const readBytes = api.clipboard_get(2048n, 64);
  assert.equal(readBytes, enc2.byteLength);
  const outCopy = new Uint8Array(readBytes);
  outCopy.set(new Uint8Array(memory.buffer, 2048, readBytes));
  assert.equal(new TextDecoder().decode(outCopy), text2);

  // Truncated read
  const truncBytes = api.clipboard_get(4096n, 4);
  assert.equal(truncBytes, 4);
  const truncCopy = new Uint8Array(4);
  truncCopy.set(new Uint8Array(memory.buffer, 4096, 4));
  assert.equal(new TextDecoder().decode(truncCopy), "Host");

  // Empty set
  assert.equal(api.clipboard_set(1024n, 0), 0);
  assert.equal(readClipboardFromSharedBuffer(sab), "");
  assert.deepEqual(events, [text1, ""]);

  disp.close();
});

test("serve-fex-browser.py sets application/javascript and COOP/COEP headers, and runner buffers pre-display_init clipboard", async () => {
  const fs = await import("node:fs");
  const servePy = fs.readFileSync(new URL("../scripts/serve-fex-browser.py", import.meta.url), "utf8");
  assert.match(servePy, /application\/javascript/);
  assert.match(servePy, /Cross-Origin-Opener-Policy.*same-origin/);
  assert.match(servePy, /Cross-Origin-Embedder-Policy.*require-corp/);
  assert.match(servePy, /Cross-Origin-Resource-Policy.*same-origin/);

  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /pendingClipboardText/);
  assert.match(runnerHtml, /setText\s*\(/);
  assert.match(runnerHtml, /getText\s*\(/);
});

test("DisplayImports reuses per-surface RGBA scratch buffer and cached memory views", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(ev),
  });
  const api = disp.imports.wasm_display;
  const shmAddr = 4096;
  const handle = api.surface_create(16, 16, WasmDispPixelFormat.ABGR8888, BigInt(shmAddr), 64);
  assert.ok(handle > 0);

  const px = new Uint8Array(memory.buffer, shmAddr, 16 * 16 * 4);
  px[0] = 0x11; px[1] = 0x22; px[2] = 0x33; px[3] = 0xff;
  assert.equal(api.surface_present(handle, 0, 0, 8, 8, 0), 0);

  px[0] = 0x44; px[1] = 0x55; px[2] = 0x66; px[3] = 0xff;
  assert.equal(api.surface_present(handle, 0, 0, 8, 8, 0), 0);

  assert.equal(presented.length, 2);
  assert.equal(presented[0].pixels.buffer, presented[1].pixels.buffer);
  assert.equal(presented[1].pixels[0], 0x44);

  const ringAddr = 16384;
  const rv = new DataView(memory.buffer, ringAddr, 4096);
  rv.setUint32(8, 16, true);
  disp.pushEvent({ type: 1, keyOrButton: 65 });
  assert.equal(api.poll_events(handle, BigInt(ringAddr), 4), 1);
  disp.pushEvent({ type: 1, keyOrButton: 66 });
  assert.equal(api.poll_events(handle, BigInt(ringAddr), 4), 1);
  disp.close();
});

test("build-code-arena-runtime.py calls ensureDisplayBridge() eagerly and includes PersistentCodeCache", async () => {
  const fs = await import("node:fs");
  const buildPy = fs.readFileSync(
    new URL("../scripts/build-code-arena-runtime.py", import.meta.url),
    "utf8",
  );
  assert.match(buildPy, /ARENA_SOURCES\s*=\s*\([^)]*"persistent-code-cache"/);
  assert.match(buildPy, /extraHostFunctions\.set\(\s*"\{DISP_NAMESPACE\}"[\s\S]*?\);\s*ensureDisplayBridge\(\);/);
});

test("DisplayImports ARGB8888 and XRGB8888 swizzle matches byte-exact RGBA for aligned and unaligned addresses", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(new Uint8Array(ev.pixels)),
  });
  const api = disp.imports.wasm_display;
  const memBytes = new Uint8Array(memory.buffer);

  // Aligned ARGB8888 (offset 1024, stride 8)
  const h1 = api.surface_create(2, 1, WasmDispPixelFormat.ARGB8888, 1024n, 8);
  memBytes.set([0x11, 0x22, 0x33, 0x44, 0xaa, 0xbb, 0xcc, 0xdd], 1024);
  assert.equal(api.surface_present(h1, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[0]), [0x33, 0x22, 0x11, 0x44, 0xcc, 0xbb, 0xaa, 0xdd]);

  // Aligned XRGB8888 (forces alpha=0xFF)
  const h2 = api.surface_create(2, 1, WasmDispPixelFormat.XRGB8888, 2048n, 8);
  memBytes.set([0x10, 0x20, 0x30, 0x00, 0x40, 0x50, 0x60, 0x12], 2048);
  assert.equal(api.surface_present(h2, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[1]), [0x30, 0x20, 0x10, 0xff, 0x60, 0x50, 0x40, 0xff]);

  // Unaligned XRGB8888 (offset 3073, stride 9)
  const h3 = api.surface_create(2, 1, WasmDispPixelFormat.XRGB8888, 3073n, 9);
  memBytes.set([0x01, 0x02, 0x03, 0x00, 0x04, 0x05, 0x06, 0x77], 3073);
  assert.equal(api.surface_present(h3, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[2]), [0x03, 0x02, 0x01, 0xff, 0x06, 0x05, 0x04, 0xff]);

  // Aligned RGBA8888 ([a, b, g, r] -> [r, g, b, a])
  const h4 = api.surface_create(2, 1, WasmDispPixelFormat.RGBA8888, 4096n, 8);
  memBytes.set([0x44, 0x11, 0x22, 0x33, 0xdd, 0xaa, 0xbb, 0xcc], 4096);
  assert.equal(api.surface_present(h4, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[3]), [0x33, 0x22, 0x11, 0x44, 0xcc, 0xbb, 0xaa, 0xdd]);

  // writeSurfaceRgba fast-path round-trip for RGBA8888 and ARGB8888
  assert.equal(disp.writeSurfaceRgba(h4, new Uint8Array([0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80])), 0);
  assert.equal(api.surface_present(h4, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[4]), [0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80]);

  assert.equal(disp.writeSurfaceRgba(h1, new Uint8Array([0x99, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22])), 0);
  assert.equal(api.surface_present(h1, 0, 0, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[5]), [0x99, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22]);

  disp.close();
});

test("DisplayImports 1-entry MRU surface lookup cache hits on repeated presents and invalidates on destroy/retire", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(ev.handle),
  });
  const api = disp.imports.wasm_display;
  const h1 = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, 1024n, 16);
  const h2 = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, 2048n, 16);
  assert.ok(h1 > 0 && h2 > 0);

  for (let i = 0; i < 4; i++) {
    assert.equal(api.surface_present(h1, 0, 0, 4, 4, WasmDispPresentFlags.FULL), 0);
  }
  assert.deepEqual(presented, [h1, h1, h1, h1]);
  assert.equal(api.surface_destroy(h1), 0);
  assert.equal(api.surface_present(h1, 0, 0, 4, 4, WasmDispPresentFlags.FULL), -9);
  assert.equal(disp.getSurface(h1), undefined);

  assert.equal(api.surface_present(h2, 0, 0, 4, 4, WasmDispPresentFlags.FULL), 0);
  disp.retire();
  assert.equal(api.surface_present(h2, 0, 0, 4, 4, WasmDispPresentFlags.FULL), -9);
  assert.equal(disp.getSurface(h2), undefined);
});

test("DisplayImports reuses exact pixel view references on repeated full-frame and dirty-rect ARGB8888 presents", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(ev.pixels),
  });
  const api = disp.imports.wasm_display;
  const shmAddr = 2048;
  // 4x4 ARGB8888 with padded stride 24 bytes (6 u32s per row)
  const h = api.surface_create(4, 4, WasmDispPixelFormat.ARGB8888, BigInt(shmAddr), 24);
  assert.ok(h > 0);

  const memBytes = new Uint8Array(memory.buffer);
  // Write 2x2 dirty rect at (1, 1): [B, G, R, A] -> [R, G, B, A]
  const row1 = shmAddr + 1 * 24 + 1 * 4;
  const row2 = shmAddr + 2 * 24 + 1 * 4;
  memBytes.set([0x01, 0x02, 0x03, 0xff, 0x11, 0x12, 0x13, 0x80], row1);
  memBytes.set([0x21, 0x22, 0x23, 0x40, 0x31, 0x32, 0x33, 0x00], row2);

  assert.equal(api.surface_present(h, 1, 1, 2, 2, 0), 0);
  assert.deepEqual(Array.from(presented[0]), [
    0x03, 0x02, 0x01, 0xff, 0x13, 0x12, 0x11, 0x80,
    0x23, 0x22, 0x21, 0x40, 0x33, 0x32, 0x31, 0x00,
  ]);

  // Second same-size dirty-rect present must reuse the exact same Uint8Array subarray instance
  memBytes.set([0xa1, 0xa2, 0xa3, 0xee], row1);
  assert.equal(api.surface_present(h, 1, 1, 2, 2, 0), 0);
  assert.equal(presented[0], presented[1]);
  assert.deepEqual(Array.from(presented[1].subarray(0, 4)), [0xa3, 0xa2, 0xa1, 0xee]);

  // Repeated full-frame presents must reuse the exact same rgbaBuffer Uint8Array instance
  assert.equal(api.surface_present(h, 0, 0, 0, 0, WasmDispPresentFlags.FULL), 0);
  assert.equal(api.surface_present(h, 0, 0, 0, 0, WasmDispPresentFlags.FULL), 0);
  assert.equal(presented[2], presented[3]);
  assert.equal(presented[2].byteLength, 4 * 4 * 4);

  // ABGR8888 dirty-rect 32-bit copy with padded stride preserves exact bytes
  const hAbgr = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, 4096n, 24);
  memBytes.set([0x10, 0x20, 0x30, 0xff, 0x40, 0x50, 0x60, 0xff], 4096 + 2 * 24 + 1 * 4);
  assert.equal(api.surface_present(hAbgr, 1, 2, 2, 1, 0), 0);
  assert.deepEqual(Array.from(presented[4]), [0x10, 0x20, 0x30, 0xff, 0x40, 0x50, 0x60, 0xff]);

  disp.close();
});

test("DisplayImports clamps overhanging/negative damage rects and early-outs on empty/zero-area dirty rects", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const events = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => events.push({ x: ev.x, y: ev.y, w: ev.width, h: ev.height, pixels: new Uint8Array(ev.pixels) }),
  });
  const api = disp.imports.wasm_display;
  const shmAddr = 1024;
  const h = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, BigInt(shmAddr), 16);
  const memBytes = new Uint8Array(memory.buffer);
  for (let i = 0; i < 16; i++) {
    memBytes.set([i, i + 1, i + 2, 0xff], shmAddr + i * 4);
  }

  // Zero-area (rw === 0 or rh === 0) and out-of-bounds dirty rects early-out cleanly without calling onPresent
  assert.equal(api.surface_present(h, 1, 1, 0, 2, 0), 0);
  assert.equal(api.surface_present(h, 1, 1, 2, 0, 0), 0);
  assert.equal(api.surface_present(h, 4, 0, 2, 2, 0), 0);
  assert.equal(api.surface_present(h, -4, 0, 4, 4, 0), 0);
  assert.equal(events.length, 0);

  // Negative origin (-1, -1, 3, 3) clamps to (0, 0, 2, 2)
  assert.equal(api.surface_present(h, -1, -1, 3, 3, 0), 0);
  assert.equal(events.length, 1);
  assert.deepEqual({ x: events[0].x, y: events[0].y, w: events[0].w, h: events[0].h }, { x: 0, y: 0, w: 2, h: 2 });
  assert.deepEqual(Array.from(events[0].pixels.subarray(0, 8)), [0, 1, 2, 0xff, 1, 2, 3, 0xff]);

  // Overhanging right/bottom (2, 2, 10, 10) clamps to (2, 2, 2, 2)
  assert.equal(api.surface_present(h, 2, 2, 10, 10, 0), 0);
  assert.equal(events.length, 2);
  assert.deepEqual({ x: events[1].x, y: events[1].y, w: events[1].w, h: events[1].h }, { x: 2, y: 2, w: 2, h: 2 });
  assert.deepEqual(Array.from(events[1].pixels.subarray(0, 8)), [10, 11, 12, 0xff, 11, 12, 13, 0xff]);

  disp.close();
});

test("display_init carries sharedInputRing and fex-browser-runner registers it in activeInputRings", async () => {
  const fs = await import("node:fs");
  const builderPy = fs.readFileSync(new URL("../scripts/build-code-arena-runtime.py", import.meta.url), "utf8");
  assert.match(
    builderPy,
    /type:\s*"display_init";[\s\S]{0,120}?sharedInputRing\?:\s*SharedArrayBuffer\s*\|\s*ArrayBuffer;/,
  );
  assert.match(
    builderPy,
    /postMessage\(\{\{[\s\S]{0,120}?type:\s*"display_init",[\s\S]{0,120}?sharedInputRing:\s*displayBridge\.sharedInputRing,/,
  );

  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /registerSharedInputRing:\s*registerSharedInputRingFn/);
  assert.match(
    runnerHtml,
    /if\s*\(msg\.type === "display_init"\)\s*\{\s*if\s*\(msg\.sharedInputRing\)\s*\{\s*registerInputRing\(msg\.sharedInputRing\);/,
  );
});

test("GpuServiceWorker prewarms high-performance WebGPU with 5000ms timeout and logs fallback reason", async () => {
  const fs = await import("node:fs");
  const gpuSvc = fs.readFileSync(fileURLToPath(GPU_SERVICE_WORKER_URL), "utf8");
  assert.match(gpuSvc, /requestAdapter\(\{\s*powerPreference:\s*"high-performance"\s*\}\)/);
  assert.match(gpuSvc, /Promise\.race\(\[[\s\S]{0,400}?5000\)/);
  assert.match(gpuSvc, /console\.warn\(\s*"\[fex-gpu-service\] webgpu unavailable, falling back:"/);
});

test("DisplayImports poll_events handles aligned Int32Array fast-path, unaligned DataView fallback, and batch splice", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;

  // Aligned guest ring at 4096
  const alignedPtr = 4096;
  const dvAligned = new DataView(memory.buffer, alignedPtr, 16 + 4 * 32);
  dvAligned.setUint32(8, 4, true);

  disp.pushEvent({ type: 1, timestampMs: 100, keyOrButton: 0x41, modifiers: 2, x: 10, y: 20, dx: -1, dy: 3 });
  disp.pushEvent({ type: 2, timestampMs: 200, keyOrButton: 1, modifiers: 0, x: -5, y: 30, dx: 4, dy: -2 });
  assert.equal(pushEventToSharedRing(disp.sharedInputRing, { type: 3, timestampMs: 300, keyOrButton: 0x42, modifiers: 1, x: 50, y: 60, dx: 0, dy: 0 }), true);

  assert.equal(api.poll_events(0, BigInt(alignedPtr), 2), 2);
  assert.equal(dvAligned.getUint32(0, true), 0);
  assert.equal(dvAligned.getUint32(4, true), 2);
  assert.equal(dvAligned.getUint32(16 + 0, true), 1);
  assert.equal(dvAligned.getInt32(16 + 8, true), 0x41);
  assert.equal(dvAligned.getInt32(16 + 24, true), -1);
  assert.equal(dvAligned.getUint32(48 + 0, true), 2);
  assert.equal(dvAligned.getInt32(48 + 16, true), -5);
  assert.equal(dvAligned.getInt32(48 + 28, true), -2);

  // Remaining 1 event drained on unaligned ring at 8194
  const unalignedPtr = 8194;
  const dvUnaligned = new DataView(memory.buffer, unalignedPtr, 16 + 4 * 32);
  dvUnaligned.setUint32(8, 4, true);
  assert.equal(api.poll_events(0, BigInt(unalignedPtr), 4), 1);
  assert.equal(dvUnaligned.getUint32(4, true), 1);
  assert.equal(dvUnaligned.getUint32(16 + 0, true), 3);
  assert.equal(dvUnaligned.getInt32(16 + 8, true), 0x42);

  // Empty poll fast-paths cleanly
  assert.equal(api.poll_events(0, BigInt(alignedPtr), 4), 0);
  assert.equal(dvAligned.getUint32(4, true), 0);

  disp.close();
});

test("GpuDisplayPresenter reuses Canvas2D ImageData with Uint8Array input and MultiWindowCompositor clips full-width Y-overhang blits", () => {
  const putCalls = [];
  const canvas2d = {
    width: 0,
    height: 0,
    getContext(kind) {
      if (kind !== "2d") return null;
      return {
        createImageData: (w, h) => ({ width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }),
        putImageData: (img, x, y) => putCalls.push({ img, x, y }),
      };
    },
  };
  const presenter = createGpuDisplayPresenter({ canvas: canvas2d, preferWebGL2: false });
  assert.equal(presenter.disp_surface_create(1, 2, 2), true);
  const frame1 = new Uint8Array(2 * 2 * 4).fill(0x11);
  const frame2 = new Uint8Array(2 * 2 * 4).fill(0x22);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 2, 2, frame1), true);
  assert.equal(presenter.disp_surface_present(1, 0, 0, 2, 2, frame2), true);
  assert.equal(putCalls.length, 2);
  assert.equal(putCalls[0].img, putCalls[1].img);
  assert.equal(putCalls[1].img.data[0], 0x22);
  presenter.destroy();

  const comp = createMultiWindowCompositor({ createPresenter: () => null });
  assert.equal(comp.onSurfaceCreate({ handle: 1, width: 2, height: 2 }), true);
  // Full-width blit with negative Y (-1) clips top row and copies row 1 to y=0
  const clipped = new Uint8Array([
    1, 2, 3, 4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16,
  ]);
  assert.equal(comp.onSurfacePresent({ handle: 1, x: 0, y: -1, width: 2, height: 2, pixels: clipped }), true);
  const read = comp.readPixels(1);
  assert.deepEqual(Array.from(read.subarray(0, 8)), [9, 10, 11, 12, 13, 14, 15, 16]);
  comp.destroy();
});

test("DisplayImports stress-tests input-ring wraparound (including uint32 head/tail wrap) and dirty-rect edge boundaries", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const events = [];
  const sharedRing = createSharedInputRing(4);
  const disp = createDisplayImports({
    memory,
    sharedInputRing: sharedRing,
    onPresent: (ev) => events.push({ x: ev.x, y: ev.y, w: ev.width, h: ev.height }),
  });
  const api = disp.imports.wasm_display;

  // 1. Corrupt/undersized shared ring guards
  assert.equal(pushEventToSharedRing(new ArrayBuffer(8), { type: 1 }), false);
  const badCap = new ArrayBuffer(16 + 32);
  new Int32Array(badCap)[2] = 999; // capacity exceeds byteLength
  assert.equal(pushEventToSharedRing(badCap, { type: 1 }), false);

  // 2. Wraparound stress on capacity=4 ring across uint32 boundary (0xfffffffe -> 2)
  const ringWords = new Int32Array(sharedRing);
  ringWords[0] = -2; // 0xfffffffe
  ringWords[1] = -2; // 0xfffffffe
  const guestRingPtr = 4096n;
  const guestDv = new DataView(memory.buffer, Number(guestRingPtr), 16 + 8 * 32);
  guestDv.setUint32(8, 8, true);

  for (let round = 0; round < 10; round++) {
    for (let k = 0; k < 4; k++) {
      assert.equal(
        pushEventToSharedRing(sharedRing, { type: 2, timestampMs: round * 10 + k, keyOrButton: k + 1 }),
        true,
      );
    }
    // 5th push must fail when ring is full
    assert.equal(pushEventToSharedRing(sharedRing, { type: 2 }), false);
    assert.equal(api.poll_events(0, guestRingPtr, 8), 4);
    for (let k = 0; k < 4; k++) {
      assert.equal(guestDv.getUint32(16 + k * 32 + 4, true), round * 10 + k);
      assert.equal(guestDv.getInt32(16 + k * 32 + 8, true), k + 1);
    }
  }

  // 3. Dirty-rect boundary checks: off-top, off-right, 0x0 full-frame, and 1x1 bottom-right corner
  const h = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, 8192n, 16);
  assert.equal(api.surface_present(h, 0, -4, 4, 4, 0), 0); // completely above
  assert.equal(api.surface_present(h, 4, 0, 2, 4, 0), 0); // completely right
  assert.equal(events.length, 0);

  assert.equal(api.surface_present(h, 0, 0, 0, 0, 0), 0); // 0x0 -> full surface
  assert.equal(api.surface_present(h, 3, 3, 10, 10, 0), 0); // bottom-right 1x1 clamp
  assert.deepEqual(events, [
    { x: 0, y: 0, w: 4, h: 4 },
    { x: 3, y: 3, w: 1, h: 1 },
  ]);

  disp.close();
});

test("GpuServiceWorker attach_client, RPC Atomics wakeup, and shutdown cleanup across multi-round restarts", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origFetch = globalThis.fetch;
  let deviceDestroyed = 0;
  let workerClosed = 0;
  const posted = [];
  const scope = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {
      workerClosed += 1;
    },
  };
  globalThis.self = scope;
  globalThis.fetch = async () => ({ ok: false });
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        async requestAdapter() {
          return {
            info: { description: "mock-gpu" },
            async requestDevice() {
              return {
                destroy() {
                  deviceDestroyed += 1;
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    await import(`${GPU_SERVICE_WORKER_URL}?w119b=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 20));

    let portClosed = false;
    const port = {
      onmessage: null,
      start() {},
      close() {
        portClosed = true;
      },
    };
    await scope.onmessage({ data: { type: "attach_client", port } });
    assert.equal(typeof port.onmessage, "function");

    const ctrlSab = new SharedArrayBuffer(8);
    const ctrl = new Int32Array(ctrlSab);
    // Unknown op returns -22 and wakes Atomics ctrl[0] = 1
    port.onmessage({ data: { op: "unknown_op", ctrl: ctrlSab } });
    assert.equal(ctrl[0], 1);
    assert.equal(ctrl[1], -22);

    const savedOnMessage = port.onmessage;
    await scope.onmessage({ data: { type: "shutdown" } });
    assert.equal(portClosed, true);
    assert.equal(port.onmessage, null);
    assert.equal(deviceDestroyed, 1);
    assert.equal(workerClosed, 1);

    // Late RPC fired on stale handler after shutdown still wakes Atomics with -19 (-ENODEV)
    ctrl[0] = 0;
    ctrl[1] = 0;
    savedOnMessage({ data: { op: "submit", ctrl: ctrlSab } });
    assert.equal(ctrl[0], 1);
    assert.equal(ctrl[1], -19);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origFetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = origFetch;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("DisplayImports enforces clipboard/ring bounds and clears cached SAB/memory refs on retire()", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true });
  const clipboardBuffer = new SharedArrayBuffer(256);
  const sharedInputRing = createSharedInputRing(4);
  const destroyed = [];
  const disp = createDisplayImports({
    memory,
    clipboardBuffer,
    sharedInputRing,
    onSurfaceDestroy: ({ handle }) => destroyed.push(handle),
  });
  const api = disp.imports.wasm_display;

  // 1. Invalid clipboard pointers/lengths return -22 (-EINVAL)
  assert.equal(api.clipboard_set(null, 4), -22);
  assert.equal(api.clipboard_set(-1n, 4), -22);
  assert.equal(api.clipboard_set(4096n, -1), -22);
  assert.equal(api.clipboard_set(BigInt(memory.buffer.byteLength), 4), -22);
  assert.equal(api.clipboard_get(null, 16), -22);
  assert.equal(api.clipboard_get(-1n, 16), -22);
  assert.equal(api.clipboard_get(4096n, -1), -22);

  // 2. Valid UTF-8 clipboard roundtrip via SharedArrayBuffer + cap=0 size query + OOB get check
  const utf8 = new TextEncoder().encode("Wafex-你好");
  new Uint8Array(memory.buffer).set(utf8, 4096);
  assert.equal(api.clipboard_set(4096n, utf8.byteLength), 0);
  assert.equal(api.clipboard_get(BigInt(memory.buffer.byteLength), 4), -22);
  assert.equal(api.clipboard_get(8192n, 0), utf8.byteLength);
  assert.equal(api.clipboard_get(8192n, 32), utf8.byteLength);
  assert.equal(
    new TextDecoder().decode(new Uint8Array(memory.buffer, 8192, utf8.byteLength).slice()),
    "Wafex-你好",
  );

  // 3. retire() destroys active surfaces, is idempotent, and blocks subsequent calls with -9 (-EBADF)
  const h = api.surface_create(8, 8, WasmDispPixelFormat.ABGR8888, 12288n, 32);
  assert.ok(h > 0);
  disp.retire();
  disp.retire();
  assert.deepEqual(destroyed, [h]);
  assert.equal(api.surface_present(h, 0, 0, 8, 8, 0), -9);
  assert.equal(api.poll_events(0, 16384n, 4), -9);
  assert.equal(api.clipboard_set(4096n, 4), -9);
  assert.equal(api.clipboard_get(8192n, 4), -9);
});

test("DisplayImports guards zero/huge dimensions, detached memory.buffer, and onSurfaceCreate throw rollback", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  let failCreate = true;
  const disp = createDisplayImports({
    memory,
    maxSurfaces: 1,
    onSurfaceCreate: () => {
      if (failCreate) throw new Error("onSurfaceCreate boom");
    },
  });
  const api = disp.imports.wasm_display;

  // 1. Zero / huge / invalid stride dimensions return -22 (-EINVAL)
  assert.equal(api.surface_create(0, 8, WasmDispPixelFormat.ARGB8888, 0n, 32), -22);
  assert.equal(api.surface_create(8, 0, WasmDispPixelFormat.ARGB8888, 0n, 32), -22);
  assert.equal(api.surface_create(99999, 8, WasmDispPixelFormat.ARGB8888, 0n, 400000), -22);
  assert.equal(api.surface_create(8, 8, WasmDispPixelFormat.ARGB8888, 0n, 16), -22);

  // 2. Throwing onSurfaceCreate rolls back maxSurfaces slot so subsequent create succeeds
  assert.equal(api.surface_create(8, 8, WasmDispPixelFormat.ARGB8888, 0n, 32), -22);
  failCreate = false;
  const h = api.surface_create(8, 8, WasmDispPixelFormat.ARGB8888, 0n, 32);
  assert.ok(h > 0);
  // maxSurfaces=1 enforced now that slot is occupied
  assert.equal(api.surface_create(8, 8, WasmDispPixelFormat.ARGB8888, 512n, 32), -12); // -ENOMEM

  // 3. Detached/empty memory.buffer returns -22 (-EINVAL) on surface_present and surface_create
  const origDesc = Object.getOwnPropertyDescriptor(WebAssembly.Memory.prototype, "buffer");
  let detached = false;
  Object.defineProperty(memory, "buffer", {
    get() {
      return detached ? new ArrayBuffer(0) : origDesc.get.call(this);
    },
  });
  detached = true;
  assert.equal(api.surface_present(h, 0, 0, 8, 8, 0), -22);
  detached = false;

  assert.equal(api.surface_destroy(h), 0);
  assert.equal(api.surface_destroy(h), -9);
  assert.equal(api.surface_present(h, 0, 0, 8, 8, 0), -9);
  disp.retire();
});

test("GpuServiceWorker and GpuImports release canvases, WebGPU/WebGL2 resource maps, and IDB across multi-round restarts", async () => {
  const {
    createGpuImports,
    WASM_GPU_RING_MAGIC,
    WASM_GPU_ABI_VERSION,
    WASM_GPU_RING_HEADER_BYTES,
  } = await import("@wasys-dev/web-devices/gpu/gpu-imports.js");

  // 1. GpuImports WebGL2 multi-round retire() cleanup
  const deleted = { shaders: 0, programs: 0, buffers: 0, textures: 0, vaos: 0, fbos: 0 };
  const mockGl = {
    getParameter: () => "mock-gl",
    createShader: () => ({}),
    shaderSource: () => {},
    compileShader: () => {},
    getShaderParameter: () => true,
    createProgram: () => ({}),
    attachShader: () => {},
    linkProgram: () => {},
    getProgramParameter: () => true,
    createBuffer: () => ({}),
    createTexture: () => ({}),
    createVertexArray: () => ({}),
    createFramebuffer: () => ({}),
    deleteShader: () => { deleted.shaders++; },
    deleteProgram: () => { deleted.programs++; },
    deleteBuffer: () => { deleted.buffers++; },
    deleteTexture: () => { deleted.textures++; },
    deleteVertexArray: () => { deleted.vaos++; },
    deleteFramebuffer: () => { deleted.fbos++; },
  };
  const memory = new WebAssembly.Memory({ initial: 2 });
  const ringHdr = new DataView(memory.buffer, 1024, WASM_GPU_RING_HEADER_BYTES);
  ringHdr.setUint32(0, WASM_GPU_RING_MAGIC, true);
  ringHdr.setUint32(4, WASM_GPU_ABI_VERSION, true);
  ringHdr.setUint32(8, WASM_GPU_RING_HEADER_BYTES, true);
  ringHdr.setUint32(12, 4096 - WASM_GPU_RING_HEADER_BYTES, true);
  for (let round = 0; round < 2; round++) {
    const gpu = createGpuImports({ memory, gl: mockGl, glCanvas: { width: 128, height: 128 } });
    const fns = gpu.imports.wasm_gpu;
    const h = fns.context_create(0, 1024n, 4096, 8192n, 4096);
    assert.ok(h > 0);
    // Calling retire() must destroy backend contexts and clear state cleanly
    gpu.retire();
    assert.equal(fns.context_create(0, 1024n, 4096, 8192n, 4096), -22);
    assert.equal(fns.context_destroy(h), -9);
  }

  // 2. GpuServiceWorker multi-round restart: unconfigures webgpuCtx, zeroes OffscreenCanvas, closes IDB
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origFetch = globalThis.fetch;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origIdb = globalThis.indexedDB;

  let unconfigured = 0;
  let devicesDestroyed = 0;
  let idbClosed = 0;
  const canvases = [];

  class MockOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
      canvases.push(this);
    }
    getContext(kind) {
      if (kind === "webgpu") {
        return {
          configure() {},
          unconfigure() { unconfigured++; },
          getCurrentTexture: () => ({ createView: () => ({}) }),
        };
      }
      if (kind === "webgl2") {
        return mockGl;
      }
      return null;
    }
    transferToImageBitmap() {
      return { close() {} };
    }
  }

  globalThis.OffscreenCanvas = MockOffscreenCanvas;
  globalThis.fetch = async () => ({ ok: false });
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() { idbClosed++; },
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put() { queueMicrotask(() => tx.oncomplete?.()); },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        async requestAdapter() {
          return {
            info: { description: "mock-gpu-w128" },
            async requestDevice() {
              return {
                destroy() { devicesDestroyed++; },
              };
            },
          };
        },
      },
    },
  });

  try {
    for (let round = 0; round < 2; round++) {
      const scope = { postMessage() {}, close() {} };
      globalThis.self = scope;
      await import(`${GPU_SERVICE_WORKER_URL}?w128-r=${round}-${Date.now()}`);
      await new Promise((r) => setTimeout(r, 25));
      const port = { onmessage: null, start() {}, close() {} };
      await scope.onmessage({ data: { type: "attach_client", port } });
      assert.equal(typeof port.onmessage, "function");
      await scope.onmessage({ data: { type: "shutdown" } });
      assert.equal(port.onmessage, null);
    }

    assert.ok(unconfigured >= 2);
    assert.equal(devicesDestroyed, 2);
    assert.equal(idbClosed, 2);
    assert.equal(canvases.length, 4);
    for (const c of canvases) {
      assert.equal(c.width, 0);
      assert.equal(c.height, 0);
    }
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origFetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = origFetch;
    if (origOffscreen === undefined) delete globalThis.OffscreenCanvas;
    else globalThis.OffscreenCanvas = origOffscreen;
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("DisplayImports, GpuDisplayPresenter, and MultiWindowCompositor release listeners, surfaces, and buffers across multi-round restarts", async () => {
  const { createGpuDisplayPresenter } = await import("@wasys-dev/web-devices/display/gpu-display-presenter.js");

  for (let round = 0; round < 2; round++) {
    const listeners = new Map();
    const canvas = {
      width: 64,
      height: 64,
      addEventListener(type, fn) {
        if (!listeners.has(type)) listeners.set(type, new Set());
        listeners.get(type).add(fn);
      },
      removeEventListener(type, fn) {
        listeners.get(type)?.delete(fn);
      },
      getContext(kind) {
        if (kind !== "webgl2") return null;
        return {
          VERTEX_SHADER: 0x8b31,
          FRAGMENT_SHADER: 0x8b30,
          COMPILE_STATUS: 0x8b81,
          LINK_STATUS: 0x8b82,
          ARRAY_BUFFER: 0x8892,
          STATIC_DRAW: 0x88e4,
          TEXTURE_2D: 0x0de1,
          RGBA: 0x1908,
          UNSIGNED_BYTE: 0x1401,
          TEXTURE_MIN_FILTER: 0x2801,
          TEXTURE_MAG_FILTER: 0x2800,
          TEXTURE_WRAP_S: 0x2802,
          TEXTURE_WRAP_T: 0x2803,
          NEAREST: 0x2600,
          CLAMP_TO_EDGE: 0x812f,
          TRIANGLE_STRIP: 0x0005,
          FLOAT: 0x1406,
          UNPACK_ALIGNMENT: 0x0cf5,
          createShader: () => ({}),
          shaderSource: () => {},
          compileShader: () => {},
          getShaderParameter: () => true,
          createProgram: () => ({}),
          attachShader: () => {},
          linkProgram: () => {},
          getProgramParameter: () => true,
          useProgram: () => {},
          getUniformLocation: () => ({}),
          getAttribLocation: () => 0,
          createBuffer: () => ({}),
          bindBuffer: () => {},
          bufferData: () => {},
          enableVertexAttribArray: () => {},
          vertexAttribPointer: () => {},
          createTexture: () => ({}),
          bindTexture: () => {},
          texParameteri: () => {},
          texImage2D: () => {},
          texSubImage2D: () => {},
          pixelStorei: () => {},
          viewport: () => {},
          drawArrays: () => {},
          deleteProgram: () => {},
          deleteShader: () => {},
          deleteBuffer: () => {},
          deleteTexture: () => {},
          isContextLost: () => false,
        };
      },
    };

    const presenter = createGpuDisplayPresenter({ canvas });
    assert.equal(listeners.get("webglcontextlost")?.size, 1);
    assert.equal(listeners.get("webglcontextrestored")?.size, 1);

    const memory = new WebAssembly.Memory({ initial: 2 });
    const disp = createDisplayImports({
      memory,
      onSurfaceCreate: presenter.onSurfaceCreate,
      onPresent: presenter.onPresent,
      onSurfaceDestroy: presenter.onSurfaceDestroy,
    });
    const api = disp.imports.wasm_display;
    const h = api.surface_create(16, 16, WasmDispPixelFormat.ARGB8888, 1024n, 64);
    assert.ok(h > 0);
    assert.equal(api.surface_present(h, 0, 0, 16, 16, 0), 0);

    disp.retire();
    presenter.destroy();
    assert.equal(disp.getSurface(h), undefined);
    assert.equal(listeners.get("webglcontextlost")?.size, 0);
    assert.equal(listeners.get("webglcontextrestored")?.size, 0);
    assert.equal(api.surface_create(16, 16, WasmDispPixelFormat.ARGB8888, 1024n, 64), -22);
  }
});

test("GpuServiceWorker emits wgslCacheHits/Misses/Entries in gpu_backend_info and get_status, and detaches device listener on shutdown", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origFetch = globalThis.fetch;
  const posted = [];
  const devListeners = new Map();
  let deviceDestroyed = 0;
  const scope = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {},
  };
  globalThis.self = scope;
  globalThis.fetch = async () => ({ ok: false });
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        async requestAdapter() {
          return {
            info: { description: "mock-gpu-w131" },
            async requestDevice() {
              return {
                addEventListener(type, fn) {
                  if (!devListeners.has(type)) devListeners.set(type, new Set());
                  devListeners.get(type).add(fn);
                },
                removeEventListener(type, fn) {
                  devListeners.get(type)?.delete(fn);
                },
                destroy() {
                  deviceDestroyed++;
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    await import(`${GPU_SERVICE_WORKER_URL}?w131-status=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));

    const info = posted.find((m) => m?.type === "gpu_backend_info");
    assert.ok(info);
    assert.equal(info.wgslCache, "memory");
    assert.equal(info.wgslCacheEntries, 0);
    assert.equal(info.wgslCacheHits, 0);
    assert.equal(info.wgslCacheMisses, 0);
    assert.equal(devListeners.get("uncapturederror")?.size, 1);

    await scope.onmessage({ data: { type: "get_status" } });
    const statusBefore = posted.find((m) => m?.type === "gpu_status");
    assert.ok(statusBefore);
    assert.equal(statusBefore.shuttingDown, false);
    assert.equal(statusBefore.wgslCacheHits, 0);
    assert.equal(statusBefore.wgslCacheMisses, 0);

    await scope.onmessage({ data: { type: "shutdown" } });
    assert.equal(deviceDestroyed, 1);
    assert.equal(devListeners.get("uncapturederror")?.size, 0);

    await scope.onmessage({ data: { type: "get_status" } });
    const statuses = posted.filter((m) => m?.type === "gpu_status");
    assert.equal(statuses[statuses.length - 1].shuttingDown, true);
    assert.equal(statuses[statuses.length - 1].backend, "closed");
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origFetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = origFetch;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("createIndexedDbWgslCache enforces maxEntries LRU eviction across memory and IndexedDB and GpuServiceWorker reports wgslCacheMaxEntries/Evictions", async () => {
  const { createIndexedDbWgslCache } = await import("@wasys-dev/web-devices/gpu/naga-spirv-bridge.js");

  const deleted = [];
  const storeMap = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              get(key) {
                const getReq = {
                  result: storeMap.has(key) ? { hash: key, wgsl: storeMap.get(key) } : undefined,
                  onsuccess: null,
                  onerror: null,
                };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              getAll() {
                const rows = [...storeMap.entries()].map(([hash, wgsl]) => ({ hash, wgsl }));
                const getReq = { result: rows, onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                storeMap.set(row.hash, row.wgsl);
                completeSoon();
              },
              delete(key) {
                deleted.push(key);
                storeMap.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const cache = createIndexedDbWgslCache("w134c-wgsl-lru", { maxEntries: 2 });
    await cache.set("s1", "// shader 1");
    await cache.set("s2", "// shader 2");
    // Refresh s1 via get() so s2 becomes LRU
    assert.equal(await cache.get("s1"), "// shader 1");
    await cache.set("s3", "// shader 3");
    await cache.flush();

    assert.deepEqual(deleted, ["s2"]);
    assert.equal(storeMap.has("s1"), true);
    assert.equal(storeMap.has("s2"), false);
    assert.equal(storeMap.has("s3"), true);
    assert.deepEqual(cache.getStats(), {
      backend: "indexeddb",
      entries: 2,
      maxEntries: 2,
      hits: 1,
      misses: 0,
      evictions: 1,
      idbErrors: 0,
    });
    await cache.close();

    const gpuSvcSrc = (await import("node:fs")).readFileSync(
      fileURLToPath(GPU_SERVICE_WORKER_URL),
      "utf8",
    );
    assert.match(gpuSvcSrc, /maxEntries:\s*1024/);
    assert.match(gpuSvcSrc, /wgslCacheEvictions/);
    assert.match(gpuSvcSrc, /wgslCacheMaxEntries/);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("GpuServiceWorker flushes and closes workerWgslCache/IndexedDB before destroying GPU device on shutdown", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origFetch = globalThis.fetch;
  const origIdb = globalThis.indexedDB;
  const events = [];

  const scope = {
    postMessage() {},
    close() {
      events.push("worker.close");
    },
  };
  globalThis.self = scope;
  globalThis.fetch = async () => ({ ok: false });
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {
            events.push("idb.close");
          },
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put() {
                queueMicrotask(() => tx.oncomplete?.());
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        async requestAdapter() {
          return {
            info: { description: "mock-gpu-w137b" },
            async requestDevice() {
              return {
                destroy() {
                  events.push("device.destroy");
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    await import(`${GPU_SERVICE_WORKER_URL}?w137b-order=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));
    await scope.onmessage({ data: { type: "shutdown" } });

    const idbIdx = events.indexOf("idb.close");
    const devIdx = events.indexOf("device.destroy");
    const wkIdx = events.indexOf("worker.close");
    assert.ok(idbIdx >= 0 && devIdx > idbIdx && wkIdx > devIdx, `unexpected order: ${events.join(",")}`);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origFetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = origFetch;
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("GpuServiceWorker exposes workerWgslCache loadAll/size/getStats and hydrates IndexedDB WGSL entries", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origFetch = globalThis.fetch;
  const origIdb = globalThis.indexedDB;
  const posted = [];
  const scope = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {},
  };
  globalThis.self = scope;
  globalThis.fetch = async () => ({ ok: false });
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = {
                      result: [{ hash: "spv-hash-1", wgsl: "// WGSL cached" }],
                      onsuccess: null,
                      onerror: null,
                    };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
              },
            };
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        async requestAdapter() {
          return null;
        },
      },
    },
  });

  try {
    const fs = await import("node:fs");
    const gpuSvcSrc = fs.readFileSync(fileURLToPath(GPU_SERVICE_WORKER_URL), "utf8");
    assert.match(gpuSvcSrc, /loadAll:\s*\(targetMap\)\s*=>/);
    assert.match(gpuSvcSrc, /getStats:\s*\(\)\s*=>/);

    await import(`${GPU_SERVICE_WORKER_URL}?w127-wgsl=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));

    const info = posted.find((m) => m?.type === "gpu_backend_info");
    assert.ok(info, "expected gpu_backend_info message");
    assert.equal(info.wgslCache, "indexeddb");
    assert.equal(info.wgslCacheEntries, 1);

    await scope.onmessage({ data: { type: "shutdown" } });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origFetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = origFetch;
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("DisplayImports poll_events(0, ...) drains browser input-probe sequence from sharedInputRing for Xwayland", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const disp = createDisplayImports({ memory });
  const ring = disp.sharedInputRing;
  assert.ok(ring, "expected sharedInputRing");

  const words = new Int32Array(ring);
  const view = new DataView(ring);
  const capacity = words[2] >>> 0;
  assert.ok(capacity >= 16);

  const pushDomEvent = (ev) => {
    const head = Atomics.load(words, 0) >>> 0;
    const tail = Atomics.load(words, 1) >>> 0;
    assert.ok(((tail - head) >>> 0) < capacity);
    const off = 16 + ((tail % capacity) >>> 0) * 32;
    view.setUint32(off + 0, ev.type >>> 0, true);
    view.setUint32(off + 4, (ev.timestampMs ?? 0) >>> 0, true);
    view.setInt32(off + 8, (ev.keyOrButton ?? 0) | 0, true);
    view.setUint32(off + 12, (ev.modifiers ?? 0) >>> 0, true);
    view.setInt32(off + 16, (ev.x ?? 0) | 0, true);
    view.setInt32(off + 20, (ev.y ?? 0) | 0, true);
    view.setInt32(off + 24, (ev.dx ?? 0) | 0, true);
    view.setInt32(off + 28, (ev.dy ?? 0) | 0, true);
    Atomics.store(words, 1, ((tail + 1) >>> 0) | 0);
  };

  pushDomEvent({ type: WasmDispEventType.MOUSE_MOTION, timestampMs: 10, x: 128, y: 128 });
  pushDomEvent({ type: WasmDispEventType.MOUSE_BUTTON_DOWN, timestampMs: 11, keyOrButton: 1, x: 128, y: 128 });
  pushDomEvent({ type: WasmDispEventType.MOUSE_BUTTON_UP, timestampMs: 12, keyOrButton: 1, x: 128, y: 128 });
  pushDomEvent({ type: WasmDispEventType.KEY_DOWN, timestampMs: 13, keyOrButton: 30 });
  pushDomEvent({ type: WasmDispEventType.KEY_UP, timestampMs: 14, keyOrButton: 30 });

  const guestRingPtr = 4096;
  const guestView = new DataView(memory.buffer, guestRingPtr);
  guestView.setUint32(0, 0, true);
  guestView.setUint32(4, 0, true);
  guestView.setUint32(8, 64, true);

  const count = disp.imports.wasm_display.poll_events(0, BigInt(guestRingPtr), 64);
  assert.equal(count, 5);

  const readEv = (i) => {
    const off = 16 + i * 32;
    return {
      type: guestView.getUint32(off + 0, true),
      keyOrButton: guestView.getInt32(off + 8, true),
      x: guestView.getInt32(off + 16, true),
      y: guestView.getInt32(off + 20, true),
    };
  };
  assert.deepEqual(readEv(0), { type: WasmDispEventType.MOUSE_MOTION, keyOrButton: 0, x: 128, y: 128 });
  assert.deepEqual(readEv(1), { type: WasmDispEventType.MOUSE_BUTTON_DOWN, keyOrButton: 1, x: 128, y: 128 });
  assert.deepEqual(readEv(2), { type: WasmDispEventType.MOUSE_BUTTON_UP, keyOrButton: 1, x: 128, y: 128 });
  assert.deepEqual(readEv(3), { type: WasmDispEventType.KEY_DOWN, keyOrButton: 30, x: 0, y: 0 });
  assert.deepEqual(readEv(4), { type: WasmDispEventType.KEY_UP, keyOrButton: 30, x: 0, y: 0 });
  disp.retire();
});

test("fex-browser-runner clears activeInputRings, activeClipboardBuffer, and host code cache between rounds", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(
    runnerHtml,
    /globalThis\.__fexCleanupRoundResources = \(\{ final = false \} = \{\}\) => \{[\s\S]{0,200}?activeInputRings\.clear\(\);[\s\S]{0,120}?activeClipboardBuffer = null;/,
  );
  assert.match(
    runnerHtml,
    /globalThis\.__fexResetRoundFps = \(\) => \{\n(?:    [^\n]*\n)*?    globalThis\.__fexCleanupRoundResources\?\.\(\{ final: false \}\);/,
  );
  assert.match(
    runnerHtml,
    /if \(rounds >= 2\) \{\s*globalThis\.__fexResetRoundFps\?\.\(\);\s*globalThis\.__fexCloseHostCodeCache\?\.\(\);/,
  );
});

test("DisplayImports getInputStats tracks pollEventsCalls, sharedRingPopped, eventsDelivered, and queuedEvents", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const disp = createDisplayImports({ memory });
  const ring = disp.sharedInputRing;
  const words = new Int32Array(ring);
  const view = new DataView(ring);
  const capacity = words[2] >>> 0;

  for (let i = 0; i < 3; i++) {
    const tail = Atomics.load(words, 1) >>> 0;
    const off = 16 + ((tail % capacity) >>> 0) * 32;
    view.setUint32(off + 0, WasmDispEventType.KEY_DOWN, true);
    view.setInt32(off + 8, 30 + i, true);
    Atomics.store(words, 1, ((tail + 1) >>> 0) | 0);
  }

  const guestRingPtr = 4096;
  const guestView = new DataView(memory.buffer, guestRingPtr);
  guestView.setUint32(8, 64, true);

  assert.equal(disp.imports.wasm_display.poll_events(0, BigInt(guestRingPtr), 2), 2);
  assert.deepEqual(disp.getInputStats(), {
    pollEventsCalls: 1,
    sharedRingPopped: 3,
    eventsDelivered: 2,
    queuedEvents: 1,
  });

  assert.equal(disp.imports.wasm_display.poll_events(0, BigInt(guestRingPtr), 64), 1);
  assert.deepEqual(disp.getInputStats(), {
    pollEventsCalls: 2,
    sharedRingPopped: 3,
    eventsDelivered: 3,
    queuedEvents: 0,
  });
  disp.retire();
});

test("DisplayImports poll_events(0, ...) aligns FexDispEvent wire bytes for Space/KeyA/motion/button with DisplayBridgeABI", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const sharedRing = createSharedInputRing(64);
  const disp = createDisplayImports({ memory, sharedInputRing: sharedRing });
  const api = disp.imports.wasm_display;

  assert.equal(
    pushEventToSharedRing(sharedRing, {
      type: WasmDispEventType.KEY_DOWN,
      timestampMs: 101,
      keyOrButton: 57, // Space evdev
      modifiers: 1, // Shift
      x: 0,
      y: 0,
    }),
    true,
  );
  assert.equal(
    pushEventToSharedRing(sharedRing, {
      type: WasmDispEventType.MOUSE_MOTION,
      timestampMs: 102,
      keyOrButton: 0,
      modifiers: 0,
      x: 64,
      y: 128,
      dx: 4,
      dy: 8,
    }),
    true,
  );
  assert.equal(
    pushEventToSharedRing(sharedRing, {
      type: WasmDispEventType.MOUSE_BUTTON_DOWN,
      timestampMs: 103,
      keyOrButton: 1, // Left click -> BTN_LEFT (272) in WaylandBridgeRuntime
      modifiers: 2, // Ctrl
      x: 64,
      y: 128,
    }),
    true,
  );

  const guestRingPtr = 8192;
  makeRingInMemory(memory, guestRingPtr, 64);
  assert.equal(api.poll_events(0, BigInt(guestRingPtr), 64), 3);

  const view = new DataView(memory.buffer);
  assert.equal(view.getUint32(guestRingPtr + 0, true), 0); // head
  assert.equal(view.getUint32(guestRingPtr + 4, true), 3); // tail
  assert.equal(view.getUint32(guestRingPtr + 8, true), 64); // capacity

  const ev0 = readEventFromMemory(memory, guestRingPtr, 0);
  assert.deepEqual(ev0, { type: 2, timestampMs: 101, keyOrButton: 57, modifiers: 1, x: 0, y: 0, dx: 0, dy: 0 });
  const ev1 = readEventFromMemory(memory, guestRingPtr, 1);
  assert.deepEqual(ev1, { type: 4, timestampMs: 102, keyOrButton: 0, modifiers: 0, x: 64, y: 128, dx: 4, dy: 8 });
  const ev2 = readEventFromMemory(memory, guestRingPtr, 2);
  assert.deepEqual(ev2, { type: 5, timestampMs: 103, keyOrButton: 1, modifiers: 2, x: 64, y: 128, dx: 0, dy: 0 });

  disp.retire();
});

test("registerSharedInputRing and fex-browser-runner deduplicate aliased SharedArrayBuffer wrappers from postMessage", async () => {
  const { MessageChannel } = await import("node:worker_threads");
  const fs = await import("node:fs");
  const memory = new WebAssembly.Memory({ initial: 1 });
  const sharedRing = createSharedInputRing();
  const disp = createDisplayImports({ memory, sharedInputRing: sharedRing });
  const api = disp.imports.wasm_display;

  const cloneViaMessageChannel = (sab) =>
    new Promise((resolve) => {
      const ch = new MessageChannel();
      ch.port2.once("message", (msg) => {
        ch.port1.close();
        ch.port2.close();
        resolve(msg);
      });
      ch.port1.postMessage(sab);
    });

  const ringA = await cloneViaMessageChannel(sharedRing);
  const ringB = await cloneViaMessageChannel(sharedRing);
  const ringC = await cloneViaMessageChannel(sharedRing);
  assert.notEqual(ringA, ringB);
  assert.notEqual(ringB, ringC);

  const ringSet = new Set();
  const tagMap = new Map();
  assert.equal(registerSharedInputRing(ringSet, ringA, tagMap), true);
  assert.equal(registerSharedInputRing(ringSet, ringB, tagMap), false);
  assert.equal(registerSharedInputRing(ringSet, ringC, tagMap), false);
  assert.equal(ringSet.size, 1);

  const otherRing = createSharedInputRing();
  assert.equal(registerSharedInputRing(ringSet, otherRing, tagMap), true);
  assert.equal(ringSet.size, 2);

  for (const r of ringSet) {
    assert.equal(
      pushEventToSharedRing(r, {
        type: WasmDispEventType.KEY_DOWN,
        timestampMs: 200,
        keyOrButton: 30,
        modifiers: 0,
      }),
      true,
    );
  }

  const guestRingPtr = 8192;
  makeRingInMemory(memory, guestRingPtr, 64);
  assert.equal(api.poll_events(0, BigInt(guestRingPtr), 64), 1);

  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /registerSharedInputRing:\s*registerSharedInputRingFn/);
  assert.match(runnerHtml, /pushEventToSharedRing:\s*pushEventToSharedRingFn/);
  assert.match(
    runnerHtml,
    /const registerInputRing = \(ring\) => \{\s*return registerSharedInputRingFn\?\.\(activeInputRings, ring, activeInputRingTags\) \?\? false;/,
  );
  assert.match(runnerHtml, /msg\.type === "display_init"[\s\S]{0,120}?registerInputRing\(msg\.sharedInputRing\)/);
  assert.match(runnerHtml, /msg\.type === "disp_surface_create"[\s\S]{0,600}?registerInputRing\(msg\.sharedInputRing\)/);
  assert.match(runnerHtml, /msg\.type === "gpu_backend_info"[\s\S]{0,120}?registerInputRing\(msg\.sharedInputRing\)/);
  assert.match(runnerHtml, /activeInputRings\.clear\(\);\s*activeInputRingTags\.clear\(\);/);
  const runnerPush = runnerHtml.match(/function pushToSharedRing\(event\) \{([\s\S]*?)\n  \}\n\n  function emitInputEvent/);
  assert.ok(runnerPush, "runner shared-ring push function exists");
  assert.match(runnerPush[1], /pushEventToSharedRingFn\(ring, ringEvent\)/);
  assert.match(runnerPush[1], /if\s*\(pushEventToSharedRingFn\(ring, ringEvent\)\)\s*window\.__fexInputPushCount\+\+/);
  assert.doesNotMatch(runnerPush[1], /new\s+(?:Int32Array|DataView)\s*\(/);

  disp.retire();
});


test("DisplayImports poll_events allocates single DataView per ring and clipboard_get caches encoded UTF-8 bytes", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;

  const guestRingPtr = 8192;
  makeRingInMemory(memory, guestRingPtr, 64);

  const OrigDataView = globalThis.DataView;
  let dataViewAllocs = 0;
  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dataViewAllocs += 1;
      super(...args);
    }
  };
  try {
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 64), 0);
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 64), 0);
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 64), 0);
  } finally {
    globalThis.DataView = OrigDataView;
  }
  assert.equal(dataViewAllocs, 1);

  const textBytes = new TextEncoder().encode("hello-clipboard");
  new Uint8Array(memory.buffer, 1024, textBytes.byteLength).set(textBytes);
  assert.equal(api.clipboard_set(1024n, textBytes.byteLength), 0);

  // Repeated clipboard_get(0) + clipboard_get(buf) for unchanged clipboard text
  assert.equal(api.clipboard_get(2048n, 0), textBytes.byteLength);
  assert.equal(api.clipboard_get(2048n, 64), textBytes.byteLength);
  assert.equal(
    new TextDecoder().decode(new Uint8Array(memory.buffer, 2048, textBytes.byteLength)),
    "hello-clipboard",
  );

  disp.retire();
});

test("DisplayImports poll_events drains sharedInputRing directly into guest ring without intermediate eventQueue allocations", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const sharedInputRing = createSharedInputRing(8);
  const disp = createDisplayImports({ memory, sharedInputRing });
  const api = disp.imports.wasm_display;

  const guestRingPtr = 8192;
  makeRingInMemory(memory, guestRingPtr, 16);

  // Push 5 events into sharedInputRing
  for (let i = 0; i < 5; i++) {
    assert.equal(
      pushEventToSharedRing(sharedInputRing, {
        type: WasmDispEventType.KEY_DOWN,
        timestampMs: 100 + i,
        keyOrButton: 30 + i,
        modifiers: 1,
        x: i * 10,
        y: i * 20,
        dx: 1,
        dy: -1,
      }),
      true,
    );
  }

  // Intercept Array.prototype.push and splice to verify direct Int32Array->Int32Array drain
  const origPush = Array.prototype.push;
  const origSplice = Array.prototype.splice;
  let arrayOps = 0;
  Array.prototype.push = function (...args) {
    arrayOps++;
    return origPush.apply(this, args);
  };
  Array.prototype.splice = function (...args) {
    arrayOps++;
    return origSplice.apply(this, args);
  };
  try {
    // Direct drain when all 5 events fit in maxEvents = 16 -> 0 Array.push/splice calls
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 16), 5);
    const dv1 = new DataView(memory.buffer, guestRingPtr);
    assert.equal(dv1.getUint32(4, true), 5); // tail = 5
    assert.equal(dv1.getUint32(16 + 4, true), 100);
    assert.equal(dv1.getInt32(16 + 4 * 32 + 8, true), 34);
    assert.equal(arrayOps, 0);
  } finally {
    Array.prototype.push = origPush;
    Array.prototype.splice = origSplice;
  }

  const stats = disp.getInputStats();
  assert.equal(stats.sharedRingPopped, 5);
  assert.equal(stats.eventsDelivered, 5);
  assert.equal(stats.queuedEvents, 0);

  disp.retire();
});

test("DisplayImports clipboard_set (SAB) and full clipboard_get avoid redundant subarray allocations across memory.grow", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;

  const text = "hello-clipboard-w211b";
  const encoded = new TextEncoder().encode(text);
  new Uint8Array(memory.buffer).set(encoded, 4096);

  const origSubarray = Uint8Array.prototype.subarray;
  let redundantSubarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    if (
      this.buffer === memory.buffer ||
      (this.byteLength === encoded.byteLength &&
        this.buffer.byteLength === encoded.byteLength &&
        args[0] === 0 &&
        args[1] === encoded.byteLength)
    ) {
      redundantSubarrayCalls += 1;
    }
    return origSubarray.apply(this, args);
  };

  try {
    assert.equal(api.clipboard_set(4096n, encoded.byteLength), 0);
    // Grow memory before clipboard_get to verify ensureMemU8 refreshes on SAB growth
    memory.grow(1);
    const outPtr = 65536;
    assert.equal(api.clipboard_get(BigInt(outPtr), 64), encoded.byteLength);
    assert.equal(redundantSubarrayCalls, 0);
    assert.equal(
      new TextDecoder().decode(new Uint8Array(memory.buffer).slice(outPtr, outPtr + encoded.byteLength)),
      text,
    );
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
  }

  disp.retire();
});

test("DisplayImports poll_events clears full eventQueue without Array.prototype.splice allocations", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;
  const guestRingPtr = 4096;
  makeRingInMemory(memory, guestRingPtr, 16);

  for (let i = 0; i < 4; i++) {
    assert.equal(disp.pushEvent({ type: WasmDispEventType.KEY_DOWN, keyOrButton: 10 + i }), true);
  }

  const origSplice = Array.prototype.splice;
  let spliceCalls = 0;
  Array.prototype.splice = function (...args) {
    spliceCalls += 1;
    return origSplice.apply(this, args);
  };
  try {
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 16), 4);
    assert.equal(spliceCalls, 0);
    assert.equal(disp.getInputStats().queuedEvents, 0);
    assert.equal(disp.getInputStats().eventsDelivered, 4);
  } finally {
    Array.prototype.splice = origSplice;
  }

  disp.retire();
});

test("DisplayImports poll_events partial drain compacts eventQueue without splice and surface destroy invalidates stale handle", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;
  const guestRingPtr = 4096;
  makeRingInMemory(memory, guestRingPtr, 16);

  // Create surface 1, then destroy it and verify stale handle is rejected everywhere
  const h1 = api.surface_create(64, 64, WasmDispPixelFormat.ARGB8888, 16384n, 64 * 4);
  assert.ok(h1 > 0);
  assert.equal(api.surface_destroy(h1), 0);
  assert.equal(api.surface_destroy(h1), -9); // -EBADF
  assert.equal(api.surface_present(h1, 0, 0, 64, 64, 0), -9); // -EBADF
  assert.equal(api.poll_events(h1, BigInt(guestRingPtr), 4), -9); // -EBADF

  // Recreate at new dimensions (resize flow)
  const h2 = api.surface_create(128, 96, WasmDispPixelFormat.ARGB8888, 16384n, 128 * 4);
  assert.ok(h2 > h1);
  assert.equal(api.surface_present(h2, 0, 0, 128, 96, 0), 0);

  for (let i = 0; i < 6; i++) {
    assert.equal(disp.pushEvent({ type: WasmDispEventType.KEY_DOWN, keyOrButton: 50 + i }), true);
  }

  const origSplice = Array.prototype.splice;
  let spliceCalls = 0;
  Array.prototype.splice = function (...args) {
    spliceCalls += 1;
    return origSplice.apply(this, args);
  };
  try {
    // Partial drain: 2 of 6
    assert.equal(api.poll_events(h2, BigInt(guestRingPtr), 2), 2);
    const dv = new DataView(memory.buffer, guestRingPtr);
    assert.equal(dv.getInt32(16 + 8, true), 50);
    assert.equal(dv.getInt32(16 + 32 + 8, true), 51);
    assert.equal(disp.getInputStats().queuedEvents, 4);

    // Remaining drain: 4 of 4
    assert.equal(api.poll_events(h2, BigInt(guestRingPtr), 8), 4);
    assert.equal(dv.getInt32(16 + 8, true), 52);
    assert.equal(dv.getInt32(16 + 3 * 32 + 8, true), 55);
    assert.equal(disp.getInputStats().queuedEvents, 0);
    assert.equal(spliceCalls, 0);
  } finally {
    Array.prototype.splice = origSplice;
  }

  disp.retire();
});

test("DisplayImports empty poll_events fast path performs zero Array allocations and skips redundant memory refreshes", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const disp = createDisplayImports({ memory });
  const api = disp.imports.wasm_display;
  const guestRingPtr = 4096;
  makeRingInMemory(memory, guestRingPtr, 16);

  // Warm the cached ring views
  assert.equal(api.poll_events(0, BigInt(guestRingPtr), 16), 0);

  const origPush = Array.prototype.push;
  const origSplice = Array.prototype.splice;
  let arrayOps = 0;
  Array.prototype.push = function (...args) {
    arrayOps += 1;
    return origPush.apply(this, args);
  };
  Array.prototype.splice = function (...args) {
    arrayOps += 1;
    return origSplice.apply(this, args);
  };
  try {
    for (let i = 0; i < 20; i += 1) {
      assert.equal(api.poll_events(0, BigInt(guestRingPtr), 16), 0);
    }
    assert.equal(api.poll_events(0, BigInt(guestRingPtr), 0), 0);
    assert.equal(arrayOps, 0);
  } finally {
    Array.prototype.push = origPush;
    Array.prototype.splice = origSplice;
  }

  // Grow memory and verify poll_events refreshes and delivers events at new ring
  memory.grow(1);
  const newRingPtr = 65536;
  makeRingInMemory(memory, newRingPtr, 16);
  assert.equal(disp.pushEvent({ type: WasmDispEventType.KEY_DOWN, keyOrButton: 77 }), true);
  assert.equal(api.poll_events(0, BigInt(newRingPtr), 16), 1);
  assert.equal(new DataView(memory.buffer, newRingPtr).getInt32(16 + 8, true), 77);

  disp.retire();
});

test("DisplayImports guards null events in pushEventToSharedRing/pushEvent and caps sharedInputRing pop to maxQueuedEvents room", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const sharedRing = createSharedInputRing(16);
  assert.equal(pushEventToSharedRing(sharedRing, null), false);
  assert.equal(pushEventToSharedRing(sharedRing, "bad"), false);

  const disp = createDisplayImports({ memory, sharedInputRing: sharedRing, maxQueuedEvents: 4 });
  assert.equal(disp.pushEvent(null), false);
  assert.equal(disp.pushEvent({ type: WasmDispEventType.KEY_DOWN, keyOrButton: 1 }), true);
  assert.equal(disp.pushEvent({ type: WasmDispEventType.KEY_DOWN, keyOrButton: 2 }), true);

  for (let k = 3; k <= 6; k++) {
    assert.equal(pushEventToSharedRing(sharedRing, { type: WasmDispEventType.KEY_DOWN, keyOrButton: k }), true);
  }

  const guestRingPtr = 4096;
  makeRingInMemory(memory, guestRingPtr, 16);
  // First poll: 2 already in eventQueue + room=2 popped from sharedInputRing = 4 total; deliver limit=3 -> 1 remains queued
  assert.equal(disp.imports.wasm_display.poll_events(0, BigInt(guestRingPtr), 3), 3);
  assert.equal(disp.getInputStats().sharedRingPopped, 2);
  assert.equal(disp.getInputStats().queuedEvents, 1);

  // Second poll: 1 in eventQueue + remaining 2 from sharedInputRing -> 3 delivered
  assert.equal(disp.imports.wasm_display.poll_events(0, BigInt(guestRingPtr), 16), 3);
  assert.equal(disp.getInputStats().sharedRingPopped, 4);
  assert.equal(disp.getInputStats().eventsDelivered, 6);
  assert.equal(disp.getInputStats().queuedEvents, 0);

  disp.retire();
});

test("DisplayImports guards 4GiB/NaN wraparound in clipboard, surface_present, and writeSurfaceRgba and supports Uint32Array in writeSurfaceRgba", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 });
  const presents = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presents.push(ev),
  });
  const api = disp.imports.wasm_display;
  const h = api.surface_create(4, 4, WasmDispPixelFormat.ABGR8888, 4096n, 16);
  assert.ok(h > 0);

  // clipboard_set / clipboard_get reject NaN and >2GiB wraparound
  assert.equal(api.clipboard_set(1024n, 0x100000004), -22);
  assert.equal(api.clipboard_set(1024n, Number.NaN), -22);
  assert.equal(api.clipboard_get(2048n, 0x100000004), -22);
  assert.equal(api.clipboard_get(2048n, Number.NaN), -22);

  // surface_present rejects 4GiB-wrapping and NaN coords/dims
  assert.equal(api.surface_present(h, 0, 0, 0x100000000, 0x100000000, 0), -22);
  assert.equal(api.surface_present(h, Number.NaN, 0, 2, 2, 0), -22);
  assert.equal(presents.length, 0);

  // writeSurfaceRgba rejects NaN/4GiB-wrapping coords and non-TypedArray input
  assert.equal(disp.writeSurfaceRgba(h, new Uint8Array(16), Number.NaN, 0, 2, 2), -22);
  assert.equal(disp.writeSurfaceRgba(h, new Uint8Array(16), 0, 0, 0x100000001, 2), -22);
  assert.equal(disp.writeSurfaceRgba(h, [1, 2, 3, 4], 0, 0, 1, 1), -22);

  // writeSurfaceRgba accepts Uint32Array on ABGR8888 without element-vs-byte indexing bugs
  const u32 = new Uint32Array([0x44332211, 0x88776655]);
  assert.equal(disp.writeSurfaceRgba(h, u32, 0, 0, 2, 1), 0);
  const memBytes = new Uint8Array(memory.buffer, 4096, 8);
  assert.deepEqual(Array.from(memBytes), [0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88]);

  // Full-width ABGR8888 writeSurfaceRgba fast-path works for both exact-length and oversized Uint8Array
  const exactFull = new Uint8Array(4 * 4 * 4);
  exactFull.fill(0x5a);
  assert.equal(disp.writeSurfaceRgba(h, exactFull, 0, 0, 4, 4), 0);
  assert.equal(new Uint8Array(memory.buffer, 4096, 64)[63], 0x5a);

  const oversized = new Uint8Array(4 * 4 * 4 + 16);
  oversized.fill(0x7c, 0, 64);
  assert.equal(disp.writeSurfaceRgba(h, oversized, 0, 0, 4, 4), 0);
  assert.equal(new Uint8Array(memory.buffer, 4096, 64)[63], 0x7c);

  disp.retire();
  assert.equal(disp.getSurface(h), undefined);
});
