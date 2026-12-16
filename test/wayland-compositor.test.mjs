// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import test from "node:test";

import {
  DOM_CODE_TO_EVDEV,
  WL_SHM_FORMAT_ABGR8888,
  WL_SHM_FORMAT_ARGB8888,
  attachDisplayInput,
  createWaylandCompositor,
} from "@wasys-dev/web-devices/wayland/wayland-compositor.js";
import { createGpuDisplayPresenter } from "@wasys-dev/web-devices/display/gpu-display-presenter.js";
import { createDisplayImports } from "@wasys-dev/web-devices/display/display-imports.js";

function fnv1a(bytes) {
  let h = 0x811c9dc5;
  for (let i = 0; i < bytes.length; i++) {
    h ^= bytes[i];
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h;
}

test("wl_shm pool mmap/attach/damage/commit presents exact pixel checksum via wasm_display", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const presented = [];
  const surfaces = new Map();
  let nextHandle = 1;

  const mockDisplay = {
    surface_create(width, height, format, shmPtr, stride) {
      const handle = nextHandle++;
      surfaces.set(handle, { width, height, format, shmAddr: Number(shmPtr), stride });
      return handle;
    },
    surface_destroy(handle) {
      surfaces.delete(handle);
      return 0;
    },
    surface_present(handle, x, y, w, h) {
      const s = surfaces.get(handle);
      const src = new Uint8Array(memory.buffer, s.shmAddr, s.stride * s.height);
      const out = new Uint8Array(w * h * 4);
      for (let row = 0; row < h; row++) {
        const start = (y + row) * s.stride + x * 4;
        out.set(src.subarray(start, start + w * 4), row * w * 4);
      }
      presented.push({ handle, x, y, w, h, hash: fnv1a(out) });
      return 0;
    },
  };

  const compositor = createWaylandCompositor({ memory, display: mockDisplay });
  const poolOffset = 1024;
  const width = 4;
  const height = 4;
  const stride = width * 4;
  const poolId = compositor.createShmPool(BigInt(poolOffset), stride * height * 2);
  const bufId = compositor.createShmBuffer(poolId, 0, width, height, stride, WL_SHM_FORMAT_ABGR8888);

  const mem = new Uint8Array(memory.buffer);
  for (let i = 0; i < width * height * 4; i++) mem[poolOffset + i] = (i * 13 + 7) & 0xff;
  const expectedFullHash = fnv1a(mem.subarray(poolOffset, poolOffset + stride * height));

  const surfId = compositor.createSurface();
  let frameFired = false;
  compositor.attach(surfId, bufId, 0, 0);
  compositor.frame(surfId, () => {
    frameFired = true;
  });
  compositor.commit(surfId);

  assert.equal(frameFired, true);
  assert.equal(presented.length, 1);
  assert.equal(presented[0].hash, expectedFullHash);

  // Dirty-rect damage (1, 1, 2, 2)
  mem[poolOffset + 1 * stride + 1 * 4] = 0xfe;
  compositor.attach(surfId, bufId, 0, 0);
  compositor.damage(surfId, 1, 1, 2, 2);
  compositor.commit(surfId);

  assert.equal(presented.length, 2);
  assert.deepEqual([presented[1].x, presented[1].y, presented[1].w, presented[1].h], [1, 1, 2, 2]);

  compositor.destroySurface(surfId);
  assert.equal(surfaces.size, 0);
});

test("xdg_toplevel configure/ack/resize and wl_seat keyboard/pointer dispatch", () => {
  const configures = [];
  const closes = [];
  const keys = [];
  const pointers = [];
  const gpuPresents = [];

  const compositor = createWaylandCompositor({
    onXdgConfigure: (ev) => configures.push(ev),
    onXdgClose: (ev) => closes.push(ev),
    onKeyboardEvent: (ev) => keys.push(ev),
    onPointerEvent: (ev) => pointers.push(ev),
    onGpuPresent: (ev) => gpuPresents.push(ev),
  });

  const surfId = compositor.createSurface();
  const xdgId = compositor.getXdgSurface(surfId);
  const toplevelId = compositor.getToplevel(xdgId);
  compositor.setTitle(toplevelId, "FEX Wayland Test");

  const cfg = compositor.configureToplevel(toplevelId, 1280, 720, ["activated"]);
  assert.equal(configures.length, 1);
  assert.equal(cfg.width, 1280);
  compositor.ackConfigure(xdgId, cfg.serial);

  compositor.setKeyboardFocus(surfId);
  compositor.setPointerFocus(surfId);

  // Dispatch FexDispEvent-shaped keyboard, pointer, resize, and quit events
  compositor.dispatchInputEvent({ type: 2, timestampMs: 10, keyOrButton: 65, modifiers: 1 });
  compositor.dispatchInputEvent({ type: 4, timestampMs: 11, x: 100, y: 200 });
  compositor.dispatchInputEvent({ type: 5, timestampMs: 12, keyOrButton: 1, x: 100, y: 200 });
  compositor.dispatchInputEvent({ type: 8, timestampMs: 13, x: 800, y: 600 });
  compositor.dispatchInputEvent({ type: 1, timestampMs: 14 });

  assert.equal(keys.length, 1);
  assert.equal(keys[0].key, 65);
  assert.equal(keys[0].state, 1);
  assert.equal(pointers.length, 4);
  assert.equal(pointers[0].kind, "motion");
  assert.equal(pointers[1].kind, "frame");
  assert.equal(pointers[2].kind, "button");
  assert.equal(pointers[3].kind, "frame");
  assert.equal(configures.length, 2);
  assert.equal(configures[1].width, 800);
  assert.equal(closes.length, 1);

  // GPU surface handoff
  compositor.attachGpuSurface(surfId, { gpuCtxHandle: 7, dispHandle: 1, width: 800, height: 600 });
  compositor.damage(surfId, 10, 20, 100, 50);
  compositor.commit(surfId);
  assert.equal(gpuPresents.length, 1);
  assert.equal(gpuPresents[0].gpuCtxHandle, 7);
  assert.deepEqual(gpuPresents[0].damage, { x: 10, y: 20, width: 100, height: 50 });
});

