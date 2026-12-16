// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  WasmDispPixelFormat,
  createDisplayImports,
} from "@wasys-dev/web-devices/display/display-imports.js";
import {
  WASM_GPU_ABI_VERSION,
  WASM_GPU_RING_HEADER_BYTES,
  WASM_GPU_RING_MAGIC,
  WasmGpuOpcode,
  WasmGpuSubmitFlags,
  copyStagingRange,
  createGpuImports,
  createSoftwareRasterBackend,
  createStagingSlab,
  createWebGL2Backend,
  createWebGPUBackend,
  normalizeGlslTo300Es,
} from "@wasys-dev/web-devices/gpu/gpu-imports.js";
import { WasmGpuVulkanOpcode } from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

function initRing(memory, ringOffset, ringBytes) {
  const view = new DataView(memory.buffer, ringOffset, WASM_GPU_RING_HEADER_BYTES);
  view.setUint32(0, WASM_GPU_RING_MAGIC, true);
  view.setUint32(4, WASM_GPU_ABI_VERSION, true);
  view.setUint32(8, WASM_GPU_RING_HEADER_BYTES, true); // data_offset = 32
  view.setUint32(12, ringBytes - WASM_GPU_RING_HEADER_BYTES, true); // data_bytes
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

test("Vulkan update and upload packets share a bounded staging reader in the real ring", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  initRing(memory, 1024, 512);
  const view = new DataView(memory.buffer, 1024, 512);
  const staging = new Uint8Array(memory.buffer, 4096, 128);
  staging.set([1, 2, 3, 4, 5, 6, 7, 8], 16);
  const batches = [];
  const gpu = createGpuImports({ memory, onBatch: (batch) => batches.push(batch.commands) });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, 1024n, 512, 4096n, 128);
  assert.ok(ctx > 0);
  writeHeader(view, 32, WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, 32);
  view.setUint32(40, 17, true);
  view.setBigUint64(48, 128n, true);
  view.setUint32(56, 16, true);
  view.setUint32(60, 4, true);
  writeHeader(view, 64, WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, 32);
  view.setUint32(72, 17, true);
  view.setUint32(76, 20, true);
  view.setBigUint64(80, 132n, true);
  view.setBigUint64(88, 4n, true);
  view.setUint32(20, 64, true);
  assert.equal(api.submit(ctx, 64, 0), 0);
  staging.fill(0);
  assert.deepEqual(batches[0].map((cmd) => [cmd.bufferId, cmd.dstOffset, ...cmd.data]), [
    [17, 128, 1, 2, 3, 4],
    [17, 132, 5, 6, 7, 8],
  ]);
  writeHeader(view, 96, WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, 24);
  assert.equal(api.submit(ctx, 88, 0), -22);
  assert.equal(view.getUint32(16, true), 64);
  assert.equal(batches.length, 1);
  assert.equal(api.context_destroy(ctx), 0);
  gpu.retire();
});

test("capture submits own only the staged bytes sent to another Worker", () => {
  for (const shared of [true, false]) {
    const memory = new WebAssembly.Memory({ initial: 4, maximum: 5, shared });
    initRing(memory, 1024, 512);
    const view = new DataView(memory.buffer, 1024, 512);
    const staging = new Uint8Array(memory.buffer, 4096, 131072);
    staging.fill(0x77);
    const sent = [];
    const gpu = createGpuImports({
      memory,
      backend: {
        kind: "capture",
        createContext() {},
        destroyContext() {},
        executeBatch(_ctx, commands) { sent.push(structuredClone(commands)); },
      },
    });
    const api = gpu.imports.wasm_gpu;
    const ctx = api.context_create(1, 1024n, 512, 4096n, staging.length);
    assert.ok(ctx > 0);
    function upload(pos, offset, length) {
      writeHeader(view, pos, WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, 32);
      view.setUint32(pos + 8, 9, true);
      view.setUint32(pos + 12, offset, true);
      view.setBigUint64(pos + 16, 0n, true);
      view.setBigUint64(pos + 24, BigInt(length), true);
    }
    upload(32, 0, staging.length);
    assert.equal(api.submit(ctx, 32, 0), 0);
    staging.set([1, 2, 3, 4], 8);
    upload(64, 8, 4);
    upload(96, 64, 0);
    assert.equal(api.submit(ctx, 96, 0), 0);
    staging.fill(0);
    assert.equal(sent[0][0].data[8], 0x77);
    assert.deepEqual([...sent[1][0].data], [1, 2, 3, 4]);
    assert.deepEqual(sent[1].map(cmd => cmd.data.buffer.byteLength), [4, 0]);
    assert.equal(api.context_destroy(ctx), 0);
    gpu.retire();
  }
});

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
  const api = gpu.imports.wasm_gpu;

  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  // Stage vertex float data at staging+0 (24 bytes)
  const stgView = new DataView(memory.buffer, stagingOffset, stagingBytes);
  for (let i = 0; i < 6; i++) stgView.setFloat32(i * 4, i * 0.5, true);

  // Encode VIEWPORT(24) + CLEAR_COLOR(24) + CLEAR(16) + BUFFER_DATA_STAGING(32) + 2x DRAW_ARRAYS(24) + SWAP_BUFFERS(16)
  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VIEWPORT, 24);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 640, true);
  v.setUint32(dataBase + cursor + 20, 480, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CLEAR_COLOR, 24);
  v.setFloat32(dataBase + cursor + 8, 0.25, true);
  v.setFloat32(dataBase + cursor + 12, 0.5, true);
  v.setFloat32(dataBase + cursor + 16, 0.75, true);
  v.setFloat32(dataBase + cursor + 20, 1.0, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CLEAR, 16);
  v.setUint32(dataBase + cursor + 8, 0x4000, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 7, true); // buffer_id
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  v.setUint32(dataBase + cursor + 16, 0, true); // staging_offset
  v.setUint32(dataBase + cursor + 20, 24, true); // data_bytes
  v.setUint32(dataBase + cursor + 24, 0x88e4, true);
  cursor += 32;

  for (let d = 0; d < 2; d++) {
    writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ARRAYS, 24);
    v.setUint32(dataBase + cursor + 8, 4, true);
    v.setInt32(dataBase + cursor + 12, 0, true);
    v.setUint32(dataBase + cursor + 16, 3, true);
    cursor += 24;
  }

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.SWAP_BUFFERS, 16);
  v.setInt32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.PRESENT), 0);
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
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  // Set read_offset = 48, write NOP(16) at [48..64), then DRAW_ARRAYS(24) at [0..24), write_offset = 24
  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 16, 48, true);
  const dataBase = ringOffset + 32;
  writeHeader(v, dataBase + 48, WasmGpuOpcode.NOP, 16);
  writeHeader(v, dataBase + 0, WasmGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + 8, 4, true);
  v.setInt32(dataBase + 12, 0, true);
  v.setUint32(dataBase + 16, 6, true);

  assert.equal(api.submit(ctx, 24, WasmGpuSubmitFlags.NONE), 0);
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
      { type: WasmGpuOpcode.VIEWPORT, x: 0, y: 0, width: 320, height: 240 },
      { type: WasmGpuOpcode.DRAW_ARRAYS, mode: 4, first: 0, count: 3 },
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
  const dispHandle = disp.imports.wasm_display.surface_create(
    16,
    16,
    WasmDispPixelFormat.ABGR8888,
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
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(dispHandle, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VIEWPORT, 24);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 16, true);
  v.setUint32(dataBase + cursor + 20, 16, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CLEAR_COLOR, 24);
  v.setFloat32(dataBase + cursor + 8, 0.0, true);
  v.setFloat32(dataBase + cursor + 12, 0.0, true);
  v.setFloat32(dataBase + cursor + 16, 0.2, true);
  v.setFloat32(dataBase + cursor + 20, 1.0, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CLEAR, 16);
  v.setUint32(dataBase + cursor + 8, 0x4000, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_BUFFER, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, 24, true);
  cursor += 32;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VERTEX_ATTRIB_PTR, 40);
  v.setUint32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 2, true);
  v.setUint32(dataBase + cursor + 24, 8, true);
  v.setUint32(dataBase + cursor + 28, 0, true);
  v.setUint32(dataBase + cursor + 32, 1, true);
  cursor += 40;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + cursor + 8, 4, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 3, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.SWAP_BUFFERS, 16);
  v.setInt32(dataBase + cursor + 8, dispHandle, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.PRESENT), 0);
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

test("reusable staging slab avoids SharedArrayBuffer aliasing and grows cleanly", () => {
  const sab = new SharedArrayBuffer(128);
  const staging = new Uint8Array(sab);
  staging.set([1, 2, 3, 4], 0);
  staging.set([5, 6, 7, 8, 9], 16);

  const slab = createStagingSlab(8);
  const s1 = copyStagingRange(slab, staging, 0, 4);
  const s2 = copyStagingRange(slab, staging, 16, 5);
  assert.equal(s1.buffer instanceof ArrayBuffer, true);
  assert.equal(s2.buffer instanceof ArrayBuffer, true);
  assert.deepEqual(Array.from(s1), [1, 2, 3, 4]);
  assert.deepEqual(Array.from(s2), [5, 6, 7, 8, 9]);

  // Reset cursor on next submit()
  slab.cursor = 0;
  const s3 = copyStagingRange(slab, staging, 0, 4);
  assert.deepEqual(Array.from(s3), [1, 2, 3, 4]);
});

