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
  WasmGpuSubmitFlags,
  createGpuImports,
} from "@wasys-dev/web-devices/gpu/gpu-imports.js";
import {
  WasmGpuVulkanOpcode,
  SPIRV_MAGIC,
  compileSpirvToWgsl,
  createVulkanWebGPUExecutor,
  decodeVulkanCommand,
  inspectSpirvHeader,
  vkFormatToWebGpu,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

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

  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_INSTANCE, 16, (o) => v.setUint32(o + 8, 1, true));
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_DEVICE, 16, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setInt32(o + 12, 1, true);
    v.setUint32(o + 16, 800, true);
    v.setUint32(o + 20, 600, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 5, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, csBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 11, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 12, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 128, true);
    v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 32, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, 32, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 192, true);
    v.setBigUint64(o + 16, 0n, true);
    v.setBigUint64(o + 24, 32n, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 24, (o) => {
    v.setUint32(o + 8, 30, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24, (o) => {
    v.setUint32(o + 8, 40, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 32, (o) => {
    v.setUint32(o + 8, 41, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 11, true);
    v.setUint32(o + 20, 12, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 1, true); // compute
    v.setUint32(o + 12, 40, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 30, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DISPATCH, 24, (o) => {
    v.setUint32(o + 8, 8, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 1, true);
    v.setFloat32(o + 28, 1.0, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 0, true); // graphics
    v.setUint32(o + 12, 41, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, 24, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 20, true);
    v.setUint32(o + 16, 0, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, () => {});
  pushPkt(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, () => {});
  pushPkt(WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, 16, (o) => {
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

test("wasm_gpu submit dispatches 0x100..0x115 Vulkan packets to WebGPU backend", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;

  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, WASM_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, WASM_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, WASM_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - WASM_GPU_RING_HEADER_BYTES, true);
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
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(1, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const cs = makeDummySpirv(5);
  new Uint8Array(memory.buffer, stagingOffset, cs.byteLength).set(cs);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  let off = 0;
  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 5, true);
  v.setUint32(dataBase + off + 16, 0, true);
  v.setUint32(dataBase + off + 20, cs.byteLength, true);
  off += 24;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24);
  v.setUint32(dataBase + off + 8, 2, true);
  v.setUint32(dataBase + off + 16, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 2, true);
  off += 16;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CMD_DISPATCH, 24);
  v.setUint32(dataBase + off + 8, 4, true);
  v.setUint32(dataBase + off + 12, 1, true);
  v.setUint32(dataBase + off + 16, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16);
  off += 16;

  assert.equal(api.submit(ctx, off, WasmGpuSubmitFlags.SYNC), 0);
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
  const dispHandle = disp.imports.wasm_display.surface_create(
    16,
    16,
    WasmDispPixelFormat.ARGB8888,
    BigInt(65536),
    16 * 4,
  );
  assert.equal(dispHandle, 1);

  const ringOffset = 1024;
  const ringBytes = 512;
  const stagingOffset = 4096;
  const stagingBytes = 512;

  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, WASM_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, WASM_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, WASM_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - WASM_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 16, 0, true);
  v.setUint32(ringOffset + 20, 0, true);
  v.setUint32(ringOffset + 24, 0, true);

  const gpu = createGpuImports({ memory, display: disp });
  const api = gpu.imports.wasm_gpu;
  const ctx = api.context_create(dispHandle, BigInt(ringOffset), ringBytes, BigInt(stagingOffset), stagingBytes);
  assert.equal(ctx, 1);

  const dataBase = ringOffset + WASM_GPU_RING_HEADER_BYTES;
  let off = 0;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, 32);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setInt32(dataBase + off + 12, dispHandle, true);
  v.setUint32(dataBase + off + 16, 16, true);
  v.setUint32(dataBase + off + 20, 16, true);
  off += 32;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 1, true);
  v.setUint32(dataBase + off + 16, 16, true);
  v.setUint32(dataBase + off + 20, 16, true);
  v.setFloat32(dataBase + off + 24, 0.2, true);
  v.setFloat32(dataBase + off + 28, 0.4, true);
  v.setFloat32(dataBase + off + 32, 0.6, true);
  v.setFloat32(dataBase + off + 36, 1.0, true);
  off += 40;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CMD_DRAW, 24);
  v.setUint32(dataBase + off + 8, 3, true);
  v.setUint32(dataBase + off + 12, 1, true);
  off += 24;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8);
  off += 8;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16);
  off += 16;

  writeHdr(v, dataBase + off, WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, 16);
  v.setUint32(dataBase + off + 8, 1, true);
  v.setUint32(dataBase + off + 12, 0, true);
  off += 16;

  assert.equal(api.submit(ctx, off, WasmGpuSubmitFlags.PRESENT), 0);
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
  const api = gpu.imports.wasm_gpu;

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const ringOffset = 1024;
  const ringBytes = 1024;
  const stagingOffset = 4096;
  const stagingBytes = 512;
  const v = new DataView(memory.buffer);
  v.setUint32(ringOffset + 0, WASM_GPU_RING_MAGIC, true);
  v.setUint32(ringOffset + 4, WASM_GPU_ABI_VERSION, true);
  v.setUint32(ringOffset + 8, WASM_GPU_RING_HEADER_BYTES, true);
  v.setUint32(ringOffset + 12, ringBytes - WASM_GPU_RING_HEADER_BYTES, true);

  // Use the same memory instance as gpu
  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: mockCanvasContext,
    canvas,
    format: "bgra8unorm",
    onPresent: (ev) => presents.push({ ...ev, backend: "webgpu" }),
  });

  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 128, format: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 90, stageHint: "compute", code: new TextEncoder().encode("// WGSL\n@compute @workgroup_size(1) fn main() {}") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 91, csModuleId: 90 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 91 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.05, g: 0.1, b: 0.25, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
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