test("WaylandCompositor handles subsurfaces, clipboard selection, and multi-window titles", () => {
  const titles = [];
  const clipEvents = [];
  const compositor = createWaylandCompositor({
    onTitleChange: (ev) => titles.push(ev),
    onClipboardChange: (ev) => clipEvents.push(ev),
  });

  const w1 = compositor.createSurface();
  const w2 = compositor.createSurface();
  const childA = compositor.createSurface();
  const childB = compositor.createSurface();

  const xdg1 = compositor.getXdgSurface(w1);
  const tl1 = compositor.getToplevel(xdg1);
  const xdg2 = compositor.getXdgSurface(w2);
  const tl2 = compositor.getToplevel(xdg2);
  compositor.setTitle(tl1, "Main Window");
  compositor.setTitle(tl2, "Tool Palette");
  assert.equal(titles.length, 2);
  assert.equal(titles[1].title, "Tool Palette");

  const subA = compositor.getSubsurface(childA, w1);
  const subB = compositor.getSubsurface(childB, w1);
  compositor.subsurfaceSetPosition(subA, 12, 24);
  compositor.subsurfaceSetDesync(subA);
  compositor.subsurfacePlaceBelow(subB, childA);
  assert.deepEqual(compositor.surfaces.get(w1).subsurfaces, [subB, subA]);
  compositor.subsurfacePlaceAbove(subB, childA);
  assert.deepEqual(compositor.surfaces.get(w1).subsurfaces, [subA, subB]);
  compositor.destroySubsurface(subB);
  assert.deepEqual(compositor.surfaces.get(w1).subsurfaces, [subA]);

  const src = compositor.createDataSource();
  compositor.dataSourceOffer(src, "text/plain;charset=utf-8");
  compositor.dataSourceSetContent(src, "text/plain;charset=utf-8", "hello-wayland-clip");
  compositor.setSelection(src, 99);
  assert.equal(clipEvents.length, 1);
  assert.equal(clipEvents[0].text, "hello-wayland-clip");
  assert.equal(compositor.readClipboard(), "hello-wayland-clip");
  compositor.destroyDataSource(src);

  const popupCfgs = [];
  const popupDones = [];
  const c2 = createWaylandCompositor({
    onPopupConfigure: (e) => popupCfgs.push(e),
    onPopupDone: (e) => popupDones.push(e),
  });
  const parentSurf = c2.createSurface();
  const parentXdg = c2.getXdgSurface(parentSurf);
  const popupSurf = c2.createSurface();
  const popupXdg = c2.getXdgSurface(popupSurf);
  const pos = c2.createPositioner();
  c2.positionerSetSize(pos, 200, 120);
  c2.positionerSetAnchorRect(pos, 10, 20, 40, 24);
  c2.positionerSetAnchor(pos, 1);
  c2.positionerSetGravity(pos, 2);
  c2.positionerSetOffset(pos, 4, 6);
  const popup = c2.getPopup(popupXdg, parentXdg, pos);
  assert.equal(c2.popups.get(popup).x, 14);
  assert.equal(c2.popups.get(popup).y, 26);
  assert.equal(c2.popups.get(popup).width, 200);
  c2.configurePopup(popup, 14, 26, 200, 120);
  assert.equal(popupCfgs.length, 1);
  c2.dismissPopup(popup);
  assert.equal(popupDones.length, 1);
  c2.destroyPositioner(pos);
});

test("WaylandCompositor auto-focuses first xdg_toplevel commit with wl_keyboard.enter, delivers KeyA, and handles null-buffer commits", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const keyEvents = [];
  const compositor = createWaylandCompositor({
    memory,
    onKeyboardEvent: (ev) => keyEvents.push(ev),
  });

  const pool = compositor.createShmPool(0n, 4096);
  const buf = compositor.createShmBuffer(pool, 0, 8, 8, 32, WL_SHM_FORMAT_ARGB8888);
  const surf = compositor.createSurface();
  const xdg = compositor.getXdgSurface(surf);
  compositor.getToplevel(xdg);

  assert.equal(compositor.seat.keyboardFocus, 0);

  // Zero-area damage + first buffer commit auto-focuses toplevel and emits wl_keyboard.enter
  compositor.attach(surf, buf);
  compositor.damage(surf, 0, 0, 0, 0);
  compositor.commit(surf);

  assert.equal(compositor.seat.keyboardFocus, surf);
  assert.equal(keyEvents.length, 1);
  assert.equal(keyEvents[0].kind, "enter");
  assert.equal(keyEvents[0].surfaceId, surf);

  // KeyA (65) reaches the auto-focused toplevel without requiring a mouse click
  compositor.dispatchInputEvent({ type: 2, timestampMs: 100, keyOrButton: 65, modifiers: 0 });
  assert.equal(keyEvents.length, 2);
  assert.equal(keyEvents[1].kind, "key");
  assert.equal(keyEvents[1].surfaceId, surf);
  assert.equal(keyEvents[1].key, 65);
  assert.equal(keyEvents[1].state, 1);

  // Detached/null-buffer commit (bufferId === 0) resets committed geometry cleanly without throwing
  compositor.attach(surf, 0);
  const detached = compositor.commit(surf);
  assert.deepEqual(detached, { surfaceId: surf, dispHandle: 0, width: 0, height: 0 });
  assert.equal(compositor.surfaces.get(surf).committed.bufferId, 0);
});