test("normalizeGlslTo300Es, WebGL2 VERTEX_ATTRIB_PTR+DRAW_ARRAYS, WebGPU vertex layout, and backendInfo", () => {
  const vs330 = "#version 330 core\nlayout(location=0) in vec2 p;\nvoid main(){ gl_Position=vec4(p,0.0,1.0); }\n";
  const fs330 = "#version 330 core\nout vec4 fragColor;\nvoid main(){ fragColor=vec4(1.0); }\n";
  const vsEs = normalizeGlslTo300Es(vs330, 0x8b31);
  const fsEs = normalizeGlslTo300Es(fs330, 0x8b30);
  assert.ok(vsEs.startsWith("#version 300 es\n"));
  assert.ok(fsEs.startsWith("#version 300 es\nprecision mediump float;\n"));

  const fs120 = "#version 120\nvarying vec3 v_col;\nvoid main(){ gl_FragColor=vec4(v_col,1.0); }\n";
  const fs120Es = normalizeGlslTo300Es(fs120, 0x8b30);
  assert.ok(fs120Es.includes("in vec3 v_col;"));
  assert.ok(fs120Es.includes("out vec4 wasm_FragColor;"));

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;
  initRing(memory, ringOffset, ringBytes);

  const glOps = [];
  const swaps = [];
  const mockCanvas = { width: 256, height: 256 };
  const mockGl = {
    createShader: (t) => ({ t }),
    deleteShader: () => {},
    shaderSource: (_s, src) => glOps.push(["shaderSource", src.split("\n")[0]]),
    compileShader: () => {},
    createProgram: () => ({}),
    deleteProgram: () => {},
    attachShader: () => {},
    linkProgram: () => {},
    useProgram: () => {},
    createBuffer: () => ({}),
    deleteBuffer: () => {},
    bindBuffer: (t) => glOps.push(["bindBuffer", t]),
    bufferData: (_t, data) => glOps.push(["bufferData", data instanceof Uint8Array, data.buffer instanceof ArrayBuffer]),
    enableVertexAttribArray: (idx) => glOps.push(["enableAttrib", idx]),
    vertexAttribPointer: (idx, size, _t, _n, stride, off) => glOps.push(["attribPtr", idx, size, stride, off]),
    viewport: (x, y, w, h) => glOps.push(["viewport", x, y, w, h]),
    drawArrays: (m, f, c) => glOps.push(["drawArrays", m, f, c]),
    flush: () => glOps.push(["flush"]),
  };

  const gpu = createGpuImports({
    memory,
    gl: mockGl,
    canvas: mockCanvas,
    detail: "MockGL",
    onSwapBuffers: (ev) => swaps.push(ev),
  });
  assert.deepEqual(gpu.backendInfo, { kind: "webgl2", detail: "MockGL", shaderCompiler: "builtin" });

  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  new TextEncoder().encodeInto(vs330, new Uint8Array(memory.buffer, stagingOffset, 256));
  new Uint8Array(memory.buffer, stagingOffset + 256, 24).fill(1);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VIEWPORT, 24);
  v.setUint32(dataBase + cursor + 16, 128, true);
  v.setUint32(dataBase + cursor + 20, 128, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_SHADER, 24);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 0x8b31, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, vs330.length, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 5, true);
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  v.setUint32(dataBase + cursor + 16, 256, true);
  v.setUint32(dataBase + cursor + 20, 24, true);
  cursor += 32;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VERTEX_ATTRIB_PTR, 40);
  v.setUint32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 2, true);
  v.setUint32(dataBase + cursor + 24, 8, true);
  v.setUint32(dataBase + cursor + 32, 5, true);
  cursor += 40;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + cursor + 8, 4, true);
  v.setUint32(dataBase + cursor + 16, 3, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.SWAP_BUFFERS, 16);
  v.setInt32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.PRESENT), 0);
  assert.equal(mockCanvas.width, 128);
  assert.ok(glOps.some((o) => o[0] === "shaderSource" && o[1] === "#version 300 es"));
  assert.ok(glOps.some((o) => o[0] === "bufferData" && o[1] === true && o[2] === true));
  assert.ok(glOps.some((o) => o[0] === "attribPtr" && o[1] === 0 && o[2] === 2 && o[3] === 8));
  assert.ok(glOps.some((o) => o[0] === "flush"));
  assert.equal(swaps[0].backend, "webgl2");
  assert.equal(swaps[0].detail, "MockGL");
  gpu.close();

  // Verify WebGPU vertex layout propagation in createWebGPUBackend
  let capturedPipelineDesc = null;
  const mockWgpuDevice = {
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: () => ({ destroy() {} }),
    createRenderPipeline: (desc) => {
      capturedPipelineDesc = desc;
      return { desc };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ setPipeline: () => {}, setVertexBuffer: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };
  const wgpu = createWebGPUBackend({
    device: mockWgpuDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });
  wgpu.createContext({ handle: 1 });
  wgpu.executeBatch({ handle: 1 }, [
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 1, shaderType: 0x8b31, sourceBytes: new TextEncoder().encode("@vertex fn main(){}") },
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 2, shaderType: 0x8b30, sourceBytes: new TextEncoder().encode("@fragment fn main(){}") },
    { type: WasmGpuOpcode.CREATE_PROGRAM, programId: 3 },
    { type: WasmGpuOpcode.LINK_PROGRAM, programId: 3, vsId: 1, fsId: 2 },
    { type: WasmGpuOpcode.USE_PROGRAM, programId: 3 },
    { type: WasmGpuOpcode.VERTEX_ATTRIB_PTR, index: 0, size: 2, stride: 8, offset: 0, bufferId: 1 },
    { type: WasmGpuOpcode.DRAW_ARRAYS, mode: 4, first: 0, count: 3 },
  ]);
  assert.equal(capturedPipelineDesc.vertex.buffers[0].arrayStride, 8);
  assert.equal(capturedPipelineDesc.vertex.buffers[0].attributes[0].format, "float32x2");
});

test("WebGL2 backend executes 0x020..0x02C state, VAO, texture, and REGISTER_UNIFORM packets", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 1024;
  initRing(memory, ringOffset, ringBytes);

  const ops = [];
  const mockProg = { id: 10 };
  const mockLoc = { name: "uMVP" };
  const mockGl = {
    enable: (c) => ops.push(["enable", c]),
    disable: (c) => ops.push(["disable", c]),
    depthFunc: (f) => ops.push(["depthFunc", f]),
    blendFunc: (s, d) => ops.push(["blendFunc", s, d]),
    scissor: (x, y, w, h) => ops.push(["scissor", x, y, w, h]),
    createProgram: () => mockProg,
    deleteProgram: () => {},
    useProgram: (p) => ops.push(["useProgram", p?.id ?? 0]),
    getUniformLocation: (_p, name) => (name === "uMVP" ? mockLoc : null),
    uniformMatrix4fv: (loc, trans, floats) => ops.push(["uniformMatrix4fv", loc === mockLoc, trans, floats.length, floats[0]]),
    uniform4fv: (loc, vals) => ops.push(["uniform4fv", loc === mockLoc, Array.from(vals)]),
    uniform1i: (loc, v0) => ops.push(["uniform1i", loc === mockLoc, v0]),
    activeTexture: (u) => ops.push(["activeTexture", u]),
    createTexture: () => ({ tex: 1 }),
    deleteTexture: () => {},
    bindTexture: (t, tex) => ops.push(["bindTexture", t, Boolean(tex)]),
    texParameteri: (t, p, v) => ops.push(["texParameteri", t, p, v]),
    createVertexArray: () => ({ vao: 1 }),
    deleteVertexArray: () => {},
    bindVertexArray: (v) => ops.push(["bindVertexArray", Boolean(v)]),
    clear: (m) => ops.push(["clear", m]),
    flush: () => ops.push(["flush"]),
  };

  const gpu = createGpuImports({ memory, gl: mockGl, canvas: { width: 256, height: 256 } });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  // Stage "uMVP" at staging+0 (4 bytes) and 16 floats at staging+16 (64 bytes)
  new TextEncoder().encodeInto("uMVP", new Uint8Array(memory.buffer, stagingOffset, 16));
  const stg = new DataView(memory.buffer, stagingOffset, stagingBytes);
  stg.setFloat32(16, 2.5, true);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.ENABLE, 16);
  v.setUint32(dataBase + cursor + 8, 0x0b71, true); // GL_DEPTH_TEST
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DEPTH_FUNC, 16);
  v.setUint32(dataBase + cursor + 8, 0x0201, true); // GL_LESS
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BLEND_FUNC, 16);
  v.setUint32(dataBase + cursor + 8, 0x0302, true);
  v.setUint32(dataBase + cursor + 12, 0x0303, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.SCISSOR, 24);
  v.setInt32(dataBase + cursor + 8, 1, true);
  v.setInt32(dataBase + cursor + 12, 2, true);
  v.setUint32(dataBase + cursor + 16, 100, true);
  v.setUint32(dataBase + cursor + 20, 120, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.GEN_VERTEX_ARRAYS, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BIND_VERTEX_ARRAY, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_PROGRAM, 16);
  v.setUint32(dataBase + cursor + 8, 10, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.USE_PROGRAM, 16);
  v.setUint32(dataBase + cursor + 8, 10, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.REGISTER_UNIFORM, 24);
  v.setUint32(dataBase + cursor + 8, 10, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, 4, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.UNIFORM_MAT4FV, 24);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  v.setUint8(dataBase + cursor + 16, 0);
  v.setUint32(dataBase + cursor + 20, 16, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.UNIFORM_1I, 16);
  v.setInt32(dataBase + cursor + 8, 0, true);
  v.setInt32(dataBase + cursor + 12, 3, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.ACTIVE_TEXTURE, 16);
  v.setUint32(dataBase + cursor + 8, 0x84c0, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_TEXTURE_2D, 16);
  v.setUint32(dataBase + cursor + 8, 5, true);
  v.setUint32(dataBase + cursor + 12, 0x0de1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.TEX_PARAMETERI, 24);
  v.setUint32(dataBase + cursor + 8, 0x0de1, true);
  v.setUint32(dataBase + cursor + 12, 0x2801, true);
  v.setInt32(dataBase + cursor + 16, 0x2600, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CLEAR, 16);
  v.setUint32(dataBase + cursor + 8, 0x4100, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.ok(ops.some((o) => o[0] === "enable" && o[1] === 0x0b71));
  assert.ok(ops.some((o) => o[0] === "depthFunc" && o[1] === 0x0201));
  assert.ok(ops.some((o) => o[0] === "bindVertexArray" && o[1] === true));
  assert.ok(ops.some((o) => o[0] === "uniformMatrix4fv" && o[1] === true && o[3] === 16 && o[4] === 2.5));
  assert.ok(ops.some((o) => o[0] === "uniform1i" && o[1] === true && o[2] === 3));
  assert.ok(ops.some((o) => o[0] === "texParameteri" && o[1] === 0x0de1 && o[3] === 0x2600));
  assert.ok(ops.some((o) => o[0] === "clear" && o[1] === 0x4100));
  gpu.close();
});

test("WebGL2 backend executes 0x02D BIND_ATTRIB_LOCATION, 0x02E ENABLE_VERTEX_ATTRIB, and normalizes es2gears_x11 shaders", () => {
  const es2gearsVs = [
    "attribute vec3 position;",
    "attribute vec3 normal;",
    "uniform mat4 ModelViewProjectionMatrix;",
    "uniform mat4 NormalMatrix;",
    "uniform vec4 LightSourcePosition;",
    "uniform vec4 MaterialColor;",
    "varying vec4 Color;",
    "void main(void) {",
    "  vec3 N = normalize(vec3(NormalMatrix * vec4(normal, 1.0)));",
    "  vec3 L = normalize(LightSourcePosition.xyz);",
    "  float diffuse = max(dot(N, L), 0.0);",
    "  Color = vec4((0.2 + diffuse) * MaterialColor.xyz, MaterialColor.a);",
    "  gl_Position = ModelViewProjectionMatrix * vec4(position, 1.0);",
    "}",
  ].join("\n");
  const es2gearsFs = [
    "precision mediump float;",
    "varying vec4 Color;",
    "void main(void) {",
    "  gl_FragColor = Color;",
    "}",
  ].join("\n");

  const vs300 = normalizeGlslTo300Es(es2gearsVs, 0x8b31);
  const fs300 = normalizeGlslTo300Es(es2gearsFs, 0x8b30);
  assert.ok(vs300.startsWith("#version 300 es\n"));
  assert.ok(vs300.includes("in vec3 position;"));
  assert.ok(vs300.includes("in vec3 normal;"));
  assert.ok(vs300.includes("out vec4 Color;"));
  assert.ok(fs300.startsWith("#version 300 es\nprecision mediump float;\nout vec4 wasm_FragColor;\n"));
  assert.ok(fs300.includes("in vec4 Color;"));
  assert.ok(fs300.includes("wasm_FragColor = Color;"));

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 1024;
  initRing(memory, ringOffset, ringBytes);

  const ops = [];
  const mockGl = {
    createShader: (t) => ({ t }),
    shaderSource: (s, src) => ops.push(["shaderSource", s.t, src]),
    compileShader: () => {},
    createProgram: () => ({ kind: "prog" }),
    attachShader: () => {},
    linkProgram: () => ops.push(["linkProgram"]),
    bindAttribLocation: (p, idx, name) => ops.push(["bindAttribLocation", Boolean(p), idx, name]),
    enableVertexAttribArray: (idx) => ops.push(["enableVertexAttribArray", idx]),
    disableVertexAttribArray: (idx) => ops.push(["disableVertexAttribArray", idx]),
    bindVertexArray: (vao) => ops.push(["bindVertexArray", vao]),
    createVertexArray: () => ({ vao: true }),
    drawArrays: (mode, first, count) => ops.push(["drawArrays", mode, first, count]),
  };

  const gpu = createGpuImports({ memory, gl: mockGl, canvas: { width: 300, height: 300 } });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  const enc = new TextEncoder();
  const posBytes = enc.encode("position");
  const normBytes = enc.encode("normal");
  new Uint8Array(memory.buffer, stagingOffset, posBytes.byteLength).set(posBytes);
  new Uint8Array(memory.buffer, stagingOffset + 32, normBytes.byteLength).set(normBytes);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_PROGRAM, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  // 0x02D BIND_ATTRIB_LOCATION(program=1, index=0, "position")
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BIND_ATTRIB_LOCATION, 24);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, posBytes.byteLength, true);
  cursor += 24;

  // 0x02D BIND_ATTRIB_LOCATION(program=1, index=1, "normal")
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BIND_ATTRIB_LOCATION, 24);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  v.setUint32(dataBase + cursor + 16, 32, true);
  v.setUint32(dataBase + cursor + 20, normBytes.byteLength, true);
  cursor += 24;

  // 0x02E ENABLE_VERTEX_ATTRIB(index=0, enable=1)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.ENABLE_VERTEX_ATTRIB, 16);
  v.setUint32(dataBase + cursor + 8, 0, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  // 0x02E ENABLE_VERTEX_ATTRIB(index=1, enable=0)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.ENABLE_VERTEX_ATTRIB, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 0, true);
  cursor += 16;

  // 0x02B BIND_VERTEX_ARRAY(0) -> default VAO (null)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BIND_VERTEX_ARRAY, 16);
  v.setUint32(dataBase + cursor + 8, 0, true);
  cursor += 16;

  // 0x00D DRAW_ARRAYS(GL_TRIANGLE_STRIP=5, first=0, count=42)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ARRAYS, 24);
  v.setUint32(dataBase + cursor + 8, 5, true);
  v.setUint32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 42, true);
  cursor += 24;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.ok(ops.some((o) => o[0] === "bindAttribLocation" && o[1] === true && o[2] === 0 && o[3] === "position"));
  assert.ok(ops.some((o) => o[0] === "bindAttribLocation" && o[1] === true && o[2] === 1 && o[3] === "normal"));
  assert.ok(ops.some((o) => o[0] === "enableVertexAttribArray" && o[1] === 0));
  assert.ok(ops.some((o) => o[0] === "disableVertexAttribArray" && o[1] === 1));
  assert.ok(ops.some((o) => o[0] === "bindVertexArray" && o[1] === null));
  assert.ok(ops.some((o) => o[0] === "drawArrays" && o[1] === 5 && o[3] === 42));
  gpu.close();
});