test("Vulkan 3D ABI: 0x10A/0x10B(40B+24B)/0x10F/0x119/0x11A, depth attachment, and nagaCompile caching", () => {
  const calls = [];
  const createdBuffers = [];
  const createdTextures = [];
  const createdPipelines = [];
  const createdBindGroups = [];
  const renderPassDescs = [];
  let nagaCalls = 0;

  const mockDevice = {
    queue: {
      writeBuffer: (_buf, dst, data) => {
        assert.equal(
          typeof SharedArrayBuffer !== "undefined" && data.buffer instanceof SharedArrayBuffer,
          false,
          "writeBuffer must receive non-shared Uint8Array",
        );
        calls.push(["writeBuffer", dst, data.byteLength]);
      },
      submit: (cmds) => calls.push(["submit", cmds.length]),
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      createdBuffers.push(desc);
      return { desc, destroy() {} };
    },
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { desc, createView: () => ({ texDesc: desc }), destroy() {} };
    },
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return { bindGroupDesc: desc };
    },
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return {
        kind: "graphics",
        desc,
        getBindGroupLayout: (setIdx) => ({ setIdx }),
      };
    },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPassDescs.push(desc);
        return {
          setPipeline: (p) => calls.push(["setPipeline", Boolean(p.desc.depthStencil)]),
          setBindGroup: (setIdx, bg) => calls.push(["setBindGroup", setIdx, Boolean(bg.bindGroupDesc)]),
          setVertexBuffer: (slot, _b, off) => calls.push(["setVertexBuffer", slot, off]),
          setIndexBuffer: (_b, fmt, off) => calls.push(["setIndexBuffer", fmt, off]),
          drawIndexed: (idxCnt, instCnt, firstIdx, vtxOff, firstInst) =>
            calls.push(["drawIndexed", idxCnt, instCnt, firstIdx, vtxOff, firstInst]),
          end: () => calls.push(["endRenderPass"]),
        };
      },
      finish: () => ({ finished: true }),
    }),
  };

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const nagaCompile = (_bytes, info) => {
    nagaCalls++;
    return info?.executionModel === 4
      ? "@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }"
      : "@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
  };

  const gpu = createGpuImports({
    memory,
    gpuDevice: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 256, height: 256 },
    detail: "lovelace",
    nagaCompile,
  });
  assert.equal(gpu.backendInfo.kind, "webgpu");
  assert.equal(gpu.backendInfo.detail, "lovelace");
  assert.equal(gpu.backendInfo.shaderCompiler, "naga");

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 256, height: 256 },
    nagaCompile,
  });
  assert.equal(exec.shaderCompiler, "naga");

  const staging = new Uint8Array(512);
  const vsBytes = makeDummySpirv(0);
  const fsBytes = makeDummySpirv(4);
  staging.set(vsBytes, 0);
  staging.set(fsBytes, 64);
  staging.set(new Uint8Array(64), 128);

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

  // Duplicate VS shader module IDs to verify WGSL cache hits nagaCompile once per unique SPIR-V
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 2, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  // UBO (0x10), Vertex (0x80), Index (0x40)
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 1, true);
    v.setBigUint64(o + 16, 64n, true);
    v.setUint32(o + 24, 0x10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, (o) => {
    v.setUint32(o + 8, 11, true);
    v.setUint32(o + 12, 1, true);
    v.setBigUint64(o + 16, 128n, true);
    v.setUint32(o + 24, 0xc0, true); // VERTEX | INDEX
  });
  pushPkt(WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, 32, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 128, true);
    v.setBigUint64(o + 16, 0n, true);
    v.setBigUint64(o + 24, 64n, true);
  });
  // 0x10A 40-byte CREATE_BIND_GROUP
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, (o) => {
    v.setUint32(o + 8, 20, true); // group_id
    v.setUint32(o + 12, 1, true); // layout_id
    v.setUint32(o + 16, 0, true); // binding
    v.setUint32(o + 20, 10, true); // buffer_id
    v.setBigUint64(o + 24, 0n, true); // offset
    v.setBigUint64(o + 32, 64n, true); // range
  });
  // 0x10B legacy 24-byte pipeline (no depth)
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 24, (o) => {
    v.setUint32(o + 8, 30, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 3, true);
  });
  // 0x10B 40-byte 3D pipeline (pos+uv stride=20, attrib_mask=0x5, depth=1, cull=back(2))
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, (o) => {
    v.setUint32(o + 8, 31, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 2, true);
    v.setUint32(o + 20, 3, true);
    v.setUint32(o + 24, 20, true); // vertex_stride
    v.setUint32(o + 28, 0x5, true); // bit0 (pos float32x3 @0) + bit2 (uv float32x2 @12)
    v.setUint32(o + 32, 1, true); // depth_enable
    v.setUint32(o + 36, 2, true); // cull_mode = back
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 256, true);
    v.setUint32(o + 20, 256, true);
    v.setFloat32(o + 36, 1.0, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 31, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 20, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, 32, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 11, true);
    v.setBigUint64(o + 24, 0n, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, 24, (o) => {
    v.setUint32(o + 8, 11, true);
    v.setUint32(o + 12, 0, true); // uint16
    v.setBigUint64(o + 16, 64n, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, 32, (o) => {
    v.setUint32(o + 8, 36, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 0, true);
    v.setInt32(o + 20, -2, true); // negative int32 vertex_offset
    v.setUint32(o + 24, 0, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, () => {});
  pushPkt(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, () => {});

  exec.executeBatch(packets);

  assert.equal(nagaCalls, 2, "identical VS SPIR-V should hit WGSL cache");
  assert.equal(createdBuffers[0].usage, 0x0040 | 0x0008 | 0x0004); // UNIFORM | COPY_DST | COPY_SRC
  assert.equal(createdBuffers[1].usage, 0x0020 | 0x0010 | 0x0008 | 0x0004); // VERTEX | INDEX | COPY_DST | COPY_SRC
  assert.equal(createdPipelines[0].depthStencil, undefined);
  assert.equal(createdPipelines[1].primitive.cullMode, "back");
  assert.equal(createdPipelines[1].depthStencil.format, "depth24plus");
  assert.deepEqual(createdPipelines[1].vertex.buffers, [
    {
      arrayStride: 20,
      stepMode: "vertex",
      attributes: [
        { shaderLocation: 0, format: "float32x3", offset: 0 },
        { shaderLocation: 1, format: "float32x2", offset: 12 },
      ],
    },
  ]);
  assert.equal(createdTextures.length, 1);
  assert.equal(createdTextures[0].format, "depth24plus");
  assert.ok(renderPassDescs[0].depthStencilAttachment);
  assert.equal(createdBindGroups.length, 1);
  assert.equal(createdBindGroups[0].entries[0].binding, 0);
  assert.equal(createdBindGroups[0].entries[0].resource.size, 64);
  assert.ok(calls.some((c) => c[0] === "setIndexBuffer" && c[1] === "uint16" && c[2] === 64));
  assert.ok(calls.some((c) => c[0] === "drawIndexed" && c[1] === 36 && c[4] === -2));

  exec.destroy();
  gpu.close();
});

test("Vulkan 0x11B..0x11F sampler/image/viewport/scissor, combined-image-sampler 0x10A, and no-VBO pipeline", () => {
  const ops = [];
  const createdPipelines = [];
  const createdBindGroups = [];
  const createdSamplers = [];

  const mockDevice = {
    queue: {
      writeBuffer: (_b, dst, data) => ops.push(["writeBuffer", dst, data.byteLength]),
      writeTexture: (dst, data, layout, size) =>
        ops.push(["writeTexture", Boolean(dst.texture), data.byteLength, layout.bytesPerRow, size]),
      submit: (cmds) => ops.push(["submit", cmds.length]),
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createTexture: (desc) => ({ desc, createView: () => ({ texView: desc }), destroy() {} }),
    createSampler: (desc) => {
      createdSamplers.push(desc);
      return { samplerDesc: desc };
    },
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return { bindGroupDesc: desc };
    },
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { kind: "graphics", desc, getBindGroupLayout: (s) => ({ setIdx: s }) };
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) =>
        ops.push(["copyBufferToTexture", src.offset, Boolean(dst.texture), size]),
      beginRenderPass: () => ({
        setPipeline: () => ops.push(["setPipeline"]),
        setBindGroup: (s, bg) => ops.push(["setBindGroup", s, bg.bindGroupDesc.entries.length]),
        setViewport: (x, y, w, h, mn, mx) => ops.push(["setViewport", x, y, w, h, mn, mx]),
        setScissorRect: (x, y, w, h) => ops.push(["setScissorRect", x, y, w, h]),
        draw: (v, i) => ops.push(["draw", v, i]),
        end: () => ops.push(["endRenderPass"]),
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 128, height: 128 },
  });

  const staging = new Uint8Array(1024);
  const vsBytes = makeDummySpirv(0);
  const fsBytes = makeDummySpirv(4);
  staging.set(vsBytes, 0);
  staging.set(fsBytes, 64);
  staging.set(new Uint8Array(64).fill(0xaa), 128);

  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const packets = [];
  let off = 0;
  const pushPkt = (type, size, flags, fill) => {
    v.setUint16(off + 0, type, true);
    v.setUint16(off + 2, flags, true);
    v.setUint32(off + 4, size, true);
    fill(off);
    packets.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, 0, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setBigUint64(o + 16, 64n, true);
    v.setUint32(o + 24, 0x10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 32, 0, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 4, true);
    v.setUint32(o + 20, 4, true);
    v.setUint32(o + 24, 37, true);
    v.setUint32(o + 28, 0x10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, 24, 0, (o) => {
    v.setUint32(o + 8, 21, true);
    v.setUint32(o + 12, 20, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, 32, 0, (o) => {
    v.setUint32(o + 8, 30, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 0, true);
    v.setUint32(o + 24, 0, true);
    v.setUint32(o + 28, 0, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, 32, 0, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 128, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, 4, true);
    v.setUint32(o + 24, 4, true);
    v.setUint32(o + 28, 16, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, 40, 0, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 20, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 4, true);
    v.setUint32(o + 28, 4, true);
  });
  // Accumulate binding 0 (UBO) and combined-image-sampler (flags=1, binding=1 -> view 21 @1 + sampler 30 @17)
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 0, (o) => {
    v.setUint32(o + 8, 40, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, 10, true);
    v.setBigUint64(o + 24, 0n, true);
    v.setBigUint64(o + 32, 64n, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 1, (o) => {
    v.setUint32(o + 8, 40, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 21, true);
    v.setBigUint64(o + 24, 30n, true);
    v.setBigUint64(o + 32, 0n, true);
  });
  // No-VBO pipeline (vertex_stride=0, attrib_mask=0)
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 50, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 2, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 16, 128, true);
    v.setUint32(o + 20, 128, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 50, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, 0, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 40, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, 32, 0, (o) => {
    v.setFloat32(o + 16, 128, true);
    v.setFloat32(o + 20, 128, true);
    v.setFloat32(o + 28, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, 24, 0, (o) => {
    v.setUint32(o + 16, 128, true);
    v.setUint32(o + 20, 128, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 36, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  pushPkt(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(packets);

  assert.equal(createdSamplers[0].magFilter, "linear");
  assert.equal(createdSamplers[0].addressModeU, "repeat");
  assert.equal(createdPipelines[0].vertex.buffers, undefined);
  assert.equal(createdBindGroups.length, 1);
  assert.deepEqual(
    createdBindGroups[0].entries.map((e) => e.binding),
    [0, 1, 17],
  );
  assert.ok(ops.some((c) => c[0] === "writeTexture" && c[2] === 64 && c[3] === 16));
  assert.ok(ops.some((c) => c[0] === "copyBufferToTexture" && c[1] === 0 && c[2] === true));
  assert.ok(ops.some((c) => c[0] === "setViewport" && c[3] === 128 && c[4] === 128));
  assert.ok(ops.some((c) => c[0] === "setScissorRect" && c[3] === 128 && c[4] === 128));
  assert.ok(ops.some((c) => c[0] === "setBindGroup" && c[1] === 0 && c[2] === 3));
  exec.destroy();
});

test("Vulkan 0x120 push constants, blend/topology/frontFace flags, and attribMask bit3/bit4", () => {
  const writes = [];
  const draws = [];
  const createdPipelines = [];
  const createdBuffers = [];
  const mockDevice = {
    queue: {
      writeBuffer: (buf, dst, data) => writes.push({ buf, dst, len: data.byteLength, firstF32: new DataView(data.buffer, data.byteOffset, data.byteLength).getFloat32(0, true) }),
      submit: () => {},
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      const b = { desc, destroy() {} };
      createdBuffers.push(b);
      return b;
    },
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { kind: "graphics", desc };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() {},
        draw(vertices) { draws.push([vertices, writes.length]); },
        end() {},
      }),
      finish: () => ({}),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const staging = new Uint8Array(512);
  const vsBytes = makeDummySpirv(0);
  const fsBytes = makeDummySpirv(4);
  staging.set(vsBytes, 0);
  staging.set(fsBytes, 64);
  new DataView(staging.buffer).setFloat32(128, 3.25, true);

  const ring = new Uint8Array(512);
  const v = new DataView(ring.buffer);
  const packets = [];
  let off = 0;
  const pushPkt = (type, size, flags, fill) => {
    v.setUint16(off + 0, type, true);
    v.setUint16(off + 2, flags, true);
    v.setUint32(off + 4, size, true);
    fill(off);
    packets.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  // flags: bit0 (blend=1) | bit1..2 (triangle-strip=1 -> 0b010=2) | bit3 (frontFace="cw"=8) => 11
  // attribMask: bit0 (0x1) | bit3 (0x8 float32x4@12) | bit4 (0x10 float32x2@28) => 0x19
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 11, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 2, true);
    v.setUint32(o + 24, 36, true);
    v.setUint32(o + 28, 0x19, true);
    v.setUint32(o + 32, 0, true);
    v.setUint32(o + 36, 2, true); // cull=back
  });
  // 0x120 VK_CMD_PUSH_CONSTANTS (32B)
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 12, 0x10, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 128, true);
  });
  // Push writes are coalesced until a draw consumes the current slot.
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, 64, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 12, 10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});

  exec.executeBatch(packets);

  assert.deepEqual(draws, [[3, 1]]);
  assert.equal(createdPipelines[0].fragment.targets[0].blend.color.srcFactor, "src-alpha");
  assert.equal(createdPipelines[0].primitive.topology, "triangle-strip");
  assert.equal(createdPipelines[0].primitive.frontFace, "cw");
  assert.equal(createdPipelines[0].primitive.cullMode, "back");
  assert.deepEqual(createdPipelines[0].vertex.buffers, [
    {
      arrayStride: 36,
      stepMode: "vertex",
      attributes: [
        { shaderLocation: 0, format: "float32x3", offset: 0 },
        { shaderLocation: 1, format: "float32x4", offset: 12 },
        { shaderLocation: 2, format: "float32x2", offset: 28 },
      ],
    },
  ]);
  assert.equal(createdBuffers.length, 1);
  assert.equal(createdBuffers[0].desc.usage, 0x0040 | 0x0008);
  assert.equal(writes.length, 1);
  assert.equal(writes[0].len, 16);
  assert.equal(writes[0].firstF32, 3.25);
  exec.destroy();
});

test("Vulkan auto-binds pushConstantBuffer at @group(1) across multiple draws in one render pass", () => {
  const passOps = [];
  const createdBuffers = [];
  const bindGroupCalls = [];
  const mockDevice = {
    queue: {
      writeBuffer: (buf, dst, data) => {
        const f32 = new DataView(data.buffer, data.byteOffset, data.byteLength).getFloat32(0, true);
        passOps.push(["writeBuffer", buf.id, dst, f32]);
      },
      submit: () => passOps.push(["submit"]),
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      const b = { id: createdBuffers.length + 1, desc, destroy() {} };
      createdBuffers.push(b);
      return b;
    },
    createBindGroup: (desc) => {
      const bg = { id: bindGroupCalls.length + 1, desc };
      bindGroupCalls.push(bg);
      return bg;
    },
    createRenderPipeline: (desc) => ({
      kind: "graphics",
      desc,
      getBindGroupLayout: (setIdx) => ({ setIdx }),
    }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => passOps.push(["setPipeline"]),
        setBindGroup: (setIdx, bg) => passOps.push(["setBindGroup", setIdx, bg.desc.entries[0].resource.buffer.id]),
        draw: (v) => passOps.push(["draw", v]),
        end: () => passOps.push(["endRenderPass"]),
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const vsWgslBytes = new TextEncoder().encode(
    "// WGSL\nstruct PC { m: mat4x4<f32> }\n@group(0) @binding(0) var<uniform> ubo: mat4x4<f32>;\nvar<immediate> pc: PC;\n@vertex fn main() -> @builtin(position) vec4<f32> { return ubo[0] + pc.m[0]; }\n",
  );
  const fsWgslBytes = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );

  const staging = new Uint8Array(1024);
  staging.set(vsWgslBytes, 0);
  staging.set(fsWgslBytes, 256);
  new DataView(staging.buffer).setFloat32(512, 1.5, true);
  new DataView(staging.buffer).setFloat32(544, 2.5, true);

  const ring = new Uint8Array(512);
  const v = new DataView(ring.buffer);
  const packets = [];
  let off = 0;
  const pushPkt = (type, size, fill) => {
    writeHdr(v, off, type, size);
    fill(off);
    packets.push(decodeVulkanCommand(v, off, type, 0, size, staging));
    off += size;
  };

  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 16, 0, true);
    v.setUint32(o + 20, vsWgslBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, (o) => {
    v.setUint32(o + 8, 2, true);
    v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 256, true);
    v.setUint32(o + 20, fsWgslBytes.byteLength, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 16, 1, true);
    v.setUint32(o + 20, 2, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 16, 64, true);
    v.setUint32(o + 20, 64, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, (o) => {
    v.setUint32(o + 8, 0, true);
    v.setUint32(o + 12, 10, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 512, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, (o) => {
    v.setUint32(o + 8, 1, true);
    v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 544, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, (o) => {
    v.setUint32(o + 8, 3, true);
    v.setUint32(o + 12, 1, true);
  });
  pushPkt(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, () => {});
  pushPkt(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, () => {});

  exec.executeBatch(packets);

  assert.equal(createdBuffers.length, 2, "each push+draw in same submit should use distinct slot buffer");
  assert.ok(passOps.some((op) => op[0] === "writeBuffer" && op[1] === 1 && op[3] === 1.5));
  assert.ok(passOps.some((op) => op[0] === "writeBuffer" && op[1] === 2 && op[3] === 2.5));
  assert.ok(passOps.some((op) => op[0] === "setBindGroup" && op[1] === 1 && op[2] === 1));
  assert.ok(passOps.some((op) => op[0] === "setBindGroup" && op[1] === 1 && op[2] === 2));
  exec.destroy();
});

test("Vulkan 0x10B flag 0x10 creates 2 vertex buffer slots and preserves partial push constants across draws", () => {
  const pipelines = [];
  const writes = [];
  let bufId = 1;
  const mockDevice = {
    queue: {
      submit: () => {},
      writeBuffer: (buf, dstOffset, data) => {
        writes.push({ bufId: buf.id, dstOffset, values: Array.from(new Float32Array(data.buffer, data.byteOffset, Math.floor(data.byteLength / 4))) });
      },
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ id: bufId++, desc, destroy() {} }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      const p = { kind: "graphics", desc, getBindGroupLayout: (s) => ({ s }) };
      pipelines.push(desc);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const vsBytes = new TextEncoder().encode("// WGSL\nstruct PC{a:f32,b:f32,c:f32,d:f32,e:f32}\nvar<immediate> pc:PC;\n@vertex fn main(@location(0) p:vec4<f32>, @location(1) n:vec3<f32>)->@builtin(position) vec4<f32>{return p+vec4<f32>(n,pc.e);}\n");
  const fsBytes = new TextEncoder().encode("// WGSL\n@fragment fn main()->@location(0) vec4<f32>{return vec4<f32>(1.0);}\n");
  const staging = new Uint8Array(1024);
  staging.set(vsBytes, 0);
  staging.set(fsBytes, 256);
  const sdv = new DataView(staging.buffer);
  sdv.setFloat32(512, 11.0, true);
  sdv.setFloat32(528, 22.0, true);

  const ring = new Uint8Array(512);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 4, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 4, true); v.setUint32(o + 16, 256, true); v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0x30, (o) => {
    v.setUint32(o + 8, 10, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 2, true);
    v.setUint32(o + 24, 24, true); v.setUint32(o + 28, 3, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 10, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 4, true); v.setUint32(o + 24, 512, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => { v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true); });
  push(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 4, true); v.setUint32(o + 24, 528, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => { v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true); });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);
  assert.equal(pipelines[0].vertex.buffers.length, 2);
  assert.equal(pipelines[0].vertex.buffers[0].arrayStride, 24);
  assert.equal(pipelines[0].vertex.buffers[1].arrayStride, 24);
  assert.equal(pipelines[0].vertex.buffers[0].attributes[0].shaderLocation, 0);
  assert.equal(pipelines[0].vertex.buffers[1].attributes[0].shaderLocation, 1);
  assert.equal(writes[1].bufId, 2);
  assert.equal(writes[1].values[0], 11.0, "partial push constant update must retain earlier bytes");
  assert.equal(writes[1].values[4], 22.0);
  exec.destroy();
});

test("Vulkan 0x121..0x123 copy/vertexLayout, offscreen 0x10D, and dynamicOffset 0x10F", () => {
  const pipelines = [];
  const bufferUsages = [];
  const texUsages = [];
  const copyBufCalls = [];
  const copyTexCalls = [];
  const beginPassViews = [];
  const bindGroupCalls = [];
  let bufIdSeq = 1;
  let texIdSeq = 1;

  const mockDevice = {
    queue: { submit() {}, writeBuffer() {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      bufferUsages.push(desc.usage);
      return { id: bufIdSeq++, destroy() {} };
    },
    createTexture: (desc) => {
      const id = texIdSeq++;
      texUsages.push(desc.usage);
      return { id, createView: () => ({ viewForTexId: id }), destroy() {} };
    },
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      pipelines.push(desc);
      return { getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (...args) => copyBufCalls.push(args),
      copyTextureToTexture: (...args) => copyTexCalls.push(args),
      beginRenderPass: (desc) => {
        beginPassViews.push(desc.colorAttachments[0].view);
        return {
          setPipeline() {},
          setBindGroup: (...args) => bindGroupCalls.push(args),
          setVertexBuffer() {},
          draw() {},
          end() {},
        };
      },
      finish: () => ({}),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({ swapchainView: true }) }) },
  });

  const spv = new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n");
  const staging = new Uint8Array(1024);
  staging.set(spv, 0);
  const sv = new DataView(staging.buffer);
  // 0x123 payload at offset 256: 2 bindings (24B) + 3 attribs (48B) = 72B.
  sv.setUint32(256 + 0, 0, true); sv.setUint32(256 + 4, 32, true); sv.setUint32(256 + 8, 0, true);
  sv.setUint32(256 + 12, 1, true); sv.setUint32(256 + 16, 16, true); sv.setUint32(256 + 20, 1, true);
  sv.setUint32(256 + 24, 0, true); sv.setUint32(256 + 28, 0, true); sv.setUint32(256 + 32, 106, true); sv.setUint32(256 + 36, 0, true);
  sv.setUint32(256 + 40, 1, true); sv.setUint32(256 + 44, 0, true); sv.setUint32(256 + 48, 37, true); sv.setUint32(256 + 52, 12, true);
  sv.setUint32(256 + 56, 2, true); sv.setUint32(256 + 60, 1, true); sv.setUint32(256 + 64, 109, true); sv.setUint32(256 + 68, 0, true);

  const ring = new ArrayBuffer(512);
  const v = new DataView(ring);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, spv.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setBigUint64(o + 16, 128n, true); v.setUint32(o + 24, 0x80, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, 0, (o) => {
    v.setUint32(o + 8, 11, true); v.setBigUint64(o + 16, 128n, true); v.setUint32(o + 24, 0x10, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 32, 0, (o) => {
    v.setUint32(o + 8, 20, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true); v.setUint32(o + 24, 37, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 32, 0, (o) => {
    v.setUint32(o + 8, 21, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true); v.setUint32(o + 24, 37, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT, 24, 0, (o) => {
    v.setUint32(o + 8, 50, true); v.setUint32(o + 12, 256, true);
    v.setUint16(o + 16, 2, true); v.setUint16(o + 18, 3, true); v.setUint32(o + 20, 72, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 50, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, 40, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setUint32(o + 12, 11, true);
    v.setBigUint64(o + 16, 8n, true); v.setBigUint64(o + 24, 16n, true); v.setBigUint64(o + 32, 64n, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, 40, 0, (o) => {
    v.setUint32(o + 8, 20, true); v.setUint32(o + 12, 21, true);
    v.setUint32(o + 16, 32, true); v.setUint32(o + 20, 32, true);
    v.setUint32(o + 24, 4, true); v.setUint32(o + 28, 4, true);
    v.setUint32(o + 32, 8, true); v.setUint32(o + 36, 8, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 0, (o) => {
    v.setUint32(o + 8, 60, true); v.setUint32(o + 16, 11, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 1, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 20, true);
    v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 50, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, 2, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 60, true); v.setUint32(o + 20, 256, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.ok((bufferUsages[0] & 0x0004) !== 0, "buffer must include COPY_SRC");
  assert.ok((texUsages[0] & 0x0001) !== 0, "texture must include COPY_SRC");
  assert.equal(pipelines[0].vertex.buffers.length, 2);
  assert.equal(pipelines[0].vertex.buffers[0].stepMode, "vertex");
  assert.equal(pipelines[0].vertex.buffers[0].attributes[1].format, "unorm8x4");
  assert.equal(pipelines[0].vertex.buffers[1].stepMode, "instance");
  assert.equal(pipelines[0].vertex.buffers[1].attributes[0].format, "float32x4");
  assert.equal(copyBufCalls.length, 1);
  assert.equal(copyBufCalls[0][4], 64);
  assert.equal(copyTexCalls.length, 1);
  assert.equal(copyTexCalls[0][2].width, 32);
  assert.equal(beginPassViews[0].viewForTexId, 1);
  assert.deepEqual(bindGroupCalls[0][2], [256]);
  exec.destroy();
});

test("Vulkan 0x10D loadOp=load, 0x10A storage buffer, 0x106 mipLevels/samples, and compute->render in one submit", () => {
  const createdBuffers = [];
  const createdTextures = [];
  const passOps = [];
  let encoderCount = 0;

  const mockDevice = {
    queue: { submit() {}, writeBuffer() {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      createdBuffers.push(desc);
      return { destroy() {} };
    },
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { createView: () => ({}), destroy() {} };
    },
    createBindGroup: (desc) => ({ desc }),
    createComputePipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => {
      const encId = ++encoderCount;
      return {
        beginComputePass: () => {
          passOps.push(`enc${encId}:beginCompute`);
          return {
            setPipeline() {},
            setBindGroup() {},
            dispatchWorkgroups: () => passOps.push(`enc${encId}:dispatch`),
            end: () => passOps.push(`enc${encId}:endCompute`),
          };
        },
        beginRenderPass: (desc) => {
          passOps.push(`enc${encId}:beginRender:${desc.colorAttachments[0].loadOp}`);
          return {
            setPipeline() {},
            setBindGroup() {},
            draw: () => passOps.push(`enc${encId}:draw`),
            end: () => passOps.push(`enc${encId}:endRender`),
          };
        },
        finish: () => ({}),
      };
    },
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  const spv = new TextEncoder().encode("// WGSL\n@compute @workgroup_size(1) fn main() {}\n");
  const staging = new Uint8Array(512);
  staging.set(spv, 0);
  const ring = new ArrayBuffer(512);
  const v = new DataView(ring);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, spv.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 32, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setBigUint64(o + 16, 256n, true); v.setUint32(o + 24, 0x80 | 0x20, true);
  });
  // mipLevels=4, samples=4 -> flags = (4 << 8) | 4 = 0x404
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 32, 0x0404, (o) => {
    v.setUint32(o + 8, 20, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true); v.setUint32(o + 24, 37, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 4, (o) => {
    v.setUint32(o + 8, 30, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 10, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24, 0, (o) => {
    v.setUint32(o + 8, 40, true); v.setUint32(o + 16, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 41, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 40, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 0, true); v.setUint32(o + 16, 30, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DISPATCH, 24, 0, (o) => {
    v.setUint32(o + 8, 4, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 16, 1, true);
  });
  // loadOp=load via flag 2
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 2, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 41, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.ok((createdBuffers[0].usage & (0x0020 | 0x0080)) === (0x0020 | 0x0080));
  assert.equal(createdTextures[0].mipLevelCount, 4);
  assert.equal(createdTextures[0].sampleCount, 4);
  assert.equal(exec.state.bindGroups.get(30).entriesByBinding.get(0).isStorage, true);
  assert.deepEqual(passOps, [
    "enc1:beginCompute",
    "enc1:dispatch",
    "enc1:endCompute",
    "enc1:beginRender:load",
    "enc1:draw",
    "enc1:endRender",
  ]);
  exec.destroy();
});

test("Vulkan 0x124 blitImage, 0x125 MRT render pass, and multi-set 0..3 binding", () => {
  const ops = [];
  const createdPipelines = [];
  let nextTexId = 1;
  const mockDevice = {
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createTexture: (desc) => ({ id: nextTexId++, desc, createView: () => ({ texId: nextTexId - 1 }), destroy() {} }),
    createSampler: (desc) => ({ desc }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { kind: "graphics", desc, getBindGroupLayout: (s) => ({ s }) };
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => ops.push(["copyTex", src.texture.id, dst.texture.id, size.width, size.height]),
      beginRenderPass: (desc) => {
        ops.push(["beginRenderPass", desc.colorAttachments.length, Boolean(desc.depthStencilAttachment), desc.colorAttachments[0]?.loadOp]);
        return {
          setPipeline: () => {},
          setViewport: (...a) => ops.push(["setViewport", ...a]),
          setScissorRect: (...a) => ops.push(["setScissorRect", ...a]),
          setBindGroup: (idx) => ops.push(["setBindGroup", idx]),
          draw: (vc) => ops.push(["draw", vc]),
          end: () => ops.push(["endRenderPass"]),
        };
      },
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const vsBytes = new TextEncoder().encode(
    "// WGSL\n@group(0) @binding(0) var<uniform> u0: vec4<f32>;\n@vertex fn main() -> @builtin(position) vec4<f32> { return u0; }\n",
  );
  const fsMrtBytes = new TextEncoder().encode(
    "// WGSL\nstruct FsOut { @location(0) c0: vec4<f32>, @location(1) c1: vec4<f32> };\n@fragment fn main(@location(0) v_uv: vec2<f32>) -> FsOut { var o: FsOut; o.c0 = vec4<f32>(v_uv, 0.0, 1.0); o.c1 = vec4<f32>(0.5); return o; }\n",
  );
  const staging = new Uint8Array(1024);
  staging.set(vsBytes, 0);
  staging.set(fsMrtBytes, 256);

  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  // Images: 1 (src 64x64), 2 (dst 64x64), 3 (dst scaled 128x128), 4 (depth 64x64)
  for (const [id, w, h] of [[1, 64, 64], [2, 64, 64], [3, 128, 128], [4, 64, 64]]) {
    push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 28, 1, (o) => {
      v.setUint32(o + 8, id, true); v.setUint32(o + 12, w, true); v.setUint32(o + 16, h, true);
    });
  }
  // Buffers & bind groups for set 0..3
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 5, true); v.setUint32(o + 12, 64, true); v.setUint32(o + 16, 0x10, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 32, 0, (o) => {
    v.setUint32(o + 8, 6, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 5, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 4, true); v.setUint32(o + 16, 256, true); v.setUint32(o + 20, fsMrtBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 2, true);
  });

  // 0x125 MRT render pass (2 color + depth)
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, 56, 2, (o) => {
    v.setUint32(o + 8, 2, true);
    v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 2, true);
    v.setUint32(o + 28, 4, true);
    v.setUint32(o + 32, 64, true);
    v.setUint32(o + 36, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 10, true);
  });
  for (let s = 0; s < 4; s++) {
    push(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, 0, (o) => {
      v.setUint32(o + 8, 0, true); v.setUint32(o + 12, s, true); v.setUint32(o + 16, 6, true);
    });
  }
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});

  // 0x124 same-size blit (1 -> 2)
  push(WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, 48, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2, true);
    v.setInt32(o + 24, 64, true); v.setInt32(o + 28, 64, true);
    v.setInt32(o + 40, 64, true); v.setInt32(o + 44, 64, true);
  });
  // 0x124 scaled linear blit (1 -> 3)
  push(WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, 48, 1, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 3, true);
    v.setInt32(o + 24, 64, true); v.setInt32(o + 28, 64, true);
    v.setInt32(o + 40, 128, true); v.setInt32(o + 44, 128, true);
  });
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.equal(createdPipelines[0].fragment.targets.length, 2);
  assert.ok(ops.some((op) => op[0] === "beginRenderPass" && op[1] === 2 && op[2] === true && op[3] === "clear"));
  for (let s = 0; s < 4; s++) {
    assert.ok(ops.some((op) => op[0] === "setBindGroup" && op[1] === s));
  }
  assert.ok(ops.some((op) => op[0] === "copyTex" && op[1] === 1 && op[2] === 2 && op[3] === 64 && op[4] === 64));
  assert.ok(ops.some((op) => op[0] === "setViewport" && op[3] === 128 && op[4] === 128));
  exec.destroy();
});

test("Vulkan 0x126..0x12A indirect/blend/stencil, compute push constants, and separate sampler/image bindings", () => {
  const ops = [];
  const createdBuffers = [];
  const createdTextures = [];
  const createdBindGroups = [];
  let nextBufId = 1;
  let nextTexId = 1;
  const mockDevice = {
    queue: {
      submit: () => {},
      writeBuffer: (buf, off, data) =>
        ops.push(["writeBuffer", buf.id, off, new Float32Array(data.buffer, data.byteOffset, 1)[0]]),
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      const b = { id: nextBufId++, desc, destroy() {} };
      createdBuffers.push(b);
      return b;
    },
    createTexture: (desc) => {
      const t = { id: nextTexId++, desc, createView: () => ({ texId: nextTexId - 1 }), destroy() {} };
      createdTextures.push(t);
      return t;
    },
    createSampler: (desc) => ({ samplerDesc: desc }),
    createBindGroup: (desc) => {
      const bg = { id: createdBindGroups.length + 1, desc };
      createdBindGroups.push(bg);
      return bg;
    },
    createComputePipeline: (desc) => ({ kind: "compute", desc, getBindGroupLayout: (s) => ({ s }) }),
    createRenderPipeline: (desc) => ({ kind: "graphics", desc, getBindGroupLayout: (s) => ({ s }) }),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => ops.push(["beginComputePass"]),
        setBindGroup: (idx, bg) => ops.push(["csBindGroup", idx, bg.id]),
        dispatchWorkgroups: (x, y, z) => ops.push(["dispatch", x, y, z]),
        dispatchWorkgroupsIndirect: (buf, off) => ops.push(["dispatchIndirect", buf.id, off]),
        end: () => ops.push(["endComputePass"]),
      }),
      beginRenderPass: () => ({
        setPipeline: () => ops.push(["beginRenderPass"]),
        setBindGroup: (idx, bg) => ops.push(["rsBindGroup", idx, bg.id]),
        setBlendConstant: (c) => ops.push(["blendConstant", c.r, c.g, c.b, c.a]),
        setStencilReference: (r) => ops.push(["stencilRef", r]),
        drawIndirect: (buf, off) => ops.push(["drawIndirect", buf.id, off]),
        drawIndexedIndirect: (buf, off) => ops.push(["drawIndexedIndirect", buf.id, off]),
        end: () => ops.push(["endRenderPass"]),
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const csWgsl = new TextEncoder().encode(
    "// WGSL\nstruct PC { val: f32 }\nvar<immediate> pc: PC;\n@compute @workgroup_size(1) fn main() { _ = pc.val; }\n",
  );
  const vsWgsl = new TextEncoder().encode(
    "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n",
  );
  const fsWgsl = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  const staging = new Uint8Array(1024);
  staging.set(csWgsl, 0);
  staging.set(vsWgsl, 256);
  staging.set(fsWgsl, 512);
  new DataView(staging.buffer).setFloat32(768, 3.0, true);
  new DataView(staging.buffer).setFloat32(800, 7.0, true);

  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  // Indirect buffer (usage 0x100 -> GPUBufferUsage.INDIRECT)
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setUint32(o + 12, 128, true); v.setUint32(o + 16, 0x100, true);
  });
  // Storage image (usage 0x08, format=0 -> rgba8unorm + STORAGE_BINDING)
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE, 28, 0, (o) => {
    v.setUint32(o + 8, 20, true); v.setUint32(o + 12, 32, true); v.setUint32(o + 16, 32, true);
    v.setUint32(o + 20, 0, true); v.setUint32(o + 24, 0x08, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, 28, 0, (o) => {
    v.setUint32(o + 8, 30, true);
  });
  // Separate sampler (flag 8), sampled image (flag 16), storage image (flag 32)
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 8, (o) => {
    v.setUint32(o + 8, 40, true); v.setUint32(o + 16, 0, true); v.setBigUint64(o + 24, 30n, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 16, (o) => {
    v.setUint32(o + 8, 40, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 20, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, 40, 32, (o) => {
    v.setUint32(o + 8, 40, true); v.setUint32(o + 16, 2, true); v.setUint32(o + 20, 20, true);
  });

  // Shaders & pipelines
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 32, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, csWgsl.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 16, 256, true); v.setUint32(o + 20, vsWgsl.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 4, true); v.setUint32(o + 16, 512, true); v.setUint32(o + 20, fsWgsl.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, 24, 0, (o) => {
    v.setUint32(o + 8, 50, true); v.setUint32(o + 16, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 51, true); v.setUint32(o + 16, 2, true); v.setUint32(o + 20, 3, true);
  });

  // Compute pass: bind pipeline, bind group 40, push 3.0 -> dispatch, push 7.0 -> dispatchIndirect
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 50, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 0, true); v.setUint32(o + 16, 40, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 20, 4, true); v.setUint32(o + 24, 768, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DISPATCH, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 16, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 20, 4, true); v.setUint32(o + 24, 800, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, 24, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setBigUint64(o + 16, 16n, true);
  });

  // Render pass: 0x129 blend constants, 0x12A stencil ref, 0x126 drawIndirect, 0x127 drawIndexedIndirect
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 51, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, 24, 0, (o) => {
    v.setFloat32(o + 8, 0.25, true); v.setFloat32(o + 12, 0.5, true);
    v.setFloat32(o + 16, 0.75, true); v.setFloat32(o + 20, 1.0, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, 16, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 0x5a, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, 32, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setBigUint64(o + 16, 0n, true);
    v.setUint32(o + 24, 2, true); v.setUint32(o + 28, 16, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setUint32(o + 12, 0, true); v.setBigUint64(o + 16, 0n, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, 32, 0, (o) => {
    v.setUint32(o + 8, 10, true); v.setBigUint64(o + 16, 32n, true);
    v.setUint32(o + 24, 2, true); v.setUint32(o + 28, 20, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.ok((createdBuffers[0].desc.usage & 0x0100) !== 0, "INDIRECT buffer usage bit set");
  assert.equal(createdTextures[0].desc.format, "rgba8unorm");
  assert.ok((createdTextures[0].desc.usage & 0x0008) !== 0, "STORAGE_BINDING texture usage bit set");
  assert.ok(createdBindGroups.some((bg) => bg.desc.entries.length === 3), "bind group 40 has 3 separate entries");
  assert.ok(ops.some((op) => op[0] === "writeBuffer" && op[3] === 3.0));
  assert.ok(ops.some((op) => op[0] === "writeBuffer" && op[3] === 7.0));
  assert.ok(ops.some((op) => op[0] === "dispatchIndirect" && op[1] === 1 && op[2] === 16));
  assert.ok(ops.some((op) => op[0] === "blendConstant" && op[1] === 0.25 && op[4] === 1.0));
  assert.ok(ops.some((op) => op[0] === "stencilRef" && op[1] === 0x5a));
  assert.ok(ops.some((op) => op[0] === "drawIndirect" && op[1] === 1 && op[2] === 0));
  assert.ok(ops.some((op) => op[0] === "drawIndirect" && op[1] === 1 && op[2] === 16));
  assert.ok(ops.some((op) => op[0] === "drawIndexedIndirect" && op[1] === 1 && op[2] === 32));
  assert.ok(ops.some((op) => op[0] === "drawIndexedIndirect" && op[1] === 1 && op[2] === 52));
  exec.destroy();
});

test("vkFormatToWebGpu, 0x12B/0x12C ext image/view, and 0x12D extended dynamic state variants", async () => {
  const { vkFormatToWebGpu } = await import("@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js");

  assert.equal(vkFormatToWebGpu(9), "r8unorm");
  assert.equal(vkFormatToWebGpu(97), "rgba16float");
  assert.equal(vkFormatToWebGpu(126), "depth32float");
  assert.equal(vkFormatToWebGpu(131), "rgba8unorm");
  const bcDevice = { features: { has: (f) => f === "texture-compression-bc" } };
  assert.equal(vkFormatToWebGpu(131, bcDevice), "bc1-rgba-unorm");
  assert.equal(vkFormatToWebGpu(145, bcDevice), "bc7-rgba-unorm");

  verifyDynamicPipelineVariants(false);
  verifyDynamicPipelineVariants(true);
});

function verifyDynamicPipelineVariants(withDepth) {
  const createdTextures = [];
  const createdViews = [];
  const createdPipelines = [];
  const setPipelines = [];
  let nextPipeId = 1;

  const mockDevice = {
    features: { has: (f) => f === "texture-compression-bc" },
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createTexture: (desc) => {
      const tex = {
        desc,
        createView: (vdesc) => {
          createdViews.push(vdesc);
          return { vdesc };
        },
        destroy() {},
      };
      createdTextures.push(tex);
      return tex;
    },
    createRenderPipeline: (desc) => {
      const p = { id: nextPipeId++, desc, getBindGroupLayout: (s) => ({ s }) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => setPipelines.push(p.id),
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const vsWgsl = new TextEncoder().encode(
    "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n",
  );
  const fsWgsl = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  const staging = new Uint8Array(512);
  staging.set(vsWgsl, 0);
  staging.set(fsWgsl, 256);

  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  // 0x12B: Cube BC7 texture (6 layers, 4 mips, flags=1 CUBE_COMPATIBLE)
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 1, (o) => {
    v.setUint32(o + 8, 10, true);
    v.setUint32(o + 16, 128, true);
    v.setUint32(o + 20, 128, true);
    v.setUint32(o + 24, 6, true);
    v.setUint32(o + 28, 145, true);
    v.setUint32(o + 32, 0x04, true);
    v.setUint32(o + 36, 4, true);
    v.setUint32(o + 40, 1, true);
    v.setUint32(o + 44, 1, true);
  });
  // 0x12B: 3D RGBA16F texture
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 11, true);
    v.setUint32(o + 16, 32, true);
    v.setUint32(o + 20, 32, true);
    v.setUint32(o + 24, 16, true);
    v.setUint32(o + 28, 97, true);
    v.setUint32(o + 32, 0x08, true);
    v.setUint32(o + 36, 1, true);
    v.setUint32(o + 40, 2, true);
    v.setUint32(o + 44, 1, true);
  });
  // 0x12C: Cube view + depth-only 2d-array view
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 20, true);
    v.setUint32(o + 12, 10, true);
    v.setUint32(o + 16, 145, true);
    v.setUint32(o + 20, 1, true);
    v.setUint32(o + 24, 3, true);
    v.setUint32(o + 28, 1, true);
    v.setUint32(o + 32, 2, true);
    v.setUint32(o + 36, 0, true);
    v.setUint32(o + 40, 6, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 21, true);
    v.setUint32(o + 12, 10, true);
    v.setUint32(o + 16, 126, true);
    v.setUint32(o + 20, 2, true);
    v.setUint32(o + 24, 5, true);
    v.setUint32(o + 28, 0, true);
    v.setUint32(o + 32, 1, true);
    v.setUint32(o + 36, 2, true);
    v.setUint32(o + 40, 4, true);
  });

  // Pipeline & dynamic state 0x12D
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, vsWgsl.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 4, true); v.setUint32(o + 16, 256, true); v.setUint32(o + 20, fsWgsl.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 50, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 2, true);
    // This legacy pass infers its depth attachment from the bound pipeline.
    v.setUint32(o + 32, withDepth ? 1 : 0, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 64, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 50, true);
  });
  // Draw 1: default pipeline (id=1)
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  // Override cullMode=front (0,1), frontFace=cw (1,1), topology=triangle-strip (2,4), depthTest=1 (3,1), depthCompare=greater (5,4)
  for (const [k, val] of [[0, 1], [1, 1], [2, 4], [3, 1], [5, 4]]) {
    push(WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, 24, 0, (o) => {
      v.setUint32(o + 8, k, true); v.setUint32(o + 12, val, true);
    });
  }
  // Draw 2: creates variant (id=2)
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  // Override cullMode=back (0,2), then back to front (0,1) to verify variant cache hit
  push(WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, 24, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 2, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, 24, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.equal(createdTextures[0].desc.format, "bc7-rgba-unorm");
  assert.equal(createdTextures[0].desc.textureBindingViewDimensions, "cube");
  assert.deepEqual(createdTextures[0].desc.size, [128, 128, 6]);
  assert.equal(createdTextures[1].desc.dimension, "3d");
  assert.equal(createdTextures[1].desc.format, "rgba16float");
  assert.equal(createdViews[0].dimension, "cube");
  assert.equal(createdViews[0].baseMipLevel, 1);
  assert.equal(createdViews[0].mipLevelCount, 2);
  assert.equal(createdViews[1].dimension, "2d-array");
  assert.equal(createdViews[1].aspect, "depth-only");
  assert.equal(createdViews[1].baseArrayLayer, 2);
  assert.equal(createdViews[1].arrayLayerCount, 4);
  assert.equal(createdPipelines.length, 3);
  assert.equal(createdPipelines[1].desc.primitive.cullMode, "front");
  assert.equal(createdPipelines[1].desc.primitive.frontFace, "cw");
  assert.equal(createdPipelines[1].desc.primitive.topology, "triangle-strip");
  if (withDepth) {
    assert.equal(createdPipelines[0].desc.depthStencil.format, "depth24plus");
    assert.equal(createdPipelines[1].desc.depthStencil.depthCompare, "greater");
  } else {
    for (const { desc } of createdPipelines) assert.equal(desc.depthStencil, undefined);
  }
  assert.deepEqual(setPipelines, [1, 2, 3, 2]);
  exec.destroy();
}

test("Vulkan 0x11C/0x11F mip/layer/compressed uploads and unaligned bufferShadow writeTexture ordering", () => {
  const ops = [];
  const mockDevice = {
    features: { has: (f) => f === "texture-compression-bc" },
    queue: {
      submit: (cmds) => ops.push(["submit", cmds.length]),
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) =>
        ops.push([
          "writeTexture",
          dst.texture.id,
          dst.mipLevel,
          dst.origin.z,
          layout.bytesPerRow,
          layout.rowsPerImage,
          size[0],
          size[1],
          data.byteLength,
        ]),
    },
    createBuffer: (desc) => ({ id: desc.size, desc, destroy() {} }),
    createTexture: (desc) => ({ id: desc.format === "bc7-rgba-unorm" ? 2 : 1, desc, destroy() {} }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => ops.push(["copyBufferToBuffer"]),
      copyBufferToTexture: (src, dst, size) =>
        ops.push([
          "copyBufferToTexture",
          dst.texture.id,
          dst.mipLevel,
          dst.origin.z,
          src.bytesPerRow,
          src.rowsPerImage,
          size[0],
          size[1],
        ]),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const staging = new Uint8Array(4096);
  staging.fill(0xab, 0, 1024);

  const ring = new Uint8Array(1024);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  // Buffer 1 (2048B) + Buffer 2 (2048B) for copyBufferToBuffer ordering check
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2048, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 2048, true);
  });
  // Upload 16*16*4 = 1024B into Buffer 1 shadow
  push(WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 1024, true);
  });
  // Image 1: 32x32 RGBA8 (2 mips, 2 layers), Image 2: 16x16 BC7 (2 mips, 3 layers)
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 32, true); v.setUint32(o + 20, 32, true);
    v.setUint32(o + 24, 2, true); v.setUint32(o + 28, 37, true); v.setUint32(o + 36, 2, true); v.setUint32(o + 40, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 3, true); v.setUint32(o + 28, 145, true); v.setUint32(o + 36, 2, true); v.setUint32(o + 40, 1, true);
  });
  // Record encoder work before unaligned 0x11C to verify flushEncoder() ordering
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2, true); v.setBigUint64(o + 32, 64n, true);
  });
  // Unaligned 16x16 RGBA8 (bpr=64, mip=1, layer=1) -> must flush encoder then writeTexture
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 1, true);
    v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 64, true);
    v.setUint32(o + 24, 16, true); v.setUint32(o + 28, 16, true);
    v.setUint32(o + 32, 1, true); v.setUint32(o + 36, 1, true);
  });
  // BC7 8x8 (bpr=256 aligned, mip=1, layer=2, flags=1) -> copyBufferToTexture with 2 block rows
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, 40, 1, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2, true);
    v.setUint32(o + 16, 0, true); v.setUint32(o + 20, 256, true);
    v.setUint32(o + 24, 8, true); v.setUint32(o + 28, 8, true);
    v.setUint32(o + 32, 1, true); v.setUint32(o + 36, 2, true);
  });
  // 0x11F compressed upload with mipLevel=1, arrayLayer=1, flags=1
  push(WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, 40, 1, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 0, true);
    v.setUint32(o + 16, 64, true); v.setUint32(o + 20, 8, true);
    v.setUint32(o + 24, 8, true); v.setUint32(o + 28, 32, true);
    v.setUint32(o + 32, 1, true); v.setUint32(o + 36, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.deepEqual(ops, [
    ["copyBufferToBuffer"],
    ["submit", 1],
    ["writeTexture", 1, 1, 1, 64, 16, 16, 16, 1024],
    ["copyBufferToTexture", 2, 1, 2, 256, 2, 8, 8],
    ["writeTexture", 2, 1, 1, 32, 2, 8, 8, 64],
    ["submit", 1],
  ]);
  exec.destroy();
});

