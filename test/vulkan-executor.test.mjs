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
  FexGpuSubmitFlags,
  createGpuImports,
} from "../runtime/private-gpu/GpuImports.js";
import {
  FexGpuVulkanOpcode,
  SPIRV_MAGIC,
  compileSpirvToWgsl,
  createVulkanWebGPUExecutor,
  decodeVulkanCommand,
  inspectSpirvHeader,
} from "../runtime/private-gpu/VulkanWebGPUExecutor.js";

function makeDummySpirv(executionModel) {
  // 5-word header + OpCapability(2 words) + OpEntryPoint(3 words) = 10 words = 40 bytes
  const buf = new Uint8Array(40);
  const v = new DataView(buf.buffer);
  v.setUint32(0, SPIRV_MAGIC, true);
  v.setUint32(4, 0x00010500, true); // SPIR-V 1.5
  v.setUint32(8, 0, true);
  v.setUint32(12, 16, true);
  v.setUint32(16, 0, true);
  // OpCapability (opcode 17, wordCount 2) Shader(1)
  v.setUint32(20, (2 << 16) | 17, true);
  v.setUint32(24, 1, true);
  // OpEntryPoint (opcode 15, wordCount 3)
  v.setUint32(28, (3 << 16) | 15, true);
  v.setUint32(32, executionModel, true);
  v.setUint32(36, 1, true);
  return buf;
}

function writeHdr(view, off, type, sizeBytes) {
  view.setUint16(off + 0, type, true);
  view.setUint16(off + 2, 0, true);
  view.setUint32(off + 4, sizeBytes, true);
}

test("SPIR-V header inspection and cached WGSL compilation", () => {
  const cs = makeDummySpirv(5); // GLCompute
  const info = inspectSpirvHeader(cs);
  assert.equal(info.valid, true);
  assert.equal(info.versionMajor, 1);
  assert.equal(info.versionMinor, 5);
  assert.equal(info.executionModel, 5);

  const cache = new Map();
  const r1 = compileSpirvToWgsl(cs, { cache });
  assert.equal(r1.cached, false);
  assert.ok(r1.wgsl.includes("@compute"));

  const r2 = compileSpirvToWgsl(cs, { cache });
  assert.equal(r2.cached, true);
  assert.equal(r2.wgsl, r1.wgsl);
});