test("WebGL2 backend preserves existing buffer object on repeated CREATE_BUFFER bind", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 1024;
  initRing(memory, ringOffset, ringBytes);

  let createdCount = 0;
  const binds = [];
  const uploads = [];
  const createdBuf = { id: "vbo1" };
  const mockGl = {
    createBuffer: () => {
      createdCount += 1;
      return createdCount === 1 ? createdBuf : { id: `unexpected_${createdCount}` };
    },
    deleteBuffer: () => {},
    bindBuffer: (target, buf) => binds.push([target, buf]),
    bufferData: (target, data, usage) => uploads.push([target, data.byteLength, usage]),
  };

  const gpu = createGpuImports({ memory, gl: mockGl, canvas: { width: 300, height: 300 } });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  new Uint8Array(memory.buffer, stagingOffset, 12).set([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  // First CREATE_BUFFER (buffer_id=7, GL_ARRAY_BUFFER=0x8892)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_BUFFER, 16);
  v.setUint32(dataBase + cursor + 8, 7, true);
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  cursor += 16;

  // BUFFER_DATA_STAGING for buffer_id=7
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  v.setUint32(dataBase + cursor + 8, 7, true);
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, 12, true);
  v.setUint32(dataBase + cursor + 24, 0x88e4, true);
  cursor += 32;

  // Subsequent re-bind via CREATE_BUFFER (buffer_id=7) must NOT call gl.createBuffer() again
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_BUFFER, 16);
  v.setUint32(dataBase + cursor + 8, 7, true);
  v.setUint32(dataBase + cursor + 12, 0x8892, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(createdCount, 1);
  assert.equal(uploads.length, 1);
  assert.deepEqual(uploads[0], [0x8892, 12, 0x88e4]);
  assert.deepEqual(binds, [
    [0x8892, createdBuf],
    [0x8892, createdBuf],
    [0x8892, createdBuf],
  ]);
  gpu.close();
});

test("WebGL2 backend executes 0x02F..0x035 FBO, texSubImage2D, delete, cull/frontFace, and uniform1f/2f/3f packets", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 1024;
  initRing(memory, ringOffset, ringBytes);

  const ops = [];
  const mockGl = {
    createFramebuffer: () => ({ fbo: true }),
    bindFramebuffer: (target, fbo) => ops.push(["bindFramebuffer", target, Boolean(fbo)]),
    deleteFramebuffer: () => ops.push(["deleteFramebuffer"]),
    createTexture: () => ({ tex: true }),
    bindTexture: (target, tex) => ops.push(["bindTexture", target, Boolean(tex)]),
    deleteTexture: () => ops.push(["deleteTexture"]),
    framebufferTexture2D: (target, att, texTarget, tex, level) =>
      ops.push(["framebufferTexture2D", target, att, texTarget, Boolean(tex), level]),
    texSubImage2D: (target, level, x, y, w, h, fmt, type, data) =>
      ops.push(["texSubImage2D", target, level, x, y, w, h, fmt, type, data.byteLength]),
    createProgram: () => ({ prog: true }),
    useProgram: () => {},
    getUniformLocation: (_p, name) => ({ name }),
    uniform1f: (loc, v0) => ops.push(["uniform1f", loc.name, v0]),
    uniform2f: (loc, v0, v1) => ops.push(["uniform2f", loc.name, v0, v1]),
    uniform3f: (loc, v0, v1, v2) => ops.push(["uniform3f", loc.name, v0, v1, v2]),
    cullFace: (mode) => ops.push(["cullFace", mode]),
    frontFace: (mode) => ops.push(["frontFace", mode]),
  };

  const gpu = createGpuImports({ memory, gl: mockGl, canvas: { width: 256, height: 256 } });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);

  const uName = new TextEncoder().encode("uVec");
  new Uint8Array(memory.buffer, stagingOffset, uName.byteLength).set(uName);
  new Uint8Array(memory.buffer, stagingOffset + 64, 16).fill(0x55);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  const v = new DataView(memory.buffer);
  let cursor = 0;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_PROGRAM, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.USE_PROGRAM, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.REGISTER_UNIFORM, 24);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setInt32(dataBase + cursor + 12, 3, true);
  v.setUint32(dataBase + cursor + 16, 0, true);
  v.setUint32(dataBase + cursor + 20, uName.byteLength, true);
  cursor += 24;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CREATE_TEXTURE_2D, 16);
  v.setUint32(dataBase + cursor + 8, 7, true);
  v.setUint32(dataBase + cursor + 12, 0x0de1, true);
  cursor += 16;

  // 0x02F GEN_FRAMEBUFFERS
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.GEN_FRAMEBUFFERS, 16);
  v.setUint32(dataBase + cursor + 8, 2, true);
  cursor += 16;

  // 0x030 BIND_FRAMEBUFFER
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.BIND_FRAMEBUFFER, 16);
  v.setUint32(dataBase + cursor + 8, 0x8d40, true);
  v.setUint32(dataBase + cursor + 12, 2, true);
  cursor += 16;

  // 0x031 FRAMEBUFFER_TEXTURE_2D
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.FRAMEBUFFER_TEXTURE_2D, 32);
  v.setUint32(dataBase + cursor + 8, 0x8d40, true);
  v.setUint32(dataBase + cursor + 12, 0x8ce0, true);
  v.setUint32(dataBase + cursor + 16, 0x0de1, true);
  v.setUint32(dataBase + cursor + 20, 7, true);
  v.setInt32(dataBase + cursor + 24, 0, true);
  cursor += 32;

  // 0x032 TEX_SUB_IMAGE_STAGING (56B)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.TEX_SUB_IMAGE_STAGING, 56);
  v.setUint32(dataBase + cursor + 8, 7, true);
  v.setUint32(dataBase + cursor + 12, 0x0de1, true);
  v.setInt32(dataBase + cursor + 16, 0, true);
  v.setInt32(dataBase + cursor + 20, 2, true);
  v.setInt32(dataBase + cursor + 24, 4, true);
  v.setUint32(dataBase + cursor + 28, 2, true);
  v.setUint32(dataBase + cursor + 32, 2, true);
  v.setUint32(dataBase + cursor + 36, 0x1908, true);
  v.setUint32(dataBase + cursor + 40, 0x1401, true);
  v.setUint32(dataBase + cursor + 44, 64, true);
  v.setUint32(dataBase + cursor + 48, 16, true);
  cursor += 56;

  // 0x034 CULL_FRONT_FACE (cullFace + frontFace)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CULL_FRONT_FACE, 16);
  v.setUint32(dataBase + cursor + 8, 1, true);
  v.setUint32(dataBase + cursor + 12, 0x0405, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.CULL_FRONT_FACE, 16);
  v.setUint32(dataBase + cursor + 8, 2, true);
  v.setUint32(dataBase + cursor + 12, 0x0901, true);
  cursor += 16;

  // 0x035 UNIFORM_1F_2F_3F (componentCount=3)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.UNIFORM_1F_2F_3F, 32);
  v.setInt32(dataBase + cursor + 8, 3, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  v.setFloat32(dataBase + cursor + 16, 1.5, true);
  v.setFloat32(dataBase + cursor + 20, 2.5, true);
  v.setFloat32(dataBase + cursor + 24, 3.5, true);
  v.setUint32(dataBase + cursor + 28, 3, true);
  cursor += 32;

  // 0x033 DELETE_RESOURCE (fbo=6, tex=2)
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DELETE_RESOURCE, 16);
  v.setUint32(dataBase + cursor + 8, 6, true);
  v.setUint32(dataBase + cursor + 12, 2, true);
  cursor += 16;

  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DELETE_RESOURCE, 16);
  v.setUint32(dataBase + cursor + 8, 2, true);
  v.setUint32(dataBase + cursor + 12, 7, true);
  cursor += 16;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.ok(ops.some((o) => o[0] === "bindFramebuffer" && o[1] === 0x8d40 && o[2] === true));
  assert.ok(ops.some((o) => o[0] === "framebufferTexture2D" && o[2] === 0x8ce0 && o[4] === true));
  assert.ok(ops.some((o) => o[0] === "texSubImage2D" && o[3] === 2 && o[4] === 4 && o[9] === 16));
  assert.ok(ops.some((o) => o[0] === "cullFace" && o[1] === 0x0405));
  assert.ok(ops.some((o) => o[0] === "frontFace" && o[1] === 0x0901));
  assert.ok(ops.some((o) => o[0] === "uniform3f" && o[1] === "uVec" && o[2] === 1.5 && o[3] === 2.5 && o[4] === 3.5));
  assert.ok(ops.some((o) => o[0] === "deleteFramebuffer"));
  assert.ok(ops.some((o) => o[0] === "deleteTexture"));
  gpu.close();
});

test("GpuImports WebGL2 decodes and executes 0x036..0x039 instancing and mipmaps", () => {
  const ops = [];
  const gl = {
    createShader: () => ({}),
    shaderSource: () => {},
    compileShader: () => {},
    createProgram: () => ({}),
    attachShader: () => {},
    linkProgram: () => {},
    useProgram: () => {},
    createBuffer: () => ({}),
    bindBuffer: () => {},
    bufferData: () => {},
    createTexture: () => ({}),
    bindTexture: () => {},
    texImage2D: () => {},
    vertexAttribPointer: () => {},
    enableVertexAttribArray: () => {},
    drawArraysInstanced: (...a) => ops.push(["drawArraysInstanced", ...a]),
    drawElementsInstanced: (...a) => ops.push(["drawElementsInstanced", ...a]),
    vertexAttribDivisor: (...a) => ops.push(["vertexAttribDivisor", ...a]),
    generateMipmap: (...a) => ops.push(["generateMipmap", ...a]),
  };
  const memory = new WebAssembly.Memory({ initial: 16 });
  const ringPtr = 4096;
  const ringBytes = 4096;
  const stagingPtr = 16384;
  const stagingBytes = 4096;
  initRing(memory, ringPtr, ringBytes);

  const gpu = createGpuImports({
    memory,
    backend: createWebGL2Backend({ gl }),
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringPtr), ringBytes, BigInt(stagingPtr), stagingBytes);
  assert.ok(ctx > 0);

  const v = new DataView(memory.buffer);
  const dataBase = ringPtr + 32;
  let cursor = 0;

  // 0x038 VERTEX_ATTRIB_DIVISOR
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.VERTEX_ATTRIB_DIVISOR, 16);
  v.setUint32(dataBase + cursor + 8, 2, true);
  v.setUint32(dataBase + cursor + 12, 1, true);
  cursor += 16;

  // 0x039 GENERATE_MIPMAP
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.GENERATE_MIPMAP, 16);
  v.setUint32(dataBase + cursor + 8, 0x0de1, true);
  cursor += 16;

  // 0x036 DRAW_ARRAYS_INSTANCED
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ARRAYS_INSTANCED, 24);
  v.setUint32(dataBase + cursor + 8, 4, true);
  v.setInt32(dataBase + cursor + 12, 0, true);
  v.setUint32(dataBase + cursor + 16, 6, true);
  v.setUint32(dataBase + cursor + 20, 12, true);
  cursor += 24;

  // 0x037 DRAW_ELEMENTS_INSTANCED
  writeHeader(v, dataBase + cursor, WasmGpuOpcode.DRAW_ELEMENTS_INSTANCED, 32);
  v.setUint32(dataBase + cursor + 8, 4, true);
  v.setUint32(dataBase + cursor + 12, 36, true);
  v.setUint32(dataBase + cursor + 16, 0x1403, true);
  v.setUint32(dataBase + cursor + 20, 0, true);
  v.setUint32(dataBase + cursor + 24, 8, true);
  cursor += 32;

  assert.equal(api.submit(ctx, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.deepEqual(ops, [
    ["vertexAttribDivisor", 2, 1],
    ["generateMipmap", 0x0de1],
    ["drawArraysInstanced", 4, 0, 6, 12],
    ["drawElementsInstanced", 4, 36, 0x1403, 0, 8],
  ]);
  gpu.close();
});