test("WaylandCompositor merges incremental damage rects without intermediate allocations and resets MRU cache on destroy", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const presents = [];
  const mockDisplay = {
    surface_create: () => 1,
    surface_destroy: () => 0,
    surface_present: (h, x, y, w, h2) => {
      presents.push([x, y, w, h2]);
      return 0;
    },
  };
  const compositor = createWaylandCompositor({ memory, display: mockDisplay });
  const pool = compositor.createShmPool(0n, 4096);
  const buf = compositor.createShmBuffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
  const surf = compositor.createSurface();

  // First commit presents full surface regardless of damage
  compositor.attach(surf, buf);
  compositor.commit(surf);
  assert.deepEqual(presents[0], [0, 0, 16, 16]);

  // Multiple damage rects + negative/overhanging + zero-area rects merge into [1, 2, 15, 10]
  compositor.attach(surf, buf);
  compositor.damage(surf, 0, 0, 0, 0);
  compositor.damage(surf, 2, 3, 4, 5);
  compositor.damage(surf, 1, 2, 20, 10);
  compositor.commit(surf);
  assert.deepEqual(presents[1], [1, 2, 15, 10]);

  // Destroy clears MRU cache so subsequent attach throws
  compositor.destroySurface(surf);
  assert.throws(() => compositor.attach(surf, buf), /unknown wl_surface/);
});

test("WaylandCompositor stress-tests subsurface ordering, seat focus handoff, and high-frequency damage/commit", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const presents = [];
  const keyEvents = [];
  const ptrEvents = [];
  const compositor = createWaylandCompositor({
    memory,
    display: {
      surface_create: () => 1,
      surface_destroy: () => 0,
      surface_present: (h, x, y, w, h2) => {
        presents.push([x, y, w, h2]);
        return 0;
      },
    },
    onKeyboardEvent: (ev) => keyEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });

  // 1. Subsurface ordering against parent and siblings
  const parent = compositor.createSurface();
  const c1 = compositor.createSurface();
  const c2 = compositor.createSurface();
  const c3 = compositor.createSurface();
  const sub1 = compositor.getSubsurface(c1, parent);
  const sub2 = compositor.getSubsurface(c2, parent);
  const sub3 = compositor.getSubsurface(c3, parent);
  compositor.subsurfaceSetPosition(sub1, 5, 10);
  compositor.subsurfaceSetDesync(sub2);
  compositor.subsurfaceSetSync(sub2);
  assert.equal(compositor.subsurfaces.get(sub2).sync, true);
  compositor.subsurfacePlaceBelow(sub3, parent);
  compositor.subsurfacePlaceAbove(sub1, parent);
  assert.deepEqual(compositor.surfaces.get(parent).subsurfaces, [sub3, sub2, sub1]);
  compositor.destroySubsurface(sub2);
  assert.deepEqual(compositor.surfaces.get(parent).subsurfaces, [sub3, sub1]);

  // 2. Seat focus handoff with active pressed keys and pointer events
  const t1 = compositor.createSurface();
  const t2 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(t1));
  compositor.getToplevel(compositor.getXdgSurface(t2));
  compositor.setKeyboardFocus(t1);
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 65, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 2, timestampMs: 2, keyOrButton: 66, modifiers: 0 });
  assert.equal(keyEvents.at(-1).surfaceId, t1);
  compositor.setKeyboardFocus(t2);
  compositor.dispatchInputEvent({ type: 2, timestampMs: 3, keyOrButton: 67, modifiers: 0 });
  assert.equal(keyEvents.at(-1).surfaceId, t2);
  assert.deepEqual(Array.from(compositor.seat.pressedKeys), [65, 66, 67]);

  compositor.setPointerFocus(t2);
  compositor.dispatchInputEvent({ type: 4, timestampMs: 4, x: 12, y: 34 });
  compositor.dispatchInputEvent({ type: 7, timestampMs: 5, dx: 0, dy: -120 });
  assert.equal(ptrEvents.at(-2).kind, "axis");
  assert.equal(ptrEvents.at(-2).dy, -120);
  assert.equal(ptrEvents.at(-1).kind, "frame");

  // Auto-focus on commit carries active pressedKeys into wl_keyboard.enter
  const pool = compositor.createShmPool(0n, 64 * 64 * 4);
  const buf = compositor.createShmBuffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);
  compositor.setKeyboardFocus(0);
  compositor.attach(t2, buf);
  compositor.commit(t2);
  const enterT2 = keyEvents.find((e) => e.kind === "enter" && e.surfaceId === t2);
  assert.ok(enterT2);
  assert.deepEqual(enterT2.keys, [65, 66, 67]);

  compositor.destroySurface(t2);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);

  // 3. High-frequency damage/commit stress (200 commits with frame callbacks)
  compositor.attach(t1, buf);
  compositor.commit(t1);
  let frameCount = 0;
  for (let i = 0; i < 200; i++) {
    compositor.attach(t1, buf);
    compositor.damage(t1, (i % 8) * 2, (i % 4) * 3, 10, 8);
    compositor.damage(t1, (i % 8) * 2 + 4, (i % 4) * 3 + 2, 12, 10);
    compositor.frame(t1, () => {
      frameCount++;
    });
    compositor.commit(t1);
  }
  assert.equal(presents.length, 202);
  assert.equal(frameCount, 200);
  assert.deepEqual(presents[2], [0, 0, 16, 12]);
  assert.deepEqual(presents[3], [2, 3, 16, 12]);
});

