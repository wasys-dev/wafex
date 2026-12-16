// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  WasmGpuVulkanOpcode,
  createVulkanWebGPUExecutor,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

function createThrowingDrawExecutor({ throwOnDraw = true, throwOnDrawIndexed = true } = {}) {
  const loggedErrors = [];
  const origError = console.error;
  console.error = (...args) => loggedErrors.push(args.join(" "));

  const mockDevice = {
    queue: {
      writeBuffer: () => {},
      submit: () => {},
    },
    createTexture: () => ({
      createView: () => ({}),
      destroy: () => {},
    }),
    createBuffer: () => ({
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        draw: () => {
          if (throwOnDraw) {
            throw new Error("mock draw failure");
          }
        },
        drawIndexed: () => {
          if (throwOnDrawIndexed) {
            throw new Error("mock drawIndexed failure");
          }
        },
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const mockCanvasContext = {
    configure: () => {},
    getCurrentTexture: () => ({
      createView: () => ({}),
    }),
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: mockCanvasContext,
    format: "bgra8unorm",
  });

  return {
    executor,
    loggedErrors,
    restoreConsole: () => {
      console.error = origError;
    },
  };
}

test("VulkanWebGPUExecutor records drawErrorCount and keeps didDrawSincePush=false when VK_CMD_DRAW throws", () => {
  const { executor, loggedErrors, restoreConsole } = createThrowingDrawExecutor({
    throwOnDraw: true,
    throwOnDrawIndexed: false,
  });
  try {
    executor.executeBatch([
      {
        type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN,
        swapchainId: 1,
        dispHandle: 1,
        width: 256,
        height: 256,
        format: 44,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
        swapchainId: 1,
        width: 256,
        height: 256,
        clearR: 0.0625,
        clearG: 0.125,
        clearB: 0.25,
        clearA: 1.0,
        loadOp: 1,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_DRAW,
        vertexCount: 3,
        instanceCount: 1,
        firstVertex: 0,
        firstInstance: 0,
      },
    ]);

    assert.equal(executor.state.drawErrorCount, 1);
    assert.equal(executor.state.lastDrawError, "mock draw failure");
    assert.equal(executor.state.didDrawSincePush, false);
    assert.equal(executor.getStats().drawErrorCount, 1);
    assert.equal(executor.getStats().lastDrawError, "mock draw failure");
    assert.ok(loggedErrors.some((msg) => msg.includes("[vulkan-webgpu] draw failed:")));
  } finally {
    restoreConsole();
  }
});

test("VulkanWebGPUExecutor records drawErrorCount and keeps didDrawSincePush=false when VK_CMD_DRAW_INDEXED throws", () => {
  const { executor, loggedErrors, restoreConsole } = createThrowingDrawExecutor({
    throwOnDraw: false,
    throwOnDrawIndexed: true,
  });
  try {
    executor.executeBatch([
      {
        type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN,
        swapchainId: 2,
        dispHandle: 2,
        width: 256,
        height: 256,
        format: 44,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER,
        bufferId: 99,
        sizeBytes: 64,
        usage: 0x0040,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
        swapchainId: 2,
        width: 256,
        height: 256,
        clearR: 0.0625,
        clearG: 0.125,
        clearB: 0.25,
        clearA: 1.0,
        loadOp: 1,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER,
        bufferId: 99,
        offsetBytes: 0,
        indexType: 0,
      },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED,
        indexCount: 3,
        instanceCount: 1,
        firstIndex: 0,
        vertexOffset: 0,
        firstInstance: 0,
      },
    ]);

    assert.equal(executor.state.drawErrorCount, 1);
    assert.equal(executor.state.lastDrawError, "mock drawIndexed failure");
    assert.equal(executor.state.didDrawSincePush, false);
    assert.equal(executor.getStats().drawErrorCount, 1);
    assert.equal(executor.getStats().lastDrawError, "mock drawIndexed failure");
    assert.ok(loggedErrors.some((msg) => msg.includes("[vulkan-webgpu] draw failed:")));
  } finally {
    restoreConsole();
  }
});