test("GpuImports reuses ring/staging typed-array views across multiple submits", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const ringAddr = 4096;
  const ringBytes = 4096;
  const stgAddr = 8192;
  const stgBytes = 4096;
  const dataOffset = 32;
  const dataBytes = ringBytes - dataOffset;

  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, dataOffset, true);
  dv.setUint32(12, dataBytes, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);

  let batches = 0;
  const gpu = createGpuImports({
    memory,
    backend: {
      kind: "trace",
      createContext() {},
      destroyContext() {},
      executeBatch(_ctx, commands) {
        if (commands.length > 0) batches++;
      },
    },
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx > 0);

  for (let i = 0; i < 4; i++) {
    const readOff = dv.getUint32(16, true);
    const abs = ringAddr + dataOffset + readOff;
    const full = new DataView(memory.buffer);
    writeHeader(full, abs, WasmGpuOpcode.CLEAR, 16);
    full.setUint32(abs + 8, 0x4000, true);
    assert.equal(api.submit(ctx, readOff + 16, WasmGpuSubmitFlags.NONE), 0);
  }
  assert.equal(batches, 4);
  gpu.close();
});

test("GpuImports WebGL2 MRU resource caches hit on repeated binds and invalidate on DELETE_RESOURCE", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const ringAddr = 4096;
  const ringBytes = 4096;
  const dataOffset = 32;
  const stgAddr = 16384;
  const stgBytes = 4096;
  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, dataOffset, true);
  dv.setUint32(12, ringBytes - dataOffset, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);

  let nextId = 1;
  const deleted = [];
  const boundBufs = [];
  const mockGl = {
    createBuffer: () => ({ id: nextId++ }),
    bindBuffer: (_t, b) => boundBufs.push(b?.id ?? null),
    deleteBuffer: (b) => deleted.push(["buf", b.id]),
    createTexture: () => ({ id: nextId++ }),
    bindTexture: () => {},
    deleteTexture: (t) => deleted.push(["tex", t.id]),
    createProgram: () => ({ id: nextId++ }),
    useProgram: () => {},
    deleteProgram: (p) => deleted.push(["prog", p.id]),
    createVertexArray: () => ({ id: nextId++ }),
    bindVertexArray: () => {},
    deleteVertexArray: (v) => deleted.push(["vao", v.id]),
    createFramebuffer: () => ({ id: nextId++ }),
    bindFramebuffer: () => {},
    deleteFramebuffer: (f) => deleted.push(["fbo", f.id]),
  };

  const gpu = createGpuImports({ memory, backend: createWebGL2Backend({ gl: mockGl }) });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx > 0);

  const full = new DataView(memory.buffer);
  let cur = 0;
  const emit = (type, bytes, fill) => {
    const abs = ringAddr + dataOffset + cur;
    writeHeader(full, abs, type, bytes);
    fill(abs);
    cur += bytes;
  };
  emit(WasmGpuOpcode.CREATE_BUFFER, 16, (a) => {
    full.setUint32(a + 8, 10, true);
    full.setUint32(a + 12, 0x8892, true);
  });
  emit(WasmGpuOpcode.CREATE_BUFFER, 16, (a) => {
    full.setUint32(a + 8, 10, true);
    full.setUint32(a + 12, 0x8892, true);
  });
  emit(WasmGpuOpcode.DELETE_RESOURCE, 16, (a) => {
    full.setUint32(a + 8, 1, true);
    full.setUint32(a + 12, 10, true);
  });
  emit(WasmGpuOpcode.CREATE_BUFFER, 16, (a) => {
    full.setUint32(a + 8, 10, true);
    full.setUint32(a + 12, 0x8892, true);
  });
  assert.equal(api.submit(ctx, cur, WasmGpuSubmitFlags.NONE), 0);

  assert.equal(boundBufs[0], 1);
  assert.equal(boundBufs[1], 1);
  assert.deepEqual(deleted, [["buf", 1]]);
  assert.equal(boundBufs[2], 2);
  gpu.close();
});