test("Vulkan 0x12E..0x134 copyImageToBuffer, clears, resolveImage, depthBias, and queryOp", () => {
  const ops = [];
  const createdPipelines = [];
  let nextBufId = 1;
  const mockDevice = {
    features: { has: () => false },
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ id: nextBufId++, desc, destroy() {} }),
    createTexture: (desc) => ({
      desc,
      createView: (vdesc) => ({ vdesc, fmt: desc.format }),
      destroy() {},
    }),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { kind: "graphics", desc, getBindGroupLayout: (s) => ({ s }) };
    },
    createQuerySet: (desc) => {
      ops.push(["createQuerySet", desc.type, desc.count]);
      return { desc, destroy: () => ops.push(["destroyQuerySet"]) };
    },
    createCommandEncoder: () => ({
      copyTextureToBuffer: (src, dst, size) =>
        ops.push(["copyTexToBuf", src.mipLevel, src.origin.z, dst.bytesPerRow, size[0], size[1]]),
      copyBufferToBuffer: (_src, srcOff, _dst, dstOff, size) =>
        ops.push(["copyBufToBuf", srcOff, dstOff, size]),
      copyTextureToTexture: (src, dst, size) =>
        ops.push(["copyTexToTex", src.mipLevel, dst.mipLevel, size.width, size.height]),
      beginRenderPass: (desc) => {
        ops.push([
          "beginRP",
          desc.colorAttachments.length,
          desc.colorAttachments[0]?.loadOp || null,
          Boolean(desc.colorAttachments[0]?.resolveTarget),
          desc.depthStencilAttachment?.depthLoadOp || null,
          desc.depthStencilAttachment?.stencilLoadOp || null,
        ]);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          beginOcclusionQuery: (q) => ops.push(["beginOcc", q]),
          endOcclusionQuery: () => ops.push(["endOcc"]),
          draw: (vc) => ops.push(["draw", vc]),
          end: () => ops.push(["endRP"]),
        };
      },
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });

  const vsBytes = new TextEncoder().encode(
    "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n",
  );
  const fsBytes = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  const staging = new Uint8Array(512);
  staging.set(vsBytes, 0);
  staging.set(fsBytes, 256);

  const ring = new Uint8Array(2048);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, flags, fill) => {
    writeHdr(v, off, type, size, flags);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, flags, size, staging));
    off += size;
  };

  // Buffer 1, Image 1 (RGBA8 2 mips 2 layers), Image 2 (D24S8), Image 3 (MSAA 4x), Image 4 (1x resolve dst)
  push(WasmGpuVulkanOpcode.VK_CREATE_BUFFER, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 4096, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 2, true); v.setUint32(o + 28, 37, true); v.setUint32(o + 36, 2, true); v.setUint32(o + 40, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 1, true); v.setUint32(o + 28, 129, true); v.setUint32(o + 36, 1, true); v.setUint32(o + 40, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 4 << 8, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 1, true); v.setUint32(o + 28, 37, true); v.setUint32(o + 36, 1, true); v.setUint32(o + 40, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, 48, 0, (o) => {
    v.setUint32(o + 8, 4, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
    v.setUint32(o + 24, 1, true); v.setUint32(o + 28, 37, true); v.setUint32(o + 36, 1, true); v.setUint32(o + 40, 1, true);
  });

  // 0x133 depth bias + depth-enabled pipeline
  push(WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, 24, 0, (o) => {
    v.setFloat32(o + 8, 2.0, true); v.setFloat32(o + 12, 0.5, true); v.setFloat32(o + 16, 1.5, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 20, vsBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, 24, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 4, true); v.setUint32(o + 16, 256, true); v.setUint32(o + 20, fsBytes.byteLength, true);
  });
  push(WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, 40, 0, (o) => {
    v.setUint32(o + 8, 50, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 20, 2, true); v.setUint32(o + 32, 1, true);
  });

  // 0x12F clear color image (2 levels x 2 layers = 4 passes)
  push(WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, 40, 2, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 2, true);
    v.setFloat32(o + 24, 1.0, true); v.setFloat32(o + 36, 1.0, true);
  });
  // 0x130 clear depth stencil image (D24S8)
  push(WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, 32, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 3, true);
    v.setFloat32(o + 16, 1.0, true); v.setUint32(o + 20, 0, true);
  });
  // 0x132 MSAA resolve (3 -> 4) & non-MSAA copy (1 -> 4)
  push(WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, 48, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, 48, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 4, true);
    v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
  });
  // 0x12E unaligned copyImageToBuffer (16x2, bpr=64)
  push(WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 1, true);
    v.setUint32(o + 20, 64, true); v.setUint32(o + 24, 16, true); v.setUint32(o + 28, 2, true);
    v.setUint32(o + 32, 1, true); v.setUint32(o + 36, 1, true);
  });

  // 0x134 Query ops (occlusion pool 1 + timestamp pool 2 without feature)
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 24, 4, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 24, 2, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 6, true); v.setUint32(o + 12, 2, true); v.setUint32(o + 20, 0, true);
  });

  // 0x131 ClearAttachments inside active render pass + occlusion query
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 16, true); v.setUint32(o + 20, 16, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, 16, 0, (o) => {
    v.setUint32(o + 8, 0, true); v.setUint32(o + 12, 50, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 4, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 20, 0, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, 56, 0, (o) => {
    v.setUint32(o + 8, 1, true); v.setFloat32(o + 16, 0.5, true); v.setFloat32(o + 28, 1.0, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_DRAW, 24, 0, (o) => {
    v.setUint32(o + 8, 3, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 5, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, 0, () => {});
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, 0, (o) => {
    v.setUint32(o + 8, 2, true); v.setUint32(o + 12, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, 0, () => {});

  exec.executeBatch(pkts);

  assert.equal(createdPipelines[0].depthStencil.depthBias, 2);
  assert.equal(createdPipelines[0].depthStencil.depthBiasClamp, 0.5);
  assert.equal(createdPipelines[0].depthStencil.depthBiasSlopeScale, 1.5);
  assert.equal(ops.filter((x) => x[0] === "beginRP" && x[2] === "clear").length, 6);
  assert.ok(ops.some((x) => x[0] === "beginRP" && x[4] === "clear" && x[5] === "clear"));
  assert.ok(ops.some((x) => x[0] === "beginRP" && x[3] === true));
  assert.ok(ops.some((x) => x[0] === "copyTexToTex" && x[3] === 16 && x[4] === 16));
  assert.ok(ops.some((x) => x[0] === "copyTexToBuf" && x[1] === 1 && x[2] === 1 && x[3] === 256));
  assert.equal(ops.filter((x) => x[0] === "copyBufToBuf").length, 2);
  assert.ok(ops.some((x) => x[0] === "createQuerySet" && x[1] === "occlusion" && x[2] === 4));
  assert.ok(!ops.some((x) => x[0] === "createQuerySet" && x[1] === "timestamp"));
  assert.ok(ops.some((x) => x[0] === "beginOcc" && x[1] === 0));
  assert.ok(ops.some((x) => x[0] === "endOcc"));
  assert.ok(ops.some((x) => x[0] === "destroyQuerySet"));
  exec.destroy();
});

test("Vulkan 0x134 resolveQuerySet with timestamp-query and software fallback without feature", () => {
  const ops = [];
  const createdBuffers = [];
  const mockDevice = {
    features: { has: (f) => f === "timestamp-query" },
    queue: { submit: () => {}, writeBuffer: () => {} },
    createBuffer: (desc) => {
      const b = { id: createdBuffers.length + 1, desc, destroy: () => ops.push(["destroyResolveBuf"]) };
      createdBuffers.push(b);
      return b;
    },
    createQuerySet: (desc) => {
      ops.push(["createQuerySet", desc.type, desc.count]);
      return { type: desc.type, destroy: () => ops.push(["destroyQuerySet", desc.type]) };
    },
    createCommandEncoder: () => ({
      writeTimestamp: (_qs, q) => ops.push(["writeTimestamp", q]),
      resolveQuerySet: (qs, first, count, buf, off) =>
        ops.push(["resolveQuerySet", qs.type, first, count, buf.id, off]),
      beginRenderPass: () => ({
        beginOcclusionQuery: (q) => ops.push(["beginOcc", q]),
        endOcclusionQuery: () => ops.push(["endOcc"]),
        end: () => ops.push(["endRP"]),
      }),
      finish: () => ({ finished: true }),
    }),
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 32, height: 32 },
  });

  const ring = new Uint8Array(512);
  const v = new DataView(ring.buffer);
  const pkts = [];
  let off = 0;
  const push = (type, size, fill) => {
    writeHdr(v, off, type, size, 0);
    fill(off);
    pkts.push(decodeVulkanCommand(v, off, type, 0, size, new Uint8Array(0)));
    off += size;
  };

  // Pool 1: timestamp (4), Pool 2: occlusion (2)
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 16, 1, true); v.setUint32(o + 24, 4, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 12, 2, true); v.setUint32(o + 16, 0, true); v.setUint32(o + 24, 2, true);
  });
  // WRITE_TIMESTAMP outside render pass -> immediate resolveQuerySet
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, (o) => {
    v.setUint32(o + 8, 6, true); v.setUint32(o + 12, 1, true); v.setUint32(o + 20, 1, true); v.setUint32(o + 24, 1, true);
  });
  // Occlusion query inside render pass -> resolved on endRender
  push(WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, 40, (o) => {
    v.setUint32(o + 8, 1, true); v.setUint32(o + 16, 32, true); v.setUint32(o + 20, 32, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, (o) => {
    v.setUint32(o + 8, 4, true); v.setUint32(o + 12, 2, true); v.setUint32(o + 20, 0, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, 32, (o) => {
    v.setUint32(o + 8, 5, true); v.setUint32(o + 12, 2, true); v.setUint32(o + 20, 0, true); v.setUint32(o + 24, 1, true);
  });
  push(WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, 8, () => {});
  push(WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, 16, () => {});

  exec.executeBatch(pkts);

  assert.ok(createdBuffers.every((b) => (b.desc.usage & (0x0200 | 0x0004)) === (0x0200 | 0x0004)));
  assert.ok(ops.some((x) => x[0] === "writeTimestamp" && x[1] === 1));
  assert.ok(ops.some((x) => x[0] === "resolveQuerySet" && x[1] === "timestamp" && x[2] === 1 && x[3] === 1));
  const endRpIdx = ops.findIndex((x) => x[0] === "endRP");
  const occResIdx = ops.findIndex((x) => x[0] === "resolveQuerySet" && x[1] === "occlusion");
  assert.ok(occResIdx > endRpIdx, "occlusion resolveQuerySet must happen after endRenderPass");
  exec.destroy();
  assert.ok(ops.some((x) => x[0] === "destroyResolveBuf"));
});

test("VulkanWebGPUExecutor caches GPURenderPipeline and GPUBindGroup and tracks stats", () => {
  let renderPipeCreates = 0;
  let bindGroupCreates = 0;
  const mockDevice = {
    features: new Set(),
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createTexture: (desc) => ({ desc, createView: () => ({}), destroy() {} }),
    createShaderModule: (desc) => ({ desc }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      renderPipeCreates++;
      return {
        desc,
        getBindGroupLayout: (idx) => ({ __id: `layout-${idx}` }),
      };
    },
    createBindGroup: (desc) => {
      bindGroupCreates++;
      return { desc };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() {},
        setBindGroup() {},
        setVertexBuffer() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const exec = createVulkanWebGPUExecutor({ device: mockDevice });
  const wgslBytes = new TextEncoder().encode(
    "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n",
  );
  const fsBytes = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  const pkts = [
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, flags: 0, bufferId: 1, deviceId: 1, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, shaderId: 1, deviceId: 1, code: wgslBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, shaderId: 2, deviceId: 1, code: fsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, flags: 0, layoutId: 1, deviceId: 1, setLayoutCount: 1, setLayout0: 1 },
    // Create two identical graphics pipelines -> second hits renderPipelineCache
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 10, layoutId: 1, vsModuleId: 1, fsModuleId: 2, topology: 3, cullMode: 0, depthEnable: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 11, layoutId: 1, vsModuleId: 1, fsModuleId: 2, topology: 3, cullMode: 0, depthEnable: 0 },
    // Create two identical bind groups -> second hits bindGroupCache on bind
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, flags: 0, groupId: 20, layoutId: 1, binding: 0, bufferId: 1, offset: 0, range: 64 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, flags: 0, groupId: 21, layoutId: 1, binding: 0, bufferId: 1, offset: 0, range: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, framebufferId: 0, width: 64, height: 64, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, flags: 0, bindPoint: 0, setIndex: 0, groupId: 20, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, flags: 0, bindPoint: 0, setIndex: 0, groupId: 21, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, flags: 0, bindPoint: 0, setIndex: 0, groupId: 20, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, flags: 0, queueId: 1, cmdbufCount: 1 },
  ];

  exec.executeBatch(pkts);
  const stats = exec.getStats();
  assert.equal(renderPipeCreates, 1);
  assert.equal(bindGroupCreates, 1);
  assert.equal(stats.pipelineCacheHits, 1);
  assert.equal(stats.bindGroupCacheHits, 2);
  assert.equal(stats.packetsProcessed, pkts.length);
  exec.destroy();
});

test("VulkanWebGPUExecutor dynamic state variants and push constant cache hit counters", () => {
  let pipeCreates = 0;
  let bgCreates = 0;
  const mockDevice = {
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createShaderModule: ({ code }) => ({ code }),
    createBindGroup: (desc) => {
      bgCreates++;
      return { desc };
    },
    createRenderPipeline: (desc) => {
      pipeCreates++;
      return { desc, getBindGroupLayout: (s) => ({ __id: s }) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() {},
        setBindGroup() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const exec = createVulkanWebGPUExecutor({ device: mockDevice });
  const vsBytes = new TextEncoder().encode(
    "// WGSL\nstruct PC { v: vec4<f32> }\nvar<immediate> pc: PC;\n@vertex fn main() -> @builtin(position) vec4<f32> { return pc.v; }\n",
  );
  const fsBytes = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  const pcData = new Uint8Array(16);
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 1, stageHint: 0, code: vsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 2, stageHint: 4, code: fsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, vertexStride: 0, attribMask: 0, depthEnable: 0, cullMode: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, swapchainId: 1, width: 32, height: 32, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, flags: 0, layoutId: 1, stageFlags: 1, dstOffset: 0, dataBytes: 16, data: pcData },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, flags: 0, stateKind: 0, value0: 1, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, flags: 0, stateKind: 0, value0: 2, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, flags: 0, stateKind: 0, value0: 1, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, flags: 0 },
  ]);
  const stats = exec.getStats();
  assert.equal(pipeCreates, 3);
  assert.equal(stats.pipelineCacheHits, 1);
  assert.ok(bgCreates >= 1);
  assert.ok(stats.bindGroupCacheHits >= 2);
  exec.destroy();
});

test("VulkanWebGPUExecutor 1-entry MRU pipeline and buffer caches hit across repeated draw calls", () => {
  const mockDevice = {
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createShaderModule: ({ code }) => ({ code }),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: (s) => ({ __id: s }) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() {},
        setVertexBuffer() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const exec = createVulkanWebGPUExecutor({ device: mockDevice });
  const vsBytes = new TextEncoder().encode(
    "// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n",
  );
  const fsBytes = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 1, stageHint: 0, code: vsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 2, stageHint: 4, code: fsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, vertexStride: 12, attribMask: 1, depthEnable: 0, cullMode: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, flags: 0, bufferId: 10, sizeBytes: 64, usage: 0x20 },
  ]);

  const drawBatch = [
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, swapchainId: 1, width: 32, height: 32, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, flags: 0, firstBinding: 0, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, flags: 0, firstBinding: 0, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, flags: 0 },
  ];
  exec.executeBatch(drawBatch);
  exec.executeBatch(drawBatch);

  const stats = exec.getStats();
  assert.ok(stats.mruPipelineHits >= 3);
  assert.ok(stats.mruBufferHits >= 4);

  exec.destroy();
  assert.equal(exec.state.mruPipelineId, -1);
  assert.equal(exec.state.mruBufferId, -1);
});