test("batched Vulkan compute dispatch + graphics render-pass + present in one QUEUE_SUBMIT", () => {
  const trace = [];
  let submitCount = 0;
  const presents = [];

  const mockDevice = {
    queue: {
      writeBuffer: (_buf, dst, data) => trace.push(["writeBuffer", dst, data.byteLength]),
      submit: (cmds) => {
        submitCount++;
        trace.push(["queueSubmit", cmds.length]);
      },
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: ({ size }) => ({ size, destroy() {} }),
    createTexture: ({ size }) => ({ size, createView: () => ({}), destroy() {} }),
    createComputePipeline: () => ({ kind: "compute" }),
    createRenderPipeline: () => ({ kind: "graphics" }),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: (p) => trace.push(["compute.setPipeline", p.kind]),
        setBindGroup: (idx) => trace.push(["compute.setBindGroup", idx]),
        dispatchWorkgroups: (x, y, z) => trace.push(["compute.dispatch", x, y, z]),
        end: () => trace.push(["compute.end"]),
      }),
      beginRenderPass: () => ({
        setPipeline: (p) => trace.push(["render.setPipeline", p.kind]),
        setBindGroup: (idx) => trace.push(["render.setBindGroup", idx]),
        setVertexBuffer: (slot, _b, off) => trace.push(["render.setVertexBuffer", slot, off]),
        draw: (v, inst) => trace.push(["render.draw", v, inst]),
        end: () => trace.push(["render.end"]),
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    onPresent: (ev) => presents.push(ev),
  });

  // Stage CS + VS + FS SPIR-V + vertex data
  const staging = new Uint8Array(512);
  const csBytes = makeDummySpirv(5);
  const vsBytes = makeDummySpirv(0);
  const fsBytes = makeDummySpirv(4);
  staging.set(csBytes, 0);
  staging.set(vsBytes, 64);
  staging.set(fsBytes, 128);
  staging.set(new Uint8Array(32), 192);

  // Encode packet sequence into a buffer and decode via decodeVulkanCommand
  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const packets = [];
  let off = 0;

  const pushPkt = (type, size, fill) => {
    writeHdr(v, off, type, size);
    fill(off);
    packets.push(decodeVulkanCommand(v, off, type, 0, size, staging));
    off += size;
  };

  pushPkt(FexGpuVulkanOpcode.VK_CREATE_INSTANCE, 16, (o) => v.setUint32(o + 8, 1, true));
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_DEVICE, 16, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setInt32(o + 12, 1, true);
    v.setUint32(o + 16, 800, true);
    v.setUint32(o + 20, 600, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 5, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, csBytes.byteLength, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 11, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 12, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 128, true);
    v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_BUFFER, 24, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 32, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_UPLOAD_STAGING, 32, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 192, true);
    v.setBigUint64(o + 16, 0n, true);
    v.setBigUint64(o + 24, 32n, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 24, (o) => {
    v.setUint32(o + 8, 30, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24, (o) => {
    v.setUint32(o + 8, 40, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 10, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 32, (o) => {
    v.setUint32(o + 8, 41, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 11, true);
    v.setUint32(o + 20, 12, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 1, true); // compute
    v.setUint32(o + 12, 40, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 30, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_DISPATCH, 24, (o) => {
    v.setUint32(o + 8, 8, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 1, true);
    v.setFloat32(o + 28, 1.0, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 0, true); // graphics
    v.setUint32(o + 12, 41, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, 24, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 20, true);
    v.setUint32(o + 16, 0, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_DRAW, 24, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, () => {});
  pushPkt(FexGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, () => {});
  pushPkt(FexGpuVulkanOpcode.VK_QUEUE_PRESENT, 16, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 0, true);
  });

  executor.executeBatch(packets);

  assert.equal(submitCount, 1);
  assert.equal(presents.length, 1);
  assert.deepEqual(trace, [
    ["writeBuffer", 0, 32],
    ["compute.setPipeline", "compute"],
    ["compute.setBindGroup", 0],
    ["compute.dispatch", 8, 1, 1],
    ["compute.end"],
    ["render.setPipeline", "graphics"],
    ["render.setVertexBuffer", 0, 0],
    ["render.draw", 3, 1],
    ["render.end"],
    ["queueSubmit", 1],
  ]);

  executor.destroy();
});

test("fex_gpu_v1 submit dispatches 0x100..0x115 Vulkan packets to WebGPU backend", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;

  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, FEX_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, FEX_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, FEX_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - FEX_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 16, 0, true);
  v.setUint32(ringOffset + 20, 0, true);
  v.setUint32(ringOffset + 24, 0, true);

  let submits = 0;
  let dispatches = 0;
  const mockDevice = {
    queue: { submit: () => submits++, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: () => ({ destroy() {} }),
    createComputePipeline: () => ({}),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => {},
        dispatchWorkgroups: () => dispatches++,
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const gpu = createGpuImports({ memory, gpuDevice: mockDevice });
  const api = gpu.imports.fex_gpu_v1;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const cs = makeDummySpirv(5);
  new Uint8Array(memory.buffer, stagingOffset, cs.byteLength).set(cs);

  const dataBase = ringOffset + FEX_GPU_RING_HEADER_BYTES;
  let off = 0;
  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 5, true);
  v.setUint32(dataBase + off + 16, 0, true);
  v.setUint32(dataBase + off + 20, cs.byteLength, true);
  off += 24;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24);
  v.setUint32(dataBase + off + 8, 2, true);
  v.setUint32(dataBase + off + 16, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 2, true);
  off += 16;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CMD_DISPATCH, 24);
  v.setUint32(dataBase + off + 8, 4, true);
  v.setUint32(dataBase + off + 12, 1, true);
  v.setUint32(dataBase + off + 16, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16);
  off += 16;

  assert.equal(api.submit(ctx, off, FexGpuSubmitFlags.SYNC), 0);
  assert.equal(dispatches, 1);
  assert.equal(submits, 1);
  gpu.close();
});

test("Vulkan render-pass + draw + submit + present produces RGBA pixels on DisplayImports without GPU", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const presented = [];
  const disp = createDisplayImports({
    memory,
    onPresent: (ev) => presented.push(ev),
  });
  const dispHandle = disp.imports.fex_disp_v1.surface_create(
    16,
    16,
    FexDispPixelFormat.ARGB8888,
    BigInt(65536),
    16 * 4,
  );
  assert.equal(dispHandle, 1);

  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;

  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, FEX_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, FEX_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, FEX_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - FEX_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 16, 0, true);
  v.setUint32(ringOffset + 20, 0, true);
  v.setUint32(ringOffset + 24, 0, true);

  const gpu = createGpuImports({ memory, display: disp });
  const api = gpu.imports.fex_gpu_v1;
  const ctx = api.context_create(dispHandle, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const dataBase = ringOffset + FEX_GPU_RING_HEADER_BYTES;
  let off = 0;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, 32);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setInt32(dataBase + off + 12, dispHandle, true);
  v.setUint32(dataBase + off + 16, 16, true);
  v.setUint32(dataBase + off + 20, 16, true);
  off += 32;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 1, true);
  v.setUint32(dataBase + off + 16, 16, true);
  v.setUint32(dataBase + off + 20, 16, true);
  v.setFloat32(dataBase + off + 24, 0.2, true);
  v.setFloat32(dataBase + off + 28, 0.4, true);
  v.setFloat32(dataBase + off + 32, 0.6, true);
  v.setFloat32(dataBase + off + 36, 1.0, true);
  off += 40;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CMD_DRAW, 24);
  v.setUint32(dataBase + off + 8, 3, true);
  v.setUint32(dataBase + off + 12, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8);
  off += 8;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16);
  off += 16;

  writeHdr(v, dataBase + off, FexGpuVulkanOpcode.VK_QUEUE_PRESENT, 16);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 0, true);
  off += 16;

  assert.equal(api.submit(ctx, off, FexGpuSubmitFlags.PRESENT), 0);
  assert.equal(presented.length, 1);

  const px = presented[0].pixels;
  assert.deepEqual(Array.from(px.subarray(0, 4)), [51, 102, 153, 255]);
  const centerOff = (8 * 16 + 8) * 4;
  assert.equal(px[centerOff + 3], 255);
  assert.notDeepEqual(Array.from(px.subarray(centerOff, centerOff + 4)), [51, 102, 153, 255]);

  gpu.close();
  disp.close();
});

