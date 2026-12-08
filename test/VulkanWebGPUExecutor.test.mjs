// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  FexGpuVulkanOpcode,
  createVulkanWebGPUExecutor,
} from "../runtime/private-gpu/VulkanWebGPUExecutor.js";

function createMockWebGpuDevice() {
  let submitCount = 0;
  const writeBufferCalls = [];
  const createDeviceBuffer = (desc) => ({
    size: desc?.size ?? 256,
    usage: desc?.usage ?? 0,
    destroy: () => {},
  });
  const device = {
    limits: {
      minUniformBufferOffsetAlignment: 256,
      minStorageBufferOffsetAlignment: 256,
      maxComputeWorkgroupsPerDimension: 65535,
    },
    queue: {
      writeBuffer: (buf, offset, data) => {
        writeBufferCalls.push({ buf, offset, byteLength: data?.byteLength ?? 0 });
      },
      submit: (cmds) => {
        submitCount += Array.isArray(cmds) ? cmds.length : 1;
      },
    },
    createBuffer: (desc) => createDeviceBuffer(desc),
    createTexture: (desc) => ({
      width: desc?.size?.width ?? 16,
      height: desc?.size?.height ?? 16,
      format: desc?.format ?? "bgra8unorm",
      createView: () => ({}),
      destroy: () => {},
    }),
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({
      getBindGroupLayout: () => ({}),
    }),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        draw: () => {},
        drawIndexed: () => {},
        end: () => {},
      }),
      copyBufferToBuffer: () => {},
      copyBufferToTexture: () => {},
      finish: () => ({}),
    }),
  };
  return {
    device,
    getSubmitCount: () => submitCount,
    resetSubmitCount: () => {
      submitCount = 0;
    },
    writeBufferCalls,
  };
}

test("VK_UPLOAD_STAGING skips mid-frame flushEncoder when target buffer was not read in active encoder", () => {
  const mock = createMockWebGpuDevice();
  const canvas = { width: 16, height: 16 };
  const canvasContext = {
    configure: () => {},
    getCurrentTexture: () => ({ createView: () => ({}) }),
  };
  const executor = createVulkanWebGPUExecutor({
    device: mock.device,
    canvas,
    canvasContext,
    format: "bgra8unorm",
  });

  executor.executeBatch([
    { type: FexGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, width: 16, height: 16, format: 44, minImageCount: 2 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x80 },
    { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: new Uint8Array(64) },
  ]);
  mock.resetSubmitCount();

  // Record a render pass + draw reading buffer 1, then upload to unrelated buffer 2.
  // Should NOT flush mid-frame; only 1 queue.submit at end of executeBatch.
  executor.executeBatch([
    {
      type: FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 1,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: FexGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(32) },
  ]);

  assert.equal(mock.getSubmitCount(), 1);
  executor.destroy();
});

test("VK_UPLOAD_STAGING flushes encoder mid-frame when target buffer WAS read by draw or copy", () => {
  const mock = createMockWebGpuDevice();
  const canvas = { width: 16, height: 16 };
  const canvasContext = {
    configure: () => {},
    getCurrentTexture: () => ({ createView: () => ({}) }),
  };
  const executor = createVulkanWebGPUExecutor({
    device: mock.device,
    canvas,
    canvasContext,
    format: "bgra8unorm",
  });

  executor.executeBatch([
    { type: FexGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, width: 16, height: 16, format: 44, minImageCount: 2 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x40 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 64, usage: 0x01 },
    { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 64, usage: 0x02 },
  ]);

  // Case 1: upload to bound index buffer (buffer 2) after drawIndexed
  mock.resetSubmitCount();
  executor.executeBatch([
    {
      type: FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 1,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: FexGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(16) },
    {
      type: FexGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 0,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: FexGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: FexGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  assert.equal(mock.getSubmitCount(), 2);

  // Case 2: upload to copyBufferToBuffer src (buffer 3) after copyBufferToBuffer
  mock.resetSubmitCount();
  executor.executeBatch([
    { type: FexGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 3, dstBufferId: 4, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
    { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 3, dstOffset: 0, data: new Uint8Array(16) },
    { type: FexGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 3, dstBufferId: 4, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
  ]);
  assert.equal(mock.getSubmitCount(), 2);

  executor.destroy();
});

test("VK_UPLOAD_STAGING keeps bufferShadow for TRANSFER_SRC|VERTEX_BUFFER when debugTrace=false", () => {
  const mock = createMockWebGpuDevice();
  const prevTrace = globalThis.__fexGpuTrace;
  globalThis.__fexGpuTrace = false;
  try {
    const executor = createVulkanWebGPUExecutor({
      device: mock.device,
      canvasContext: mock.canvasContext,
      debugTrace: false,
    });

    executor.executeBatch([
      // Unified staging+VB buffer (TRANSFER_SRC=0x01 | VERTEX_BUFFER=0x80) must keep shadow
      { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x01 | 0x80 },
      { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 10, dstOffset: 0, data: new Uint8Array(64).fill(0x55) },
      // Pure vertex buffer (0x80 only) still skips shadow
      { type: FexGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 11, sizeBytes: 256, usage: 0x80 },
      { type: FexGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 11, dstOffset: 0, data: new Uint8Array(64).fill(0x77) },
    ]);
    assert.equal(executor.state.bufferShadow.has(10), true);
    assert.equal(executor.state.bufferShadow.has(11), false);
    executor.destroy();
  } finally {
    globalThis.__fexGpuTrace = prevTrace;
  }
});