test("VulkanWebGPUExecutor maps DXVK swapchain/RT formats and caches GPUBindGroupLayout/GPUPipelineLayout", () => {
  assert.equal(vkFormatToWebGpu(50), "bgra8unorm-srgb");
  assert.equal(vkFormatToWebGpu(43), "rgba8unorm-srgb");
  assert.equal(vkFormatToWebGpu(130), "depth32float-stencil8");
  assert.equal(vkFormatToWebGpu(129), "depth24plus-stencil8");
  assert.equal(vkFormatToWebGpu(97), "rgba16float");
  assert.equal(vkFormatToWebGpu(109), "rgba32float");
  assert.equal(vkFormatToWebGpu(122), "rg11b10ufloat");

  let bglCreates = 0;
  let plCreates = 0;
  const mockDevice = {
    createBindGroupLayout: (desc) => {
      bglCreates++;
      return { desc };
    },
    createPipelineLayout: (desc) => {
      plCreates++;
      return { desc };
    },
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: { submit() {} },
  };
  const exec = createVulkanWebGPUExecutor({ device: mockDevice });
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_DESCRIPTOR_SET_LAYOUT, flags: 0, layoutId: 1, bindingCount: 2, stagingOffset: 0, bytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_DESCRIPTOR_SET_LAYOUT, flags: 0, layoutId: 2, bindingCount: 2, stagingOffset: 0, bytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, flags: 0, layoutId: 10, setLayoutId: 1, pushConstBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, flags: 0, layoutId: 11, setLayoutId: 2, pushConstBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, flags: 0, layoutId: 12, setLayoutId: 1, pushConstBytes: 32 },
  ]);

  const stats = exec.getStats();
  assert.equal(bglCreates, 1);
  assert.equal(plCreates, 2);
  assert.equal(stats.pipelineLayoutCacheHits, 1);
  assert.equal(stats.pipelineLayoutCacheMisses, 2);
  assert.equal(stats.pipelineLayoutCacheSize, 2);
  exec.destroy();
  assert.equal(exec.getStats().pipelineLayoutCacheSize, 0);
});