test("WaylandCompositor cleans up cascading surface/xdg/popup/subsurface resources, ignores invalid resize, and tears down cleanly across rounds", () => {
  const destroyedDispHandles = [];
  const configures = [];
  const display = {
    nextHandle: 1,
    surface_create() {
      return this.nextHandle++;
    },
    surface_present() {},
    surface_destroy(h) {
      destroyedDispHandles.push(h);
    },
  };
  const compositor = createWaylandCompositor({
    display,
    onXdgConfigure(ev) {
      configures.push(ev);
    },
  });

  const pool = compositor.createShmPool(0n, 128 * 128 * 4);
  const buf = compositor.createShmBuffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);

  // Round 1 window + child subsurface + popup
  const parent = compositor.createSurface();
  const parentXdg = compositor.getXdgSurface(parent);
  const parentTl = compositor.getToplevel(parentXdg);
  const child = compositor.createSurface();
  compositor.getSubsurface(child, parent);
  const popSurf = compositor.createSurface();
  const popXdg = compositor.getXdgSurface(popSurf);
  compositor.getPopup(popXdg, parentXdg, 0);

  compositor.attach(parent, buf);
  compositor.commit(parent);
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 30, modifiers: 0 });
  assert.equal(compositor.seat.keyboardFocus, parent);
  assert.equal(compositor.seat.pressedKeys.size, 1);

  // Invalid/non-positive resize events must be ignored (not wrapped via >>> 0)
  compositor.dispatchInputEvent({ type: 8, x: 0, y: 480 });
  compositor.dispatchInputEvent({ type: 8, x: -1, y: 480 });
  assert.equal(configures.length, 0);
  compositor.dispatchInputEvent({ type: 8, x: 800, y: 600 });
  assert.equal(configures.length, 1);
  assert.equal(configures[0].width, 800);
  assert.equal(configures[0].height, 600);

  // Destroying parent surface cascades to xdgSurface, toplevel, subsurface, popup, pressedKeys, and dispHandle
  compositor.destroySurface(parent);
  assert.deepEqual(destroyedDispHandles, [1]);
  assert.equal(compositor.xdgSurfaces.has(parentXdg), false);
  assert.equal(compositor.toplevels.has(parentTl), false);
  assert.equal(compositor.subsurfaces.size, 0);
  assert.equal(compositor.popups.size, 0);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pressedKeys.size, 0);

  // Round 2 window destroyed via destroyToplevel / destroyXdgSurface + full compositor.destroy()
  const s2 = compositor.createSurface();
  const x2 = compositor.getXdgSurface(s2);
  const t2 = compositor.getToplevel(x2);
  compositor.attach(s2, buf);
  compositor.commit(s2);
  compositor.destroyToplevel(t2);
  assert.equal(compositor.toplevels.size, 0);
  compositor.destroyXdgSurface(x2);
  assert.equal(compositor.xdgSurfaces.has(x2), false);
  assert.equal(compositor.xdgSurfaces.has(popXdg), true);

  compositor.destroy();
  assert.equal(compositor.surfaces.size, 0);
  assert.equal(compositor.xdgSurfaces.size, 0);
  assert.deepEqual(destroyedDispHandles, [1, 2]);
  assert.equal(compositor.clipboard.mimeTypes.length, 0);
});

test("WaylandCompositor + GpuDisplayPresenter 2-round teardown leaves zero leaked textures, listeners, or pending callbacks", () => {
  let liveTextures = 0;
  let livePrograms = 0;
  const listeners = new Map();
  const glMock = {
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
    createShader: () => ({}),
    shaderSource() {},
    compileShader() {},
    getShaderParameter: () => true,
    deleteShader() {},
    createProgram: () => {
      livePrograms += 1;
      return {};
    },
    attachShader() {},
    linkProgram() {},
    getProgramParameter: () => true,
    deleteProgram() {
      livePrograms -= 1;
    },
    getUniformLocation: () => ({}),
    createTexture: () => {
      liveTextures += 1;
      return {};
    },
    bindTexture() {},
    texParameteri() {},
    texImage2D() {},
    texSubImage2D() {},
    pixelStorei() {},
    viewport() {},
    useProgram() {},
    activeTexture() {},
    uniform1i() {},
    drawArrays() {},
    deleteTexture() {
      liveTextures -= 1;
    },
    isContextLost: () => false,
  };
  const canvas = {
    width: 64,
    height: 64,
    getContext: (kind) => (kind === "webgl2" ? glMock : null),
    addEventListener: (ev, fn) => listeners.set(ev, fn),
    removeEventListener: (ev, fn) => {
      if (listeners.get(ev) === fn) listeners.delete(ev);
    },
  };

  for (let round = 0; round < 2; round++) {
    const presenter = createGpuDisplayPresenter({ canvas });
    let nextH = 1;
    const display = {
      surface_create: (w, h) => {
        const hdl = nextH++;
        presenter.disp_surface_create(hdl, w, h);
        return hdl;
      },
      surface_present: (hdl, x, y, w, h) => presenter.disp_surface_present(hdl, x, y, w, h, new Uint8Array(w * h * 4)),
      surface_destroy: (hdl) => presenter.disp_surface_destroy(hdl),
    };
    const compositor = createWaylandCompositor({ display });
    const pool = compositor.createShmPool(0n, 64 * 64 * 4);
    const buf = compositor.createShmBuffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);
    const s = compositor.createSurface();
    let pendingCbFired = false;
    compositor.frame(s, () => {
      pendingCbFired = true;
    });
    compositor.attach(s, buf);
    compositor.commit(s);
    assert.equal(pendingCbFired, true);
    assert.equal(liveTextures, 1);

    // Queue an uncommitted frame callback and switch to GPU surface (must destroy SHM handle)
    let staleCbFired = false;
    compositor.frame(s, () => {
      staleCbFired = true;
    });
    compositor.attachGpuSurface(s, { gpuCtxHandle: 1, dispHandle: 0, width: 64, height: 64 });
    compositor.commit(s);
    assert.equal(staleCbFired, true);
    assert.equal(liveTextures, 0);

    compositor.destroy();
    presenter.destroy();
    assert.equal(liveTextures, 0);
    assert.equal(livePrograms, 0);
    assert.equal(listeners.size, 0);
  }
});

