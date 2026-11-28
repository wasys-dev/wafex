// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  FexDispPixelFormat,
  createDisplayImports,
} from "../runtime/private-display/DisplayImports.js";
import {
  FEX_GPU_ABI_VERSION,
  FEX_GPU_RING_HEADER_BYTES,
  FEX_GPU_RING_MAGIC,
  FexGpuOpcode,
  FexGpuSubmitFlags,
  createGpuImports,
  createWebGL2Backend,
  createWebGPUBackend,
} from "../runtime/private-gpu/GpuImports.js";

function initRing(memory, ringOffset, ringBytes) {
  const view = new DataView(memory.buffer, ringOffset, FEX_GPU_RING_HEADER_BYTES);
  view.setUint32(0, FEX_GPU_RING_MAGIC, true);
  view.setUint32(4, FEX_GPU_ABI_VERSION, true);
  view.setUint32(8, FEX_GPU_RING_HEADER_BYTES, true); // data_offset = 32
  view.setUint32(12, ringBytes - FEX_GPU_RING_HEADER_BYTES, true); // data_bytes
  view.setUint32(16, 0, true); // read_offset
  view.setUint32(20, 0, true); // write_offset
  view.setUint32(24, 0, true); // submit_seq
  view.setUint32(28, 0, true); // reserved
}

function writeHeader(view, off, type, sizeBytes, flags = 0) {
  view.setUint16(off + 0, type, true);
  view.setUint16(off + 2, flags, true);
  view.setUint32(off + 4, sizeBytes, true);
}

test("batched command packet decode, staging upload, and 1-submit N-draws + swap", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 4096;
  initRing(memory, ringOffset, ringBytes);

  const batches = [];
  const swaps = [];
  const gpu = createGpuImports({
    memory,
    onBatch: (b) => batches.push(b),
    onSwapBuffers: (s) => swaps.push(s),
  });
  const api = gpu.imports.fex_gpu_v1;

  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  // Stage vertex float data at staging+0 (24 bytes)
  const stgView = new DataView(memory.buffer, stagingOffset, stagingBytes);
  for (let i = 0; i < 6; i++) stgView.setFloat32(i * 4, i * 0.5, true);

  // Encode VIEWPORT(24) + CLEAR_COLOR(24) + CLEAR(16) + BUFFER_DATA_STAGING(32) + 2x DRAW_ARRAYS(24) + SWAP_BUFFERS(16)
  const dataBase = ringOffset + FEX_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.VIEWPORT, 24);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 640, true);
  v.setUint32(dataBase + cursor + 20, 480, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.CLEAR_COLOR, 24);
  v.setFloat32(dataBase + cursor + 8, 0.25, true);
  v.setFloat32(dataBase + cursor + 12, 0.5, true);
  v.setFloat32(dataBase + cursor + 16, 0.75, true);
  v.setFloat32(dataBase + cursor + 20, 1.0, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.CLEAR, 16);
  v.setUint32(dataBase + cursor + 8, 0x4000, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 7, true); // buffer_id
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  v.setUint32(dataBase + cursor + 16, 0, true); // staging_offset
  v.setUint32(dataBase + cursor + 20, 24, true); // data_bytes
  v.setUint32(dataBase + cursor + 24, 0x88e4, true);
  cursor += 32;

  for (let d = 0; d < 2; d++) {
    writeHeader(v, dataBase + cursor, FexGpuOpcode.DRAW_ARRAYS, 24);
    v.setUint32(dataBase + cursor + 8, 4, true);
    v.setInt32(dataBase + cursor + 12, 0, true);
    v.setUint32(dataBase + cursor + 16, 3, true);
    cursor += 24;
  }

  writeHeader(v, dataBase + cursor, FexGpuOpcode.SWAP_BUFFERS, 16);
  v.setInt32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, FexGpuSubmitFlags.PRESENT), 0);
  assert.equal(batches.length, 1);
  assert.equal(batches[0].commands.length, 7);
  assert.equal(swaps.length, 1);
  assert.equal(gpu.backend.contexts.get(ctx).draws, 2);
  assert.equal(gpu.backend.contexts.get(ctx).swaps, 1);
  assert.equal(v.getUint32(ringOffset + 16, true), cursor); // read_offset updated
  assert.equal(v.getUint32(ringOffset + 24, true), 1); // submit_seq == 1

  assert.equal(api.context_destroy(ctx), 0);
  gpu.close();
});