test("VulkanWebGPUExecutor handles swapchain VK_CMD_CLEAR_COLOR_IMAGE, format-aware blit, and bgra8unorm/srgb present", () => {
  const configured = [];
  const cleared = [];
  const presented = [];
  const blitTargets = [];
  const swapchainTex = { createView: () => ({ isSwapchainView: true }) };

  const mockDevice = {
    createTexture: (desc) => ({ desc, createView: () => ({ texDesc: desc }), destroy() {} }),
    createShaderModule: ({ code }) => ({ code }),
    createSampler: (desc) => ({ desc }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      blitTargets.push(desc.fragment?.targets?.[0]?.format);
      return { desc, getBindGroupLayout: () => ({ __id: 0 }) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        if (desc.colorAttachments?.[0]?.loadOp === "clear") {
          cleared.push(desc.colorAttachments[0]);
        }
        return {
          setPipeline() {},
          setViewport() {},
          setScissorRect() {},
          setBindGroup() {},
          draw() {},
          end() {},
        };
      },
      copyTextureToTexture() {},
      finish: () => ({}),
    }),
    queue: { submit() {} },
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure: (cfg) => configured.push(cfg),
      getCurrentTexture: () => swapchainTex,
    },
    canvas: { width: 64, height: 64 },
    onPresent: (ev) => presented.push(ev),
  });

  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, flags: 0, swapchainId: 1, dispHandle: 7, width: 128, height: 96, format: 50 }, // bgra8unorm-srgb
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, flags: 0, imageId: 10, imageType: 1, vkFormat: 37, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, samples: 1, usage: 0x10 }, // rgba8unorm
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, flags: 0, imageId: 1, r: 0.1, g: 0.85, b: 0.95, a: 1.0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, flags: 1, srcImageId: 10, dstImageId: 1, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 64, dstY1: 64 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, flags: 0, swapchainId: 1, imageIndex: 0 },
  ]);

  assert.equal(configured.length, 1);
  assert.equal(configured[0].format, "bgra8unorm-srgb");
  assert.equal(cleared.length, 1);
  assert.equal(cleared[0].view.isSwapchainView, true);
  assert.deepEqual(blitTargets, ["bgra8unorm-srgb"]);
  assert.equal(presented.length, 1);
  assert.equal(presented[0].format, "bgra8unorm-srgb");
  exec.destroy();
});