test("WaylandCompositor rejects stale seat focus, drops uncommitted callbacks on destroy, and DisplayImports.retire() survives throwing onSurfaceDestroy", () => {
  const memory = new WebAssembly.Memory({ initial: 4 });
  let destroyCalls = 0;
  let throwOnDestroy = false;
  const display = createDisplayImports({
    memory,
    onSurfaceDestroy: () => {
      destroyCalls += 1;
      if (throwOnDestroy && destroyCalls === 1) {
        throw new Error("boom in teardown listener");
      }
    },
  });

  const compositor = createWaylandCompositor({ display: display.imports.wasm_display });
  const pool = compositor.createShmPool(0n, 32 * 32 * 4);
  const buf = compositor.createShmBuffer(pool, 0, 32, 32, 32 * 4, WL_SHM_FORMAT_ARGB8888);
  const s1 = compositor.createSurface();
  const s2 = compositor.createSurface();

  let uncommittedFired = false;
  compositor.frame(s1, () => {
    uncommittedFired = true;
  });
  compositor.attach(s1, buf);
  compositor.commit(s1);
  assert.equal(uncommittedFired, true);

  let danglingFired = false;
  compositor.frame(s2, () => {
    danglingFired = true;
  });

  compositor.setKeyboardFocus(s1);
  compositor.setPointerFocus(s1);
  assert.equal(compositor.seat.keyboardFocus, s1);
  assert.equal(compositor.seat.pointerFocus, s1);

  compositor.dispatchInputEvent({ type: 4, x: 12, y: 34, modifiers: 5 });
  assert.equal(compositor.seat.pointerX, 12);
  assert.equal(compositor.seat.pointerY, 34);

  // Destroy s1 and verify stale focus assignment is rejected
  compositor.destroySurface(s1);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);
  compositor.setKeyboardFocus(s1);
  compositor.setPointerFocus(s1);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);

  // Full compositor destroy resets seat pointer coords and drops uncommitted callbacks
  compositor.destroy();
  assert.equal(danglingFired, false);
  assert.equal(compositor.seat.pointerX, 0);
  assert.equal(compositor.seat.pointerY, 0);
  assert.equal(compositor.seat.modifiers, 0);

  // DisplayImports.retire() must clean up all surfaces even if onSurfaceDestroy throws
  const h1 = display.imports.wasm_display.surface_create(8, 8, 1, 0n, 32);
  const h2 = display.imports.wasm_display.surface_create(8, 8, 1, 0n, 32);
  assert.equal(h1 > 0 && h2 > 0, true);
  destroyCalls = 0;
  throwOnDestroy = true;
  display.retire();
  display.retire();
  assert.equal(destroyCalls, 2);
  assert.equal(display.getSurface(h1), undefined);
  assert.equal(display.getSurface(h2), undefined);
  assert.equal(display.pushEvent({ type: 1 }), false);
});

test("WaylandCompositor clamps negative configure sizes, rejects cyclic subsurfaces/self-popups, and supports idempotent double-destroy", () => {
  const configures = [];
  const compositor = createWaylandCompositor({
    onXdgConfigure: (ev) => configures.push(ev),
  });

  const s1 = compositor.createSurface();
  const s2 = compositor.createSurface();
  const x1 = compositor.getXdgSurface(s1);
  const x2 = compositor.getXdgSurface(s2);
  const tl1 = compositor.getToplevel(x1);

  // 1. Negative configure sizes clamp to 0 instead of wrapping via >>> 0; 0x0 stays 0x0
  const evNeg = compositor.configureToplevel(tl1, -100, -50);
  assert.equal(evNeg.width, 0);
  assert.equal(evNeg.height, 0);
  const evZero = compositor.configureToplevel(tl1, 0, 0);
  assert.equal(evZero.width, 0);
  assert.equal(evZero.height, 0);

  const pos = compositor.createPositioner();
  compositor.positionerSetSize(pos, -10, -20);
  assert.throws(() => compositor.getPopup(x2, x2, pos), /self-parenting/);
  const pop = compositor.getPopup(x2, x1, pos);
  const popCfg = compositor.configurePopup(pop, 0, 0, -5, -8);
  assert.equal(popCfg.width, 0);
  assert.equal(popCfg.height, 0);

  // 2. Subsurface rejects self-parenting, duplicate child role, and ancestor cycles
  const s3 = compositor.createSurface();
  const s4 = compositor.createSurface();
  assert.throws(() => compositor.getSubsurface(s3, s3), /cyclic subsurface/);
  const sub1 = compositor.getSubsurface(s3, s1);
  const sub2 = compositor.getSubsurface(s4, s3);
  assert.throws(() => compositor.getSubsurface(s3, s4), /already has wl_subsurface/);
  assert.throws(() => compositor.getSubsurface(s1, s4), /cyclic subsurface/);

  // 3. Double-destroy is idempotent across all object types
  compositor.destroySubsurface(sub2);
  compositor.destroySubsurface(sub2);
  compositor.destroySubsurface(sub1);
  compositor.destroyPopup(pop);
  compositor.destroyPopup(pop);
  compositor.destroyToplevel(tl1);
  compositor.destroyToplevel(tl1);
  compositor.destroyXdgSurface(x1);
  compositor.destroyXdgSurface(x1);
  compositor.destroySurface(s1);
  compositor.destroySurface(s1);
  compositor.destroy();
  compositor.destroy();
  assert.equal(compositor.surfaces.size, 0);
});

test("attachDisplayInput wires DOM key/mouse events on #fex-display to WaylandCompositor wl_keyboard/wl_pointer with auto-enter and coordinate scaling", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const kbdEvents = [];
  const ptrEvents = [];
  const ringEvents = [];
  const compositor = createWaylandCompositor({
    memory,
    display: {
      surface_create: () => 1,
      surface_present: () => 0,
      surface_destroy: () => 0,
    },
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });

  // Create + commit a toplevel surface so keyboardFocus and pointerFocus auto-enter
  const sid = compositor.createSurface();
  const xdg = compositor.getXdgSurface(sid);
  compositor.getToplevel(xdg);
  const pool = compositor.createShmPool(0n, 4096);
  const buf = compositor.createShmBuffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
  compositor.attach(sid, buf, 0, 0);
  compositor.commit(sid);

  const canvasListeners = new Map();
  const winListeners = new Map();
  let focused = false;
  const mockCanvas = {
    width: 256,
    height: 256,
    getBoundingClientRect: () => ({ left: 10, top: 20, width: 512, height: 512 }),
    focus: () => { focused = true; },
    addEventListener: (t, fn) => canvasListeners.set(t, fn),
    removeEventListener: (t) => canvasListeners.delete(t),
  };
  const mockWindow = {
    addEventListener: (t, fn) => winListeners.set(t, fn),
    removeEventListener: (t) => winListeners.delete(t),
  };

  const bridge = attachDisplayInput(mockCanvas, {
    compositor,
    windowTarget: mockWindow,
    pushToRing: (ev) => ringEvents.push(ev),
  });

  // Mouse move at (10+128, 20+256) in 512x512 CSS -> (64, 128) in 256x256 canvas
  canvasListeners.get("mousemove")({ clientX: 138, clientY: 276, movementX: 4, movementY: 8 });
  canvasListeners.get("mousedown")({ clientX: 138, clientY: 276, button: 0 });
  canvasListeners.get("mouseup")({ clientX: 138, clientY: 276, button: 0 });
  winListeners.get("keydown")({ code: "KeyA", shiftKey: true });
  winListeners.get("keyup")({ code: "KeyA", shiftKey: false });

  assert.equal(focused, true);
  assert.equal(ringEvents.length, 5);
  assert.deepEqual(
    ptrEvents.filter((e) => e.kind !== "frame").map((e) => [e.kind, e.surfaceId, e.x, e.y]),
    [
      ["enter", sid, 0, 0],
      ["motion", sid, 64, 128],
      ["button", sid, 64, 128],
      ["button", sid, 64, 128],
    ],
  );
  assert.deepEqual(
    kbdEvents.map((e) => [e.kind, e.surfaceId, e.key, e.state]),
    [
      ["enter", sid, undefined, undefined],
      ["key", sid, 30, 1],
      ["key", sid, 30, 0],
    ],
  );

  bridge.detach();
  assert.equal(canvasListeners.size, 0);
  assert.equal(winListeners.size, 0);
  compositor.destroy();
});