test("GpuImports ringU32 fast decode skips NOPs, increments submit_seq, and reuses SharedArrayBuffer slab", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const ringAddr = 4096; // 4-byte aligned -> ringU32 fast-path
  const ringBytes = 4096;
  const dataOffset = 32;
  const dataBytes = ringBytes - dataOffset;
  const stgAddr = 16384;
  const stgBytes = 4096;
  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, dataOffset, true);
  dv.setUint32(12, dataBytes, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);

  const seenBatches = [];
  const gpu = createGpuImports({
    memory,
    onBatch: (b) => seenBatches.push(b.commands),
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx > 0);

  const full = new DataView(memory.buffer);
  const stg = new Uint8Array(memory.buffer, stgAddr, stgBytes);
  stg.set([1, 2, 3, 4], 0);
  let cur = 0;
  // Emit NOP padding packet + CLEAR + NOP + BUFFER_DATA
  writeHeader(full, ringAddr + dataOffset + cur, WasmGpuOpcode.NOP, 8);
  cur += 8;
  writeHeader(full, ringAddr + dataOffset + cur, WasmGpuOpcode.CLEAR, 16);
  full.setUint32(ringAddr + dataOffset + cur + 8, 0x4000, true);
  cur += 16;
  writeHeader(full, ringAddr + dataOffset + cur, WasmGpuOpcode.NOP, 16);
  cur += 16;
  writeHeader(full, ringAddr + dataOffset + cur, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  full.setUint32(ringAddr + dataOffset + cur + 8, 7, true);
  full.setUint32(ringAddr + dataOffset + cur + 12, 0x8892, true);
  full.setUint32(ringAddr + dataOffset + cur + 16, 0, true);
  full.setUint32(ringAddr + dataOffset + cur + 20, 4, true);
  full.setUint32(ringAddr + dataOffset + cur + 24, 0x88e4, true);
  cur += 32;

  assert.equal(api.submit(ctx, cur, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(seenBatches.length, 1);
  assert.equal(seenBatches[0].length, 2);
  assert.equal(seenBatches[0][0].type, WasmGpuOpcode.CLEAR);
  assert.equal(seenBatches[0][1].type, WasmGpuOpcode.BUFFER_DATA_STAGING);
  assert.deepEqual(Array.from(seenBatches[0][1].data), [1, 2, 3, 4]);
  assert.equal(dv.getUint32(16, true), cur);
  assert.equal(dv.getUint32(20, true), cur);
  assert.equal(dv.getUint32(24, true), 1);

  gpu.close();
});

test("GpuImports submit coalesces empty/NOP-only batches and guards cached ringU32 across memory.grow", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const ringAddr = 4096;
  const ringBytes = 4096;
  const dataOffset = 32;
  const dataBytes = ringBytes - dataOffset;
  const stgAddr = 8192;
  const stgBytes = 4096;
  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, dataOffset, true);
  dv.setUint32(12, dataBytes, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);

  const batches = [];
  const gpu = createGpuImports({
    memory,
    onBatch: (b) => batches.push({ count: b.commands.length, flags: b.flags }),
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx > 0);

  // Empty submit with NONE skips executeBatch while advancing submit_seq
  assert.equal(api.submit(ctx, 0, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches.length, 0);
  assert.equal(dv.getUint32(24, true), 1);

  // Empty submit with PRESENT still dispatches
  assert.equal(api.submit(ctx, 0, WasmGpuSubmitFlags.PRESENT), 0);
  assert.equal(batches.length, 1);
  assert.deepEqual(batches[0], { count: 0, flags: WasmGpuSubmitFlags.PRESENT });
  assert.equal(dv.getUint32(24, true), 2);

  // NOP-only range advances read_offset/submit_seq without calling executeBatch
  const full = new DataView(memory.buffer);
  writeHeader(full, ringAddr + dataOffset, WasmGpuOpcode.NOP, 16);
  assert.equal(api.submit(ctx, 16, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches.length, 1);
  assert.equal(dv.getUint32(16, true), 16);
  assert.equal(dv.getUint32(24, true), 3);

  // Growing WebAssembly.Memory detaches old buffer; ringU32 guard refreshes cleanly
  memory.grow(1);
  const full2 = new DataView(memory.buffer);
  const dv2 = new DataView(memory.buffer, ringAddr, ringBytes);
  writeHeader(full2, ringAddr + dataOffset + 16, WasmGpuOpcode.CLEAR, 16);
  full2.setUint32(ringAddr + dataOffset + 24, 0x4000, true);
  assert.equal(api.submit(ctx, 32, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches.length, 2);
  assert.deepEqual(batches[1], { count: 1, flags: WasmGpuSubmitFlags.NONE });
  assert.equal(dv2.getUint32(16, true), 32);
  assert.equal(dv2.getUint32(24, true), 4);

  gpu.close();
});

test("GpuImports supports 512 KiB ring, 8 MiB staging slices, and cross-worker context_create/submit rebind", () => {
  const ringBytes = 512 * 1024;
  const dataOffset = 32;
  const dataBytes = ringBytes - dataOffset;
  const stgBytes = 8 * 1024 * 1024;
  // 256 pages = 16 MiB shared WebAssembly.Memory
  const memory = new WebAssembly.Memory({ initial: 256, maximum: 256, shared: true });
  const ringAddr = 4096;
  const stgAddr = 1024 * 1024;

  const hdr = new DataView(memory.buffer, ringAddr, ringBytes);
  hdr.setUint32(0, WASM_GPU_RING_MAGIC, true);
  hdr.setUint32(4, WASM_GPU_ABI_VERSION, true);
  hdr.setUint32(8, dataOffset, true);
  hdr.setUint32(12, dataBytes, true);
  hdr.setUint32(16, 0, true);
  hdr.setUint32(20, 0, true);
  hdr.setUint32(24, 0, true);

  const stg = new Uint8Array(memory.buffer, stgAddr, stgBytes);
  stg[0] = 0x5a;
  stg[stgBytes - 1] = 0xa5;

  // 1. Direct copyStagingRange with 8 MiB SharedArrayBuffer slice grows slab cleanly without truncation
  const slab = createStagingSlab();
  const fullCopy = copyStagingRange(slab, stg, 0, stgBytes, true);
  assert.equal(fullCopy.byteLength, stgBytes);
  assert.equal(fullCopy[0], 0x5a);
  assert.equal(fullCopy[stgBytes - 1], 0xa5);
  assert.equal(fullCopy.buffer instanceof ArrayBuffer, true);

  // 2. Worker 1 binds 512 KiB ring + 8 MiB staging and submits an 8 MiB BUFFER_DATA_STAGING packet
  const batches1 = [];
  const gpu1 = createGpuImports({
    memory,
    onBatch: (b) => batches1.push(b.commands),
  });
  const api1 = gpu1.imports.wasm_gpu;
  const ctx1 = api1.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx1 > 0);

  const full = new DataView(memory.buffer);
  let cursor = 0;
  writeHeader(full, ringAddr + dataOffset + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  full.setUint32(ringAddr + dataOffset + cursor + 8, 0x8892, true); // GL_ARRAY_BUFFER
  full.setUint32(ringAddr + dataOffset + cursor + 12, 0x88e4, true); // GL_STATIC_DRAW
  full.setUint32(ringAddr + dataOffset + cursor + 16, 0, true); // stagingOffset = 0
  full.setUint32(ringAddr + dataOffset + cursor + 20, stgBytes, true); // 8 MiB
  cursor += 32;

  assert.equal(api1.submit(ctx1, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches1.length, 1);
  assert.equal(batches1[0].length, 1);
  assert.equal(batches1[0][0].data.byteLength, stgBytes);
  assert.equal(batches1[0][0].data[0], 0x5a);
  assert.equal(batches1[0][0].data[stgBytes - 1], 0xa5);
  assert.equal(hdr.getUint32(16, true), cursor);
  assert.equal(hdr.getUint32(24, true), 1);

  // 3. Worker 2 rebinds the same shared ring + staging and decodes from readOffset -> writeOffset
  const batches2 = [];
  const gpu2 = createGpuImports({
    memory,
    onBatch: (b) => batches2.push(b.commands),
  });
  const api2 = gpu2.imports.wasm_gpu;
  const ctx2 = api2.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx2 > 0);

  stg[128] = 0x33;
  stg[129] = 0x44;
  writeHeader(full, ringAddr + dataOffset + cursor, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
  full.setUint32(ringAddr + dataOffset + cursor + 8, 0x8892, true);
  full.setUint32(ringAddr + dataOffset + cursor + 12, 0x88e4, true);
  full.setUint32(ringAddr + dataOffset + cursor + 16, 128, true);
  full.setUint32(ringAddr + dataOffset + cursor + 20, 2, true);
  cursor += 32;

  assert.equal(api2.submit(ctx2, cursor, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches2.length, 1);
  assert.equal(batches2[0].length, 1);
  assert.deepEqual(Array.from(batches2[0][0].data), [0x33, 0x44]);
  assert.equal(hdr.getUint32(16, true), cursor);
  assert.equal(hdr.getUint32(24, true), 2);

  gpu1.close();
  gpu2.close();
});

test("build-code-arena-runtime.py wires single GpuServiceWorker RPC and shutdown lifecycle", async () => {
  const fs = await import("node:fs");
  const builderPy = fs.readFileSync(new URL("../scripts/build-code-arena-runtime.py", import.meta.url), "utf8");
  assert.match(builderPy, /"gpu-service-worker"/);
  assert.match(builderPy, /new URL\("\.\/gpu\/gpu-service-worker\.js", import\.meta\.url\)[\s\S]{0,160}new Worker\(/);
  assert.match(builderPy, /name: "fex-gpu-service"/);
  assert.match(builderPy, /case "gpu_rpc_attach":/);
  assert.match(builderPy, /gpuServiceWorker\.postMessage\(\{ type: "shutdown" \}\)/);
  assert.match(builderPy, /const canUseRpc =/);
  assert.match(builderPy, /gpu_rpc_attach/);
  assert.match(builderPy, /Atomics\.wait\(ctrlI32, 0, 0, 30000\)/);
  assert.doesNotMatch(builderPy, /ensureGpuPrewarm/);
});

test("createGpuImports with allowPerContextMemory serves multiple WebAssembly.Memory instances", () => {
  const mem1 = new WebAssembly.Memory({ initial: 1 });
  const mem2 = new WebAssembly.Memory({ initial: 1 });
  const batches = [];
  const gpu = createGpuImports({
    allowPerContextMemory: true,
    maxContexts: 4,
    onBatch: ({ ctxHandle, commands }) => batches.push({ handle: ctxHandle, count: commands.length }),
  });

  const initRing = (mem, ringAddr, stgAddr) => {
    const dv = new DataView(mem.buffer, ringAddr, 4096);
    dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
    dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
    dv.setUint32(8, 32, true);
    dv.setUint32(12, 4096 - 32, true);
    dv.setUint32(16, 0, true);
    dv.setUint32(20, 0, true);
    dv.setUint32(24, 0, true);
    dv.setUint32(28, 0, true);
    writeHeader(dv, 32, WasmGpuOpcode.CLEAR, 16);
    dv.setUint32(40, 0x4000, true);
    return { ringAddr: BigInt(ringAddr), stgAddr: BigInt(stgAddr) };
  };

  const r1 = initRing(mem1, 4096, 8192);
  const r2 = initRing(mem2, 16384, 20480);
  const c1 = gpu.imports.wasm_gpu.context_create(1, r1.ringAddr, 4096, r1.stgAddr, 4096, mem1);
  const c2 = gpu.imports.wasm_gpu.context_create(2, r2.ringAddr, 4096, r2.stgAddr, 4096, mem2);
  assert.ok(c1 > 0 && c2 > 0 && c1 !== c2);
  assert.equal(gpu.imports.wasm_gpu.submit(c1, 16, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(gpu.imports.wasm_gpu.submit(c2, 16, WasmGpuSubmitFlags.NONE), 0);
  assert.deepEqual(batches, [
    { handle: c1, count: 1 },
    { handle: c2, count: 1 },
  ]);
  assert.equal(gpu.imports.wasm_gpu.context_destroy(c1), 0);
  assert.equal(gpu.imports.wasm_gpu.context_destroy(c2), 0);
  gpu.retire();
});

test("GpuImports reuses frozen EMPTY_COMMANDS across empty PRESENT submits and updates ring header cleanly", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const ringAddr = 4096;
  const ringBytes = 4096;
  const stgAddr = 8192;
  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, 32, true);
  dv.setUint32(12, ringBytes - 32, true);

  const seenCommands = [];
  const gpu = createGpuImports({
    memory,
    onBatch: (b) => seenCommands.push(b.commands),
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), 4096);
  assert.equal(api.submit(ctx, 0, WasmGpuSubmitFlags.PRESENT), 0);
  assert.equal(api.submit(ctx, 0, WasmGpuSubmitFlags.PRESENT), 0);
  assert.equal(seenCommands.length, 2);
  assert.equal(seenCommands[0], seenCommands[1]);
  assert.equal(seenCommands[0].length, 0);
  assert.equal(dv.getUint32(24, true), 2);
  gpu.close();
});

test("GpuImports stress: ring/staging wraparound, context rebind, and memory.grow view refresh", () => {
  for (const shared of [false, true]) {
    const memory = new WebAssembly.Memory({ initial: 2, maximum: 6, shared });
    const ringAddr = 1024;
    const dataBytes = 128;
    const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
    const stgAddr = 4096;
    const stgBytes = 8192;
    initRing(memory, ringAddr, ringBytes);

    const batches = [];
    const gpu1 = createGpuImports({
      memory,
      onBatch: (b) => batches.push(b.commands.map((c) => ({ type: c.type, data: c.data ? c.data.slice() : null }))),
    });
    const api1 = gpu1.imports.wasm_gpu;
    const ctx1 = api1.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
    assert.ok(ctx1 > 0);

    const dataBase = ringAddr + WASM_GPU_RING_HEADER_BYTES;
    const stg = new Uint8Array(memory.buffer, stgAddr, stgBytes);
    let dv = new DataView(memory.buffer);

    // 1. Multiple submits wrapping the 128-byte command ring + varying staging offsets
    let writeOff = 0;
    for (let round = 0; round < 10; round++) {
      const payloadLen = 64 + (round % 3) * 128;
      const stgOff = (round * 257) % (stgBytes - payloadLen);
      stg.fill((round + 1) & 0xff, stgOff, stgOff + payloadLen);

      if (writeOff + 32 > dataBytes) {
        const tailPad = dataBytes - writeOff;
        if (tailPad >= 8) {
          writeHeader(dv, dataBase + writeOff, WasmGpuOpcode.NOP, tailPad);
        }
        writeOff = 0;
      }
      writeHeader(dv, dataBase + writeOff, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
      dv.setUint32(dataBase + writeOff + 8, 10 + round, true);
      dv.setUint32(dataBase + writeOff + 12, 0x8892, true);
      dv.setUint32(dataBase + writeOff + 16, stgOff, true);
      dv.setUint32(dataBase + writeOff + 20, payloadLen, true);
      dv.setUint32(dataBase + writeOff + 24, 0x88e4, true);
      writeOff = (writeOff + 32) % dataBytes;

      assert.equal(api1.submit(ctx1, writeOff, WasmGpuSubmitFlags.NONE), 0);
      const lastCmd = batches[batches.length - 1][0];
      assert.equal(lastCmd.data.byteLength, payloadLen);
      assert.equal(lastCmd.data[0], (round + 1) & 0xff);
      assert.equal(lastCmd.data[payloadLen - 1], (round + 1) & 0xff);
    }

    // 2. Grow WebAssembly.Memory between submits and verify cachedBuffer invalidates cleanly
    memory.grow(2);
    dv = new DataView(memory.buffer);
    const grownStg = new Uint8Array(memory.buffer, stgAddr, stgBytes);
    grownStg.fill(0x7c, 512, 512 + 1024);

    if (writeOff + 32 > dataBytes) {
      const tailPad = dataBytes - writeOff;
      if (tailPad >= 8) writeHeader(dv, dataBase + writeOff, WasmGpuOpcode.NOP, tailPad);
      writeOff = 0;
    }
    writeHeader(dv, dataBase + writeOff, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
    dv.setUint32(dataBase + writeOff + 8, 99, true);
    dv.setUint32(dataBase + writeOff + 12, 0x8892, true);
    dv.setUint32(dataBase + writeOff + 16, 512, true);
    dv.setUint32(dataBase + writeOff + 20, 1024, true);
    dv.setUint32(dataBase + writeOff + 24, 0x88e4, true);
    writeOff = (writeOff + 32) % dataBytes;

    assert.equal(api1.submit(ctx1, writeOff, WasmGpuSubmitFlags.NONE), 0);
    assert.equal(batches[batches.length - 1][0].data.byteLength, 1024);
    assert.equal(batches[batches.length - 1][0].data[0], 0x7c);

    // 3. Rebind a second GpuImports instance after growing memory to a ring/staging in newly grown pages
    const highRingAddr = 3 * 65536;
    const highStgAddr = 3 * 65536 + 4096;
    initRing(memory, highRingAddr, ringBytes);
    const rebindBatches = [];
    const gpu2 = createGpuImports({
      memory,
      onBatch: (b) => rebindBatches.push(b.commands),
    });
    const api2 = gpu2.imports.wasm_gpu;
    const ctx2 = api2.context_create(2, BigInt(highRingAddr), ringBytes, BigInt(highStgAddr), 4096);
    assert.ok(ctx2 > 0);

    new Uint8Array(memory.buffer, highStgAddr, 64).fill(0x9e);
    writeHeader(dv, highRingAddr + WASM_GPU_RING_HEADER_BYTES, WasmGpuOpcode.BUFFER_DATA_STAGING, 32);
    dv.setUint32(highRingAddr + WASM_GPU_RING_HEADER_BYTES + 8, 100, true);
    dv.setUint32(highRingAddr + WASM_GPU_RING_HEADER_BYTES + 12, 0x8892, true);
    dv.setUint32(highRingAddr + WASM_GPU_RING_HEADER_BYTES + 16, 0, true);
    dv.setUint32(highRingAddr + WASM_GPU_RING_HEADER_BYTES + 20, 64, true);
    dv.setUint32(highRingAddr + WASM_GPU_RING_HEADER_BYTES + 24, 0x88e4, true);
    assert.equal(api2.submit(ctx2, 32, WasmGpuSubmitFlags.NONE), 0);
    assert.equal(rebindBatches.length, 1);
    assert.equal(rebindBatches[0][0].data.byteLength, 64);
    assert.equal(rebindBatches[0][0].data[0], 0x9e);

    gpu1.close();
    gpu2.close();
  }
});

test("GpuImports context_create/destroy lifecycle, invalid packets/opcodes, and wraparound bounds", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4 });
  const batches = [];
  const gpu = createGpuImports({
    memory,
    maxContexts: 2,
    onBatch: (b) => batches.push(b),
  });
  const api = gpu.imports.wasm_gpu;

  // Invalid context_create parameters
  assert.equal(api.context_create(1, 1024, 256, 2048n, 256), -22); // non-BigInt ptr
  assert.equal(api.context_create(1, -1n, 256, 2048n, 256), -22);
  assert.equal(api.context_create(1, 1024n, 16, 2048n, 256), -22); // ringBytes <= header
  assert.equal(api.context_create(1, BigInt(memory.buffer.byteLength), 256, 2048n, 256), -22);

  // Bad ring header magic
  const ringA = 4096;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + 128;
  const stgA = 8192;
  const dv = new DataView(memory.buffer);
  dv.setUint32(ringA, 0xdeadbeef, true);
  assert.equal(api.context_create(1, BigInt(ringA), ringBytes, BigInt(stgA), 256), -22);

  // Valid contexts up to maxContexts=2, 3rd returns -ENOMEM (-12)
  initRing(memory, ringA, ringBytes);
  const ringB = 4608;
  initRing(memory, ringB, ringBytes);
  const ctx1 = api.context_create(1, BigInt(ringA), ringBytes, BigInt(stgA), 256);
  const ctx2 = api.context_create(1, BigInt(ringB), ringBytes, BigInt(stgA), 256);
  assert.ok(ctx1 > 0 && ctx2 > 0);
  assert.equal(api.context_create(1, BigInt(ringB), ringBytes, BigInt(stgA), 256), -12);

  // Destroy ctx2 and verify double-destroy/submit returns -EBADF (-9)
  assert.equal(api.context_destroy(ctx2), 0);
  assert.equal(api.context_destroy(ctx2), -9);
  assert.equal(api.submit(ctx2, 0, WasmGpuSubmitFlags.NONE), -9);

  // Invalid writeOffset > dataBytes
  assert.equal(api.submit(ctx1, 129, WasmGpuSubmitFlags.NONE), -22);

  // Packet length < 8 -> -EINVAL (-22)
  const dataBase = ringA + WASM_GPU_RING_HEADER_BYTES;
  writeHeader(dv, dataBase, WasmGpuOpcode.NOP, 4);
  assert.equal(api.submit(ctx1, 8, WasmGpuSubmitFlags.NONE), -22);

  // Packet length extending past writeOffset -> -EINVAL (-22)
  writeHeader(dv, dataBase, WasmGpuOpcode.NOP, 32);
  assert.equal(api.submit(ctx1, 16, WasmGpuSubmitFlags.NONE), -22);

  // Unknown opcode -> -EINVAL (-22)
  writeHeader(dv, dataBase, 0x7fff, 8);
  assert.equal(api.submit(ctx1, 8, WasmGpuSubmitFlags.NONE), -22);

  // True command-ring wraparound: readOffset=96, writeOffset=16 (32B tail + 16B head)
  dv.setUint32(ringA + 16, 96, true); // readOffset
  writeHeader(dv, dataBase + 96, WasmGpuOpcode.CLEAR_COLOR, 24);
  dv.setFloat32(dataBase + 104, 0.25, true);
  dv.setFloat32(dataBase + 108, 0.5, true);
  dv.setFloat32(dataBase + 112, 0.75, true);
  dv.setFloat32(dataBase + 116, 1.0, true);
  writeHeader(dv, dataBase + 120, WasmGpuOpcode.NOP, 8);
  writeHeader(dv, dataBase, WasmGpuOpcode.CLEAR, 16);
  dv.setUint32(dataBase + 8, 0x4000, true);
  assert.equal(api.submit(ctx1, 16, WasmGpuSubmitFlags.PRESENT), 0);
  assert.equal(batches.length, 1);
  assert.equal(batches[0].commands.length, 2);
  assert.equal(batches[0].commands[0].type, WasmGpuOpcode.CLEAR_COLOR);
  assert.equal(batches[0].commands[1].type, WasmGpuOpcode.CLEAR);
  assert.equal(dv.getUint32(ringA + 16, true), 16);
  assert.equal(dv.getUint32(ringA + 20, true), 16); // writeOffset
  assert.equal(dv.getUint32(ringA + 24, true), 1); // submit_seq

  // Retire invalidates remaining contexts
  gpu.retire();
  assert.equal(api.submit(ctx1, 0, WasmGpuSubmitFlags.NONE), -9);
  assert.equal(api.context_destroy(ctx1), -9);
  assert.equal(api.context_create(1, BigInt(ringA), ringBytes, BigInt(stgA), 256), -22);
});

test("GpuImports high-throughput ring wraparound, executeBatch error propagation, and multi-round teardown", () => {
  const initRing = (dv, ptr, bytes) => {
    dv.setUint32(ptr + 0, WASM_GPU_RING_MAGIC, true);
    dv.setUint32(ptr + 4, WASM_GPU_ABI_VERSION, true);
    dv.setUint32(ptr + 8, WASM_GPU_RING_HEADER_BYTES, true);
    dv.setUint32(ptr + 12, bytes, true);
    dv.setUint32(ptr + 16, 0, true);
    dv.setUint32(ptr + 20, 0, true);
    dv.setUint32(ptr + 24, 0, true);
    dv.setUint32(ptr + 28, 0, true);
  };
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4 });
  const dv = new DataView(memory.buffer);
  const ringPtr = 1024;
  const dataBytes = 128;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
  const stgPtr = 4096;
  initRing(dv, ringPtr, dataBytes);

  let failNextBatch = false;
  let failDestroy = false;
  let backendDestroyed = 0;
  const seenCommands = [];
  const gpu = createGpuImports({
    memory,
    maxContexts: 1,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {
        if (failDestroy) throw new Error("destroyContext boom");
      },
      destroy() {
        backendDestroyed++;
      },
      executeBatch(_ctx, commands) {
        if (failNextBatch) throw new Error("executeBatch boom");
        seenCommands.push(...commands);
      },
    },
  });
  const api = gpu.imports.wasm_gpu;
  const ctx1 = api.context_create(1, BigInt(ringPtr), ringBytes, BigInt(stgPtr), 256);
  assert.ok(ctx1 > 0);

  // High-throughput 120-iteration ring wraparound (16B CLEAR packets in 128B ring)
  let wOff = 0;
  for (let i = 0; i < 120; i++) {
    if (wOff + 16 > dataBytes) wOff = 0;
    writeHeader(dv, ringPtr + WASM_GPU_RING_HEADER_BYTES + wOff, WasmGpuOpcode.CLEAR, 16);
    dv.setUint32(ringPtr + WASM_GPU_RING_HEADER_BYTES + wOff + 8, i, true);
    wOff += 16;
    assert.equal(api.submit(ctx1, wOff, WasmGpuSubmitFlags.NONE), 0);
  }
  assert.equal(seenCommands.length, 120);
  assert.equal(dv.getUint32(ringPtr + 24, true), 120);

  // executeBatch error returns -EINVAL (-22) on both command and flag-only paths
  failNextBatch = true;
  if (wOff + 16 > dataBytes) wOff = 0;
  writeHeader(dv, ringPtr + WASM_GPU_RING_HEADER_BYTES + wOff, WasmGpuOpcode.CLEAR, 16);
  wOff += 16;
  assert.equal(api.submit(ctx1, wOff, WasmGpuSubmitFlags.NONE), -22);
  assert.equal(api.submit(ctx1, wOff, WasmGpuSubmitFlags.PRESENT), -22);
  failNextBatch = false;

  // Throwing destroyContext still removes ctx1 so Round 2 can create a new context under maxContexts=1
  failDestroy = true;
  assert.throws(() => api.context_destroy(ctx1), /destroyContext boom/);
  failDestroy = false;
  assert.equal(api.submit(ctx1, wOff, WasmGpuSubmitFlags.NONE), -9);
  const ctx2 = api.context_create(1, BigInt(ringPtr), ringBytes, BigInt(stgPtr), 256);
  assert.ok(ctx2 > ctx1);

  gpu.retire();
  assert.equal(backendDestroyed, 1);
});

test("GpuImports retire() destroys WebGPUBackend vulkanExecutor resources across rounds", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4 });
  const destroyedTextures = [];
  const gpu = createGpuImports({
    memory,
    gpuDevice: {
      queue: { writeBuffer: () => {}, submit: () => {} },
      createBuffer: () => ({ destroy: () => {} }),
      createTexture: () => ({ createView: () => ({}), destroy: () => destroyedTextures.push(1) }),
      createSampler: () => ({}),
      createBindGroupLayout: () => ({}),
      createBindGroup: () => ({}),
      createShaderModule: () => ({}),
      createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
      createCommandEncoder: () => ({
        beginRenderPass: () => ({ setPipeline: () => {}, setViewport: () => {}, setScissorRect: () => {}, setBindGroup: () => {}, draw: () => {}, end: () => {} }),
        finish: () => ({}),
      }),
    },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  const dv = new DataView(memory.buffer);
  dv.setUint32(1024 + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(1024 + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(1024 + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(1024 + 12, 256, true);
  dv.setUint32(1024 + 16, 0, true);
  dv.setUint32(1024 + 20, 0, true);
  dv.setUint32(1024 + 24, 0, true);
  dv.setUint32(1024 + 28, 0, true);
  const ctx = gpu.imports.wasm_gpu.context_create(1, 1024n, WASM_GPU_RING_HEADER_BYTES + 256, 4096n, 256);
  assert.ok(ctx > 0);

  // Submit a VK_CREATE_IMAGE packet (opcode 0x106, 24 bytes) so vulkanExecutor allocates a texture
  const cmdOff = 1024 + WASM_GPU_RING_HEADER_BYTES;
  writeHeader(dv, cmdOff, 0x106, 24);
  dv.setUint32(cmdOff + 8, 55, true); // imageId
  dv.setUint32(cmdOff + 12, 32, true); // width
  dv.setUint32(cmdOff + 16, 32, true); // height
  dv.setUint32(cmdOff + 20, 37, true); // format
  assert.equal(gpu.imports.wasm_gpu.submit(ctx, 24, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(destroyedTextures.length, 0);

  gpu.retire();
  assert.equal(destroyedTextures.length, 1);
});

test("GpuImports enforces 4-byte ring alignment bounds and tears down multi-context SharedArrayBuffer state cleanly", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 2, shared: true });
  const gpu = createGpuImports({ memory });
  const api = gpu.imports.wasm_gpu;
  const dv = new DataView(memory.buffer);

  // 1. Unaligned dataOffset / dataBytes in ring header must return -22 (-EINVAL)
  dv.setUint32(1024 + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(1024 + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(1024 + 8, WASM_GPU_RING_HEADER_BYTES + 2, true); // unaligned dataOffset
  dv.setUint32(1024 + 12, 256, true);
  assert.equal(api.context_create(1, 1024n, 512, 4096n, 256), -22);

  dv.setUint32(1024 + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(1024 + 12, 255, true); // unaligned dataBytes
  assert.equal(api.context_create(1, 1024n, 512, 4096n, 256), -22);

  // 2. Valid SharedArrayBuffer multi-context create + unaligned submit/readOffset guards
  dv.setUint32(1024 + 12, 256, true);
  dv.setUint32(1024 + 16, 0, true);
  const c1 = api.context_create(1, 1024n, 512, 4096n, 256);
  const c2 = api.context_create(2, 1024n, 512, 4096n, 256);
  assert.ok(c1 > 0 && c2 > 0 && c1 !== c2);

  assert.equal(api.submit(c1, 3, WasmGpuSubmitFlags.NONE), -22); // unaligned wOff
  dv.setUint32(1024 + 16, 5, true); // corrupt unaligned readOffset
  assert.equal(api.submit(c1, 8, WasmGpuSubmitFlags.NONE), -22);
  dv.setUint32(1024 + 16, 0, true);

  // 3. Destroy c1, then retire() cleans up remaining c2 and blocks further ops
  assert.equal(api.context_destroy(c1), 0);
  gpu.retire();
  gpu.retire(); // idempotent
  assert.equal(api.submit(c2, 0, WasmGpuSubmitFlags.NONE), -9); // -EBADF
  assert.equal(api.context_destroy(c2), -9);
  assert.equal(api.context_create(3, 1024n, 512, 4096n, 256), -22);
});

test("GpuImports rolls back failed createContext, guards detached memory on submit, and survives throwing destroyContext in retire()", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const dv = new DataView(memory.buffer);
  dv.setUint32(1024 + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(1024 + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(1024 + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(1024 + 12, 256, true);
  dv.setUint32(1024 + 16, 0, true);

  let failCreate = true;
  let destroyCtxCalls = 0;
  let backendDestroyed = false;
  const mockBackend = {
    kind: "mock",
    createContext() {
      if (failCreate) throw new Error("backend createContext boom");
    },
    destroyContext() {
      destroyCtxCalls += 1;
      if (destroyCtxCalls === 1) throw new Error("backend destroyContext boom");
    },
    executeBatch() {},
    destroy() {
      backendDestroyed = true;
    },
  };

  const gpu = createGpuImports({ memory, backend: mockBackend });
  const api = gpu.imports.wasm_gpu;

  // 1. Failing backend createContext rolls back cleanly without leaking handle
  assert.equal(api.context_create(1, 1024n, 512, 4096n, 256), -22);

  // 2. Subsequent valid createContext succeeds, and detached memory.buffer on submit returns -EINVAL
  failCreate = false;
  const c1 = api.context_create(1, 1024n, 512, 4096n, 256);
  const c2 = api.context_create(2, 1024n, 512, 4096n, 256);
  assert.ok(c1 > 0 && c2 > 0);

  const origDescriptor = Object.getOwnPropertyDescriptor(WebAssembly.Memory.prototype, "buffer");
  let forceDetached = false;
  Object.defineProperty(memory, "buffer", {
    get() {
      return forceDetached ? new ArrayBuffer(0) : origDescriptor.get.call(this);
    },
  });
  forceDetached = true;
  assert.equal(api.submit(c1, 0, WasmGpuSubmitFlags.NONE), -22);

  // 3. retire() cleans up all contexts and calls backend.destroy() even if destroyContext throws
  gpu.retire();
  assert.equal(destroyCtxCalls, 2);
  assert.equal(backendDestroyed, true);
  assert.equal(api.submit(c2, 0, WasmGpuSubmitFlags.NONE), -9);
});

test("GpuImports avoids duplicate DataView on context_create, reuses EMPTY_U8 for 0-byte staging, and pools software vkCommands", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const ringAddr = 1024;
  const ringBytes = 4096;
  const dataOffset = 32;
  const dataBytes = ringBytes - dataOffset;

  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, dataOffset, true);
  dv.setUint32(12, dataBytes, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);

  let createdCtx = null;
  const backend = {
    kind: "mock-pool",
    contexts: new Map(),
    createContext(ctx) {
      createdCtx = ctx;
      this.contexts.set(ctx.handle, ctx);
    },
    destroyContext(ctx) {
      this.contexts.delete(ctx.handle);
    },
    executeBatch() {},
  };

  const gpu = createGpuImports({ memory, backend });
  const api = gpu.imports.wasm_gpu;
  const OrigDataView = globalThis.DataView;
  let dataViewCount = 0;
  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dataViewCount += 1;
      super(...args);
    }
  };
  let h1;
  let h2;
  try {
    h1 = api.context_create(1, BigInt(ringAddr), ringBytes, 0n, 0);
    h2 = api.context_create(2, BigInt(ringAddr), ringBytes, 0n, 0);
  } finally {
    globalThis.DataView = OrigDataView;
  }
  assert.ok(h1 > 0 && h2 > 0);
  assert.equal(dataViewCount, 2); // 1 ringView per context_create (no throwaway hdrView)
  assert.equal(createdCtx.stagingView.byteLength, 0);

  // Submitting empty ring twice reuses cached views cleanly
  assert.equal(api.submit(h1, 0, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(api.submit(h2, 0, WasmGpuSubmitFlags.NONE), 0);
  gpu.retire();
});

test("GpuImports UNIFORM_MAT4FV reuses cached DataViews across repeated submits and memory.grow", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4 });
  const ringAddr = 1024;
  const ringBytes = 4096;
  const stgAddr = 8192;
  const stgBytes = 4096;
  initRing(memory, ringAddr, ringBytes);

  const batches = [];
  const gpu = createGpuImports({
    memory,
    onBatch: (b) => batches.push(b.commands),
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
  assert.ok(ctx > 0);

  let dv = new DataView(memory.buffer);
  const dataBase = ringAddr + WASM_GPU_RING_HEADER_BYTES;
  const dataBytes = ringBytes - WASM_GPU_RING_HEADER_BYTES;

  const writeMat4Submit = (writeOff, valBase) => {
    for (let i = 0; i < 16; i++) {
      dv.setFloat32(stgAddr + i * 4, valBase + i * 0.5, true);
    }
    const off = dataBase + writeOff;
    writeHeader(dv, off, WasmGpuOpcode.UNIFORM_MAT4FV, 24);
    dv.setInt32(off + 8, 3, true); // location
    dv.setUint32(off + 12, 1, true); // count
    dv.setUint8(off + 16, 0); // transpose
    dv.setUint32(off + 20, 0, true); // stagingOffset
    return (writeOff + 24) % dataBytes;
  };

  let writeOff = 0;
  const OrigDataView = globalThis.DataView;
  const OrigUint8Array = globalThis.Uint8Array;
  const OrigUint32Array = globalThis.Uint32Array;
  let dvCount = 0;
  let u8Count = 0;
  let u32Count = 0;

  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dvCount += 1;
      super(...args);
    }
  };
  globalThis.Uint8Array = class CountingUint8Array extends OrigUint8Array {
    constructor(...args) {
      u8Count += 1;
      super(...args);
    }
  };
  globalThis.Uint32Array = class CountingUint32Array extends OrigUint32Array {
    constructor(...args) {
      u32Count += 1;
      super(...args);
    }
  };

  try {
    // 1st submit: lazily caches stagingDv (1 DataView) for non-shared ArrayBuffer
    writeOff = writeMat4Submit(writeOff, 1);
    assert.equal(api.submit(ctx, writeOff, WasmGpuSubmitFlags.NONE), 0);
    assert.equal(dvCount, 1);
    assert.equal(u8Count, 0);
    assert.equal(u32Count, 0);

    // 2nd & 3rd submits: 0 DataView, 0 Uint8Array, 0 Uint32Array allocations
    dvCount = 0;
    writeOff = writeMat4Submit(writeOff, 10);
    assert.equal(api.submit(ctx, writeOff, WasmGpuSubmitFlags.NONE), 0);
    writeOff = writeMat4Submit(writeOff, 20);
    assert.equal(api.submit(ctx, writeOff, WasmGpuSubmitFlags.NONE), 0);
    assert.equal(dvCount, 0);
    assert.equal(u8Count, 0);
    assert.equal(u32Count, 0);
  } finally {
    globalThis.DataView = OrigDataView;
    globalThis.Uint8Array = OrigUint8Array;
    globalThis.Uint32Array = OrigUint32Array;
  }

  assert.equal(batches.length, 3);
  assert.equal(batches[0][0].floats[0], 1);
  assert.equal(batches[1][0].floats[0], 10);
  assert.equal(batches[2][0].floats[0], 20);
  assert.equal(batches[2][0].floats[15], 27.5);

  // After memory.grow(), cachedBuffer and stagingDvBuffer both invalidate and decode cleanly
  memory.grow(1);
  dv = new DataView(memory.buffer);
  writeOff = writeMat4Submit(writeOff, 42);
  assert.equal(api.submit(ctx, writeOff, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches.length, 4);
  assert.equal(batches[3][0].floats[0], 42);

  // SharedArrayBuffer-backed memory uses slab.dv directly (0 DataView allocations on submit)
  if (typeof SharedArrayBuffer !== "undefined") {
    const sabMem = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
    initRing(sabMem, ringAddr, ringBytes);
    const sabBatches = [];
    const sabGpu = createGpuImports({
      memory: sabMem,
      onBatch: (b) => sabBatches.push(b.commands),
    });
    const sabApi = sabGpu.imports.wasm_gpu;
    const sabCtx = sabApi.context_create(1, BigInt(ringAddr), ringBytes, BigInt(stgAddr), stgBytes);
    assert.ok(sabCtx > 0);
    const sabDv = new DataView(sabMem.buffer);
    for (let i = 0; i < 16; i++) sabDv.setFloat32(stgAddr + i * 4, 100 + i, true);
    writeHeader(sabDv, dataBase, WasmGpuOpcode.UNIFORM_MAT4FV, 24);
    sabDv.setInt32(dataBase + 8, 5, true);
    sabDv.setUint32(dataBase + 12, 1, true);
    sabDv.setUint8(dataBase + 16, 1);
    sabDv.setUint32(dataBase + 20, 0, true);

    let sabDvCount = 0;
    globalThis.DataView = class CountingSabDataView extends OrigDataView {
      constructor(...args) {
        sabDvCount += 1;
        super(...args);
      }
    };
    try {
      assert.equal(sabApi.submit(sabCtx, 24, WasmGpuSubmitFlags.NONE), 0);
    } finally {
      globalThis.DataView = OrigDataView;
    }
  assert.equal(sabDvCount, 0);
    assert.equal(sabBatches.length, 1);
    assert.equal(sabBatches[0][0].floats[0], 100);
    assert.equal(sabBatches[0][0].floats[15], 115);
    sabGpu.retire();
  }

  gpu.retire();
});

test("normalizeGlslTo300Es handles non-string input and WebGL2 backend guards null createShader and mutates viewport in-place", () => {
  assert.equal(normalizeGlslTo300Es(null, 0x8b30), "");
  assert.equal(
    normalizeGlslTo300Es("#version 300 es\nvoid main() { gl_FragColor = vec4(1.0); }", 0x8b30),
    "#version 300 es\nprecision mediump float;\nvoid main() { gl_FragColor = vec4(1.0); }",
  );

  let shaderSourceCalls = 0;
  const gl = {
    viewport() {},
    createShader: () => null,
    shaderSource: () => { shaderSourceCalls += 1; },
    compileShader() {},
    createProgram: () => ({}),
    attachShader() {},
    linkProgram() {},
    useProgram() {},
  };
  const backend = createWebGL2Backend({ gl });
  const ctx = { handle: 1 };
  backend.createContext(ctx);
  backend.executeBatch(ctx, [
    { type: WasmGpuOpcode.VIEWPORT, x: 1, y: 2, width: 100, height: 80 },
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 1, shaderType: 0x8b31, sourceBytes: new TextEncoder().encode("void main(){}") },
  ]);
  assert.equal(shaderSourceCalls, 0);
  backend.destroyContext(ctx);
  backend.destroy();
});

test("createWebGPUBackend caches GPUShaderModule across repeated LINK_PROGRAM and createSoftwareRasterBackend cleans up on destroyContext", () => {
  let shaderModuleCount = 0;
  let pipelineCount = 0;
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: (desc) => {
      shaderModuleCount += 1;
      return { desc };
    },
    createRenderPipeline: () => {
      pipelineCount += 1;
      return {};
    },
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: { submit: () => {} },
  };
  const wgpu = createWebGPUBackend({ device: mockDevice });
  const ctx = { handle: 1 };
  wgpu.createContext(ctx);
  const enc = new TextEncoder();
  wgpu.executeBatch(ctx, [
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 1, shaderType: 0x8b31, sourceBytes: enc.encode("@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }") },
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 2, shaderType: 0x8b30, sourceBytes: enc.encode("@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }") },
    { type: WasmGpuOpcode.CREATE_PROGRAM, programId: 10 },
    { type: WasmGpuOpcode.LINK_PROGRAM, programId: 10, vsId: 1, fsId: 2 },
    { type: WasmGpuOpcode.LINK_PROGRAM, programId: 10, vsId: 1, fsId: 2 },
  ]);
  assert.equal(shaderModuleCount, 2); // cached across repeated LINK_PROGRAM
  assert.equal(pipelineCount, 2);
  wgpu.destroyContext(ctx);
  wgpu.destroy();

  const sw = createSoftwareRasterBackend();
  sw.createContext(ctx);
  sw.executeBatch(ctx, [
    { type: WasmGpuOpcode.VIEWPORT, x: 0, y: 0, width: 32, height: 32 },
    { type: WasmGpuOpcode.VIEWPORT, x: 1, y: 2, width: 16, height: 16 },
    { type: WasmGpuOpcode.CREATE_SHADER, shaderId: 1, shaderType: 0x8b31, sourceBytes: new Uint8Array(4) },
  ]);
  const st = sw.contexts.get(1);
  assert.deepEqual(st.viewport, { x: 1, y: 2, width: 16, height: 16 });
  sw.destroyContext(ctx);
  assert.equal(st.shaders.size, 0);
  assert.equal(sw.contexts.size, 0);
  sw.destroy();
});

test("GpuImports WebGL2 guards null createProgram, WebGPUBackend drains vkCommands on error, and ring reset recovers after decode error", () => {
  // 1. WebGL2 backend ignores null createProgram() (e.g. lost context) without storing null
  const progCalls = [];
  const glMock = {
    createShader: () => null,
    createProgram: () => null,
    attachShader: () => {},
    linkProgram: () => {},
    useProgram: (p) => progCalls.push(p),
  };
  const glBackend = createWebGL2Backend({ gl: glMock });
  const glCtx = { handle: 1 };
  glBackend.createContext(glCtx);
  glBackend.executeBatch(glCtx, [
    { type: WasmGpuOpcode.CREATE_PROGRAM, programId: 42 },
    { type: WasmGpuOpcode.USE_PROGRAM, programId: 42 },
  ]);
  assert.deepEqual(progCalls, [null]);
  glBackend.destroy();

  // 2. WebGPUBackend drains glCommands even when glFallback.executeBatch throws, so next batch does not replay failed commands
  let glFail = true;
  let viewportCalls = 0;
  const wgpu = createWebGPUBackend({
    device: {
      createShaderModule: () => ({}),
      createBuffer: () => ({ destroy() {} }),
      createTexture: () => ({ createView: () => ({}), destroy() {} }),
      createSampler: () => ({}),
      createBindGroupLayout: () => ({}),
      createPipelineLayout: () => ({}),
      createBindGroup: () => ({}),
      createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
      queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
      createCommandEncoder: () => ({ finish: () => ({}) }),
    },
    gl: {
      viewport() {
        viewportCalls++;
        if (glFail) throw new Error("gl boom");
      },
    },
  });
  const wgCtx = { handle: 1 };
  wgpu.createContext(wgCtx);
  assert.throws(
    () =>
      wgpu.executeBatch(wgCtx, [
        { type: WasmGpuOpcode.VIEWPORT, x: 0, y: 0, width: 16, height: 16 },
        { type: WasmGpuOpcode.VIEWPORT, x: 0, y: 0, width: 32, height: 32 },
      ]),
    /gl boom/,
  );
  assert.equal(viewportCalls, 1);
  glFail = false;
  viewportCalls = 0;
  wgpu.executeBatch(wgCtx, [{ type: WasmGpuOpcode.VIEWPORT, x: 0, y: 0, width: 64, height: 64 }]);
  assert.equal(viewportCalls, 1); // previous failed glCommands were drained
  wgpu.destroy();

  // 3. Ring reset recovery: after decodeRingRange error (-22), resetting readOffset == writeOffset recovers cleanly
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 });
  const dv = new DataView(memory.buffer);
  const ringPtr = 1024;
  const dataBytes = 128;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
  dv.setUint32(ringPtr + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(ringPtr + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(ringPtr + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(ringPtr + 12, dataBytes, true);
  dv.setUint32(ringPtr + 16, 0, true);
  dv.setUint32(ringPtr + 20, 0, true);
  dv.setUint32(ringPtr + 24, 0, true);
  dv.setUint32(ringPtr + 28, 0, true);

  let batches = 0;
  const gpu = createGpuImports({
    memory,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {},
      executeBatch() {
        batches++;
      },
    },
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256);
  assert.ok(ctx > 0);
  // Write bad packet at offset 0 -> -EINVAL
  writeHeader(dv, ringPtr + WASM_GPU_RING_HEADER_BYTES, 0x7fff, 8);
  assert.equal(api.submit(ctx, 8, WasmGpuSubmitFlags.NONE), -22);
  // Reset ring readOffset = 8, writeOffset = 8 -> submit_seq advances and next valid packet succeeds
  dv.setUint32(ringPtr + 16, 8, true);
  assert.equal(api.submit(ctx, 8, WasmGpuSubmitFlags.NONE), 0);
  writeHeader(dv, ringPtr + WASM_GPU_RING_HEADER_BYTES + 8, WasmGpuOpcode.CLEAR, 16);
  assert.equal(api.submit(ctx, 24, WasmGpuSubmitFlags.NONE), 0);
  assert.equal(batches, 1);
  gpu.retire();
});

test("GpuImports copyStagingRange rejects out-of-bounds staging offsets/lengths on both non-SAB and SAB", () => {
  const slab = createStagingSlab(64);
  const nonSab = new Uint8Array(16);
  assert.throws(() => copyStagingRange(slab, nonSab, -1, 4, false), RangeError);
  assert.throws(() => copyStagingRange(slab, nonSab, 0, -1, false), RangeError);
  assert.throws(() => copyStagingRange(slab, nonSab, 12, 8, false), RangeError);
  assert.equal(copyStagingRange(slab, nonSab, 0, 0, false).byteLength, 0);

  const sab = new SharedArrayBuffer(16);
  const sabView = new Uint8Array(sab);
  assert.throws(() => copyStagingRange(slab, sabView, 8, 12, true), RangeError);
  assert.equal(slab.cursor, 0);
});

test("GpuImports guards negative/4GiB-wraparound stagingBytes, cmdRingBytes, NaN writeOffset, and post-retire ops", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true });
  const dv = new DataView(memory.buffer);
  const ringPtr = 1024;
  const dataBytes = 128;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
  dv.setUint32(ringPtr + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(ringPtr + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(ringPtr + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(ringPtr + 12, dataBytes, true);

  const gpu = createGpuImports({ memory });
  const api = gpu.imports.wasm_gpu;

  // Negative or 4GiB-wrapping sizes must fail with -EINVAL (-22)
  assert.equal(api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, -4), -22);
  assert.equal(api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 0x100000000), -22);
  assert.equal(api.context_create(1, BigInt(ringPtr), -4, 2048n, 256), -22);
  assert.equal(api.context_create(1, BigInt(ringPtr), 0x100000000 + ringBytes, 2048n, 256), -22);

  const ctx = api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256);
  assert.ok(ctx > 0);
  assert.equal(api.submit(ctx, Number.NaN, 0), -22);
  assert.equal(api.submit(ctx, -4, 0), -22);
  assert.equal(api.submit(ctx, 0x100000000, 0), -22);

  gpu.retire();
  assert.equal(api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256), -22);
  assert.equal(api.submit(ctx, 0, 0), -9);
  assert.equal(api.context_destroy(ctx), -9);
  assert.equal(api.buffer_readback(ctx, 1, 0n, 4096n, 4), -9);
});