test("VulkanWebGPUExecutor caches per-frame swapchain texture/view and blit bind group layout across frames", () => {
  let getCurrentTexCount = 0;
  let createViewCount = 0;
  let getBglCount = 0;
  const presented = [];
  const clearedValues = [];
  const swapchainTex = {
    createView: () => {
      createViewCount += 1;
      return { viewId: createViewCount };
    },
  };

  const mockDevice = {
    createTexture: (desc) => ({ desc, createView: () => ({ texDesc: desc }), destroy() {} }),
    createShaderModule: ({ code }) => ({ code }),
    createSampler: (desc) => ({ desc }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => ({
      desc,
      getBindGroupLayout: () => {
        getBglCount += 1;
        return { bglId: getBglCount };
      },
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        if (desc.colorAttachments?.[0]?.loadOp === "clear") {
          clearedValues.push(desc.colorAttachments[0].clearValue);
        }
        return {
          setPipeline() {},
          setViewport() {},
          setScissorRect() {},
          setBindGroup() {},
          draw() {},
          end() {},
        };
      },
      copyTextureToTexture() {},
      finish: () => ({}),
    }),
    queue: { submit() {} },
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure() {},
      getCurrentTexture: () => {
        getCurrentTexCount += 1;
        return swapchainTex;
      },
    },
    canvas: { width: 64, height: 64 },
    onPresent: (ev) => presented.push(ev),
  });

  // Frame 1: R8G8B8A8_UNORM (37) swapchain with clear + render pass + blit -> only 1 getCurrentTexture/createView
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, flags: 0, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 37 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, flags: 0, imageId: 10, imageType: 1, vkFormat: 44, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, samples: 1, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, flags: 0, imageId: 1, r: 0.0, g: 1.0, b: 1.0, a: 1.0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 2, swapchainId: 1, framebufferId: 0, width: 64, height: 64, loadOp: 0, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, flags: 1, srcImageId: 10, dstImageId: 1, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 64, dstY1: 64 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, flags: 0, swapchainId: 1, imageIndex: 0 },
  ]);
  assert.equal(getCurrentTexCount, 1);
  assert.equal(createViewCount, 1);
  assert.equal(getBglCount, 1);
  assert.equal(presented[0].format, "rgba8unorm");
  assert.deepEqual(clearedValues[0], { r: 0.0, g: 1.0, b: 1.0, a: 1.0 });

  // Frame 2: refreshes swapchain texture/view once, reuses cached blitBindGroupLayout
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, flags: 0, imageId: 1, r: 1.0, g: 0.0, b: 1.0, a: 1.0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, flags: 1, srcImageId: 10, dstImageId: 1, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 64, dstY1: 64 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, flags: 0, swapchainId: 1, imageIndex: 1 },
  ]);
  assert.equal(getCurrentTexCount, 2);
  assert.equal(createViewCount, 2);
  assert.equal(getBglCount, 1);
  assert.deepEqual(clearedValues[1], { r: 1.0, g: 0.0, b: 1.0, a: 1.0 });

  exec.destroy();
});