test("WaylandCompositor auto-enters foreground xdg_toplevel on first key or pointer event when unfocused", () => {
  const kbdEvents = [];
  const ptrEvents = [];
  const compositor = createWaylandCompositor({
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });

  const sid1 = compositor.createSurface();
  const xdg1 = compositor.getXdgSurface(sid1);
  compositor.getToplevel(xdg1);

  const sid2 = compositor.createSurface();
  const xdg2 = compositor.getXdgSurface(sid2);
  compositor.getToplevel(xdg2);

  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);

  // Keyboard press before clicking canvas auto-enters foreground xdg_toplevel (sid2)
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 30, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 3, timestampMs: 2, keyOrButton: 30, modifiers: 0 });
  assert.equal(compositor.seat.keyboardFocus, sid2);
  assert.deepEqual(
    kbdEvents.map((e) => [e.kind, e.surfaceId, e.key, e.state]),
    [
      ["enter", sid2, undefined, undefined],
      ["key", sid2, 30, 1],
      ["key", sid2, 30, 0],
    ],
  );

  // Pointer motion/button before pointer_enter auto-enters foreground xdg_toplevel (sid2)
  compositor.dispatchInputEvent({ type: 4, timestampMs: 3, x: 42, y: 84 });
  compositor.dispatchInputEvent({ type: 5, timestampMs: 4, keyOrButton: 1, x: 42, y: 84 });
  assert.equal(compositor.seat.pointerFocus, sid2);
  assert.deepEqual(
    ptrEvents.filter((e) => e.kind !== "frame").map((e) => [e.kind, e.surfaceId, e.x, e.y]),
    [
      ["enter", sid2, 42, 84],
      ["motion", sid2, 42, 84],
      ["button", sid2, 42, 84],
    ],
  );

  compositor.destroy();
});