test("GpuImports wasm_gpu.buffer_readback copies backend bytes into guest memory and returns -38 when unsupported", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true });
  const dv = new DataView(memory.buffer);
  const ringPtr = 1024;
  const dataBytes = 128;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
  dv.setUint32(ringPtr + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(ringPtr + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(ringPtr + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(ringPtr + 12, dataBytes, true);

  const readCalls = [];
  const gpu = createGpuImports({
    memory,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {},
      executeBatch() {},
      readBuffer(bufferId, offset, size) {
        readCalls.push({ bufferId, offset, size });
        return new Uint8Array([0x33, 0x66, 0x99, 0xff]);
      },
    },
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256);
  assert.ok(ctx > 0);

  const dstPtr = 4096n;
  assert.equal(api.buffer_readback(ctx, 7, 16n, dstPtr, 4), 0);
  assert.deepEqual(readCalls, [{ bufferId: 7, offset: 16, size: 4 }]);
  assert.deepEqual(Array.from(new Uint8Array(memory.buffer, Number(dstPtr), 4)), [0x33, 0x66, 0x99, 0xff]);
  assert.equal(api.buffer_readback(ctx, 7, 0n, dstPtr, 0), 0);
  assert.equal(api.buffer_readback(ctx, 7, 0n, BigInt(memory.buffer.byteLength - 2), 4), -22);
  assert.equal(api.buffer_readback(999, 7, 0n, dstPtr, 4), -9);
  gpu.retire();

  // Graceful -38 (-ENOSYS) when backend lacks readBuffer
  const gpuNoReadback = createGpuImports({
    memory,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {},
      executeBatch() {},
    },
  });
  const api2 = gpuNoReadback.imports.wasm_gpu;
  const ctx2 = api2.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256);
  assert.equal(api2.buffer_readback(ctx2, 7, 0n, dstPtr, 4), -38);
  gpuNoReadback.retire();
});