test("VulkanWebGPUExecutor caches render pass pipeline/bindGroup/vertex/index state and static texture views across frames", () => {
  let setPipelineCount = 0;
  let setBindGroupCount = 0;
  let setVertexBufferCount = 0;
  let setIndexBufferCount = 0;
  let staticTexCreateViewCount = 0;

  const mockDevice = {
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBuffer: () => ({ destroy() {} }),
    createTexture: (desc) => ({
      desc,
      createView: () => {
        staticTexCreateViewCount += 1;
        return { __staticView: staticTexCreateViewCount };
      },
      destroy() {},
    }),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() { setPipelineCount += 1; },
        setBindGroup() { setBindGroupCount += 1; },
        setVertexBuffer() { setVertexBufferCount += 1; },
        setIndexBuffer() { setIndexBufferCount += 1; },
        draw() {},
        drawIndexed() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };

  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure() {},
      getCurrentTexture: () => ({ createView: () => ({}) }),
    },
    canvas: { width: 64, height: 64 },
  });

  // Setup resources
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x80 | 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, imageType: 1, vkFormat: 126, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, samples: 1, usage: 0x20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, stageHint: "vertex", code: new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, stageHint: "fragment", code: new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 5, vertModuleId: 1, fragModuleId: 2, topology: 3 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, entries: [{ binding: 0, kind: "buffer", bufferId: 10, offset: 0, range: 256 }] },
  ]);

  // Pass 1: duplicate binds within same render pass are deduplicated; CLEAR_DEPTH_STENCIL_IMAGE caches static view
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 20, depth: 1.0, stencil: 0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 20, depth: 1.0, stencil: 0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 10, indexType: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 10, indexType: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
  ]);

  assert.equal(setPipelineCount, 1);
  assert.equal(setBindGroupCount, 1);
  assert.equal(setVertexBufferCount, 1);
  assert.equal(setIndexBufferCount, 1);
  assert.equal(staticTexCreateViewCount, 1);

  // Pass 2: new render pass resets per-pass cache so bindings are re-emitted once
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 10, indexType: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(setPipelineCount, 2);
  assert.equal(setBindGroupCount, 2);
  assert.equal(setVertexBufferCount, 2);
  assert.equal(setIndexBufferCount, 2);

  exec.destroy();
});