test("DOM_CODE_TO_EVDEV, attachDisplayInput, and fex-browser-runner map Space/Escape/Enter/Arrows/WASD and scaled multi-window mouse coords", () => {
  const expectedCodes = {
    Space: 57,
    Escape: 1,
    Enter: 28,
    ArrowUp: 103,
    ArrowLeft: 105,
    ArrowRight: 106,
    ArrowDown: 108,
    KeyW: 17,
    KeyA: 30,
    KeyS: 31,
    KeyD: 32,
  };
  for (const [code, evdev] of Object.entries(expectedCodes)) {
    assert.equal(DOM_CODE_TO_EVDEV[code], evdev, `DOM_CODE_TO_EVDEV.${code}`);
  }

  const runnerHtml = fs.readFileSync(
    new URL("./fex-browser-runner.html", import.meta.url),
    "utf8",
  );
  for (const [code, evdev] of Object.entries(expectedCodes)) {
    assert.match(runnerHtml, new RegExp(`\\b${code}:\\s*${evdev}\\b`));
  }
  assert.match(runnerHtml, /attachCanvasInputListeners\(\s*multiWinContainer,/);

  const kbdEvents = [];
  const ptrEvents = [];
  const ringEvents = [];
  const compositor = createWaylandCompositor({
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });
  const sid = compositor.createSurface();
  const xdg = compositor.getXdgSurface(sid);
  compositor.getToplevel(xdg);

  const canvasListeners = new Map();
  const winListeners = new Map();
  const mockCanvas = {
    width: 256,
    height: 256,
    // Simulate a second multi-window canvas at (300, 80) scaled down to 128x128 CSS px
    getBoundingClientRect: () => ({ left: 300, top: 80, width: 128, height: 128 }),
    focus: () => {},
    addEventListener: (t, fn) => canvasListeners.set(t, fn),
    removeEventListener: (t) => canvasListeners.delete(t),
  };
  const mockWindow = {
    addEventListener: (t, fn) => winListeners.set(t, fn),
    removeEventListener: (t) => winListeners.delete(t),
  };

  const bridge = attachDisplayInput(mockCanvas, {
    compositor,
    windowTarget: mockWindow,
    pushToRing: (ev) => ringEvents.push(ev),
  });

  for (const code of Object.keys(expectedCodes)) {
    winListeners.get("keydown")({ code });
  }
  assert.deepEqual(
    kbdEvents.filter((e) => e.kind === "key").map((e) => [e.surfaceId, e.key, e.state]),
    Object.values(expectedCodes).map((evdev) => [sid, evdev, 1]),
  );

  // (300 + 32, 80 + 64) in 128x128 CSS -> (64, 128) in 256x256 canvas
  canvasListeners.get("mousemove")({ clientX: 332, clientY: 144, movementX: 2, movementY: 4 });
  canvasListeners.get("mousedown")({ clientX: 332, clientY: 144, button: 0 });
  assert.deepEqual(
    ptrEvents.filter((e) => e.kind !== "frame").map((e) => [e.kind, e.surfaceId, e.x, e.y, e.button]),
    [
      ["enter", sid, 64, 128, undefined],
      ["motion", sid, 64, 128, undefined],
      ["button", sid, 64, 128, 1],
    ],
  );
  assert.equal(ringEvents.at(-1).keyOrButton, 1);

  bridge.detach();
  compositor.destroy();
});

test("WaylandCompositor emits monotonic serials and wl_pointer.frame for Space keydown/keyup + mousemove + mousedown/mouseup on unfocused foreground xdg_toplevel", () => {
  const kbdEvents = [];
  const ptrEvents = [];
  const compositor = createWaylandCompositor({
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });

  const sid = compositor.createSurface();
  const xdg = compositor.getXdgSurface(sid);
  compositor.getToplevel(xdg);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);

  // Space down/up (57), mousemove, mousedown, mouseup
  compositor.dispatchInputEvent({ type: 2, timestampMs: 10, keyOrButton: DOM_CODE_TO_EVDEV.Space, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 3, timestampMs: 11, keyOrButton: DOM_CODE_TO_EVDEV.Space, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 4, timestampMs: 12, x: 100, y: 120 });
  compositor.dispatchInputEvent({ type: 5, timestampMs: 13, keyOrButton: 1, x: 100, y: 120 });
  compositor.dispatchInputEvent({ type: 6, timestampMs: 14, keyOrButton: 1, x: 100, y: 120 });

  assert.deepEqual(
    kbdEvents.map((e) => [e.kind, e.surfaceId, e.key, e.state]),
    [
      ["enter", sid, undefined, undefined],
      ["key", sid, 57, 1],
      ["key", sid, 57, 0],
    ],
  );
  assert.ok(kbdEvents[0].serial < kbdEvents[1].serial);
  assert.ok(kbdEvents[1].serial < kbdEvents[2].serial);

  assert.deepEqual(
    ptrEvents.map((e) => [e.kind, e.surfaceId, e.x, e.y, e.button, e.state]),
    [
      ["enter", sid, 100, 120, undefined, undefined],
      ["frame", sid, undefined, undefined, undefined, undefined],
      ["motion", sid, 100, 120, undefined, undefined],
      ["frame", sid, undefined, undefined, undefined, undefined],
      ["button", sid, 100, 120, 1, 1],
      ["frame", sid, undefined, undefined, undefined, undefined],
      ["button", sid, 100, 120, 1, 0],
      ["frame", sid, undefined, undefined, undefined, undefined],
    ],
  );
  assert.ok(ptrEvents[0].serial < ptrEvents[4].serial);
  assert.ok(ptrEvents[4].serial < ptrEvents[6].serial);

  compositor.destroy();
});

test("WaylandCompositor hands off focus to remaining foreground toplevel after active destroy and guards invalid resize", () => {
  const kbdEvents = [];
  const ptrEvents = [];
  const configures = [];
  const compositor = createWaylandCompositor({
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
    onXdgConfigure: (ev) => configures.push(ev),
  });

  const s1 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(s1));
  const s2 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(s2));

  compositor.setKeyboardFocus(s1);
  compositor.setPointerFocus(s1);
  compositor.destroySurface(s1);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);

  // Next input auto-enters remaining toplevel s2, and invalid resize (0 / negative) is ignored
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 57, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 4, timestampMs: 2, x: 50, y: 60 });
  compositor.dispatchInputEvent({ type: 8, x: 0, y: 480 });
  compositor.dispatchInputEvent({ type: 8, x: -10, y: 480 });
  compositor.dispatchInputEvent({ type: 8, x: 800, y: 600 });

  assert.equal(compositor.seat.keyboardFocus, s2);
  assert.equal(compositor.seat.pointerFocus, s2);
  assert.equal(kbdEvents[0].kind, "enter");
  assert.equal(kbdEvents[0].surfaceId, s2);
  assert.equal(kbdEvents[1].kind, "key");
  assert.equal(kbdEvents[1].key, 57);
  assert.equal(ptrEvents[0].kind, "enter");
  assert.equal(ptrEvents[0].surfaceId, s2);
  assert.equal(configures.length, 1);
  assert.equal(configures[0].surfaceId, s2);
  assert.equal(configures[0].width, 800);
  assert.equal(configures[0].height, 600);

  compositor.destroy();
});

test("WaylandCompositor suppresses phantom input when no toplevel exists and prioritizes committed GPU toplevel", () => {
  const kbdEvents = [];
  const ptrEvents = [];
  const compositor = createWaylandCompositor({
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
    onPointerEvent: (ev) => ptrEvents.push(ev),
  });

  // 1. With zero toplevels, key/motion/button/wheel must not emit surfaceId=0 events or stick pressedKeys
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 65, modifiers: 0 });
  compositor.dispatchInputEvent({ type: 4, timestampMs: 2, x: 10, y: 20 });
  compositor.dispatchInputEvent({ type: 5, timestampMs: 3, keyOrButton: 1, x: 10, y: 20 });
  compositor.dispatchInputEvent({ type: 7, timestampMs: 4, dx: 0, dy: 1 });
  assert.equal(kbdEvents.length, 0);
  assert.equal(ptrEvents.length, 0);
  assert.equal(compositor.seat.pressedKeys.size, 0);

  // 2. Committed GPU toplevel (s1) takes foreground priority over uncommitted toplevel (s2)
  const s1 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(s1));
  compositor.attachGpuSurface(s1, { gpuCtxHandle: 1, width: 64, height: 64 });
  compositor.commit(s1);

  const s2 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(s2));

  // Clear focus (e.g., via destroy of a 3rd surface or setKeyboardFocus(0)), then dispatch key
  compositor.setKeyboardFocus(0);
  compositor.setPointerFocus(0);
  compositor.dispatchInputEvent({ type: 2, timestampMs: 5, keyOrButton: 66, modifiers: 0 });
  assert.equal(compositor.seat.keyboardFocus, s1);
  assert.equal(kbdEvents[0].kind, "enter");
  assert.equal(kbdEvents[0].surfaceId, s1);

  compositor.destroy();
});