test("createWebGPUBackend exposes readBuffer forwarding to VulkanWebGPUExecutor.readBuffer", async () => {
  const copyBufCalls = [];
  const expected = new Uint8Array([0x12, 0x34, 0x56, 0x78]);
  const mockDevice = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => {
      if ((desc.usage & 0x0001) !== 0) {
        return {
          ...desc,
          mapAsync: async () => {},
          getMappedRange: (off, len) => expected.buffer.slice(off, off + len),
          unmap: () => {},
          destroy: () => {},
        };
      }
      return { ...desc, destroy: () => {} };
    },
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => {
        copyBufCalls.push({ src, srcOff, dst, dstOff, size });
      },
      finish: () => ({}),
    }),
  };
  const backend = createWebGPUBackend({
    device: mockDevice,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });
  const ctx = { handle: 1 };
  backend.createContext(ctx);
  backend.executeBatch(ctx, [{ type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 5, sizeBytes: 16, usage: 0x80 }], 0);
  const out = await backend.readBuffer(5, 0, 4, ctx.handle);
  assert.equal(copyBufCalls.length, 1);
  assert.deepEqual(Array.from(out), [0x12, 0x34, 0x56, 0x78]);
  assert.equal(await backend.readBuffer(999, 0, 4), null);
  assert.deepEqual(Array.from(await backend.readBuffer(5, 64, 4)), []);
  backend.destroyContext(ctx);
  backend.destroy();
});