test("VulkanWebGPUExecutor multi-submit compute+graphics and swapchain resize present", () => {
  let submits = 0;
  const presents = [];
  const exec = createVulkanWebGPUExecutor({
    device: {
      queue: {
        submit: () => {
          submits++;
        },
        writeBuffer: () => {},
        writeTexture: () => {},
      },
      createBuffer: () => ({ destroy: () => {} }),
      createTexture: () => ({ createView: () => ({}), destroy: () => {} }),
      createShaderModule: () => ({}),
      createComputePipeline: () => ({ getBindGroupLayout: () => ({}) }),
      createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
      createBindGroup: () => ({}),
      createCommandEncoder: () => ({
        beginComputePass: () => ({
          setPipeline: () => {},
          setBindGroup: () => {},
          dispatchWorkgroups: () => {},
          end: () => {},
        }),
        beginRenderPass: () => ({
          setPipeline: () => {},
          setBindGroup: () => {},
          setVertexBuffer: () => {},
          setIndexBuffer: () => {},
          draw: () => {},
          end: () => {},
        }),
        finish: () => ({}),
      }),
    },
    canvasContext: {
      configure: () => {},
      getCurrentTexture: () => ({ createView: () => ({}) }),
    },
    onPresent: (ev) => presents.push(ev),
  });

  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, stageHint: "compute", code: new TextEncoder().encode("// WGSL\n@compute @workgroup_size(1) fn main() {}") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 2, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 3, vertModuleId: 1, fragModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: 0.2, g: 0.4, b: 0.6, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 3 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);

  // Swapchain resize + clear-only submit + present
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 2, dispHandle: 1, width: 128, height: 96, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 2, flags: 0, loadOp: 1, r: 0.8, g: 0.1, b: 0.2, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 2, imageIndex: 1, dispHandle: 1 },
  ]);

  assert.equal(submits, 3);
  assert.equal(presents.length, 2);
  assert.equal(presents[0].width, 64);
  assert.equal(presents[1].width, 128);
  assert.equal(presents[1].height, 96);
  assert.equal(presents[1].imageIndex, 1);
  exec.destroy();
});