test("WaylandCompositor guards 4GiB-wrapping SHM/GPU geometry, clears focus on destroyToplevel, and avoids double surface_destroy on failed create", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 });
  const destroyedHandles = [];
  let failCreate = false;
  let nextDispHandle = 1;
  const display = {
    surface_create() {
      if (failCreate) return -22;
      return nextDispHandle++;
    },
    surface_present() {
      return 0;
    },
    surface_destroy(h) {
      destroyedHandles.push(h);
    },
  };
  const kbdEvents = [];
  const compositor = createWaylandCompositor({
    memory,
    display,
    onKeyboardEvent: (ev) => kbdEvents.push(ev),
  });

  // 1. 4GiB-wrapping SHM pool/buffer/GPU geometry must throw RangeError
  assert.throws(() => compositor.createShmPool(0n, 0x100000004), RangeError);
  const pool = compositor.createShmPool(0n, 4096);
  assert.throws(() => compositor.resizeShmPool(pool, 0x100000008), RangeError);
  assert.throws(() => compositor.createShmBuffer(pool, 0, 0x100000001, 1, 4), RangeError);
  assert.throws(() => compositor.createShmBuffer(pool, 0, 1, 1, 0x100000004), RangeError);

  const s1 = compositor.createSurface();
  const xdg1 = compositor.getXdgSurface(s1);
  const tl1 = compositor.getToplevel(xdg1);
  assert.throws(() => compositor.attachGpuSurface(s1, { gpuCtxHandle: 1, width: 0x100000000, height: 64 }), RangeError);

  // 2. Failed surface_create after resizing must not double-destroy previous dispHandle
  const buf1 = compositor.createShmBuffer(pool, 0, 4, 4, 16);
  compositor.attach(s1, buf1);
  compositor.commit(s1); // creates dispHandle 1
  const buf2 = compositor.createShmBuffer(pool, 0, 8, 8, 32);
  compositor.attach(s1, buf2);
  failCreate = true;
  assert.throws(() => compositor.commit(s1), /surface_create failed/);
  compositor.destroySurface(s1);
  assert.deepEqual(destroyedHandles, [1]);

  // 3. destroyToplevel clears seat focus so next input hands off to remaining foreground toplevel
  const s2 = compositor.createSurface();
  const tl2 = compositor.getToplevel(compositor.getXdgSurface(s2));
  const s3 = compositor.createSurface();
  compositor.getToplevel(compositor.getXdgSurface(s3));

  compositor.setKeyboardFocus(s2);
  compositor.setPointerFocus(s2);
  compositor.dispatchInputEvent({ type: 2, timestampMs: 1, keyOrButton: 30, modifiers: 0 });
  assert.equal(compositor.seat.pressedKeys.has(30), true);

  compositor.destroyToplevel(tl2);
  assert.equal(compositor.seat.keyboardFocus, 0);
  assert.equal(compositor.seat.pointerFocus, 0);
  assert.equal(compositor.seat.pressedKeys.size, 0);

  compositor.dispatchInputEvent({ type: 2, timestampMs: 2, keyOrButton: 31, modifiers: 0 });
  assert.equal(compositor.seat.keyboardFocus, s3);
  assert.equal(kbdEvents.at(-2).kind, "enter");
  assert.equal(kbdEvents.at(-2).surfaceId, s3);
  assert.deepEqual(kbdEvents.at(-2).keys, []);

  compositor.destroy();
});

test("WaylandCompositor commitSurface 1-callback fast path allows re-queuing and destroySurface cleans xdg/non-xdg surfaces", () => {
  const compositor = createWaylandCompositor({});
  const s1 = compositor.createSurface();
  const sPlain = compositor.createSurface();
  const x1 = compositor.getXdgSurface(s1);
  const tl1 = compositor.getToplevel(x1);
  assert.ok(tl1 > 0);

  let fired1 = 0;
  let fired2 = 0;
  compositor.frame(s1, () => {
    fired1 += 1;
    // Re-queueing inside the 1-callback fast path must defer to the next commitSurface()
    compositor.frame(s1, () => {
      fired2 += 1;
    });
  });
  compositor.commit(s1);
  assert.equal(fired1, 1);
  assert.equal(fired2, 0);

  compositor.commit(s1);
  assert.equal(fired2, 1);

  compositor.destroySurface(sPlain);
  compositor.destroySurface(s1);
  assert.throws(() => compositor.commit(s1), /unknown wl_surface/);
  assert.throws(() => compositor.commit(sPlain), /unknown wl_surface/);
  compositor.destroy();
});

test("WaylandCompositor destroy() cleans up multiple active surfaces and clears state", () => {
  const destroyedHandles = [];
  let nextHandle = 1;
  const mockDisplay = {
    surface_create: () => nextHandle++,
    surface_present: () => {},
    surface_destroy: (h) => destroyedHandles.push(h),
  };
  const memory = new WebAssembly.Memory({ initial: 1 });
  const compositor = createWaylandCompositor({ memory, display: mockDisplay });

  const pool = compositor.createShmPool(0, 4096);
  const buf = compositor.createShmBuffer(pool, 0, 16, 16, 64);

  const s1 = compositor.createSurface();
  const s2 = compositor.createSurface();
  compositor.attach(s1, buf);
  compositor.commit(s1);
  compositor.attach(s2, buf);
  compositor.commit(s2);

  const x1 = compositor.getXdgSurface(s1);
  compositor.getToplevel(x1);
  assert.equal(compositor.surfaces.size, 2);
  assert.equal(compositor.toplevels.size, 1);

  compositor.destroy();
  assert.deepEqual(destroyedHandles.sort((a, b) => a - b), [1, 2]);
  assert.equal(compositor.surfaces.size, 0);
  assert.equal(compositor.toplevels.size, 0);
  assert.equal(compositor.xdgSurfaces.size, 0);
});