test("Vulkan WebGPU executor handles swapchain resize/configure, multiple QUEUE_SUBMITs, and QUEUE_PRESENT flush", () => {
  let encoderCount = 0;
  let submitCount = 0;
  let configured = null;
  const presents = [];
  const canvas = { width: 256, height: 256 };

  const mockDevice = {
    queue: {
      submit: (cmds) => {
        submitCount++;
        assert.equal(cmds.length, 1);
        assert.equal(cmds[0].finished, true);
      },
    },
    createShaderModule: ({ code }) => ({ code }),
    createComputePipeline: () => ({ kind: "compute" }),
    createRenderPipeline: () => ({ kind: "graphics" }),
    createCommandEncoder: () => {
      encoderCount++;
      let finished = false;
      return {
        beginComputePass: () => ({
          setPipeline: () => {},
          dispatchWorkgroups: () => {},
          end: () => {},
        }),
        beginRenderPass: () => ({
          setPipeline: () => {},
          draw: () => {},
          end: () => {},
        }),
        finish: () => {
          assert.equal(finished, false, "must not finish the same GPUCommandEncoder twice");
          finished = true;
          return { finished: true };
        },
      };
    },
  };

  const mockCanvasContext = {
    configure: (opts) => {
      configured = opts;
    },
    getCurrentTexture: () => ({ createView: () => ({}) }),
  };

  const gpu = createGpuImports({
    memory: new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true }),
    gpuDevice: mockDevice,
    canvasContext: mockCanvasContext,
    canvas,
    format: "bgra8unorm",
    detail: "MockDawn",
    onSwapBuffers: (ev) => presents.push(ev),
  });
  const api = gpu.imports.fex_gpu_v1;

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 512;
  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, FEX_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, FEX_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, FEX_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - FEX_GPU_RING_HEADER_BYTES, true);

  // Use the same memory instance as gpu
  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: mockCanvasContext,
    canvas,
    format: "bgra8unorm",
    onPresent: (ev) => presents.push({ ...ev, backend: "webgpu" }),
  });

  exec.executeBatch([
    { type: FexGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 128, format: 1 },
    { type: FexGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: FexGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.05, g: 0.1, b: 0.25, a: 1 },
    { type: FexGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: FexGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: FexGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
  ]);

  assert.equal(canvas.width, 128);
  assert.equal(canvas.height, 128);
  assert.equal(configured.alphaMode, "opaque");
  assert.equal(encoderCount, 2);
  assert.equal(submitCount, 2);
  assert.equal(presents.length, 1);
  assert.equal(presents[0].width, 128);
  assert.equal(presents[0].height, 128);
  assert.equal(presents[0].backend, "webgpu");
  exec.destroy();
  gpu.close();
  void api;
});