test("GpuImports.buffer_readback reuses cached memoryU8 after submit and handles memory.grow()", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: false });
  const dv = new DataView(memory.buffer);
  const ringPtr = 1024;
  const dataBytes = 128;
  const ringBytes = WASM_GPU_RING_HEADER_BYTES + dataBytes;
  dv.setUint32(ringPtr + 0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(ringPtr + 4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(ringPtr + 8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(ringPtr + 12, dataBytes, true);

  let payload = new Uint8Array([0xaa, 0xbb, 0xcc, 0xdd]);
  const gpu = createGpuImports({
    memory,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {},
      executeBatch() {},
      readBuffer() {
        return payload;
      },
    },
  });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringPtr), ringBytes, 2048n, 256);
  // submit() caches ctx.memoryU8 on ctx.cachedBuffer
  assert.equal(api.submit(ctx, 0, 0), 0);
  assert.equal(api.buffer_readback(ctx, 1, 0n, 4096n, 4), 0);
  assert.deepEqual(Array.from(new Uint8Array(memory.buffer, 4096, 4)), [0xaa, 0xbb, 0xcc, 0xdd]);

  // Grow memory (detaches old ArrayBuffer) -> buffer_readback must still write to the new grown buffer
  memory.grow(1);
  payload = new Uint8Array([0x11, 0x22, 0x33, 0x44]);
  assert.equal(api.buffer_readback(ctx, 1, 0n, 65536n, 4), 0);
  assert.deepEqual(Array.from(new Uint8Array(memory.buffer, 65536, 4)), [0x11, 0x22, 0x33, 0x44]);
  gpu.retire();
});
