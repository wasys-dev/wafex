// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  FEX_DISP_EVENT_BYTES,
  FEX_DISP_EVENT_RING_HEADER_BYTES,
  FexDispEventType,
  FexDispPixelFormat,
  FexDispPresentFlags,
  createDisplayImports,
  createSharedInputRing,
  pushEventToSharedRing,
} from "../runtime/private-display/DisplayImports.js";

function makeRingInMemory(memory, offset, capacity) {
  const view = new DataView(memory.buffer, offset);
  view.setUint32(0, 0, true); // head
  view.setUint32(4, 0, true); // tail
  view.setUint32(8, capacity, true);
  view.setUint32(12, 0, true); // reserved
}

function readEventFromMemory(memory, ringOffset, index) {
  const view = new DataView(memory.buffer);
  const off = ringOffset + FEX_DISP_EVENT_RING_HEADER_BYTES + index * FEX_DISP_EVENT_BYTES;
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
  const api = disp.imports.fex_disp_v1;

  assert.equal(api.surface_create(0, 10, FexDispPixelFormat.ARGB8888, 0n, 40), -22);
  assert.equal(api.surface_create(4, 4, 99, 0n, 16), -22);
  assert.equal(api.surface_create(4, 4, FexDispPixelFormat.ARGB8888, 0n, 8), -22);
  assert.equal(api.surface_create(4, 4, FexDispPixelFormat.ARGB8888, 65536n, 16), -22);

  // Create 4x4 ARGB8888 surface at offset 1024, stride 16
  // Little-endian ARGB8888 ((a<<24)|(r<<16)|(g<<8)|b) -> bytes [b, g, r, a]
  const shmOffset = 1024;
  const handle = api.surface_create(4, 4, FexDispPixelFormat.ARGB8888, BigInt(shmOffset), 16);
  assert.equal(handle, 1);
  assert.equal(created.length, 1);

  const memBytes = new Uint8Array(memory.buffer);
  const pxOffset = shmOffset + 2 * 16 + 1 * 4;
  memBytes[pxOffset + 0] = 0x11; // B
  memBytes[pxOffset + 1] = 0x22; // G
  memBytes[pxOffset + 2] = 0x33; // R
  memBytes[pxOffset + 3] = 0x44; // A

  assert.equal(api.surface_present(handle, 1, 2, 1, 1, FexDispPresentFlags.VSYNC), 0);
  assert.equal(presented.length, 1);
  assert.deepEqual(Array.from(presented[0].pixels), [0x33, 0x22, 0x11, 0x44]);

  assert.equal(api.surface_present(handle, 0, 0, 0, 0, FexDispPresentFlags.FULL), 0);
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
  const api = disp.imports.fex_disp_v1;

  const guestRingOffset = 4096;
  makeRingInMemory(memory, guestRingOffset, 64);

  assert.equal(
    disp.pushEvent({
      type: FexDispEventType.MOUSE_MOTION,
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
      type: FexDispEventType.KEY_DOWN,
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
  assert.equal(ev0.type, FexDispEventType.MOUSE_MOTION);
  assert.equal(ev0.x, 120);
  assert.equal(ev0.y, 240);
  assert.equal(ev0.dx, 3);
  assert.equal(ev0.dy, -4);

  const ev1 = readEventFromMemory(memory, guestRingOffset, 1);
  assert.equal(ev1.type, FexDispEventType.KEY_DOWN);
  assert.equal(ev1.keyOrButton, 65);
  assert.equal(ev1.timestampMs, 12345);

  disp.close();
});