test("command ring wrap-around with NOP tail padding and mock WebGPU/WebGL2 backends", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 32 + 64; // data_bytes = 64
  const stagingOffset = 4096;
  const stagingBytes = 512;
  initRing(memory, ringOffset, ringBytes);

  const webgpuCalls = [];
  const mockDevice = {
    queue: {
      submit: (cmds) => webgpuCalls.push(["submit", cmds.length]),
      writeBuffer: () => webgpuCalls.push(["writeBuffer"]),
    },
    createBuffer: () => ({ destroy() {} }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setViewport: (...args) => webgpuCalls.push(["viewport", ...args]),
        draw: (...args) => webgpuCalls.push(["draw", ...args]),
        end: () => webgpuCalls.push(["endPass"]),
      }),
      finish: () => ({}),
    }),
  };
  const mockCanvasContext = {
    getCurrentTexture: () => ({ createView: () => ({}) }),
  };

  const gpu = createGpuImports({
    memory,
    backend: createWebGPUBackend({ device: mockDevice, canvasContext: mockCanvasContext }),
  });
  const api = gpu.imports.fex_gpu_v1;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  // Set read_offset = 48, write NOP(16) at [48..64), then DRAW_ARRAYS(24) at [0..24), write_offset = 24
  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 16, 48, true);
  const dataBase = ringOffset + 32;
  writeHeader(v, dataBase + 48, FexGpuOpcode.NOP, 16);
  writeHeader(v, dataBase + 0, FexGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + 8, 4, true);
  v.setInt32(dataBase + 12, 0, true);
  v.setUint32(dataBase + 16, 6, true);

  assert.equal(api.submit(ctx, 24, FexGpuSubmitFlags.NONE), 0);
  assert.ok(webgpuCalls.some((c) => c[0] === "draw" && c[1] === 6));
  assert.ok(webgpuCalls.some((c) => c[0] === "submit" && c[1] === 1));
  gpu.close();

  // Also smoke-check WebGL2 backend construction + batch execution
  const glCalls = [];
  const mockGl = {
    viewport: (...a) => glCalls.push(["viewport", ...a]),
    clearColor: (...a) => glCalls.push(["clearColor", ...a]),
    clear: (m) => glCalls.push(["clear", m]),
    drawArrays: (...a) => glCalls.push(["drawArrays", ...a]),
  };
  const glBackend = createWebGL2Backend({ gl: mockGl });
  glBackend.createContext({ handle: 1 });
  glBackend.executeBatch(
    { handle: 1 },
    [
      { type: FexGpuOpcode.VIEWPORT, x: 0, y: 0, width: 320, height: 240 },
      { type: FexGpuOpcode.DRAW_ARRAYS, mode: 4, first: 0, count: 3 },
    ],
  );
  assert.equal(glCalls.length, 2);
});

test("GL clear + shader/buffer + draw_arrays + swap_buffers renders RGBA pixels onto DisplayImports", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(ev),
  });
  const dispHandle = disp.imports.fex_disp_v1.surface_create(
    16,
    16,
    FexDispPixelFormat.ABGR8888,
    BigInt(65536),
    16 * 4,
  );
  assert.equal(dispHandle, 1);

  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;
  initRing(memory, ringOffset, ringBytes);

  // Stage 3 NDC triangle vertices (x, y) at staging+0
  const stgView = new DataView(memory.buffer, stagingOffset, stagingBytes);
  const verts = [0.0, 0.8, -0.8, -0.8, 0.8, -0.8];
  for (let i = 0; i < verts.length; i++) stgView.setFloat32(i * 4, verts[i], true);

  const gpu = createGpuImports({ memory, display: disp });
  const api = gpu.imports.fex_gpu_v1;
  const ctx = api.context_create(dispHandle, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const dataBase = ringOffset + FEX_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.VIEWPORT, 24);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 16, true);
  v.setUint32(dataBase + cursor + 20, 16, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.CLEAR_COLOR, 24);
  v.setFloat32(dataBase + cursor + 8, 0.0, true);
  v.setFloat32(dataBase + cursor + 12, 0.0, true);
  v.setFloat32(dataBase + cursor + 16, 0.2, true);
  v.setFloat32(dataBase + cursor + 20, 1.0, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.CLEAR, 16);
  v.setUint32(dataBase + cursor + 8, 0x4000, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.CREATE_BUFFER, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, 24, true);
  cursor += 32;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.VERTEX_ATTRIB_PTR, 40);
  v.setUint32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 2, true);
  v.setUint32(dataBase + cursor + 24, 8, true);
  v.setUint32(dataBase + cursor + 28, 0, true);
  v.setUint32(dataBase + cursor + 32, 1, true);
  cursor += 40;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + cursor + 8, 4, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 3, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, FexGpuOpcode.SWAP_BUFFERS, 16);
  v.setInt32(dataBase + cursor + 8, dispHandle, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, FexGpuSubmitFlags.PRESENT), 0);
  assert.equal(presented.length, 1);
  assert.equal(presented[0].width, 16);
  assert.equal(presented[0].height, 16);

  // Corner pixel (0,0) has clear color [0, 0, 51, 255]
  const px = presented[0].pixels;
  assert.deepEqual(Array.from(px.subarray(0, 4)), [0, 0, 51, 255]);

  // Center pixel (8, 8) was rasterized by the triangle (distinct non-clear color, alpha=255)
  const centerOff = (8 * 16 + 8) * 4;
  assert.equal(px[centerOff + 3], 255);
  assert.notDeepEqual(Array.from(px.subarray(centerOff, centerOff + 4)), [0, 0, 51, 255]);

  gpu.close();
  disp.close();
});
