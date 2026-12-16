// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  WasmGpuVulkanOpcode,
  createVulkanWebGPUExecutor,
  decodeVulkanCommand,
  normalizeUnnormalizedSamplersWgsl,
  unflipVertexPositionY,
  unpackEmulatedVkFormatToRgba8,
  vkFormatToWebGpu,
  vkVertexFormatToWebGpu,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

test("vkFormatToWebGpu maps DXVK swapchain formats B8G8R8A8_UNORM, R8G8B8A8_UNORM, and B8G8R8A8_SRGB", () => {
  assert.equal(vkFormatToWebGpu(44), "bgra8unorm"); // VK_FORMAT_B8G8R8A8_UNORM
  assert.equal(vkFormatToWebGpu(37), "rgba8unorm"); // VK_FORMAT_R8G8B8A8_UNORM
  assert.equal(vkFormatToWebGpu(50), "bgra8unorm-srgb"); // VK_FORMAT_B8G8R8A8_SRGB
});

test("VulkanWebGPUExecutor handles repeated swapchain presents, clear values, and depth view caching without leaking", () => {
  let getCurrentTexCalls = 0;
  let swapchainCreateViewCalls = 0;
  let depthCreateTextureCalls = 0;
  let depthCreateViewCalls = 0;
  const renderPassClearValues = [];
  const presents = [];
  const configuredFormats = [];

  const mockDevice = {
    queue: {
      writeBuffer: () => {},
      submit: () => {},
    },
    createTexture: (desc) => {
      if (desc?.format === "depth24plus") {
        depthCreateTextureCalls++;
      }
      return {
        createView: () => {
          if (desc?.format === "depth24plus") {
            depthCreateViewCalls++;
          }
          return { __depthView: depthCreateViewCalls };
        },
        destroy: () => {},
      };
    },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPassClearValues.push(desc.colorAttachments[0].clearValue);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const mockCanvas = { width: 0, height: 0 };
  const mockCanvasContext = {
    configure: (opts) => {
      configuredFormats.push(opts.format);
      if (opts.format === "bgra8unorm-srgb") {
        throw new Error("srgb configure unsupported on mock canvas");
      }
    },
    getCurrentTexture: () => {
      getCurrentTexCalls++;
      return {
        createView: () => {
          swapchainCreateViewCalls++;
          return { __scView: swapchainCreateViewCalls };
        },
      };
    },
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: mockCanvas,
    canvasContext: mockCanvasContext,
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  // Swapchain with B8G8R8A8_SRGB falls back cleanly to bgra8unorm without throwing
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN,
      swapchainId: 1,
      dispHandle: 7,
      width: 640,
      height: 480,
      format: 50,
    },
  ]);
  assert.deepEqual(configuredFormats, ["bgra8unorm-srgb", "bgra8unorm-srgb", "bgra8unorm"]);
  assert.equal(mockCanvas.width, 640);
  assert.equal(mockCanvas.height, 480);

  // Repeat 24 presents with alternating clear values and non-finite clear guard
  for (let frame = 0; frame < 24; frame++) {
    const isEven = (frame & 1) === 0;
    executor.executeBatch([
      {
        type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
        swapchainId: 1,
        flags: 0,
        loadOp: 1,
        r: isEven ? 0.95 : 0.1,
        g: isEven ? 0.25 : 0.85,
        b: isEven ? 0.15 : 0.35,
        a: frame === 0 ? Number.NaN : 1.0,
      },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: frame % 3, dispHandle: 7 },
    ]);
  }

  assert.equal(presents.length, 24);
  assert.equal(getCurrentTexCalls, 24);
  assert.equal(swapchainCreateViewCalls, 24);
  assert.equal(depthCreateTextureCalls, 0);
  assert.equal(depthCreateViewCalls, 0);
  assert.deepEqual(renderPassClearValues[0], { r: 0.95, g: 0.25, b: 0.15, a: 1 });
  assert.deepEqual(renderPassClearValues[1], { r: 0.1, g: 0.85, b: 0.35, a: 1 });
});

test("VulkanWebGPUExecutor degrades gracefully for empty descriptor sets, missing layouts, and null canvas textures", () => {
  const setBindGroupCalls = [];
  const createBindGroupCalls = [];

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({ __id: "bgl" }),
    createPipelineLayout: () => ({ __id: "pl" }),
    createRenderPipeline: () => ({
      getBindGroupLayout: (setIndex) => {
        if (setIndex === 2) throw new Error("unused set index");
        return { __id: `set-${setIndex}` };
      },
    }),
    createBindGroup: (desc) => {
      createBindGroupCalls.push(desc);
      return { __gpuBindGroup: true, entries: desc.entries };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: (idx, bg) => setBindGroupCalls.push({ idx, bg }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const mockCanvasContext = {
    configure: () => {},
    getCurrentTexture: () => {
      throw new Error("canvas texture temporarily unavailable");
    },
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: mockCanvasContext,
    format: "bgra8unorm",
  });

  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_DESCRIPTOR_SET_LAYOUT, layoutId: 10, bindingCount: 0, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 20, setLayoutId: 10, pushConstBytes: 0, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 10, flags: 0 },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 40,
      layoutId: 20,
      vertexModuleId: 0,
      fragmentModuleId: 0,
      flags: 0,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, flags: 0, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 40 },
    // Empty descriptor set on valid setIndex 0 -> creates empty GPUBindGroup (not raw JS object)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 30, flags: 0 },
    // Missing/unused setIndex 2 -> getBindGroupLayout throws, gracefully skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 2, groupId: 30, flags: 0 },
    // MRT pass with null canvas texture -> no TypeError
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [], flags: 0, r: 0.2, g: 0.4, b: 0.6, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(createBindGroupCalls.length, 1);
  assert.deepEqual(createBindGroupCalls[0].entries, []);
  assert.equal(setBindGroupCalls.length, 1);
  assert.equal(setBindGroupCalls[0].idx, 0);
  assert.equal(setBindGroupCalls[0].bg.__gpuBindGroup, true);
});

test("VulkanWebGPUExecutor tracks multi-image swapchain presents, PRESENT_SRC_KHR layouts, and getStats().swapchainPresents", () => {
  const copyCalls = [];
  const presents = [];
  const mockSwapchainTex = { createView: () => ({}) };

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => ({ __desc: desc, createView: () => ({}), destroy: () => {} }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ setPipeline: () => {}, setBindGroup: () => {}, end: () => {} }),
      copyTextureToTexture: (src, dst, size) => copyCalls.push({ src, dst, size }),
      finish: () => ({}),
    }),
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => mockSwapchainTex },
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN,
      swapchainId: 5,
      dispHandle: 9,
      width: 320,
      height: 240,
      format: 44,
      minImageCount: 3,
    },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE,
      imageId: 77,
      width: 320,
      height: 240,
      vkFormat: 44,
      usage: 0x10,
      flags: 0,
    },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 5, imageIndex: 0, dispHandle: 9 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 5, imageIndex: 1, dispHandle: 9, srcImageId: 77 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 5, imageIndex: 2, dispHandle: 9 },
  ]);

  assert.equal(executor.getStats().swapchainPresents, 3);
  assert.equal(presents.length, 3);
  assert.deepEqual(presents.map((p) => p.imageIndex), [0, 1, 2]);
  assert.ok(presents.every((p) => p.minImageCount === 3 && p.layout === 1000001002));
  assert.equal(copyCalls.length, 1);
  assert.equal(copyCalls[0].dst.texture, mockSwapchainTex);

  const sc = executor.state.swapchains.get(5);
  assert.deepEqual(sc.imageLayouts, [1000001002, 1000001002, 1000001002]);
  assert.equal(sc.lastPresentedImageIndex, 2);
});

test("VulkanWebGPUExecutor propagates CLEAR_COLOR_IMAGE + BEGIN_RENDER_PASS clear values and exposes getStats().lastClearColor", () => {
  const passes = [];
  const presents = [];
  const scView = { __scView: true };

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        passes.push(desc.colorAttachments[0]);
        return { setPipeline: () => {}, setBindGroup: () => {}, end: () => {} };
      },
      finish: () => ({}),
    }),
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => scView }) },
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  // B8G8R8A8_UNORM swapchain clear via VK_CMD_CLEAR_COLOR_IMAGE followed by loadOp=load render pass
  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 1, r: 0.95, g: 0.25, b: 0.15, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 2, loadOp: 0, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);

  assert.equal(passes.length, 2);
  assert.equal(passes[0].loadOp, "clear");
  assert.deepEqual(passes[0].clearValue, { r: 0.95, g: 0.25, b: 0.15, a: 1.0 });
  assert.equal(passes[1].loadOp, "load"); // Preserves prior clear instead of overwriting with black
  assert.deepEqual(executor.getStats().lastClearColor, { r: 0.95, g: 0.25, b: 0.15, a: 1.0 });
  assert.deepEqual(presents[0].clearColor, { r: 0.95, g: 0.25, b: 0.15, a: 1.0 });

  // R8G8B8A8_UNORM swapchain clear via VK_CMD_BEGIN_RENDER_PASS
  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 2, dispHandle: 2, width: 256, height: 256, format: 37 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 2, flags: 0, loadOp: 1, r: 0.1, g: 0.85, b: 0.35, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 2, imageIndex: 0, dispHandle: 2 },
  ]);

  assert.equal(passes[2].loadOp, "clear");
  assert.deepEqual(passes[2].clearValue, { r: 0.1, g: 0.85, b: 0.35, a: 1.0 });
  assert.deepEqual(executor.getStats().lastClearColor, { r: 0.1, g: 0.85, b: 0.35, a: 1.0 });
  assert.equal(presents[1].format, "rgba8unorm");
  assert.deepEqual(presents[1].clearColor, { r: 0.1, g: 0.85, b: 0.35, a: 1.0 });
});

test("VulkanWebGPUExecutor submits zero-draw clear-only DXVK swapchain presents across B8G8R8A8_UNORM, R8G8B8A8_UNORM, and B8G8R8A8_SRGB", () => {
  let queueSubmits = 0;
  let endedPasses = 0;
  const presents = [];

  const mockDevice = {
    queue: {
      writeBuffer: () => {},
      submit: (cmds) => {
        queueSubmits += cmds.length;
      },
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        end: () => {
          endedPasses++;
        },
      }),
      finish: () => ({}),
    }),
  };

  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  const formats = [
    { vk: 44, wgpu: "bgra8unorm", color: { r: 0.0, g: 1.0, b: 1.0, a: 1.0 } }, // B8G8R8A8_UNORM (cyan)
    { vk: 37, wgpu: "rgba8unorm", color: { r: 1.0, g: 0.0, b: 1.0, a: 1.0 } }, // R8G8B8A8_UNORM (magenta)
    { vk: 50, wgpu: "bgra8unorm-srgb", color: { r: 0.95, g: 0.25, b: 0.15, a: 1.0 } }, // B8G8R8A8_SRGB
  ];

  for (let i = 0; i < formats.length; i++) {
    const f = formats[i];
    executor.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: i + 1, dispHandle: i + 1, width: 256, height: 256, format: f.vk },
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: i + 1, flags: 0, loadOp: 1, ...f.color },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: i + 1, imageIndex: i, dispHandle: i + 1 },
    ]);
    assert.deepEqual(executor.getStats().lastClearColor, f.color);
    assert.equal(executor.getStats().swapchainPresents, i + 1);
    assert.equal(presents[i].format, f.wgpu);
    assert.deepEqual(presents[i].clearColor, f.color);
  }

  assert.equal(endedPasses, 3);
  assert.equal(queueSubmits, 3);
});

test("VulkanWebGPUExecutor configures swapchain with COPY_DST usage, falls back cleanly on -srgb/COPY_DST rejection, and records shaderModuleErrors", () => {
  const copyCalls = [];
  const createExecutor = (configureFn, createShaderModuleFn = () => ({})) => {
    const mockDevice = {
      queue: { writeBuffer: () => {}, submit: () => {} },
      createTexture: () => ({ createView: () => ({}) }),
      createShaderModule: createShaderModuleFn,
      createCommandEncoder: () => ({
        copyTextureToTexture: (src, dst, size) => copyCalls.push({ src, dst, size }),
        finish: () => ({}),
      }),
    };
    return createVulkanWebGPUExecutor({
      device: mockDevice,
      canvas: { width: 0, height: 0 },
      canvasContext: { configure: configureFn, getCurrentTexture: () => ({}) },
      format: "bgra8unorm",
    });
  };

  // 1. Primary path requests usage: 0x13 (RENDER_ATTACHMENT | COPY_DST | COPY_SRC)
  const calls1 = [];
  const ex1 = createExecutor((desc) => calls1.push(desc));
  ex1.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 50 },
  ]);
  assert.equal(calls1.length, 1);
  assert.deepEqual(calls1[0], {
    device: calls1[0].device,
    format: "bgra8unorm-srgb",
    usage: 0x13,
    alphaMode: "opaque",
  });
  assert.equal(ex1.state.swapchains.get(1).wgpuFormat, "bgra8unorm-srgb");
  assert.equal(ex1.state.swapchains.get(1).supportsCopyDst, true);

  // 2. COPY_DST rejected on scFormat -> falls back to { format: scFormat, alphaMode: "opaque" }, supportsCopyDst=false, skips copyTextureToTexture
  const calls2 = [];
  const ex2 = createExecutor((desc) => {
    calls2.push(desc);
    if (desc.usage) throw new Error("COPY_DST unsupported");
  });
  ex2.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 2, dispHandle: 2, width: 256, height: 256, format: 50 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 256, height: 256, vkFormat: 50, usage: 0x10, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 2, imageIndex: 0, dispHandle: 2, srcImageId: 10 },
  ]);
  assert.equal(calls2.length, 2);
  assert.equal(calls2[0].usage, 0x13);
  assert.equal(calls2[1].usage, undefined);
  assert.equal(ex2.state.swapchains.get(2).wgpuFormat, "bgra8unorm-srgb");
  assert.equal(ex2.state.swapchains.get(2).supportsCopyDst, false);
  assert.equal(copyCalls.length, 0);

  // 3. -srgb rejected -> falls back to { format: "bgra8unorm", usage: 0x13 }, wgpuFormat="bgra8unorm", supportsCopyDst=true
  const calls3 = [];
  const ex3 = createExecutor((desc) => {
    calls3.push(desc);
    if (desc.format === "bgra8unorm-srgb") throw new Error("srgb unsupported");
  });
  ex3.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 3, dispHandle: 3, width: 256, height: 256, format: 50 },
  ]);
  assert.equal(calls3.length, 3);
  assert.equal(calls3[2].format, "bgra8unorm");
  assert.equal(calls3[2].usage, 0x13);
  assert.equal(ex3.state.swapchains.get(3).wgpuFormat, "bgra8unorm");
  assert.equal(ex3.state.swapchains.get(3).supportsCopyDst, true);

  // 4. Shader module creation error increments shaderModuleErrors without corrupting batch state
  const ex4 = createExecutor(
    () => {},
    () => {
      throw new Error("invalid wgsl");
    },
  );
  ex4.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 99, code: new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 4, dispHandle: 4, width: 128, height: 128, format: 44 },
  ]);
  assert.equal(ex4.getStats().shaderModuleErrors, 1);
  assert.equal(ex4.state.shaders.has(99), false);
  assert.equal(ex4.state.swapchains.get(4).wgpuFormat, "bgra8unorm");
});

test("VulkanWebGPUExecutor handles DXVK multi-submit frames with clear-only passes and validation errors before swapchain present", () => {
  const presents = [];
  let submitCount = 0;
  let throwNextBeginRenderPass = false;
  const mockDevice = {
    queue: {
      writeBuffer: () => {},
      submit: () => {
        submitCount++;
      },
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => {
        if (throwNextBeginRenderPass) {
          throwNextBeginRenderPass = false;
          throw new Error("simulated invalid render pass");
        }
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      copyTextureToTexture: () => {},
      finish: () => ({}),
    }),
  };
  const mockCanvasContext = {
    configure: () => {},
    getCurrentTexture: () => ({ createView: () => ({}) }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: mockCanvasContext,
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  // Submit 1: swapchain creation + clear-only render pass + VK_QUEUE_SUBMIT
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 10, dispHandle: 3, width: 800, height: 600, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 10, flags: 0, loadOp: 1, r: 0.1, g: 0.2, b: 0.3, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // Submit 2: CLEAR_COLOR_IMAGE + invalid beginRenderPass + draw + VK_QUEUE_SUBMIT
  throwNextBeginRenderPass = true;
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 0.4, g: 0.5, b: 0.6, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 10, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // Submit 3: empty/present-only batch triggers onPresent without throwing
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 10, imageIndex: 0, dispHandle: 3, srcImageId: 0 },
  ]);

  assert.equal(submitCount, 2);
  assert.equal(presents.length, 1);
  assert.equal(presents[0].swapchainId, 10);
  assert.equal(presents[0].dispHandle, 3);
  assert.equal(presents[0].width, 800);
  assert.equal(presents[0].height, 600);
  assert.equal(ex.getStats().swapchainPresents, 1);
});

test("VulkanWebGPUExecutor deduplicates repeated vertex/index/dynamic-offset binds and resets across passes", () => {
  const calls = [];
  const makePass = () => ({
    setPipeline: (p) => calls.push(["setPipeline", p.__id]),
    setBindGroup: (slot, bg, dyn) => calls.push(["setBindGroup", slot, bg.__id, dyn ? dyn[0] : null]),
    setVertexBuffer: (slot, b, off) => calls.push(["setVertexBuffer", slot, b.__id, off]),
    setIndexBuffer: (b, fmt, off) => calls.push(["setIndexBuffer", b.__id, fmt, off]),
    draw: (vc) => calls.push(["draw", vc]),
    drawIndexed: (ic) => calls.push(["drawIndexed", ic]),
    end: () => calls.push(["end"]),
  });
  let nextId = 1;
  const mockDevice = {
    queue: { submit: () => {}, writeBuffer: () => {}, writeTexture: () => {} },
    createBuffer: () => ({ __id: nextId++, destroy: () => {} }),
    createTexture: () => ({
      __id: nextId++,
      createView: () => ({ __id: nextId++ }),
      destroy: () => {},
    }),
    createShaderModule: () => ({ __id: nextId++ }),
    createRenderPipeline: () => ({ __id: nextId++, getBindGroupLayout: () => ({ __id: 99 }) }),
    createBindGroup: () => ({ __id: nextId++ }),
    createCommandEncoder: () => ({
      beginRenderPass: () => makePass(),
      finish: () => ({}),
    }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure: () => {},
      getCurrentTexture: () => ({ createView: () => ({ __id: 500 }) }),
    },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, size: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, size: 256, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new Uint8Array(0) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vertModuleId: 1, fragModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, entries: [{ binding: 0, kind: "buffer", bufferId: 1, offset: 0, range: 64 }] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 2, dynamicOffset: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 2, dynamicOffset: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 2, dynamicOffset: 128 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  const bgCalls = calls.filter((c) => c[0] === "setBindGroup");
  const vbCalls = calls.filter((c) => c[0] === "setVertexBuffer");
  const ibCalls = calls.filter((c) => c[0] === "setIndexBuffer");
  assert.equal(bgCalls.length, 2);
  assert.equal(bgCalls[0][3], 64);
  assert.equal(bgCalls[1][3], 128);
  assert.equal(vbCalls.length, 1);
  assert.equal(ibCalls.length, 1);
  assert.ok(calls.some((c) => c[0] === "draw" && c[1] === 3));
  assert.ok(calls.some((c) => c[0] === "drawIndexed" && c[1] === 6));
});

test("VulkanWebGPUExecutor handles multi-submit + multi-image swapchain present sequence", () => {
  let submitCount = 0;
  const presents = [];
  const makePass = () => ({
    setPipeline: () => {},
    setBindGroup: () => {},
    setVertexBuffer: () => {},
    setIndexBuffer: () => {},
    draw: () => {},
    end: () => {},
  });
  const mockDevice = {
    queue: {
      submit: () => {
        submitCount++;
      },
      writeBuffer: () => {},
      writeTexture: () => {},
    },
    createBuffer: () => ({ destroy: () => {} }),
    createTexture: () => ({ createView: () => ({}), destroy: () => {} }),
    createShaderModule: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createComputePipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => makePass(),
      beginComputePass: () => ({ setPipeline: () => {}, setBindGroup: () => {}, dispatchWorkgroups: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure: () => {},
      getCurrentTexture: () => ({ createView: () => ({}) }),
    },
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 2, dispHandle: 5, width: 320, height: 240, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new Uint8Array(0) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vertModuleId: 1, fragModuleId: 1 },
  ]);

  for (let frame = 0; frame < 3; frame++) {
    const r = (frame + 1) * 0.25;
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 2, flags: 0, loadOp: 1, r, g: 0.5, b: 0.75, a: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 2, imageIndex: frame, dispHandle: 5, srcImageId: 0 },
    ]);
  }

  assert.equal(submitCount, 3);
  assert.equal(presents.length, 3);
  assert.deepEqual(presents.map((p) => p.imageIndex), [0, 1, 2]);
  assert.equal(ex.getStats().swapchainPresents, 3);
  assert.ok(Math.abs(ex.getStats().lastClearColor.r - 0.75) < 1e-6);
});

test("VulkanWebGPUExecutor allocates persistent swapchain images and copies dirty image on VK_QUEUE_PRESENT", () => {
  const createdTextures = [];
  const copies = [];
  const canvasTex = { __canvasTex: true, createView: () => ({ __canvasView: true }) };

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => {
      const tex = { __texId: createdTextures.length + 1, desc, createView: () => ({}), destroy: () => {} };
      createdTextures.push(tex);
      return tex;
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copies.push({ src: src.texture, dst: dst.texture, size }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  // Create swapchain id=10 with minImageCount=3 -> persistent images 11, 12, 13
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 10, dispHandle: 1, width: 256, height: 256, format: 37, minImageCount: 3 },
  ]);
  assert.equal(createdTextures.length, 3);

  // Untouched swapchain image 0 -> VK_QUEUE_PRESENT should NOT copy over canvas
  ex.executeBatch([{ type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 10, imageIndex: 0, dispHandle: 1 }]);
  assert.equal(copies.length, 0);

  // Create offscreen source image id=50 and blit it into swapchain image 12 (slot 1)
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 50, width: 256, height: 256, format: 37 },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: 50,
      dstImageId: 12,
      srcX0: 0, srcY0: 0, srcX1: 256, srcY1: 256,
      dstX0: 0, dstY0: 0, dstX1: 256, dstY1: 256,
      flags: 0,
    },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 10, imageIndex: 1, dispHandle: 1 },
  ]);
  assert.equal(copies.length, 2);
  assert.equal(copies[1].src, createdTextures[1]); // swapchain slot 1 (id=12)
  assert.equal(copies[1].dst, canvasTex);
  assert.deepEqual(copies[1].size, { width: 256, height: 256, depthOrArrayLayers: 1 });
});

test("VulkanWebGPUExecutor adds viewFormats, normalizes negative viewports, and guards null-pipeline bind groups", () => {
  const texDescs = [];
  const viewports = [];
  const setBindGroupCalls = [];
  const canvasTex = { createView: () => ({}) };

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => {
      texDescs.push(desc);
      return { createView: () => ({}), destroy: () => {} };
    },
    createBindGroup: () => ({ __gpuBg: true }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setViewport: (x, y, w, h, minD, maxD) => viewports.push({ x, y, w, h, minD, maxD }),
        setBindGroup: (idx, bg) => setBindGroupCalls.push({ idx, bg }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 100, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, layoutId: 1, binding: 0, bufferId: 100, flags: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, width: 256, height: 256, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0.492188, y: 256.492188, width: 256, height: -256, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(texDescs[0].viewFormats, ["bgra8unorm-srgb"]);
  assert.equal(viewports.length, 1);
  assert.ok(viewports[0].x >= 0 && viewports[0].y >= 0);
  assert.ok(viewports[0].w > 0 && viewports[0].h > 0);
  assert.ok(viewports[0].x + viewports[0].w <= 256);
  assert.ok(viewports[0].y + viewports[0].h <= 256);
  assert.equal(setBindGroupCalls.length, 0);
});

test("VulkanWebGPUExecutor pads missing WGSL bindgroup entries with typed dummy resources and binds push constants on active variant", () => {
  const createdBindGroups = [];
  const createdTextures = [];
  const passBindGroups = [];
  const baseLayout = { __layout: "base" };
  const variantLayout = { __layout: "variant" };
  const canvasTex = { createView: () => ({ __canvasView: true }) };

  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ __buf: true, desc, destroy: () => {} }),
    createTexture: (desc) => {
      const t = { __tex: true, desc, createView: (vd) => ({ __view: vd || "default" }), destroy: () => {} };
      createdTextures.push(t);
      return t;
    },
    createSampler: () => ({ __smp: true }),
    createShaderModule: ({ code }) => ({ code }),
    createRenderPipeline: (desc) => {
      const isVariant = desc.fragment?.targets?.[0]?.format === "rgba8unorm";
      return {
        __pipe: isVariant ? "variant" : "base",
        getBindGroupLayout: () => (isVariant ? variantLayout : baseLayout),
      };
    },
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return { __bg: createdBindGroups.length, desc };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: (idx, bg) => passBindGroups.push({ idx, bg }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl = "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
  const fsWgsl =
    "// WGSL\n@group(0) @binding(0) var s_img: texture_2d<f32>;\n" +
    "@group(0) @binding(16) var smp0: sampler;\n" +
    "@group(0) @binding(1) var s_gamma: texture_1d<f32>;\n" +
    "@group(0) @binding(17) var smp1: sampler;\n" +
    "@group(1) @binding(0) var<uniform> pc: vec4<f32>;\n" +
    "@fragment fn main() -> @location(0) vec4<f32> {\n" +
    "  return textureSample(s_img, smp0, vec2<f32>(0.0)) + textureSample(s_gamma, smp1, 0.0) + pc;\n" +
    "}\n// wasm_push_group=1\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 256, height: 256, format: 37 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 20, imageId: 10, format: 37, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 30, magFilter: 1, minFilter: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    // Bind only binding 0 (combined sampler+image -> 0 + 16), leaving binding 1 (1D) & 17 (sampler) unbound!
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 5, layoutId: 1, binding: 0, bufferId: 20, bufferOffset: 30, flags: 1 },
    // Offscreen render pass targeting rgba8unorm image 10 -> triggers format-overridden variant
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 10, width: 256, height: 256, flags: 1, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  const set0Bg = createdBindGroups.find((d) => d.entries.length === 4);
  assert.ok(set0Bg, `expected 4-entry BindGroup, got ${JSON.stringify(createdBindGroups.map((d) => d.entries.length))}`);
  assert.deepEqual(set0Bg.entries.map((e) => e.binding), [0, 1, 16, 17]);
  assert.ok(createdTextures.some((t) => t.desc.dimension === "1d"));
  assert.ok(createdBindGroups.some((d) => d.layout === variantLayout));
});

test("re-binds descriptor sets with variant BindGroupLayout on dynamic state switch and pre-pipeline bind", () => {
  const baseLayout = { name: "base-layout" }; // intentionally NO __id, matching real Chrome GPUBindGroupLayout
  const variantLayout = { name: "variant-layout" };
  const createdBindGroups = [];
  const passEvents = [];

  const canvasTex = { createView: () => ({ __view: "canvas" }) };
  const mockDevice = {
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ __view: "tex" }) }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      const isVariant = desc.primitive?.cullMode === "front";
      return {
        __pipe: isVariant ? "variant" : "base",
        getBindGroupLayout: () => (isVariant ? variantLayout : baseLayout),
      };
    },
    createBindGroup: (desc) => {
      const bg = { __bg: createdBindGroups.length + 1, desc };
      createdBindGroups.push(bg);
      return bg;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => passEvents.push(["setPipeline", p.__pipe]),
        setBindGroup: (idx, bg) => passEvents.push(["setBindGroup", idx, bg.desc.layout.name]),
        draw: () => passEvents.push(["draw"]),
        end: () => passEvents.push(["end"]),
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl = "// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
  const fsWgsl =
    "// WGSL\n@group(0) @binding(0) var s_img: texture_2d<f32>;\n" +
    "@group(0) @binding(16) var smp0: sampler;\n" +
    "@fragment fn main() -> @location(0) vec4<f32> { return textureSample(s_img, smp0, vec2<f32>(0.0)); }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 20, imageId: 10, format: 44, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 30, magFilter: 1, minFilter: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 5, layoutId: 1, binding: 0, bufferId: 20, bufferOffset: 30, flags: 1 },
    // Pass 1: Bind pipeline -> bind set 0 -> flip dynamic cullMode -> draw (must re-bind set 0 with variant-layout before draw!)
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 1, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 0, value0: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Pass 2: Bind set 0 BEFORE pipeline -> bind pipeline -> draw
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 1, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdBindGroups.length, 2, "expected separate BindGroups for base-layout and variant-layout");
  assert.deepEqual(passEvents, [
    ["setPipeline", "base"],
    ["setBindGroup", 0, "base-layout"],
    ["setPipeline", "variant"],
    ["setBindGroup", 0, "variant-layout"],
    ["draw"],
    ["end"],
    ["setPipeline", "variant"],
    ["setBindGroup", 0, "variant-layout"],
    ["draw"],
    ["end"],
  ]);
});

test("reconciles colliding push-constant group, omits unreferenced WGSL bindings, and binds empty group 0", () => {
  const createdShaders = [];
  const createdBindGroups = [];
  const passBindGroups = [];
  const canvasTex = { createView: () => ({ __view: "canvas" }) };
  const mockDevice = {
    createShaderModule: ({ code }) => {
      const mod = { code };
      createdShaders.push(mod);
      return mod;
    },
    createBuffer: (desc) => ({ desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ __view: "tex" }) }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => ({
      desc,
      getBindGroupLayout: (idx) => ({ __set: idx }),
    }),
    createBindGroup: (desc) => {
      const bg = { __bg: createdBindGroups.length + 1, desc };
      createdBindGroups.push(bg);
      return bg;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: (idx, bg) => passBindGroups.push({ idx, entries: bg.desc.entries }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl =
    "// WGSL\nvar<push_constant> pc: vec4<f32>;\n" +
    "@vertex fn main() -> @builtin(position) vec4<f32> { return pc; }\n";
  const fsWgsl =
    "// WGSL\n@group(0) @binding(0) var unused0: texture_2d<f32>;\n" +
    "@group(1) @binding(1) var<uniform> unused1: vec4<f32>;\n" +
    "@group(1) @binding(2) var<uniform> fsState: vec4<f32>;\n" +
    "@fragment fn main() -> @location(0) vec4<f32> { return fsState; }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 100, sizeBytes: 256, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    // Set 0 has buffer binding 0, Set 1 has buffer bindings 0, 1, 2
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 5, layoutId: 1, binding: 0, bufferId: 100, bufferOffset: 0, range: 64, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 6, layoutId: 2, binding: 0, bufferId: 100, bufferOffset: 0, range: 64, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 6, layoutId: 2, binding: 1, bufferId: 100, bufferOffset: 0, range: 64, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 6, layoutId: 2, binding: 2, bufferId: 100, bufferOffset: 0, range: 56, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 1, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 1, groupId: 6, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  const pipeEntry = ex.state.pipelines.get(1);
  assert.equal(pipeEntry.pushConstantGroup, 3);
  assert.ok(createdShaders.some((s) => s.code.includes("@group(3) @binding(0)")));

  const bound0 = passBindGroups.find((b) => b.idx === 0);
  const bound1 = passBindGroups.find((b) => b.idx === 1);
  const bound3 = passBindGroups.find((b) => b.idx === 3);
  assert.deepEqual(bound0?.entries, [], "group 0 must be empty when unused0 is unreferenced");
  assert.deepEqual(
    bound1?.entries.map((e) => e.binding),
    [2],
    "group 1 must only include statically referenced binding 2",
  );
  assert.equal(bound3?.entries.length, 1, "push constants must be bound at remapped group 3");
});

test("handles sparse/unused vertex layout, BGRA8 format, dynamic stride (kind=7), pre-pass bind, and dummy slot fallback", () => {
  const createdPipelines = [];
  const passOps = [];
  const canvasTex = { createView: () => ({ __view: "canvas" }) };
  const mockDevice = {
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ __buf: true, desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ __view: "tex" }) }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return {
        desc,
        getBindGroupLayout: (idx) => ({ __set: idx }),
      };
    },
    createBindGroup: (desc) => ({ desc }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => passOps.push(["setPipeline", p.desc.vertex.buffers]),
        setBindGroup: () => {},
        setVertexBuffer: (slot, buf, off) => passOps.push(["setVertexBuffer", slot, buf.desc.size, off]),
        draw: () => passOps.push(["draw"]),
        end: () => passOps.push(["end"]),
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl =
    "// WGSL\nstruct VsIn { @location(0) pos: vec4<f32>, @location(1) col: vec4<f32> };\n" +
    "@vertex fn main(in: VsIn) -> @builtin(position) vec4<f32> { return in.pos + in.col; }\n";
  const fsWgsl = "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 1024, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
      pipelineId: 1,
      bindings: [
        { binding: 0, stride: 0, inputRate: 0 },
        { binding: 1, stride: 16, inputRate: 0 },
        { binding: 2, stride: 16, inputRate: 0 }, // unused @location(5) -> must be omitted!
      ],
      attributes: [
        { location: 0, binding: 0, vkFormat: 109, offset: 0 },
        { location: 1, binding: 1, vkFormat: 44, offset: 0 },  // VK_FORMAT_B8G8R8A8_UNORM -> unorm8x4-bgra
        { location: 5, binding: 2, vkFormat: 109, offset: 0 }, // unused by VS!
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    // Bind slot 0 BEFORE beginRenderPass; leave slot 1 unbound to verify dummy fallback!
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bindingCount: 1, bufferId: 10, offsetBytes: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 1, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 7, value0: 0, value1: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines.length, 2, "expected base pipeline + dynamic stride=20 variant");
  assert.equal(createdPipelines[0].vertex.buffers.length, 2, "unused binding 2 must be omitted");
  assert.equal(createdPipelines[0].vertex.buffers[1].attributes[0].format, "unorm8x4-bgra");
  assert.equal(createdPipelines[1].vertex.buffers[0].arrayStride, 20);
  const vb0 = passOps.find((op) => op[0] === "setVertexBuffer" && op[1] === 0);
  const vb1 = passOps.find((op) => op[0] === "setVertexBuffer" && op[1] === 1);
  assert.deepEqual(vb0, ["setVertexBuffer", 0, 1024, 64]);
  assert.deepEqual(vb1, ["setVertexBuffer", 1, 4096, 0]);
});

test("replays pre-pass viewport/scissor, preserves state across CLEAR_ATTACHMENTS, and uploads 1D identity LUT", () => {
  const passOps = [];
  const writtenTextures = [];
  const canvasTex = { createView: () => ({ __view: "canvas" }) };
  const mockDevice = {
    queue: {
      writeTexture: (dst, data, layout, size) => {
        writtenTextures.push({ tex: dst.texture, bytes: data.byteLength, size, r0: data[0], r255: data[255 * 4] });
      },
      submit: () => {},
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ __buf: true, desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ __view: "tex", desc }) }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => ({
      desc,
      getBindGroupLayout: (idx) => ({ __set: idx }),
    }),
    createBindGroup: (desc) => ({ desc }),
    createCommandEncoder: () => ({
      beginRenderPass: (rpDesc) => ({
        setPipeline: () => passOps.push(["setPipeline"]),
        setBindGroup: (idx) => passOps.push(["setBindGroup", idx]),
        setVertexBuffer: (slot) => passOps.push(["setVertexBuffer", slot]),
        setViewport: (x, y, w, h) => passOps.push(["setViewport", x, y, w, h]),
        setScissorRect: (x, y, w, h) => passOps.push(["setScissorRect", x, y, w, h]),
        draw: () => passOps.push(["draw"]),
        end: () => passOps.push(["end", rpDesc.colorAttachments?.[0]?.loadOp]),
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl = "// WGSL\n@vertex fn main(@location(0) p: vec4<f32>) -> @builtin(position) vec4<f32> { return p; }\n";
  const fsWgsl =
    "// WGSL\n@group(0) @binding(0) var s_gamma: texture_1d<f32>;\n" +
    "@group(0) @binding(16) var smp: sampler;\n" +
    "@fragment fn main() -> @location(0) vec4<f32> { return textureSample(s_gamma, smp, 0.5); }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, attribMask: 1, vertexStride: 16 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 5, layoutId: 1, binding: 0, bufferId: 0, bufferOffset: 0, flags: 1 },
    // Set viewport & scissor BEFORE beginRenderPass
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 256, width: 256, height: -256, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 256, height: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bindingCount: 1, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 2, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    // ClearAttachments mid-pass -> must reopen pass and restore pipeline, bind group, vbo, viewport, scissor!
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: 0, r: 0.06, g: 0.12, b: 0.25, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(writtenTextures.length, 1);
  assert.equal(
    writtenTextures[0].tex.desc.usage,
    0x04 | 0x02,
    "1D identity LUT must have TEXTURE_BINDING | COPY_DST (0x06), not STORAGE_BINDING",
  );
  assert.deepEqual(writtenTextures[0].size, [256, 1, 1]);
  assert.equal(writtenTextures[0].r0, 0);
  assert.equal(writtenTextures[0].r255, 255);

  const drawIdx = passOps.findIndex((op) => op[0] === "draw");
  assert.ok(drawIdx > 0);
  const afterClear = passOps.slice(0, drawIdx);
  const lastEnd = afterClear.map((op) => op[0]).lastIndexOf("end");
  const reopenedOps = afterClear.slice(lastEnd + 1);
  assert.ok(reopenedOps.some((op) => op[0] === "setPipeline"), "pipeline must be restored after CLEAR_ATTACHMENTS");
  assert.ok(reopenedOps.some((op) => op[0] === "setBindGroup" && op[1] === 0), "bindGroup 0 must be restored after CLEAR_ATTACHMENTS");
  assert.ok(reopenedOps.some((op) => op[0] === "setVertexBuffer" && op[1] === 0), "VBO 0 must be restored after CLEAR_ATTACHMENTS");
  assert.ok(reopenedOps.some((op) => op[0] === "setViewport" && op[3] === 256 && op[4] === 256), "viewport must be restored after CLEAR_ATTACHMENTS");
  assert.ok(reopenedOps.some((op) => op[0] === "setScissorRect" && op[3] === 256 && op[4] === 256), "scissor must be restored after CLEAR_ATTACHMENTS");
});

test("forwards VK_CMD_SET_SPEC_CONSTANTS to vertex/fragment constants and unflips Naga Y under negative viewport", () => {
  const createdPipelines = [];
  const canvasTex = { createView: () => ({ __view: "canvas" }) };
  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ __buf: true, desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ __view: "tex", desc }) }),
    createSampler: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { desc, getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvas: { width: 256, height: 256 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => canvasTex },
    format: "bgra8unorm",
  });

  const vsWgsl =
    "// WGSL\n@id(5) override vs_scale: f32 = 1.0;\n" +
    "@vertex fn main() -> @builtin(position) vec4<f32> {\n" +
    "  var pos = vec4<f32>(0.0, 0.5, 0.0, 1.0);\n" +
    "  let _e36 = pos.y;\n" +
    "  pos.y = -(_e36);\n" +
    "  return pos;\n}\n";
  const fsWgsl =
    "// WGSL\n@id(12) override ov_enable: u32 = 0u;\n" +
    "@id(1) override ov_dword1: u32 = 0u;\n" +
    "@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_SPEC_CONSTANTS,
      pipelineId: 1,
      entries: [
        { stageBits: 0x01, constantId: 5, sizeBytes: 4, valueU32: 0x40000000 }, // 2.0f
        { stageBits: 0x10, constantId: 12, sizeBytes: 4, valueU32: 1 },
        { stageBits: 0x10, constantId: 1, sizeBytes: 4, valueU32: 0x00e00000 },
        { stageBits: 0x10, constantId: 99, sizeBytes: 4, valueU32: 123 }, // undeclared -> filtered out
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    // First draw with positive viewport -> keeps Naga negation
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 256, height: 256, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // Second draw with negative viewport height -> creates Y-unflipped variant
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 256, width: 256, height: -256, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines.length, 2);
  assert.deepEqual(createdPipelines[0].vertex.constants, { 5: 2.0 });
  assert.deepEqual(createdPipelines[0].fragment.constants, { 12: 1, 1: 0x00e00000 });
  assert.match(createdPipelines[0].vertex.module.code, /pos\.y = -\(_e36\);/);
  assert.match(createdPipelines[1].vertex.module.code, /pos\.y = \(_e36\);/);
  assert.deepEqual(createdPipelines[1].fragment.constants, { 12: 1, 1: 0x00e00000 });
});

test("vkVertexFormatToWebGpu maps D3D11 vertex attribute formats accurately", () => {
  assert.equal(vkVertexFormatToWebGpu(37), "unorm8x4");
  assert.equal(vkVertexFormatToWebGpu(44), "unorm8x4-bgra");
  assert.equal(vkVertexFormatToWebGpu(83), "float16x2");
  assert.equal(vkVertexFormatToWebGpu(91), "unorm16x4");
  assert.equal(vkVertexFormatToWebGpu(97), "float16x4");
  assert.equal(vkVertexFormatToWebGpu(100), "float32");
  assert.equal(vkVertexFormatToWebGpu(103), "float32x2");
  assert.equal(vkVertexFormatToWebGpu(104), "uint32x3");
  assert.equal(vkVertexFormatToWebGpu(106), "float32x3");
  assert.equal(vkVertexFormatToWebGpu(109), "float32x4");
});

test("VulkanWebGPUExecutor replays pre-pass bind groups/index buffers, preserves across clearAttachments, and forwards draw offsets", () => {
  const createdPipelines = [];
  const passEvents = [];
  const mockDevice = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createShaderModule: (desc) => ({ desc }),
    createBuffer: (desc) => ({ desc }),
    createTexture: (desc) => ({ desc, createView: () => ({}) }),
    createBindGroupLayout: (desc) => ({ desc }),
    createPipelineLayout: (desc) => ({ desc }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return {
        getBindGroupLayout: (idx) => ({ idx }),
      };
    },
    createCommandEncoder: () => ({
      beginRenderPass: (rpDesc) => {
        passEvents.push({ op: "beginRenderPass", rpDesc });
        return {
          setPipeline: (p) => passEvents.push({ op: "setPipeline", p }),
          setBindGroup: (slot, bg) => passEvents.push({ op: "setBindGroup", slot, bg }),
          setVertexBuffer: (slot, buf, off) => passEvents.push({ op: "setVertexBuffer", slot, buf, off }),
          setIndexBuffer: (buf, fmt, off) => passEvents.push({ op: "setIndexBuffer", buf, fmt, off }),
          setViewport: () => {},
          setScissorRect: () => {},
          draw: (vc, ic, fv, fi) => passEvents.push({ op: "draw", vc, ic, fv, fi }),
          drawIndexed: (ic, inst, fi, vo, finst) =>
            passEvents.push({ op: "drawIndexed", ic, inst, fi, vo, finst }),
          end: () => passEvents.push({ op: "endRenderPass" }),
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: {
      configure: () => {},
      getCurrentTexture: () => ({ createView: () => ({ id: "scView" }) }),
    },
  });

  const vsWgsl =
    "// WGSL\n" +
    "@group(0) @binding(0) var<uniform> ubo : vec4<f32>;\n" +
    "@vertex fn main(@location(0) p: vec2<f32>, @location(1) c: vec4<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 0.0, 1.0) + ubo + c; }\n";
  const fsWgsl =
    "// WGSL\n" +
    "@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\n";

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 11, sizeBytes: 256, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 12, sizeBytes: 256, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, entries: [{ binding: 0, kind: 0, resourceId: 12, offset: 0, range: 64 }] },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
      pipelineId: 1,
      bindings: [{ binding: 0, stride: 24, inputRate: 0 }],
      attributes: [
        { location: 0, binding: 0, vkFormat: 103, offset: 0 }, // R32G32_SFLOAT
        { location: 1, binding: 0, vkFormat: 109, offset: 8 }, // R32G32B32A32_SFLOAT
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    // Bind descriptor set, vertex buffer, and index buffer BEFORE beginRenderPass
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 0, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 10, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 11, indexType: 1, offsetBytes: 8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 1, r: Number.NaN, g: 0.25, b: 0.5, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 256, height: 256, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 2, firstVertex: 1, firstInstance: 4 },
    // ClearAttachments must preserve both descriptor set and index buffer across pass reopen
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: 0, r: 0, g: 0, b: 0, a: 1, depth: 1, stencil: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 2, firstIndex: 3, vertexOffset: -4, firstInstance: 5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines.length, 1);
  assert.deepEqual(createdPipelines[0].vertex.buffers[0], {
    arrayStride: 24,
    stepMode: "vertex",
    attributes: [
      { shaderLocation: 0, format: "float32x2", offset: 0 },
      { shaderLocation: 1, format: "float32x4", offset: 8 },
    ],
  });

  const bindGroups = passEvents.filter((e) => e.op === "setBindGroup");
  assert.equal(bindGroups.length, 2); // initial pass + reopened pass after clearAttachments
  const indexBinds = passEvents.filter((e) => e.op === "setIndexBuffer");
  assert.equal(indexBinds.length, 2);
  assert.equal(indexBinds[0].fmt, "uint32");
  assert.equal(indexBinds[0].off, 8);

  const drawEv = passEvents.find((e) => e.op === "draw");
  assert.deepEqual(drawEv, { op: "draw", vc: 3, ic: 2, fv: 1, fi: 4 });
  const drawIdxEv = passEvents.find((e) => e.op === "drawIndexed");
  assert.deepEqual(drawIdxEv, { op: "drawIndexed", ic: 6, inst: 2, fi: 3, vo: -4, finst: 5 });
});

test("logGpuTrace is gated behind debugTrace or globalThis.__fexGpuTrace and VK_CMD_COPY_BUFFER syncs bufferShadow", () => {
  const prevWarn = console.warn;
  const prevFlag = globalThis.__fexGpuTrace;
  const warnings = [];
  console.warn = (...args) => warnings.push(args.join(" "));

  try {
    delete globalThis.__fexGpuTrace;
    const copies = [];
    const makeMockDev = () => ({
      queue: { writeBuffer: () => {}, submit: () => {} },
      createShaderModule: (d) => ({ d }),
      createBuffer: (d) => ({ d }),
      createTexture: (d) => ({ d, createView: () => ({}) }),
      createBindGroupLayout: (d) => ({ d }),
      createPipelineLayout: (d) => ({ d }),
      createBindGroup: (d) => ({ d }),
      createRenderPipeline: (d) => ({ d, getBindGroupLayout: () => ({}) }),
      createCommandEncoder: () => ({
        copyBufferToBuffer: (s, so, d, doff, sz) => copies.push({ s, so, d, doff, sz }),
        beginRenderPass: () => ({
          setPipeline: () => {},
          setBindGroup: () => {},
          setVertexBuffer: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          draw: () => {},
          end: () => {},
        }),
        finish: () => ({}),
      }),
    });

    const quietEx = createVulkanWebGPUExecutor({
      device: makeMockDev(),
      canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
    });
    quietEx.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
      { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 1, r: 0.1, g: 0.2, b: 0.3, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    ]);
    assert.equal(warnings.filter((w) => w.includes("[fex-gpu-trace]")).length, 0);

    // Enabling globalThis.__fexGpuTrace turns tracing on
    globalThis.__fexGpuTrace = true;
    quietEx.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 1, r: 0.4, g: 0.5, b: 0.6, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    ]);
    assert.ok(warnings.some((w) => w.includes("[fex-gpu-trace] clear img=1")));

    // Explicit debugTrace: true + VK_CMD_COPY_BUFFER shadow sync
    warnings.length = 0;
    delete globalThis.__fexGpuTrace;
    const tracedEx = createVulkanWebGPUExecutor({
      device: makeMockDev(),
      canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
      debugTrace: true,
    });
    const srcFloats = new Float32Array([0.5, 0.25, 0.0, 1.0]);
    const vsWgsl =
      "// WGSL\n@group(2) @binding(0) var<uniform> ubo : vec4<f32>;\n@vertex fn main(@location(0) p: vec4<f32>) -> @builtin(position) vec4<f32> { return p + ubo; }\n";
    const fsWgsl = "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n";
    tracedEx.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
      { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
      {
        type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
        pipelineId: 1,
        bindings: [{ binding: 0, stride: 16, inputRate: 0 }],
        attributes: [{ location: 0, binding: 0, vkFormat: 109, offset: 0 }],
      },
      { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 32, usage: 0x80 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 32, usage: 0x10 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, layoutId: 1, binding: 0, bufferId: 2, bufferOffset: 0, flags: 0 },
      { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 4, data: new Uint8Array(srcFloats.buffer) },
      { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 4, dstOffset: 0, sizeBytes: 16 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 2, groupId: 1, flags: 0, dynamicOffset: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    ]);
    assert.equal(copies.length, 1);
    assert.ok(warnings.some((w) => w.includes("w115-consts buf=2 off=0 shadowLen=32 wv0=[0.5,0.25,0,1]")), warnings.join("\n"));
  } finally {
    console.warn = prevWarn;
    if (prevFlag === undefined) {
      delete globalThis.__fexGpuTrace;
    } else {
      globalThis.__fexGpuTrace = prevFlag;
    }
  }
});

test("unflipVertexPositionY handles Naga out_Position0_ patterns and applyViewportToPass clamps negative/origin viewports and scissors", () => {
  // Direct unflipVertexPositionY edge cases
  assert.equal(unflipVertexPositionY(""), null);
  assert.equal(unflipVertexPositionY("@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }"), null);
  const nagaVs = [
    "struct VertexOutput { @builtin(position) out_Position0_: vec4<f32>, };",
    "@vertex fn main() -> VertexOutput {",
    "  var out: VertexOutput;",
    "  let _e12 = 0.5;",
    "  out.out_Position0_ = vec4<f32>(0.0, _e12, 0.0, 1.0);",
    "  let _e18 = out.out_Position0_.y;",
    "  out.out_Position0_.y = -(_e18);",
    "  return out;",
    "}",
  ].join("\n");
  const unflipped = unflipVertexPositionY(nagaVs);
  assert.ok(unflipped);
  assert.match(unflipped, /out\.out_Position0_\.y = \(_e18\);/);
  assert.doesNotMatch(unflipped, /out\.out_Position0_\.y = -\(_e18\);/);

  // Integration: applyViewportToPass + scissor clamping + negY=true vs negY=false pipeline variants
  const viewports = [];
  const scissors = [];
  const createdPipelines = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createShaderModule: (d) => d,
    createBuffer: (d) => ({ d }),
    createTexture: (d) => ({ d, createView: () => ({}) }),
    createBindGroupLayout: (d) => ({ d }),
    createPipelineLayout: (d) => ({ d }),
    createBindGroup: (d) => ({ d }),
    createRenderPipeline: (d) => {
      createdPipelines.push(d);
      return { d, getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setVertexBuffer: () => {},
        setViewport: (x, y, w, h, minD, maxD) => viewports.push({ x, y, w, h, minD, maxD }),
        setScissorRect: (x, y, w, h) => scissors.push({ x, y, w, h }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 200, height: 100, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(`// WGSL\n${nagaVs}`) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 200, height: 100, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    // Non-zero origin + oversized width + negative height
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 20, y: 100, width: 300, height: -80, minDepth: -0.5, maxDepth: 2.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: -10, y: 10, width: 500, height: 200 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // Positive height + clamped origin
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: -5, y: 150, width: 50, height: 40, minDepth: 0.2, maxDepth: 0.8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(viewports[0], { x: 20, y: 20, w: 180, h: 80, minD: 0, maxD: 1 });
  assert.deepEqual(viewports[1], { x: 0, y: 99, w: 50, h: 1, minD: 0.2, maxD: 0.8 });
  assert.deepEqual(scissors[0], { x: 0, y: 10, w: 200, h: 90 });
  assert.equal(createdPipelines.length, 2);
  assert.match(createdPipelines[0].vertex.module.code, /out\.out_Position0_\.y = -\(_e18\);/);
  assert.match(createdPipelines[1].vertex.module.code, /out\.out_Position0_\.y = \(_e18\);/);
});

test("normalizeUnnormalizedSamplersWgsl rewrites unnormalized 2D/1D/3D textureSample* calls cleanly", () => {
  const wgsl = `
@group(0) @binding(0) var s_tex2d: texture_2d<f32>;
@group(0) @binding(16) var smp_unnorm: sampler;
@binding(17) @group(0) var smp_norm: sampler;
@group(0) @binding(1) var s_tex1d: texture_1d<f32>;
@group(0) @binding(2) var s_tex3d: texture_3d<f32>;

@fragment
fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  let c0 = textureSample(s_tex2d, smp_unnorm, (pos.xy + vec2<f32>(0.5, 0.5)));
  let c1 = textureSampleLevel(s_tex1d, smp_unnorm, pos.x, 0.0);
  let c2 = textureSampleGrad(s_tex3d, smp_unnorm, vec3<f32>(pos.xy, 1.0), vec3<f32>(1.0), vec3<f32>(1.0));
  let c3 = textureSample(s_tex2d, smp_norm, vec2<f32>(0.5, 0.5));
  return c0 + c1 + c2 + c3;
}
`;
  const patched = normalizeUnnormalizedSamplersWgsl(wgsl, new Set(["0:16"]));
  assert.ok(patched);
  assert.match(
    patched,
    /textureSample\(s_tex2d, smp_unnorm, \(\(\(pos\.xy \+ vec2<f32>\(0\.5, 0\.5\)\)\) \/ vec2<f32>\(textureDimensions\(s_tex2d\)\)\)\);/,
  );
  assert.match(
    patched,
    /textureSampleLevel\(s_tex1d, smp_unnorm, \(\(pos\.x\) \/ f32\(textureDimensions\(s_tex1d\)\)\), 0\.0\);/,
  );
  assert.match(
    patched,
    /textureSampleGrad\(s_tex3d, smp_unnorm, \(\(vec3<f32>\(pos\.xy, 1\.0\)\) \/ vec3<f32>\(textureDimensions\(s_tex3d\)\)\), vec3<f32>\(1\.0\), vec3<f32>\(1\.0\)\);/,
  );
  // Normalized sampler at 0:17 must remain untouched when only 0:16 is unnormalized
  assert.match(patched, /textureSample\(s_tex2d, smp_norm, vec2<f32>\(0\.5, 0\.5\)\);/);
  assert.equal(normalizeUnnormalizedSamplersWgsl(wgsl, new Set(["0:99"])), null);
});

test("VulkanWebGPUExecutor normalizes WGSL sampler coordinates when bound sampler has unnormalized flag", () => {
  const createdPipelines = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createShaderModule: (d) => d,
    createBuffer: (d) => ({ d }),
    createTexture: (d) => ({ d, createView: () => ({}) }),
    createSampler: (d) => ({ d }),
    createBindGroupLayout: (d) => ({ d }),
    createPipelineLayout: (d) => ({ d }),
    createBindGroup: (d) => ({ d }),
    createRenderPipeline: (d) => {
      createdPipelines.push(d);
      return { d, getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setVertexBuffer: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`;
  const fsWgsl = `// WGSL
@group(0) @binding(0) var s0_: texture_2d<f32>;
@group(0) @binding(16) var smp_: sampler;
@fragment fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  return textureSample(s0_, smp_, pos.xy);
}
`;
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 248, height: 222, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 256, height: 256, format: 37, usage: 0x15 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 11, imageId: 10, format: 37, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 45, flags: 1, magFilter: 0, minFilter: 0, addressModeU: 2, addressModeV: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 0, bufferId: 11, bufferOffset: 45, flags: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 98, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 248, height: 222, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 98 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines.length, 2);
  assert.match(
    createdPipelines[1].fragment.module.code,
    /textureSample\(s0_, smp_, \(\(pos\.xy\) \/ vec2<f32>\(textureDimensions\(s0_\)\)\)\);/,
  );
});

test("normalizeUnnormalizedSamplersWgsl rewrites textureSampleBias and textureSampleGrad across dimensions and skips normalized samplers", () => {
  const src = `// WGSL
@group(0) @binding(0) var s1d: texture_1d<f32>;
@group(0) @binding(1) var s2d: texture_2d<f32>;
@group(0) @binding(2) var s3d: texture_3d<f32>;
@group(0) @binding(16) var smp: sampler;
@group(0) @binding(17) var smpNorm: sampler;
@fragment fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  let a = textureSampleBias(s1d, smp, pos.x, -0.5);
  let b = textureSampleBias(s2d, smp, pos.xy + vec2<f32>(1.0), 0.25);
  let c = textureSampleGrad(s2d, smp, pos.xy, dpdx(pos.xy), dpdy(pos.xy));
  let d = textureSampleGrad(s3d, smp, pos.xyz, vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 1.0, 0.0));
  let e = textureSampleBias(s2d, smpNorm, pos.xy, 0.0);
  return a + b + c + d + e;
}`;
  const out = normalizeUnnormalizedSamplersWgsl(src, new Set(["0:16"]));
  assert.match(out, /textureSampleBias\(s1d, smp, \(\(pos\.x\) \/ f32\(textureDimensions\(s1d\)\)\), -0\.5\)/);
  assert.match(out, /textureSampleBias\(s2d, smp, \(\(pos\.xy \+ vec2<f32>\(1\.0\)\) \/ vec2<f32>\(textureDimensions\(s2d\)\)\), 0\.25\)/);
  assert.match(out, /textureSampleGrad\(s2d, smp, \(\(pos\.xy\) \/ vec2<f32>\(textureDimensions\(s2d\)\)\), dpdx\(pos\.xy\), dpdy\(pos\.xy\)\)/);
  assert.match(out, /textureSampleGrad\(s3d, smp, \(\(pos\.xyz\) \/ vec3<f32>\(textureDimensions\(s3d\)\)\), vec3<f32>\(1\.0, 0\.0, 0\.0\), vec3<f32>\(0\.0, 1\.0, 0\.0\)\)/);
  assert.match(out, /textureSampleBias\(s2d, smpNorm, pos\.xy, 0\.0\)/);
});

test("VulkanWebGPUExecutor reuses remapped shader modules and pipeline variants across multi-pass unnormalized draws", () => {
  const createdPipelines = [];
  const createdShaderModules = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: () => ({ destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => {
      const mod = { code: desc.code };
      createdShaderModules.push(mod);
      return mod;
    },
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`;
  const fsWgsl = `// WGSL
@group(0) @binding(0) var s0_: texture_2d<f32>;
@group(0) @binding(16) var smp_: sampler;
@fragment fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  return textureSampleGrad(s0_, smp_, pos.xy, vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0));
}
`;
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 128, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 64, height: 64, format: 37, usage: 0x15 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 11, imageId: 10, format: 37, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 45, flags: 1, magFilter: 0, minFilter: 0, addressModeU: 2, addressModeV: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 0, bufferId: 11, bufferOffset: 45, flags: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 98, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 128, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 98 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 128, flags: 2, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 98 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdShaderModules.length, 3);
  assert.equal(createdPipelines.length, 2);
});

test("VulkanWebGPUExecutor falls back to loadOp=load blit on cross-format bgra8unorm/rgba8unorm VK_CMD_COPY_IMAGE and strips blend on integer target override", () => {
  const copyCalls = [];
  const blitPassDescs = [];
  const createdPipelines = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: () => ({ destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({ label: desc.format }), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copyCalls.push({ src, dst, size }),
      beginRenderPass: (desc) => {
        blitPassDescs.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const vsWgsl = `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`;
  const fsWgsl = `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`;
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 64, height: 64, format: 37, usage: 0x15 }, // rgba8unorm
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 11, width: 64, height: 64, format: 44, usage: 0x15 }, // bgra8unorm
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 12, width: 64, height: 64, format: 50, usage: 0x15 }, // bgra8unorm-srgb
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 13, width: 64, height: 64, format: 41, usage: 0x15 }, // rgba8uint
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 20, imageId: 13, format: 41, aspectMask: 1 },
    // Cross-base-format copy (rgba8unorm -> bgra8unorm) must blit with loadOp="load"
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 10, dstImageId: 11, srcX: 0, srcY: 0, dstX: 0, dstY: 0, width: 32, height: 32 },
    // Same-base-format copy (bgra8unorm -> bgra8unorm-srgb) uses copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 11, dstImageId: 12, srcX: 0, srcY: 0, dstX: 0, dstY: 0, width: 32, height: 32 },
    // Graphics pipeline with blend overridden onto rgba8uint offscreen target strips blend
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 70,
      vsModuleId: 1,
      fsModuleId: 2,
      blendEnable: 1,
      srcColorBlendFactor: 6,
      dstColorBlendFactor: 7,
      colorBlendOp: 0,
      srcAlphaBlendFactor: 1,
      dstAlphaBlendFactor: 0,
      alphaBlendOp: 0,
      colorWriteMask: 0xf,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 13, width: 64, height: 64, flags: 1, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 70 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(copyCalls.length, 1);
  assert.equal(blitPassDescs.some((d) => d.colorAttachments?.[0]?.loadOp === "load"), true);
  const intPipeline = createdPipelines.find((p) => p.fragment?.targets?.[0]?.format === "rgba8uint");
  assert.ok(intPipeline);
  assert.equal(intPipeline.fragment.targets[0].blend, undefined);
});

test("VulkanWebGPUExecutor forwards VK_CREATE_SAMPLER mipmapFilter and hardens VK_CMD_BLIT_IMAGE flip/scale UVs", () => {
  const samplerDescs = [];
  const blitViewports = [];
  const blitShaders = [];
  const copyCalls = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: () => ({ destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => {
      samplerDescs.push(desc);
      return desc;
    },
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => {
      blitShaders.push(desc.code);
      return { code: desc.code };
    },
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copyCalls.push({ src, dst, size }),
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: (x, y, w, h) => blitViewports.push({ x, y, w, h }),
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 0, minFilter: 0, mipmapMode: 0, addressModeU: 0, addressModeV: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 128, height: 128, format: 37, usage: 0x15 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 11, width: 64, height: 64, format: 37, usage: 0x15 },
    // Flipped Y + sub-rect scale blit (src [0,128]->[64,0] into dst [0,0]->[64,64])
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: 10,
      dstImageId: 11,
      srcX0: 0,
      srcY0: 128,
      srcX1: 64,
      srcY1: 0,
      dstX0: 0,
      dstY0: 0,
      dstX1: 64,
      dstY1: 64,
      flags: 1,
    },
    // Degenerate zero-area blit must be ignored (no copy or blit)
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: 10,
      dstImageId: 11,
      srcX0: 10,
      srcY0: 10,
      srcX1: 10,
      srcY1: 20,
      dstX0: 0,
      dstY0: 0,
      dstX1: 10,
      dstY1: 10,
      flags: 0,
    },
  ]);

  assert.equal(samplerDescs[0].mipmapFilter, "nearest");
  assert.equal(samplerDescs[1].mipmapFilter, "linear");
  assert.equal(copyCalls.length, 0);
  assert.deepEqual(blitViewports, [{ x: 0, y: 0, w: 64, h: 64 }]);
  assert.equal(blitShaders.length, 1);
  // Flip-Y sub-rect: u0=0.0, u1=0.5 (u2x=1.0), v0=1.0, v1=0.0 (v2y=2.0)
  assert.match(blitShaders[0], /vec2<f32>\(0\.000000, 0\.000000\), vec2<f32>\(1\.000000, 0\.000000\), vec2<f32>\(0\.000000, 2\.000000\)/);
});

test("VulkanWebGPUExecutor forwards uint16/uint32 VK_CMD_BIND_INDEX_BUFFER + VK_CMD_DRAW_INDEXED offsets and clamps VK_CREATE_IMAGE_VIEW_EXT array/mip/3D views", () => {
  const indexBinds = [];
  const indexedDraws = [];
  const createdViews = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: (viewDesc) => {
        createdViews.push({ texFmt: desc.format, texDim: desc.dimension, viewDesc });
        return { viewDesc };
      },
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: (buf, fmt, offset) => indexBinds.push({ buf, fmt, offset }),
        drawIndexed: (indexCount, instanceCount, firstIndex, vertexOffset, firstInstance) =>
          indexedDraws.push({ indexCount, instanceCount, firstIndex, vertexOffset, firstInstance }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`;
  const fsWgsl = `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`;
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 5, size: 256, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    // 2D array texture with 4 mips and 6 layers
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 30, width: 64, height: 64, depthOrLayers: 6, mipLevels: 4, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    // View with VK_REMAINING_MIP_LEVELS / VK_REMAINING_ARRAY_LAYERS + clamped out-of-range check
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 31, imageId: 30, vkFormat: 37, aspectMask: 1, viewType: 5, baseMipLevel: 1, levelCount: 0xffffffff, baseArrayLayer: 2, layerCount: 10 },
    // 3D texture view must omit baseArrayLayer / arrayLayerCount
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 32, width: 16, height: 16, depthOrLayers: 8, mipLevels: 2, imageType: 2, vkFormat: 37, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 33, imageId: 32, vkFormat: 37, aspectMask: 1, viewType: 2, baseMipLevel: 0, levelCount: 2, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // uint16 index buffer with non-zero firstIndex & negative vertexOffset
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 5, indexType: 0, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 2, firstIndex: 3, vertexOffset: -4, firstInstance: 1 },
    // uint32 index buffer
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 5, indexType: 1, offsetBytes: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 12, instanceCount: 1, firstIndex: 6, vertexOffset: 8, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(indexBinds.length, 2);
  assert.equal(indexBinds[0].fmt, "uint16");
  assert.equal(indexBinds[0].offset, 16);
  assert.equal(indexBinds[1].fmt, "uint32");
  assert.equal(indexBinds[1].offset, 64);

  assert.deepEqual(indexedDraws, [
    { indexCount: 6, instanceCount: 2, firstIndex: 3, vertexOffset: -4, firstInstance: 1 },
    { indexCount: 12, instanceCount: 1, firstIndex: 6, vertexOffset: 8, firstInstance: 0 },
  ]);

  const arrView = createdViews.find((v) => v.viewDesc?.dimension === "2d-array");
  assert.ok(arrView);
  assert.equal(arrView.viewDesc.aspect, "all"); // aspectMask=2 on color texture normalized to "all"
  assert.equal(arrView.viewDesc.baseMipLevel, 1);
  assert.equal(arrView.viewDesc.mipLevelCount, undefined);
  assert.equal(arrView.viewDesc.baseArrayLayer, 2);
  assert.equal(arrView.viewDesc.arrayLayerCount, 4); // clamped from 10 to 6 - 2

  const view3d = createdViews.find((v) => v.viewDesc?.dimension === "3d");
  assert.ok(view3d);
  assert.equal(view3d.viewDesc.baseArrayLayer, undefined);
  assert.equal(view3d.viewDesc.arrayLayerCount, undefined);
  assert.equal(view3d.viewDesc.mipLevelCount, 2);
});

test("VulkanWebGPUExecutor handles D3D11 R32G32B32/A32_SFLOAT vertex layout, VK_WHOLE_SIZE uniform buffers, and WGSL location filtering", () => {
  const createdPipelines = [];
  const createdBindGroups = [];
  const vertexBinds = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        setVertexBuffer: (slot, buf, off) => vertexBinds.push({ slot, buf, off }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  // WGSL only consumes @location(0) vec3 and @location(1) vec4; location(2) in layout must be filtered out
  const vsWgsl = `// WGSL
struct VsIn {
  @location(0) pos: vec3<f32>,
  @location(1) col: vec4<f32>,
};
@group(0) @binding(0) var<uniform> ubo: vec4<f32>;
@vertex fn main(in: VsIn) -> @builtin(position) vec4<f32> {
  return vec4<f32>(in.pos, 1.0) + in.col + ubo;
}
`;
  const fsWgsl = `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`;
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 128, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, size: 1024, usage: 0x20 }, // VB
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, size: 256, usage: 0x40 }, // UBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode(vsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode(fsWgsl) },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
      pipelineId: 50,
      bindings: [{ binding: 0, stride: 28, inputRate: 0 }],
      attributes: [
        { location: 0, binding: 0, vkFormat: 106, offset: 0 }, // R32G32B32_SFLOAT
        { location: 1, binding: 0, vkFormat: 109, offset: 12 }, // R32G32B32A32_SFLOAT
        { location: 2, binding: 0, vkFormat: 64, offset: 28 }, // unused location filtered out
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 50, vsModuleId: 1, fsModuleId: 2 },
    // Bind UBO with VK_WHOLE_SIZE (0xffffffff) at offset 64 -> must omit size instead of passing 4294967295
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 0, bufferId: 2, bufferOffset: 64, range: 0xffffffff, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 128, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 50 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 32 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(vkVertexFormatToWebGpu(64), "unorm10-10-10-2");
  assert.equal(vkVertexFormatToWebGpu(106), "float32x3");
  assert.equal(vkVertexFormatToWebGpu(109), "float32x4");

  assert.equal(createdPipelines.length, 1);
  assert.deepEqual(createdPipelines[0].vertex.buffers, [
    {
      arrayStride: 28,
      stepMode: "vertex",
      attributes: [
        { shaderLocation: 0, format: "float32x3", offset: 0 },
        { shaderLocation: 1, format: "float32x4", offset: 12 },
      ],
    },
  ]);

  assert.equal(createdBindGroups.length, 1);
  assert.deepEqual(createdBindGroups[0].entries, [
    { binding: 0, resource: { buffer: createdBindGroups[0].entries[0].resource.buffer, offset: 64 } },
  ]);
  assert.equal(createdBindGroups[0].entries[0].resource.size, undefined);
  assert.equal(vertexBinds.length, 1);
  assert.equal(vertexBinds[0].off, 32);
});

test("VulkanWebGPUExecutor clamps VK_CMD_CLEAR_ATTACHMENTS depth/aspectMask=0 and VK_CMD_COPY_BUFFER_TO_IMAGE mip/layer bounds", () => {
  const passDescs = [];
  const copyBufCalls = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => copyBufCalls.push({ src, dst, size }),
      beginRenderPass: (desc) => {
        passDescs.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, size: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, width: 64, height: 64, depthOrLayers: 2, mipLevels: 3, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    // Out-of-bounds mipLevel (9 -> 2) and arrayLayer (5 -> 1) and oversized copy (64 -> 16 at mip 2)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, bufferOffset: 0, width: 64, height: 64, bytesPerRow: 256, mipLevel: 9, arrayLayer: 5, flags: 0 },
    // Zero-size copy must be ignored
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, bufferOffset: 0, width: 0, height: 16, bytesPerRow: 0, mipLevel: 0, arrayLayer: 0, flags: 0 },
    // aspectMask=0 clear outside pass must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 0, colorAttachment: 0, r: 1, g: 0, b: 0, a: 1, depth: 0.5 },
    // Outside-pass depth clear with out-of-range depth (2.5 -> 1.0) + color clear
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 3, colorAttachment: 0, r: 0.25, g: 0.5, b: 0.75, a: 1.0, depth: 2.5 },
  ]);

  assert.equal(copyBufCalls.length, 1);
  assert.equal(copyBufCalls[0].dst.mipLevel, 2);
  assert.equal(copyBufCalls[0].dst.origin.z, 1);
  assert.deepEqual(copyBufCalls[0].size, [16, 16, 1]);

  assert.equal(passDescs.length, 1);
  assert.equal(passDescs[0].depthStencilAttachment.depthClearValue, 1.0);
  assert.deepEqual(ex.getStats().lastClearColor, { r: 0.25, g: 0.5, b: 0.75, a: 1.0 });
});

test("VulkanWebGPUExecutor caches GPUShaderModule and renderPipeline across identical shader hashes with new moduleIds", () => {
  let nagaCalls = 0;
  let shaderModuleCreates = 0;
  let pipelineCreates = 0;
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => {
      shaderModuleCreates++;
      return { code: desc.code };
    },
    createRenderPipeline: (desc) => {
      pipelineCreates++;
      return { ...desc, getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({ beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }), finish: () => ({}) }),
  };

  // Valid minimal SPIR-V header (magic + version + generator + bound + schema + 2 words)
  const spvWords = new Uint32Array([0x07230203, 0x00010000, 0, 1, 0, 0x00030011, 1]);
  const spvBytes = new Uint8Array(spvWords.buffer);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    nagaCompile: () => {
      nagaCalls++;
      return `@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }`;
    },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: spvBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    // Recreate same SPIR-V/WGSL under new moduleIds (11, 12) and new pipelineId (20)
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 11, code: spvBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 12, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 20, vsModuleId: 11, fsModuleId: 12 },
  ]);

  assert.equal(nagaCalls, 1);
  assert.equal(shaderModuleCreates, 2);
  assert.equal(pipelineCreates, 1);
  const stats = ex.getStats();
  assert.equal(stats.shaderModuleCacheHits, 2);
  assert.equal(stats.pipelineCacheHits, 1);
});

test("VulkanWebGPUExecutor avoids redundant createBindGroup across unchanged VK_CREATE_BIND_GROUP updates and shared GPUBindGroupLayout pipelines", () => {
  let createBindGroupCalls = 0;
  const sharedBgl = { label: "shared-bgl" };
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => sharedBgl,
    createBindGroup: (desc) => {
      createBindGroupCalls++;
      return { ...desc };
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => sharedBgl }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@group(0) @binding(0) var<uniform> ubo: vec4<f32>;\n@vertex fn main() -> @builtin(position) vec4<f32> { return ubo; }\n`);
  const fs1Wgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\n`);
  const fs2Wgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(0.0, 1.0, 0.0, 1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, size: 256, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fs1Wgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 3, code: fs2Wgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 11, vsModuleId: 1, fsModuleId: 3 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 0, bufferId: 1, bufferOffset: 0, range: 64, flags: 0 },
    // Frame 1: pipeline 10 with group 7
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Unchanged VK_CREATE_BIND_GROUP update on group 7 must not invalidate cached gpuBindGroup
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 0, bufferId: 1, bufferOffset: 0, range: 64, flags: 0 },
    // Frame 2: pipeline 11 (different pipeline, same sharedBgl) with group 7 -> must hit bindGroupCache
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 11 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createBindGroupCalls, 1);
  assert.ok(ex.getStats().bindGroupCacheHits >= 1);
});

test("VulkanWebGPUExecutor handles MSAA/cross-format VK_CMD_RESOLVE_IMAGE, negative-height viewport, scissor clamping, and color-only pass depth stripping", () => {
  const resolvePasses = [];
  const viewports = [];
  const scissors = [];
  const createdPipelines = [];
  const copyCalls = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: (vd) => ({ tex: desc, vd }), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (s, d, sz) => copyCalls.push({ s, d, sz }),
      beginRenderPass: (desc) => {
        resolvePasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: (x, y, w, h, minD, maxD) => viewports.push({ x, y, w, h, minD, maxD }),
          setScissorRect: (x, y, w, h) => scissors.push({ x, y, w, h }),
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({ label: "sc" }) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 128, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, samples: 4, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 128, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, samples: 1, flags: 0 },
    // MSAA resolve directly to swapchain (swapchainId=1) with out-of-range mip/layer clamped to 0
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 10, dstImageId: 1, width: 128, height: 64, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 3, srcLayer: 2, dstMip: 0, dstLayer: 0 },
    // Cross-format non-MSAA resolve (rgba8unorm -> bgra8unorm swapchain) must blit instead of copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 11, dstImageId: 1, width: 64, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },
    // Zero-area resolve must be ignored
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 11, dstImageId: 1, width: 0, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },
    // Color-only pass + depthTestEnable=0 + negative-height viewport + out-of-bounds scissor
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 3, value0: 0, value1: 0 }, // depthTestEnable = false
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 64, width: 128, height: -64, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: -10, y: 10, width: 500, height: 200 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(copyCalls.length, 0);
  // resolvePasses[0] is MSAA resolve, [1] is cross-format blit, [2] is color render pass
  assert.ok(resolvePasses[0].colorAttachments[0].resolveTarget);
  assert.equal(resolvePasses[0].colorAttachments[0].view.vd.baseMipLevel, 0);
  assert.equal(resolvePasses[0].colorAttachments[0].view.vd.baseArrayLayer, 0);
  assert.deepEqual(viewports[1], { x: 0, y: 0, w: 128, h: 64, minD: 0, maxD: 1 });
  assert.deepEqual(scissors[1], { x: 0, y: 10, w: 128, h: 54 });
  const colorPassPipe = createdPipelines[createdPipelines.length - 1];
  assert.deepEqual(colorPassPipe.depthStencil, {
    format: "depth24plus",
    depthWriteEnabled: false,
    depthCompare: "always",
  });
});

test("VulkanWebGPUExecutor guards zero/unpipelined VK_CMD_DISPATCH, aligns VK_CMD_COPY_BUFFER, and clamps VK_CMD_COPY_IMAGE_TO_BUFFER", () => {
  const dispatches = [];
  const copyBufCalls = [];
  const copyTexToBufCalls = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createComputePipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => {},
        dispatchWorkgroups: (x, y, z) => dispatches.push({ x, y, z }),
        end: () => {},
      }),
      copyBufferToBuffer: (s, so, d, doff, sz) => copyBufCalls.push({ s, so, d, doff, sz }),
      copyTextureToBuffer: (src, dst, sz) => copyTexToBufCalls.push({ src, dst, sz }),
      finish: () => ({}),
    }),
  };

  const csWgsl = new TextEncoder().encode(`// WGSL\n@compute @workgroup_size(1) fn main() {}\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 2, mipLevels: 3, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    // Dispatch before pipeline bound must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 4, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 30, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 30 },
    // Zero-group dispatch must be skipped; valid dispatch runs
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 0, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 2, groupY: 3, groupZ: 1 },
    // Unaligned VK_CMD_COPY_BUFFER size=6 -> rounded up to 8
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 0, dstOffset: 4, sizeBytes: 6 },
    // Unaligned row readback (rawBpr=10, 2 rows) -> 4-byte aligned dstOff & size in copyBufferToBuffer
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 2, dstOffset: 0, width: 16, height: 2, bytesPerRow: 10, mipLevel: 5, arrayLayer: 4 },
  ]);

  assert.deepEqual(dispatches, [{ x: 2, y: 3, z: 1 }]);
  assert.equal(copyTexToBufCalls.length, 1);
  assert.equal(copyTexToBufCalls[0].src.mipLevel, 2); // clamped from 5
  assert.equal(copyTexToBufCalls[0].src.origin.z, 1); // clamped from 4
  assert.deepEqual(copyTexToBufCalls[0].sz, [4, 2, 1]); // mip 2 width = 16 >> 2 = 4

  // copyBufCalls[0] is VK_CMD_COPY_BUFFER (sz=8), [1..2] are 2 rows of readback
  assert.equal(copyBufCalls.length, 3);
  assert.equal(copyBufCalls[0].sz, 8);
  assert.equal(copyBufCalls[1].doff % 4, 0);
  assert.equal(copyBufCalls[1].sz % 4, 0);
  assert.equal(copyBufCalls[2].doff % 4, 0);
  assert.equal(copyBufCalls[2].sz % 4, 0);
});

test("VulkanWebGPUExecutor replays pre-pass blendConstants/stencilReference and hardens drawIndirect/drawIndexedIndirect", () => {
  const blendConsts = [];
  const stencilRefs = [];
  const indirectDraws = [];
  const indexedIndirectDraws = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setIndexBuffer: () => {},
        setBlendConstant: (c) => blendConsts.push(c),
        setStencilReference: (r) => stencilRefs.push(r),
        drawIndirect: (buf, off) => indirectDraws.push({ buf, off }),
        drawIndexedIndirect: (buf, off) => indexedIndirectDraws.push({ buf, off }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x100 }, // indirect
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x40 }, // index
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    // Pre-pass blend constants (with NaN -> 0) and stencil reference must be replayed on BEGIN_RENDER_PASS
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: 0.25, g: Number.NaN, b: 0.5, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, reference: 0x5a },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // drawCount=0 and unbound-index drawIndexedIndirect must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 1, offset: 0, drawCount: 0, stride: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 1, offset: 0, drawCount: 1, stride: 20 },
    // Valid drawIndirect (count=2, stride=20, offset=4 -> 4, 24)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 1, offset: 4, drawCount: 2, stride: 20 },
    // Bind index buffer then drawIndexedIndirect (count=2, stride=24, offset=8 -> 8, 32)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 1, offset: 8, drawCount: 2, stride: 24 },
    // CLEAR_ATTACHMENTS must preserve blendConsts & stencilReference across pass reopen
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: 0, r: 0, g: 0, b: 0, a: 1, depth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(blendConsts, [
    { r: 0.25, g: 0, b: 0.5, a: 1.0 },
    { r: 0.25, g: 0, b: 0.5, a: 1.0 },
  ]);
  assert.deepEqual(stencilRefs, [0x5a, 0x5a]);
  assert.deepEqual(indirectDraws.map((d) => d.off), [4, 24]);
  assert.deepEqual(indexedIndirectDraws.map((d) => d.off), [8, 32]);
});

test("VulkanWebGPUExecutor unflipVertexPositionY handles nested SV_Position structs and normalizeUnnormalizedSamplersWgsl handles 2d_array/depth_2d", () => {
  const vsNested = `// WGSL
struct VsOut { @builtin(position) pos: vec4<f32> };
@vertex fn main(@location(0) p: vec3<f32>) -> VsOut {
  var out: VsOut;
  out.pos = vec4<f32>(p, 1.0);
  out.pos.y = -(p.y * 2.0);
  return out;
}`;
  const unflipped = unflipVertexPositionY(vsNested);
  assert.ok(unflipped);
  assert.match(unflipped, /out\.pos\.y = \(p\.y \* 2\.0\);/);

  const fsArr = `// WGSL
@group(0) @binding(0) var arrTex: texture_2d_array<f32>;
@group(0) @binding(1) var depTex: texture_depth_2d;
@group(0) @binding(16) var smp: sampler;
@fragment fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  let c = textureSample(arrTex, smp, pos.xy, 0);
  let d = textureSampleLevel(depTex, smp, pos.xy, 0);
  return c + vec4<f32>(d);
}`;
  const norm = normalizeUnnormalizedSamplersWgsl(fsArr, new Set(["0:16"]));
  assert.ok(norm);
  assert.match(norm, /textureSample\(arrTex, smp, \(\(pos\.xy\) \/ vec2<f32>\(textureDimensions\(arrTex\)\)\), 0\)/);
  assert.match(norm, /textureSampleLevel\(depTex, smp, \(\(pos\.xy\) \/ vec2<f32>\(textureDimensions\(depTex\)\)\), 0\)/);
});

test("VulkanWebGPUExecutor pads comparison samplers, 4B-aligns storage buffer size, and aligns vertex/index offsets", () => {
  const createdSamplers = [];
  const createdBindGroups = [];
  const vertexBinds = [];
  const indexBinds = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => {
      const s = { ...desc };
      createdSamplers.push(s);
      return s;
    },
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        setVertexBuffer: (slot, _buf, off) => vertexBinds.push({ slot, off }),
        setIndexBuffer: (_buf, fmt, off) => indexBinds.push({ fmt, off }),
        drawIndexed: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL
@group(0) @binding(0) var<storage, read> ssbo: array<u32>;
@group(0) @binding(1) var depTex: texture_depth_2d;
@group(0) @binding(17) var cmpSmp: sampler_comparison;
@fragment fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  let d = textureSampleCompare(depTex, cmpSmp, pos.xy, 0.5);
  return vec4<f32>(f32(ssbo[0]) * d);
}
`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x80 }, // vertex
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x40 }, // index
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 256, usage: 0x20 }, // storage
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    // Only bind storage buffer with unaligned range 66 -> clamped/aligned to 64; depTex & cmpSmp omitted -> padded
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 5, layoutId: 1, binding: 0, bufferId: 3, bufferOffset: 0, range: 66, flags: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 5, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 33 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 1, offsetBytes: 18 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdSamplers.some((s) => s.compare === "less"), true);
  assert.equal(createdBindGroups.length, 1);
  const ssboEntry = createdBindGroups[0].entries.find((e) => e.binding === 0);
  assert.equal(ssboEntry.resource.size, 64);
  const cmpEntry = createdBindGroups[0].entries.find((e) => e.binding === 17);
  assert.equal(cmpEntry.resource.compare, "less");
  assert.deepEqual(vertexBinds, [{ slot: 0, off: 32 }]);
  assert.deepEqual(indexBinds, [{ fmt: "uint32", off: 16 }]);
});

test("VulkanWebGPUExecutor tracks sRGB view format on offscreen render passes, adds BC viewFormats, and skips blit on depth targets", () => {
  const createdTextures = [];
  const createdPipelines = [];
  const copyCalls = [];
  const blitPassDescs = [];
  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      const t = { ...desc, createView: (vd) => ({ desc, vd }), destroy: () => {} };
      createdTextures.push(desc);
      return t;
    },
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (s, d, sz) => copyCalls.push({ s, d, sz }),
      beginRenderPass: (desc) => {
        blitPassDescs.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // BC1 texture must receive bc1-rgba-unorm-srgb in viewFormats
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 131, usage: 0x04, flags: 0 },
    // bgra8unorm texture with bgra8unorm-srgb render-target view (viewId=20)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 20, imageId: 11, vkFormat: 50, aspectMask: 1, viewType: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    // Two depth32float textures: scaled blit must NOT call blitTextureToTarget (colorAttachments)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 13, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 12, dstImageId: 13, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 32, dstY1: 32, flags: 0 },
    // Render pass targeting viewId=20 (bgra8unorm-srgb) overrides pipeline target format
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 20, width: 64, height: 64, flags: 1, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  const bc1Tex = createdTextures.find((t) => t.format === "bc1-rgba-unorm");
  assert.ok(bc1Tex);
  assert.deepEqual(bc1Tex.viewFormats, ["bc1-rgba-unorm-srgb"]);
  // Depth blit must not create a color-attachment blit render pass
  assert.equal(blitPassDescs.length, 1); // only the draw render pass, no color blit pass
  assert.equal(copyCalls.length, 1); // depth32float fell back to copyTextureToTexture
  assert.equal(createdPipelines.some((p) => p.fragment?.targets?.[0]?.format === "bgra8unorm-srgb"), true);
});

test("VulkanWebGPUExecutor sets stripIndexFormat on dynamic triangle-strip, clips negative-origin scissor, and 4B-aligns dynamic stride", () => {
  const createdPipelines = [];
  const scissors = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { ...desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: (x, y, w, h) => scissors.push({ x, y, w, h }),
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        drawIndexed: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, attribMask: 1, vertexStride: 12 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 64, flags: 0, loadOp: 0 },
    // Negative-origin scissor (-10, 5, 30, 20) -> clipped to (0, 5, 20, 20)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: -10, y: 5, width: 30, height: 20 },
    // Dynamic triangle-strip (value0=4) + dynamic vertex stride (18 -> 16) + uint16 index buffer
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 2, value0: 4, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 7, value0: 0, value1: 18 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 4, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(scissors[0], { x: 0, y: 5, w: 20, h: 20 });
  const stripPipe = createdPipelines[createdPipelines.length - 1];
  assert.equal(stripPipe.primitive.topology, "triangle-strip");
  assert.equal(stripPipe.primitive.stripIndexFormat, "uint16");
  assert.equal(stripPipe.vertex.buffers[0].arrayStride, 16);
});

test("VulkanWebGPUExecutor clamps VK_REMAINING_* in VK_CMD_CLEAR_COLOR_IMAGE, clamps depth in VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, and skips depth VK_CMD_RESOLVE_IMAGE", () => {
  const clearPasses = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: (vd) => ({ desc, vd }), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        clearPasses.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 2, mipLevels: 2, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, samples: 4, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, samples: 1, flags: 0 },
    // Unknown imageId=999 must be ignored (no swapchain clear)
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 999, r: 1, g: 0, b: 0, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    // VK_REMAINING_MIP_LEVELS / VK_REMAINING_ARRAY_LAYERS on 2-mip x 2-layer image -> exactly 4 passes (not infinite loop!)
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 0, g: 1, b: 0, a: 1, baseMipLevel: 0, levelCount: 0xffffffff, baseArrayLayer: 0, layerCount: 0xffffffff },
    // Depth clear with out-of-range depth (-0.5 -> 0.0)
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 12, depth: -0.5, stencil: 0, baseMipLevel: 0, baseArrayLayer: 0 },
    // Depth MSAA resolve must be skipped cleanly
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 11, dstImageId: 12, width: 32, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },
  ]);

  assert.equal(clearPasses.length, 5); // 4 color clear passes + 1 depth clear pass
  assert.equal(clearPasses[4].depthStencilAttachment.depthClearValue, 0.0);
});

test("VulkanWebGPUExecutor enforces copyBufferToImage/copyImageToBuffer row-length/offset alignment and copyBuffer bounds", () => {
  const bufToTex = [];
  const texToBuf = [];
  const bufToBuf = [];
  const writeTex = [];
  const mockDev = {
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => writeTex.push({ dst, data, layout, size }),
      submit: () => {},
    },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => bufToTex.push({ src, dst, size }),
      copyTextureToBuffer: (src, dst, size) => texToBuf.push({ src, dst, size }),
      copyBufferToBuffer: (s, so, d, doff, sz) => bufToBuf.push({ s, so, d, doff, sz }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 4, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    // Zero-extent VK_UPLOAD_IMAGE_STAGING must be skipped
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 10, width: 0, height: 4, bytesPerRow: 0, mipLevel: 0, arrayLayer: 0, data: new Uint8Array([1, 2, 3, 4]) },
    // Unaligned bufferOffset (6 -> 4) & undersized bytesPerRow (8 -> min 16*4=64 -> repacked to 256) + custom rowsPerImage=32
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 2, imageId: 10, bufferOffset: 6, bytesPerRow: 8, rowsPerImage: 32, width: 16, height: 8, mipLevel: 0, arrayLayer: 0, flags: 0 },
    // Aligned 256B row (64*4=256) with unaligned bufferOffset (6 -> 4) uses direct copyBufferToTexture
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 2, imageId: 11, bufferOffset: 6, bytesPerRow: 256, rowsPerImage: 4, width: 64, height: 4, mipLevel: 0, arrayLayer: 0, flags: 0 },
    // copyImageToBuffer with undersized bytesPerRow (12 -> min 16*4=64 -> aligned 256) + custom rowsPerImage=24
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 2, dstOffset: 0, width: 16, height: 4, bytesPerRow: 12, rowsPerImage: 24, mipLevel: 0, arrayLayer: 0 },
    // copyBuffer size=14 at srcOffset=8 on 16B buffer -> clamped to 16 - 8 = 8 (not 16)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 8, dstOffset: 0, sizeBytes: 14 },
  ]);

  assert.equal(writeTex.length, 0);
  assert.equal(bufToTex.length, 2);
  // First copy (rawBpr=64) repacks 8 rows via copyBufferToBuffer into uploadScratch starting at aligned so=4
  const repackRows = bufToBuf.filter((c) => c.d?.usage === 0x0c && c.sz === 64);
  assert.equal(repackRows.length, 8);
  assert.equal(repackRows[0].so, 4);
  assert.equal(repackRows[0].doff, 0);
  assert.equal(bufToTex[0].src.offset, 0);
  assert.equal(bufToTex[0].src.bytesPerRow, 256);
  assert.equal(bufToTex[0].src.rowsPerImage, 32);
  // Second copy (rawBpr=256) keeps direct aligned offset=4
  assert.equal(bufToTex[1].src.offset, 4);
  assert.equal(bufToTex[1].src.bytesPerRow, 256);
  assert.equal(bufToTex[1].src.rowsPerImage, 4);

  assert.equal(texToBuf.length, 1);
  assert.equal(texToBuf[0].dst.bytesPerRow, 256);
  assert.equal(texToBuf[0].dst.rowsPerImage, 24);

  const cpy = bufToBuf.find((c) => c.so === 8);
  assert.ok(cpy);
  assert.equal(cpy.sz, 8);
});

test("VulkanWebGPUExecutor clamps offscreen renderArea, matches depth size to offscreen target, and populates stencilLoadOp/StoreOp on depth-stencil MRT", () => {
  const createdTextures = [];
  const passDescs = [];
  const viewports = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, createView: () => ({ tex: desc }), destroy: () => {} };
    },
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        passDescs.push(desc);
        return {
          setPipeline: () => {},
          setViewport: (x, y, w, h) => viewports.push({ x, y, w, h }),
          setScissorRect: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 96, height: 48, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 96, height: 48, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x15, flags: 0 }, // depth24plus-stencil8
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    // Offscreen pass with oversized cmd.width/height (512x512) -> clamped to 96x48, depth texture created at 96x48
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 10, width: 512, height: 512, flags: 1, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 512, height: 512, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // MRT pass with depth24plus-stencil8 attachment (imageId=11) must populate stencilLoadOp/stencilStoreOp
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [10], depthImageId: 11, width: 96, height: 48, flags: 2, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  const depthTex = createdTextures.find((t) => t.format === "depth24plus");
  assert.ok(depthTex);
  assert.deepEqual(depthTex.size, [96, 48, 1]);
  assert.deepEqual(viewports[0], { x: 0, y: 0, w: 96, h: 48 });

  assert.equal(passDescs.length, 2);
  assert.equal(passDescs[1].depthStencilAttachment.stencilLoadOp, "clear");
  assert.equal(passDescs[1].depthStencilAttachment.stencilStoreOp, "store");
});

test("VulkanWebGPUExecutor skips zero-count draw/drawIndexed/dispatch and clamps indirect drawCount & unaligned offsets", () => {
  const draws = [];
  const indexedDraws = [];
  const indirectDraws = [];
  const indexedIndirectDraws = [];
  const dispatches = [];
  const indirectDispatches = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createComputePipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setIndexBuffer: () => {},
        draw: (v, i) => draws.push({ v, i }),
        drawIndexed: (idx, i) => indexedDraws.push({ idx, i }),
        drawIndirect: (_b, off) => indirectDraws.push(off),
        drawIndexedIndirect: (_b, off) => indexedIndirectDraws.push(off),
        end: () => {},
      }),
      beginComputePass: () => ({
        setPipeline: () => {},
        dispatchWorkgroups: (x, y, z) => dispatches.push({ x, y, z }),
        dispatchWorkgroupsIndirect: (_b, off) => indirectDispatches.push(off),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const csWgsl = new TextEncoder().encode(`// WGSL\n@compute @workgroup_size(1) fn main() {}\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 40, usage: 0x100 }, // fits 2x16B indirect or 2x20B indexed indirect
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x40 }, // index buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 3, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 20, csModuleId: 3 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // Zero-count draws must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 0, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 0, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // drawIndexed without bound index buffer and zero-count must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 0, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    // Oversized drawCount=5 on 40B indirect buffer (offset=6 -> 4) -> clamped to 2 draws (offsets 4, 20)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 1, offset: 6, drawCount: 5, stride: 16 },
    // Oversized drawCount=5 on 40B indexed indirect buffer (offset=0) -> clamped to 2 draws (offsets 0, 20)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 1, offset: 0, drawCount: 5, stride: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Unpipelined dispatch skipped; zero-group dispatch skipped; indirect dispatch offset aligned (10 -> 8)
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 0, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 2, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 1, offset: 10 },
  ]);

  assert.deepEqual(draws, [{ v: 3, i: 1 }]);
  assert.deepEqual(indexedDraws, [{ idx: 6, i: 1 }]);
  assert.deepEqual(indirectDraws, [4, 20]);
  assert.deepEqual(indexedIndirectDraws, [0, 20]);
  assert.deepEqual(dispatches, [{ x: 2, y: 1, z: 1 }]);
  assert.deepEqual(indirectDispatches, [8]);
});

test("VulkanWebGPUExecutor clamps sampler maxAnisotropy, pads missing samplers in fallback bindGroups, and 4B-aligns dynamicOffset", () => {
  const samplerDescs = [];
  const createdBindGroups = [];
  const boundDynOffsets = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => {
      const s = { ...desc };
      samplerDescs.push(s);
      return s;
    },
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: (_idx, _bg, dyn) => {
          if (dyn) boundDynOffsets.push(dyn[0]);
        },
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  // Fallback pipeline without WGSL binding info (no @group in vs/fs)
  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // All-linear with maxAnisotropy=32 -> clamped to 16
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, maxAnisotropy: 32, addressModeU: 0, addressModeV: 0 },
    // Nearest filter with maxAnisotropy=8 -> maxAnisotropy omitted
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 0, minFilter: 1, mipmapMode: 1, maxAnisotropy: 8, addressModeU: 0, addressModeV: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    // Bind group referencing uncreated samplerId=999 -> must pad with dummy sampler
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 7, layoutId: 1, binding: 1, bufferId: 0, bufferOffset: 999, flags: 8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // Dynamic offset 67 -> 4B-aligned to 64
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 7, flags: 2, dynamicOffset: 67 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(samplerDescs[0].maxAnisotropy, 16);
  assert.equal(samplerDescs[1].maxAnisotropy, undefined);
  assert.equal(createdBindGroups.length, 1);
  assert.equal(createdBindGroups[0].entries.length, 1);
  assert.equal(createdBindGroups[0].entries[0].binding, 1);
  assert.deepEqual(boundDynOffsets, [64]);
});

test("VulkanWebGPUExecutor isolates renderPipelineCache by blend/cull/frontFace/depth and recovers from pipeline creation errors", () => {
  let gfxCreateCount = 0;
  let throwNextPipeline = false;
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      if (!desc.vertex?.module) throw new Error("missing vertex module");
      if (throwNextPipeline) {
        throwNextPipeline = false;
        throw new Error("mock gfx pipeline fail");
      }
      gfxCreateCount++;
      return { ...desc, id: gfxCreateCount, getBindGroupLayout: () => ({}) };
    },
    createComputePipeline: () => {
      throw new Error("mock compute pipeline fail");
    },
    createCommandEncoder: () => ({ beginRenderPass: () => ({ end: () => {} }), finish: () => ({}) }),
  };

  const vsWgsl = new TextEncoder().encode(`// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`);
  const fsWgsl = new TextEncoder().encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`);
  const csWgsl = new TextEncoder().encode(`// WGSL\n@compute @workgroup_size(1) fn main() {}\n`);
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 3, code: csWgsl },
    // Missing shader moduleId=999 on graphics & compute must not throw
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 999, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 2, csModuleId: 999 },
    // Throwing createComputePipeline must not abort the batch
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 3, csModuleId: 3 },
    // Distinct blend/cull/frontFace/depth pipelines must NOT collide in renderPipelineCache
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, flags: 0, blendEnable: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 11, vsModuleId: 1, fsModuleId: 2, flags: 0, blendEnable: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 12, vsModuleId: 1, fsModuleId: 2, flags: 0x04, blendEnable: 0 }, // frontFace=cw
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 13, vsModuleId: 1, fsModuleId: 2, flags: 0x08, blendEnable: 0 }, // depthEnable=1
    // Exact duplicate of pipeline 10 -> hits renderPipelineCache
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 14, vsModuleId: 1, fsModuleId: 2, flags: 0, blendEnable: 0 },
  ]);

  assert.equal(gfxCreateCount, 4);
  assert.equal(ex.getStats().pipelineCacheHits, 1);

  throwNextPipeline = true;
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 15, vsModuleId: 1, fsModuleId: 2, flags: 0x02, blendEnable: 0 }, // cullMode=back (throws)
  ]);
  assert.equal(ex.state.pipelines.has(15), false);
});

test("VulkanWebGPUExecutor clamps VK_CREATE_IMAGE_EXT, VK_CREATE_IMAGE_VIEW_EXT, and VK_CMD_COPY_IMAGE bounds and format fallbacks", () => {
  const createdTextures = [];
  const createdViews = [];
  const copies = [];
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return {
        ...desc,
        createView: (viewDesc) => {
          if (viewDesc?.dimension === "2d-array" && viewDesc?.arrayLayerCount === 99) {
            throw new Error("bad view");
          }
          createdViews.push({ texFormat: desc.format, viewDesc });
          return { viewDesc };
        },
        destroy: () => {},
      };
    },
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copies.push({ src, dst, size }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    // 1D texture: clamps height=1, depthOrLayers=1, mipLevels=1, sampleCount=1, no RENDER_ATTACHMENT (0x10)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 64, height: 16, depthOrLayers: 4, vkFormat: 37, usage: 0x08, mipLevels: 4, imageType: 0, samples: 4, flags: 1 },
    // Depth texture with storage bit requested: strips STORAGE_BINDING (0x08) and clamps sampleCount=2 -> 4
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 32, height: 32, depthOrLayers: 6, vkFormat: 126, usage: 0x08, mipLevels: 3, imageType: 1, samples: 2, flags: 0 },
    // 2D image 16x16 with 2 layers for view + copy clamping
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 16, height: 16, depthOrLayers: 2, vkFormat: 37, usage: 0x04, mipLevels: 3, imageType: 1, samples: 1, flags: 1 },
    // 2D image 8x8 for copy target
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 8, height: 8, depthOrLayers: 1, vkFormat: 37, usage: 0x04, mipLevels: 1, imageType: 1, samples: 1, flags: 0 },
    // Cube view requested on 2-layer image -> degrades to 2d-array, clamps mipLevelCount/arrayLayerCount
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 10, imageId: 3, vkFormat: 37, aspectMask: 1, viewType: 3, baseMipLevel: 1, levelCount: 10, baseArrayLayer: 0, layerCount: 6 },
    // 1d-array view requested -> maps to 1d
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 11, imageId: 1, vkFormat: 37, aspectMask: 1, viewType: 4, baseMipLevel: 0, levelCount: 0xffffffff, baseArrayLayer: 0, layerCount: 0xffffffff },
    // Copy 3->4 with oversized width/height (clamped to min(16-4, 8-2)=6, min(16-6, 8-4)=4)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 3, dstImageId: 4, width: 32, height: 32, srcX: 4, srcY: 6, dstX: 2, dstY: 4 },
    // Copy with out-of-bounds srcX >= 16 -> skipped cleanly
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 3, dstImageId: 4, width: 4, height: 4, srcX: 16, srcY: 0, dstX: 0, dstY: 0 },
  ]);

  const tex1 = createdTextures.find((t) => t.dimension === "1d");
  assert.deepEqual(tex1.size, [64, 1, 1]);
  assert.equal(tex1.mipLevelCount, undefined);
  assert.equal(tex1.sampleCount, undefined);
  assert.equal(tex1.textureBindingViewDimensions, undefined);
  assert.equal((tex1.usage & 0x10), 0);

  const tex2Meta = ex.state.imageMeta.get(2);
  assert.equal(tex2Meta.samples, 4);
  assert.equal(tex2Meta.mipLevels, 1);
  assert.equal(tex2Meta.depthOrLayers, 1);
  const tex2 = createdTextures[1];
  assert.equal((tex2.usage & 0x08), 0);

  const tex3 = createdTextures[2];
  assert.equal(tex3.textureBindingViewDimensions, undefined); // depthOrLayers=2 < 6

  const view10 = createdViews.find((v) => v.viewDesc?.baseMipLevel === 1);
  assert.equal(view10.viewDesc.dimension, "2d-array");
  assert.equal(view10.viewDesc.mipLevelCount, 2);
  assert.equal(view10.viewDesc.arrayLayerCount, 2);

  const view11 = createdViews.find((v) => v.viewDesc?.dimension === "1d");
  assert.ok(view11);
  assert.equal(view11.viewDesc.mipLevelCount, undefined);
  assert.equal(view11.viewDesc.arrayLayerCount, undefined);

  assert.equal(copies.length, 1);
  assert.deepEqual(copies[0].size, { width: 6, height: 4, depthOrArrayLayers: 1 });
});

test("VulkanWebGPUExecutor enforces 4B alignment, zero-size guards, and bounds clamping on VK_CREATE_BUFFER, VK_UPLOAD_STAGING, and VK_CMD_COPY_BUFFER", () => {
  const createdBuffers = [];
  const writes = [];
  const bufCopies = [];
  const mockDev = {
    queue: {
      writeBuffer: (buf, offset, data) => writes.push({ bufId: buf.id, offset, bytes: new Uint8Array(data) }),
      submit: () => {},
    },
    createBuffer: (desc) => {
      const b = { id: createdBuffers.length + 1, ...desc, destroy: () => {} };
      createdBuffers.push(b);
      return b;
    },
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) =>
        bufCopies.push({ srcId: src.id, srcOff, dstId: dst.id, dstOff, size }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    // Zero-size buffer -> clamped to 4B
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 0, usage: 0x10 },
    // 10-byte buffer -> aligned to 12B
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 10, usage: 0x10 },
    // Zero-byte staging upload -> skipped
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(0) },
    // Unaligned offset=2, length=5 -> padded to offset=0, length=8 ([0, 0, 11, 22, 33, 44, 55, 0])
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 2, data: new Uint8Array([11, 22, 33, 44, 55]) },
    // Out-of-bounds staging upload (dstOffset >= 12) -> skipped writeBuffer
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 16, data: new Uint8Array([1, 2, 3, 4]) },
    // Same-buffer copy -> skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 2, dstBufferId: 2, srcOffset: 0, dstOffset: 4, sizeBytes: 4 },
    // Copy 2->1 with oversized sizeBytes=64 -> clamped to dstLimit (4B)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 2, dstBufferId: 1, srcOffset: 0, dstOffset: 0, sizeBytes: 64 },
  ]);

  assert.equal(createdBuffers[0].size, 4);
  assert.equal(createdBuffers[1].size, 12);
  assert.equal(writes.length, 1);
  assert.equal(writes[0].offset, 0);
  assert.equal(writes[0].bytes.byteLength, 8);
  assert.deepEqual(Array.from(writes[0].bytes), [0, 0, 11, 22, 33, 44, 55, 0]);
  assert.equal(bufCopies.length, 1);
  assert.deepEqual(bufCopies[0], { srcId: 2, srcOff: 0, dstId: 1, dstOff: 0, size: 4 });
});

test("VulkanWebGPUExecutor guards swapchain resize, stale swapchainId in BEGIN_RENDER_PASS/QUEUE_PRESENT, and present copy bounds", () => {
  let destroyedCount = 0;
  let presents = 0;
  const copies = [];
  let currentTex = { width: 128, height: 96, createView: () => ({}) };
  const canvas = { width: 64, height: 64 };
  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: () => ({}),
      destroy: () => {
        destroyedCount++;
      },
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ end: () => {} }),
      copyTextureToTexture: (src, dst, size) => copies.push({ src, dst, size }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas,
    canvasContext: { configure: () => {}, getCurrentTexture: () => currentTex },
    onPresent: () => {
      presents++;
    },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 10, dispHandle: 1, width: 64, height: 64, format: 44, minImageCount: 2 },
    // Resize same swapchainId -> destroys the 2 old swapchain images & updates canvas size
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 10, dispHandle: 1, width: 200, height: 150, format: 44, minImageCount: 2 },
    // Stale swapchainId=999 in BEGIN_RENDER_PASS must NOT overwrite activeSwapchainId=10
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 999, width: 200, height: 150, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Stale swapchainId=999 in QUEUE_PRESENT must be skipped
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 999, imageIndex: 0 },
    // Mark slot 0 swapchain image (10+1=11) dirty via offscreen render pass, then present against smaller dstTex (128x96)
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 10, framebufferId: 11, width: 200, height: 150, flags: 1, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 10, imageIndex: 0 },
    // Second present on same slot without new render pass must not re-copy (dirty reset to false)
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 10, imageIndex: 0 },
  ]);

  assert.equal(destroyedCount, 2);
  assert.deepEqual(canvas, { width: 200, height: 150 });
  assert.equal(ex.state.activeSwapchainId, 10);
  assert.equal(presents, 2);
  assert.equal(copies.length, 1);
  assert.deepEqual(copies[0].size, { width: 128, height: 96, depthOrArrayLayers: 1 });
  assert.equal(ex.state.imageMeta.get(11)?.dirty, false);
});

test("VulkanWebGPUExecutor handles VK_CMD_QUERY_OP timestamp fallback, out-of-range indices, and resolve clamping", () => {
  const createdQuerySets = [];
  const destroyedQuerySets = [];
  const beginOcclusionCalls = [];
  const endOcclusionCalls = [];
  const writeTsCalls = [];
  const resolveCalls = [];
  let hasTimestampFeature = false;

  const mockDev = {
    features: { has: (f) => f === "timestamp-query" && hasTimestampFeature },
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createQuerySet: (desc) => {
      const qs = { ...desc, id: createdQuerySets.length + 1, destroy: () => destroyedQuerySets.push(qs.id) };
      createdQuerySets.push(qs);
      return qs;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        beginOcclusionQuery: (idx) => beginOcclusionCalls.push(idx),
        endOcclusionQuery: () => endOcclusionCalls.push(true),
        end: () => {},
      }),
      writeTimestamp: (qs, idx) => writeTsCalls.push({ qsId: qs.id, idx }),
      resolveQuerySet: (qs, first, count, buf, off) =>
        resolveCalls.push({ qsId: qs.id, first, count, bufSize: buf.size, off }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    // 1. Timestamp pool without timestamp-query feature -> querySet=null, CPU fallback only
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 1, queryType: 1, queryCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 6, poolId: 1, firstQuery: 0, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 3, poolId: 1, firstQuery: 5, queryCount: 2 }, // out-of-range reset
    // 2. Occlusion pool (count=2)
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 2, queryType: 0, queryCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 4, poolId: 2, firstQuery: 99 }, // out-of-range begin -> skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 5, poolId: 2, firstQuery: 1, queryCount: 5 }, // not active -> no endOcclusionQuery; resolve clamped to count=1
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Recreate poolId=2 -> destroys old querySet
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 2, queryType: 0, queryCount: 2 },
  ]);

  assert.equal(ex.state.queryPools.get(1).querySet, null);
  assert.ok(ex.state.queryPools.get(1).values[0] > 0n);
  assert.equal(beginOcclusionCalls.length, 0);
  assert.equal(endOcclusionCalls.length, 0);
  assert.equal(resolveCalls.length, 1);
  assert.deepEqual(resolveCalls[0], { qsId: 1, first: 1, count: 1, bufSize: 16, off: 0 });
  assert.deepEqual(destroyedQuerySets, [1]);

  // 3. Timestamp pool WITH timestamp-query feature
  hasTimestampFeature = true;
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 3, queryType: 1, queryCount: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 6, poolId: 3, firstQuery: 4, queryCount: 1 }, // out-of-range -> skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 6, poolId: 3, firstQuery: 2, queryCount: 8 }, // clamped to 2
  ]);

  assert.equal(writeTsCalls.length, 1);
  assert.equal(writeTsCalls[0].idx, 2);
  assert.equal(resolveCalls.length, 2);
  assert.deepEqual(resolveCalls[1], { qsId: 3, first: 2, count: 2, bufSize: 32, off: 0 });
});

test("VulkanWebGPUExecutor clamps VK_CMD_DISPATCH workgroups, handles 3D VK_CMD_CLEAR_COLOR_IMAGE, and aligns VK_CMD_COPY_BUFFER offsets", () => {
  const dispatches = [];
  const clearViews = [];
  const bufCopies = [];
  const csWgsl = new TextEncoder().encode(`// WGSL\n@compute @workgroup_size(1) fn main() {}\n`);

  const mockDev = {
    limits: { maxComputeWorkgroupsPerDimension: 65535 },
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: (viewDesc) => {
        clearViews.push(viewDesc ?? { defaultView: true });
        return { viewDesc };
      },
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createComputePipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        dispatchWorkgroups: (x, y, z) => dispatches.push([x, y, z]),
        end: () => {},
      }),
      beginRenderPass: () => ({ end: () => {} }),
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) =>
        bufCopies.push({ srcOff, dstOff, size }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 10, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 100000, groupY: 70000, groupZ: 2 },
    // 3D texture with depth=8, mipLevels=2 -> clearing all mips/layers must only create 2 "3d" views (not 16 "2d" views)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, width: 8, height: 8, depthOrLayers: 8, vkFormat: 37, usage: 0x04, mipLevels: 2, imageType: 2, samples: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 20, baseMipLevel: -1, levelCount: 0xffffffff, baseArrayLayer: 3, layerCount: 0xffffffff, r: 1, g: 0, b: 0, a: 1 },
    // Copy buffer with unaligned offsets (6 -> 4, 2 -> 0) on transfer/staging buffers
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 30, sizeBytes: 16, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 31, sizeBytes: 16, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 30, dstOffset: 0, data: new Uint8Array([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 30, dstBufferId: 31, srcOffset: 6, dstOffset: 2, sizeBytes: 4 },
  ]);

  assert.deepEqual(dispatches, [[65535, 65535, 2]]);
  assert.equal(clearViews.length, 2);
  assert.deepEqual(clearViews[0], { dimension: "3d", baseMipLevel: 0, mipLevelCount: 1 });
  assert.deepEqual(clearViews[1], { dimension: "3d", baseMipLevel: 1, mipLevelCount: 1 });
  assert.equal(bufCopies.length, 1);
  assert.deepEqual(bufCopies[0], { srcOff: 4, dstOff: 0, size: 4 });
  assert.deepEqual(Array.from(ex.state.bufferShadow.get(31).subarray(2, 6)), [6, 7, 8, 9]);
});

test("VulkanWebGPUExecutor hardens vertexBuffer slot/offset bounds, signed vertexOffset/firstInstance, and viewport/scissor edge cases", () => {
  const vbCalls = [];
  const vpCalls = [];
  const scCalls = [];
  const drawCalls = [];
  const drawIdxCalls = [];
  const mockDev = {
    limits: { maxVertexBuffers: 8 },
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setViewport: (x, y, w, h, minD, maxD) => vpCalls.push({ x, y, w, h, minD, maxD }),
        setScissorRect: (x, y, w, h) => scCalls.push({ x, y, w, h }),
        setVertexBuffer: (slot, _buf, offset) => vbCalls.push({ slot, offset }),
        setIndexBuffer: () => {},
        draw: (vc, ic, fv, fi) => drawCalls.push({ vc, ic, fv, fi }),
        drawIndexed: (ic, inc, fi, vo, fin) => drawIdxCalls.push({ ic, inc, fi, vo, fin }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 16, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 100, height: 80, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    // Non-finite viewport width/height -> fallback to 100x80; minDepth=-0.5 -> 0, maxDepth=-0.2 -> 0
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: Number.NaN, height: Number.POSITIVE_INFINITY, minDepth: -0.5, maxDepth: -0.2 },
    // Negative scissor width/height -> clamped to 1x1 (not 4294967286)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 10, y: 20, width: -10, height: -5 },
    // Out-of-range vertex buffer slot 8 -> skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 8, bufferId: 1, offsetBytes: 0 },
    // Unaligned vertex buffer offset 66 -> aligned down to 64
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 66 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 0, indexType: 0 },
    // Negative firstVertex / firstInstance -> clamped to 0
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: -2, firstInstance: -1 },
    // Signed vertexOffset=-4 preserved, negative firstIndex/firstInstance clamped to 0
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: -3, vertexOffset: -4, firstInstance: -2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(vpCalls, [{ x: 0, y: 0, w: 100, h: 80, minD: 0, maxD: 0 }]);
  assert.deepEqual(scCalls, [{ x: 10, y: 20, w: 1, h: 1 }]);
  assert.deepEqual(vbCalls, [{ slot: 0, offset: 64 }]);
  assert.deepEqual(drawCalls, [{ vc: 3, ic: 1, fv: 0, fi: 0 }]);
  assert.deepEqual(drawIdxCalls, [{ ic: 6, inc: 1, fi: 0, vo: -4, fin: 0 }]);
});

test("VulkanWebGPUExecutor flushes recorded encoder before VK_UPLOAD_STAGING writeBuffer and honors VK_SAMPLER_ADDRESS_MODE_REPEAT", () => {
  const timeline = [];
  const samplers = [];
  const mockDev = {
    queue: {
      writeBuffer: (_buf, off, data) => timeline.push(`writeBuffer:${off}:${data.byteLength}`),
      submit: () => timeline.push("submit"),
    },
    createBuffer: (desc) => ({ ...desc, destroy() {} }),
    createSampler: (desc) => {
      samplers.push(desc);
      return desc;
    },
    createTexture: () => ({ createView: () => ({}), destroy() {} }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => timeline.push("copyBufferToBuffer"),
      beginRenderPass: () => ({
        setViewport() {},
        setScissorRect() {},
        end() {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ createView: () => ({}) }) },
  });

  const cbufData = new Uint8Array(64).fill(1);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 0, addressModeV: 1, addressModeW: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 0, dstOffset: 0, sizeBytes: 64 },
    // VK_UPLOAD_STAGING after recorded encoder work must flush/submit before writeBuffer
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: cbufData },
  ]);

  assert.equal(samplers[0].addressModeU, "repeat");
  assert.equal(samplers[0].addressModeV, "mirror-repeat");
  assert.equal(samplers[0].addressModeW, "repeat");
  assert.deepEqual(timeline, ["copyBufferToBuffer", "submit", "writeBuffer:0:64"]);
});

test("VulkanWebGPUExecutor handles BC1/BC3/BC7 with and without texture-compression-bc and re-resolves mid-pass dynamic compare/cull/frontFace", () => {
  // 1. BC1/BC3/BC7 mapping with vs without texture-compression-bc
  const devNoBc = { features: new Set(), queue: { writeTexture: () => {}, submit: () => {} } };
  const devWithBc = { features: new Set(["texture-compression-bc"]), queue: { writeTexture: () => {}, submit: () => {} } };
  assert.equal(vkFormatToWebGpu(131, devWithBc), "bc1-rgba-unorm");
  assert.equal(vkFormatToWebGpu(137, devWithBc), "bc3-rgba-unorm");
  assert.equal(vkFormatToWebGpu(145, devWithBc), "bc7-rgba-unorm");
  assert.equal(vkFormatToWebGpu(131, devNoBc), "rgba8unorm");
  assert.equal(vkFormatToWebGpu(137, devNoBc), "rgba8unorm");
  assert.equal(vkFormatToWebGpu(145, devNoBc), "rgba8unorm");

  // 2. Fallback rgba8unorm upload for BC1 (flags=1) must pad/use rgba8unorm row stride (16 bytes for 4px)
  const writeTexCalls = [];
  const createdPipes = [];
  const passPipes = [];
  const mockDev = {
    features: new Set(), // texture-compression-bc disabled
    queue: {
      writeTexture: (dst, data, layout, size) => writeTexCalls.push({ dataLen: data.byteLength, layout, size }),
      submit: () => {},
    },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (d) => ({ ...d, destroy() {} }),
    createTexture: (d) => ({ ...d, createView: () => ({}), destroy() {} }),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (d) => {
      const p = { desc: d, getBindGroupLayout: () => ({}) };
      createdPipes.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => passPipes.push(p),
        setViewport() {},
        setScissorRect() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  const spvHdr = new Uint8Array(new Uint32Array([0x07230203, 0x00010000, 0, 2, 0]).buffer);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 4, height: 4, vkFormat: 131, mipLevels: 1, depthOrLayers: 1, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 1, width: 4, height: 4, flags: 1, data: new Uint8Array(8) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, stageHint: 1, code: spvHdr },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, stageHint: 2, code: spvHdr },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, layoutId: 1, depthEnable: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 10, bindPoint: 0 },
    // Mid-pass dynamic state changes (cull=front, frontFace=cw, depthCompare=greater-equal) must re-resolve pipeline before draw
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 0, value0: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 1, value0: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 5, value0: 6 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(writeTexCalls.length, 1);
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 16);
  assert.equal(writeTexCalls[0].dataLen, 64);
  assert.equal(passPipes.at(-1).desc.primitive.cullMode, "front");
  assert.equal(passPipes.at(-1).desc.primitive.frontFace, "cw");
  assert.equal(passPipes.at(-1).desc.depthStencil.depthCompare, "greater-equal");
});

test("VulkanWebGPUExecutor hardens MRT (depth-only, multi-format, mismatched dims, MSAA depth), VK_CMD_RESOLVE_IMAGE, and VK_CMD_BLIT_IMAGE edges", () => {
  const createdTextures = [];
  const createdPipelines = [];
  const renderPasses = [];
  const copyCalls = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\nstruct FsOut { @location(0) c0: vec4<f32>, @location(1) c1: vec4<f32> };\n@fragment fn main() -> FsOut { return FsOut(vec4<f32>(1.0), vec4<f32>(0.5)); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, width: desc.size[0], height: desc.size[1], createView: (vd) => ({ desc, vd }), destroy: () => {} };
    },
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyTextureToTexture: (s, d, sz) => copyCalls.push({ s, d, sz }),
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 256, height: 256, createView: () => ({ label: "sc" }) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    // Images:
    // 10: 64x64 rgba8unorm
    // 11: 64x64 rgba16float (vkFormat 97)
    // 12: 32x32 rgba8unorm (mismatched size)
    // 13: 128x128 depth32float (vkFormat 126)
    // 14: 64x64 bgra8unorm MSAA 4x
    // 15: 64x64 rgba8unorm-srgb (vkFormat 43)
    // 16: 32x32 bgra8unorm
    // 17: 64x64 depth24plus-stencil8 (vkFormat 129)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 97, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 13, width: 128, height: 128, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 14, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, samples: 4, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 15, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 43, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 16, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 17, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x15, flags: 0 },

    // 1) Depth-only MRT pass: empty colorImageIds + depthImageId=13 -> colorAttachments: [], fragment stripped
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [], depthImageId: 13, width: 0, height: 0, flags: 2, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // 2) Multi-format MRT (rgba8unorm + rgba16float) + mismatched 32x32 third slot -> slot 2 becomes null, targets=["rgba8unorm","rgba16float",null]
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [10, 11, 12], depthImageId: 0, width: 64, height: 64, flags: 0, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // 3) MSAA 4x MRT without depthImageId -> auto depth texture must have sampleCount: 4, pipeline multisample.count === 4
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [14], depthImageId: 0, width: 64, height: 64, flags: 2, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // 4) MSAA resolve with mismatched size (64x64 -> 32x32) must be skipped cleanly (no broken resolveTarget pass)
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 14, dstImageId: 16, width: 32, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },
    // 5) Non-MSAA sRGB -> linear resolve (rgba8unorm-srgb -> rgba8unorm) must blit, not copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 15, dstImageId: 10, width: 64, height: 64, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },
    // 6) Non-MSAA same-format resolve with oversized width/height (128x128 into 32x32) clamps copyTextureToTexture to 32x32
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 10, dstImageId: 12, width: 128, height: 128, srcX: 0, srcY: 0, dstX: 0, dstY: 0, srcMip: 0, srcLayer: 0, dstMip: 0, dstLayer: 0 },

    // 7) Blit guards: MSAA blit, depth24plus blit, and out-of-bounds dstX blit must all be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 14, dstImageId: 10, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 64, dstY1: 64, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 17, dstImageId: 17, srcX0: 0, srcY0: 0, srcX1: 64, srcY1: 64, dstX0: 0, dstY0: 0, dstX1: 64, dstY1: 64, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 10, dstImageId: 12, srcX0: 0, srcY0: 0, srcX1: 32, srcY1: 32, dstX0: 64, dstY0: 0, dstX1: 96, dstY1: 32, flags: 0 },
  ]);

  // 1) Depth-only MRT
  assert.equal(renderPasses[0].colorAttachments.length, 0);
  assert.ok(renderPasses[0].depthStencilAttachment);
  assert.equal(createdPipelines[1].desc.fragment, undefined);
  assert.equal(createdPipelines[1].desc.depthStencil.format, "depth32float");

  // 2) Multi-format MRT + mismatched 3rd slot
  assert.equal(renderPasses[1].colorAttachments.length, 3);
  assert.equal(renderPasses[1].colorAttachments[2], null);
  assert.deepEqual(
    createdPipelines[2].desc.fragment.targets.map((t) => t?.format ?? null),
    ["rgba8unorm", "rgba16float", null],
  );

  // 3) MSAA 4x auto depth & pipeline multisample
  const msaaDepth = createdTextures.find((t) => t.format === "depth24plus" && t.sampleCount === 4);
  assert.ok(msaaDepth);
  assert.equal(createdPipelines[3].desc.multisample?.count, 4);

  // 4, 5, 6) Resolve: only sRGB->linear blit pass (renderPasses[3]) and clamped 32x32 copyCalls[0]
  assert.equal(renderPasses.length, 4);
  assert.equal(copyCalls.length, 1);
  assert.deepEqual(copyCalls[0].sz, { width: 32, height: 32, depthOrArrayLayers: 1 });
});

test("VulkanWebGPUExecutor hardens VK_CMD_COPY_IMAGE, VK_CMD_CLEAR_COLOR_IMAGE, storage buffer bindings, and VK_CMD_DISPATCH_INDIRECT bounds", () => {
  const renderPasses = [];
  const computePasses = [];
  const indirectDispatches = [];
  const copyCalls = [];
  const createdBindGroups = [];
  let swapchainTex = null;

  const csWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<storage, read_write> buf: array<u32>;\n@compute @workgroup_size(1) fn main() { buf[0] = 1u; }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({ desc }), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createComputePipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      copyTextureToTexture: (s, d, sz) => copyCalls.push({ s, d, sz }),
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      beginComputePass: () => {
        const cp = {
          setPipeline: () => {},
          setBindGroup: () => {},
          dispatchWorkgroups: () => {},
          dispatchWorkgroupsIndirect: (buf, off) => indirectDispatches.push({ bufSize: buf.size, off }),
          end: () => {},
        };
        computePasses.push(cp);
        return cp;
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => swapchainTex },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // 10: 32x32 rgba8unorm
    // 11: 32x32 bgra8unorm
    // 12: 32x32 rgba8unorm MSAA 4x
    // 13: 32x32 depth24plus-stencil8
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x15, samples: 4, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 13, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x15, flags: 0 },

    // Depth clear via VK_CMD_CLEAR_COLOR_IMAGE skipped; MSAA -> 1x copy skipped; depth24plus copy skipped; bgra -> rgba copy uses blit pass
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 13, r: 1, g: 0, b: 0, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 12, dstImageId: 10, width: 32, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 13, dstImageId: 13, width: 32, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 11, dstImageId: 10, width: 32, height: 32, srcX: 0, srcY: 0, dstX: 0, dstY: 0 },

    // Compute storage buffer (sizeBytes 16) with out-of-bounds offset=32 + VK_WHOLE_SIZE -> clamped to offset=12, size=4
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 20, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 0, flags: 4, bufferId: 1, bufferOffset: 32, range: 0xffffffff },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 1, setIndex: 0, groupId: 30, flags: 0 },
    // Out-of-bounds indirect dispatch (offset=8, 8+12=20 > 16) skipped; in-bounds (offset=4, 4+12=16 <= 16) runs
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 1, offset: 8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 1, offset: 4 },
  ]);

  assert.equal(copyCalls.length, 0);
  // Only the bgra->rgba blit pass ran (no depth clear pass)
  assert.equal(renderPasses.length, 1);
  // createdBindGroups[0] is the blit bind group; [1] is the compute storage bind group
  assert.equal(createdBindGroups.length, 2);
  assert.equal(createdBindGroups[1].entries[0].resource.offset, 12);
  assert.equal(createdBindGroups[1].entries[0].resource.size, 4);
  assert.deepEqual(indirectDispatches, [{ bufSize: 16, off: 4 }]);
});

test("VulkanWebGPUExecutor clamps negative/oversized viewport & scissor to active render target and guards VK_CMD_DRAW_INDEXED index buffer bounds", () => {
  const vpCalls = [];
  const scCalls = [];
  const drawIdxCalls = [];
  const setIbCalls = [];

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: (x, y, w, h, minD, maxD) => vpCalls.push({ x, y, w, h, minD, maxD }),
        setScissorRect: (x, y, w, h) => scCalls.push({ x, y, w, h }),
        setIndexBuffer: (buf, fmt, off) => setIbCalls.push({ size: buf.size, fmt, off }),
        drawIndexed: (ic, inc, fi, vo, fin) => drawIdxCalls.push({ ic, inc, fi, vo, fin }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 100, height: 80, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 16, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 100, height: 80, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    // Negative-origin viewport clamps origin to 0 and width/height to render target; oversized-origin clamps to (99, 79, 1, 1)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: -20, y: -10, width: 120, height: 90, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 200, y: 200, width: 50, height: 50, minDepth: 0, maxDepth: 1 },
    // Negative-origin and oversized-origin scissors
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: -10, y: -5, width: 30, height: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 150, y: 120, width: 40, height: 40 },
    // uint16 IB at offset 4: non-zero vertexOffset (-2), firstIndex (2), instanceCount (3), firstInstance (4)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 4, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 3, firstIndex: 2, vertexOffset: -2, firstInstance: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(vpCalls, [
    { x: 0, y: 0, w: 100, h: 80, minD: 0, maxD: 1 },
    { x: 99, y: 79, w: 1, h: 1, minD: 0, maxD: 1 },
  ]);
  assert.deepEqual(scCalls, [
    { x: 0, y: 0, w: 20, h: 15 },
    { x: 99, y: 79, w: 1, h: 1 },
  ]);
  assert.deepEqual(setIbCalls, [{ size: 16, fmt: "uint16", off: 4 }]);
  assert.deepEqual(drawIdxCalls, [{ ic: 6, inc: 3, fi: 2, vo: -2, fin: 4 }]);
});

test("VulkanWebGPUExecutor maps full alpha blend factors/ops, guards RTT self-sampling, and runs multi-object DrawIndexed in one pass", () => {
  const createdTextures = [];
  const createdPipelines = [];
  const createdBindGroups = [];
  const passOps = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<uniform> ubo: vec4<f32>;\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p + ubo.xyz, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(1) var tex0: texture_2d<f32>;\n@group(0) @binding(2) var smp0: sampler;\n@fragment fn main() -> @location(0) vec4<f32> { return textureSample(tex0, smp0, vec2<f32>(0.5)); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return {
        ...desc,
        width: desc.size[0],
        height: desc.size[1],
        createView: (vd) => ({ label: `view:${desc.size[0]}x${desc.size[1]}`, vd }),
        destroy: () => {},
      };
    },
    createSampler: () => ({ label: "smp" }),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: (idx, bg, dyn) => passOps.push(["bg", idx, bg.entries?.[1]?.resource?.label ?? "?", dyn ? [...dyn] : null]),
        setVertexBuffer: (slot, buf, off) => passOps.push(["vb", slot, buf.size, off]),
        setIndexBuffer: (buf, fmt, off) => passOps.push(["ib", fmt, off]),
        drawIndexed: (ic, inc, fi, vo, fin) => passOps.push(["drawIdx", ic, inc, fi, vo, fin]),
        end: () => passOps.push(["end"]),
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 128, height: 128, createView: () => ({ label: "sc" }) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 128, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    // Full blend mapping: color subtract (src-alpha, one), alpha min (clamped to one, one), writeMask 0x7
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 10,
      vsModuleId: 1,
      fsModuleId: 2,
      vertexStride: 12,
      attribMask: 1,
      blendEnable: 1,
      srcColorBlendFactor: 6,
      dstColorBlendFactor: 1,
      colorBlendOp: 1,
      srcAlphaBlendFactor: 10,
      dstAlphaBlendFactor: 11,
      alphaBlendOp: 3,
      colorWriteMask: 0x7,
    },
    // Offscreen RTT image (64x64) + viewId=20 + sampler=1
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 20, imageId: 10, vkFormat: 0, aspectMask: 1, viewType: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2 },
    // Buffers for multi-object draw
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 512, usage: 0x10 }, // UBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x80 },  // VB1
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 128, usage: 0x80 }, // VB2
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 32, usage: 0x40 },  // IB1
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 5, sizeBytes: 64, usage: 0x40 },  // IB2
    // BindGroup 30: UBO + RTT viewId=20 + sampler=1
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 0, flags: 0, bufferId: 1, bufferOffset: 0, range: 256 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 1, flags: 16, bufferId: 20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 2, flags: 8, bufferOffset: 1 },

    // Pass 1: RTT offscreen render to imageId=10; accidentally binding groupId=30 (which references viewId=20 of imageId=10) must use dummy view
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 10, width: 64, height: 64, flags: 1, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 30, flags: 2, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 4, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // Pass 2: Swapchain render sampling RTT viewId=20, with 2 objects (dynamic UBO offset 0 -> 256, VB/IB switch, dynamic blend off + writeMask 0x5)
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 128, height: 128, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // Object 1
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 30, flags: 2, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 4, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    // Object 2: disable blend + writeMask=0x5, switch dynOffset=256, VB3@16, IB5@8 (uint32)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 8, value0: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 9, value0: 0x5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 30, flags: 2, dynamicOffset: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 3, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 5, offsetBytes: 8, indexType: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 12, instanceCount: 2, firstIndex: 3, vertexOffset: 1, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  // Verify static blend mapping
  const t0 = createdPipelines[0].desc.fragment.targets[0];
  assert.deepEqual(t0.blend, {
    color: { srcFactor: "src-alpha", dstFactor: "one", operation: "subtract" },
    alpha: { srcFactor: "one", dstFactor: "one", operation: "min" },
  });
  assert.equal(t0.writeMask, 0x7);

  // Verify dynamic blendEnable=false + colorWriteMask=0x5 variant
  const tDyn = createdPipelines[1].desc.fragment.targets[0];
  assert.equal(tDyn.blend, undefined);
  assert.equal(tDyn.writeMask, 0x5);

  // Verify RTT texture has TEXTURE_BINDING (0x04) | RENDER_ATTACHMENT (0x10)
  const rttTex = createdTextures.find((t) => t.size[0] === 64 && t.size[1] === 64);
  assert.ok(rttTex);
  assert.equal((rttTex.usage & 0x14), 0x14);

  // Pass 1 used dummy 1x1 view due to RTT conflict; Pass 2 sampled real 64x64 RTT view
  const bgOps = passOps.filter((op) => op[0] === "bg");
  assert.equal(bgOps[0][2], "view:1x1");
  assert.equal(bgOps[1][2], "view:64x64");
  assert.deepEqual(bgOps[1][3], [0]);
  assert.deepEqual(bgOps[2][3], [256]);

  // Pass 2 drew both objects with switched VB/IB
  const drawOps = passOps.filter((op) => op[0] === "drawIdx");
  assert.equal(drawOps.length, 3);
  assert.deepEqual(drawOps[2], ["drawIdx", 12, 2, 3, 1, 0]);
});

test("VulkanWebGPUExecutor hardens VK_UPLOAD_STAGING padding/flush/Infinity, VK_CMD_COPY_BUFFER bounds, and dynamic VB/IB Infinity offsets", () => {
  const timeline = [];
  const copyBufferCalls = [];
  const vbCalls = [];
  const ibCalls = [];

  const mockDev = {
    queue: {
      writeBuffer: (_buf, off, data) => timeline.push(`write:${off}:${data.byteLength}`),
      submit: () => timeline.push("submit"),
    },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: (_s, so, _d, doff, sz) => {
        timeline.push(`copy:${so}:${doff}:${sz}`);
        copyBufferCalls.push({ so, doff, sz });
      },
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setVertexBuffer: (slot, _buf, off) => vbCalls.push({ slot, off }),
        setIndexBuffer: (_buf, fmt, off) => ibCalls.push({ fmt, off }),
        drawIndexed: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 12, usage: 0x40 },
    // Copy 1->2 with unaligned offsets/size (srcOff=2->0, dstOff=6->4, size=10->12 clamped to 12-4=8)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 2, dstOffset: 6, sizeBytes: 10 },
    // Same-buffer copy and Infinity sizeBytes must be skipped cleanly
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 1, srcOffset: 0, dstOffset: 4, sizeBytes: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 0, dstOffset: 0, sizeBytes: Number.POSITIVE_INFINITY },
    // VK_UPLOAD_STAGING after recorded copy must flush encoder first, and pad unaligned 2..8 to 0..8
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 2, data: new Uint8Array([1, 2, 3, 4, 5, 6]) },
    // Out-of-bounds / Infinity dstOffset must be skipped cleanly
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: Number.POSITIVE_INFINITY, data: new Uint8Array([9, 9, 9, 9]) },
    // Dynamic VB/IB binding with Infinity/NaN offsets clamped to 0, and deduplicated repeated bind
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: Number.POSITIVE_INFINITY },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: Number.NaN, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 4, indexType: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(copyBufferCalls, [{ so: 0, doff: 4, sz: 8 }]);
  // copy -> submit (flushed before writeBuffer) -> write:0:8 -> submit (batch end)
  assert.deepEqual(timeline.slice(0, 3), ["copy:0:4:8", "submit", "write:0:8"]);
  assert.deepEqual(vbCalls, [{ slot: 0, off: 0 }]);
  assert.deepEqual(ibCalls, [
    { fmt: "uint16", off: 0 },
    { fmt: "uint32", off: 4 },
  ]);
});

test("VulkanWebGPUExecutor aligns BC1..BC7 textures/mips/256B copyBufferToTexture and isolates RTT+Blend pipeline cache", () => {
  const createdTextures = [];
  const writeTexCalls = [];
  const copyBufToTexCalls = [];
  const createdPipelines = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var t0: texture_2d<f32>;\n@group(0) @binding(1) var s0: sampler;\n@fragment fn main() -> @location(0) vec4<f32> { return textureSample(t0, s0, vec2<f32>(0.5)); }\n`,
  );

  // 1) With texture-compression-bc enabled
  const mockBcDev = {
    features: new Set(["texture-compression-bc"]),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) =>
        writeTexCalls.push({ dst, dataLen: data.byteLength, layout, size }),
      submit: () => {},
    },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} };
    },
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => desc,
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => copyBufToTexCalls.push({ src, dst, size }),
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockBcDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // NPOT 6x6 BC1 (131) -> aligned to 8x8; mipLevels=2
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 6, height: 6, depthOrLayers: 1, mipLevels: 2, imageType: 1, vkFormat: 131, usage: 0x04, flags: 0 },
    // BC2 (135), BC3 (137), BC4 (139), BC5 (141), BC7 (145)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 135, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 137, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 139, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 141, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 6, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 145, usage: 0x04, flags: 0 },
    // Mip 1 upload on BC1 8x8 (mipW=4, mipH=4) with oversized 8x8 -> clamped to 4x4, bytesPerRow=8
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 1, width: 8, height: 8, mipLevel: 1, flags: 1, data: new Uint8Array(8) },
    // copyBufferToTexture on BC4 (8B/block) and BC7 (16B/block) -> 256B aligned bytesPerRow
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 4, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 6, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },

    // RTT + Blend cache isolation: same shaders, pipeline 10 (no blend) vs pipeline 11 (blendEnable=1)
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, blendEnable: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 11, vsModuleId: 1, fsModuleId: 2, blendEnable: 1, srcColorBlendFactor: 6, dstColorBlendFactor: 7, colorBlendOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 0, flags: 16, bufferId: 20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 1, flags: 8, bufferOffset: 1 },
    // Pass 1: write RTT 20 with non-blended pipeline 10
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 20, width: 64, height: 64, flags: 1, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Pass 2: sample RTT 20 with pipeline 10 (no blend) then pipeline 11 (blended)
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 30, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 11 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  const bc1Tex = createdTextures.find((t) => t.format === "bc1-rgba-unorm");
  assert.ok(bc1Tex);
  assert.deepEqual(bc1Tex.size, [8, 8, 1]);
  assert.ok(createdTextures.some((t) => t.format === "bc2-rgba-unorm"));
  assert.ok(createdTextures.some((t) => t.format === "bc3-rgba-unorm"));
  assert.ok(createdTextures.some((t) => t.format === "bc4-r-unorm"));
  assert.ok(createdTextures.some((t) => t.format === "bc5-rg-unorm"));
  assert.ok(createdTextures.some((t) => t.format === "bc7-rgba-unorm"));

  assert.equal(writeTexCalls.length, 1);
  assert.deepEqual(writeTexCalls[0].size, [4, 4, 1]);
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 8);
  assert.equal(writeTexCalls[0].layout.rowsPerImage, 1);

  assert.equal(copyBufToTexCalls.length, 2);
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[1].src.bytesPerRow, 256);

  // Blended vs non-blended pipelines must not cross-talk in renderPipelineCache
  assert.equal(createdPipelines.length, 2);
  assert.equal(createdPipelines[0].desc.fragment.targets[0].blend, undefined);
  assert.ok(createdPipelines[1].desc.fragment.targets[0].blend);

  // 2) Without texture-compression-bc, BC1/BC2/BC4/BC5/BC7 degrade safely to rgba8unorm
  for (const fmt of [133, 135, 139, 141, 145]) {
    assert.equal(vkFormatToWebGpu(fmt, { features: new Set() }), "rgba8unorm");
  }
});

test("VulkanWebGPUExecutor hardens VK_CREATE_SAMPLER compare/unfilterable/anisotropy and blit/clear/resolve mip-layer clamping", () => {
  const samplerDescs = [];
  const createdBindGroups = [];
  const copyCalls = [];
  const renderPasses = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var dTex: texture_depth_2d;\n@group(0) @binding(1) var dSmp: sampler_comparison;\n@fragment fn main() -> @location(0) vec4<f32> { let c = textureSampleCompare(dTex, dSmp, vec2<f32>(0.5), 0.5); return vec4<f32>(c); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: (vd) => ({ desc, vd }), destroy: () => {} }),
    createSampler: (desc) => {
      samplerDescs.push(desc);
      return { ...desc };
    },
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return desc;
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      copyTextureToTexture: (s, d, sz) => copyCalls.push({ s, d, sz }),
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // 1) Anisotropy clamped to 16; Infinity -> 1; compareEnable strips anisotropy; unfilterable forces nearest
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 0, addressModeV: 0, maxAnisotropy: 64 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2, maxAnisotropy: Number.POSITIVE_INFINITY },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 3, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2, compareEnable: 1, compareOp: 3, maxAnisotropy: 8 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 4, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2, unfilterable: 1, maxAnisotropy: 8 },

    // Comparison sampler mismatch: binding non-comparison samplerId=1 to sampler_comparison slot must fall back to dummy comparison sampler
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x14, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 0, flags: 16, bufferId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 1, flags: 8, bufferOffset: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 20, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // Blit with out-of-range mip/layer (srcMip=9->1, srcLayer=9->1) on 16x16 2-mip 2-layer rgba8unorm textures -> clamped to 8x8 at mip 1, z=1
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 16, height: 16, depthOrLayers: 2, mipLevels: 2, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 16, height: 16, depthOrLayers: 2, mipLevels: 2, imageType: 1, vkFormat: 37, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 11, dstImageId: 12, srcX0: 0, srcY0: 0, srcX1: 16, srcY1: 16, dstX0: 0, dstY0: 0, dstX1: 16, dstY1: 16, srcMip: 9, dstMip: 9, srcLayer: 9, dstLayer: 9, flags: 0 },
  ]);

  assert.equal(samplerDescs[0].maxAnisotropy, 16);
  assert.equal(samplerDescs[1].maxAnisotropy, undefined);
  assert.equal(samplerDescs[2].compare, "less-equal");
  assert.equal(samplerDescs[2].maxAnisotropy, undefined);
  assert.equal(samplerDescs[3].magFilter, "nearest");
  assert.equal(samplerDescs[3].minFilter, "nearest");
  assert.equal(samplerDescs[3].mipmapFilter, "nearest");
  assert.equal(samplerDescs[3].maxAnisotropy, undefined);

  // Dummy comparison sampler was synthesized (compare: "less") and bound instead of non-comparison samplerId=1
  const boundSmp = createdBindGroups[0].entries.find((e) => e.binding === 1).resource;
  assert.equal(boundSmp.compare, "less");

  assert.equal(copyCalls.length, 1);
  assert.equal(copyCalls[0].s.mipLevel, 1);
  assert.equal(copyCalls[0].s.origin.z, 1);
  assert.deepEqual(copyCalls[0].sz, { width: 8, height: 8, depthOrArrayLayers: 1 });
});

test("VulkanWebGPUExecutor handles instanced drawing (stepMode=instance, 4B stride), compute-to-graphics barrier, and dynamic stencil/blend constants", () => {
  const timeline = [];
  const createdPipelines = [];

  const csWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<storage, read_write> instances: array<vec4<f32>>;\n@compute @workgroup_size(1) fn main() { instances[0] = vec4<f32>(1.0); }\n`,
  );
  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main(@location(0) pos: vec3<f32>, @location(1) instOffset: vec4<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(pos + instOffset.xyz, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => timeline.push("submit") },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => desc,
    createShaderModule: (desc) => ({ code: desc.code }),
    createComputePipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginComputePass: () => {
        timeline.push("beginCompute");
        return {
          setPipeline: () => {},
          setBindGroup: (idx) => timeline.push(`cBg:${idx}`),
          dispatchWorkgroups: (x, y, z) => timeline.push(`dispatch:${x},${y},${z}`),
          end: () => timeline.push("endCompute"),
        };
      },
      beginRenderPass: () => {
        timeline.push("beginRender");
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setBlendConstant: (c) => timeline.push(`blendConst:${c.r},${c.g},${c.b},${c.a}`),
          setStencilReference: (r) => timeline.push(`stencilRef:${r}`),
          setBindGroup: (idx) => timeline.push(`gBg:${idx}`),
          setVertexBuffer: (slot, buf, off) => timeline.push(`vb:${slot}:${buf.size}:${off}`),
          setIndexBuffer: (_buf, fmt, off) => timeline.push(`ib:${fmt}:${off}`),
          draw: (vc, ic, fv, fi) => timeline.push(`draw:${vc},${ic},${fv},${fi}`),
          drawIndexed: (ic, inc, fi, vo, fin) => timeline.push(`drawIdx:${ic},${inc},${fi},${vo},${fin}`),
          end: () => timeline.push("endRender"),
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 128, usage: 0xa0 }, // storage + vertex instance buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x80 },  // vertex buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 32, usage: 0x40 },  // index buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 3, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 10, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 0, flags: 4, bufferId: 1, bufferOffset: 0, range: 128 },
    // Custom vertex layout: slot 0 = vertex (stride 12), slot 1 = instance (inputRate=1, unaligned stride 18 -> 16), slot 9 = out-of-range skipped
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
      pipelineId: 11,
      bindings: [
        { binding: 0, stride: 12, inputRate: 0 },
        { binding: 1, stride: 18, inputRate: 1 },
        { binding: 9, stride: 16, inputRate: 1 },
      ],
      attributes: [
        { location: 0, binding: 0, vkFormat: 106, offset: 0 },
        { location: 1, binding: 1, vkFormat: 109, offset: 0 },
        { location: 2, binding: 9, vkFormat: 109, offset: 0 },
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 11, vsModuleId: 2, fsModuleId: 3, depthEnable: 1 },

    // 1) Compute pass writes bufferId=1
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 1, setIndex: 0, groupId: 20, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 4, groupY: 1, groupZ: 1 },

    // 2) Pre-pass dynamic blendConstants & stencilReference + transition to Graphics RenderPass
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: 0.25, g: 0.5, b: 0.75, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, reference: 42 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 11 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 1, bufferId: 1, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, offsetBytes: 0, indexType: 0 },
    // Instanced draw & drawIndexed
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 4, instanceCount: 8, firstVertex: 0, firstInstance: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: 1, g: 0, b: 0, a: 0.5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, reference: 0xff },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 8, firstIndex: 0, vertexOffset: 0, firstInstance: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines[0].desc.vertex.buffers.length, 2);
  assert.equal(createdPipelines[0].desc.vertex.buffers[0].stepMode, "vertex");
  assert.equal(createdPipelines[0].desc.vertex.buffers[1].stepMode, "instance");
  assert.equal(createdPipelines[0].desc.vertex.buffers[1].arrayStride, 16);

  // Compute pass must end before render pass begins, compute bindGroup must not leak into graphics, and stencil/blend constants replay + update
  const endComputeIdx = timeline.indexOf("endCompute");
  const beginRenderIdx = timeline.indexOf("beginRender");
  assert.ok(endComputeIdx !== -1 && beginRenderIdx > endComputeIdx);
  assert.equal(timeline.includes("gBg:0"), false);
  assert.ok(timeline.includes("blendConst:0.25,0.5,0.75,1"));
  assert.ok(timeline.includes("stencilRef:42"));
  assert.ok(timeline.includes("vb:1:128:16"));
  assert.ok(timeline.includes("draw:4,8,0,2"));
  assert.ok(timeline.includes("blendConst:1,0,0,0.5"));
  assert.ok(timeline.includes("stencilRef:255"));
  assert.ok(timeline.includes("drawIdx:6,8,0,0,2"));
});

test("VulkanWebGPUExecutor configures sRGB swapchain viewFormats, clamps cube/2d-array views, and maps extended vertex formats", () => {
  const configured = [];
  const createdTextures = [];
  const createdViews = [];
  const createdPipelines = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\nstruct VsIn { @location(0) a: vec4<f32>, @location(1) b: vec4<f32>, @location(2) c: vec2<f32>, @location(3) d: vec4<f32>, @location(4) e: i32, @location(5) f: u32 };\n@vertex fn main(v: VsIn) -> @builtin(position) vec4<f32> { return v.a; }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => {
      createdTextures.push(desc);
      return {
        ...desc,
        width: desc.size[0],
        height: desc.size[1],
        createView: (vd) => {
          createdViews.push(vd);
          return { desc, vd };
        },
        destroy: () => {},
      };
    },
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({ finish: () => ({}) }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: {
      configure: (desc) => configured.push(desc),
      getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }),
    },
  });

  ex.executeBatch([
    // sRGB swapchain (vkFormat=50 bgra8unorm-srgb) -> configure receives viewFormats: ["bgra8unorm"]
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 50 },
    // 12-layer cube-array/2d-array rgba8unorm-srgb texture
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 12, mipLevels: 3, imageType: 1, vkFormat: 43, usage: 0x04, flags: 1 },
    // Cube view with VK_REMAINING_ARRAY_LAYERS (0xffffffff) -> clamped to arrayLayerCount: 6
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 20, imageId: 10, vkFormat: 37, aspectMask: 1, viewType: 3, baseMipLevel: -1, levelCount: 1, baseArrayLayer: -2, layerCount: 0xffffffff },
    // Cube view starting at layer 8 (4 layers left < 6) -> downgraded to 2d-array, arrayLayerCount: 4
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 21, imageId: 10, vkFormat: 43, aspectMask: 1, viewType: 3, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 8, layerCount: 8 },
    // 2d view requesting layerCount=4 -> clamped to arrayLayerCount: 1
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 22, imageId: 10, vkFormat: 37, aspectMask: 1, viewType: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 2, layerCount: 4 },

    // Vertex attribute format coverage via VK_CMD_SET_VERTEX_LAYOUT
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_SET_VERTEX_LAYOUT,
      pipelineId: 30,
      bindings: [{ binding: 0, stride: 36, inputRate: 0 }],
      attributes: [
        { location: 0, binding: 0, vkFormat: 37, offset: 0 },  // unorm8x4
        { location: 1, binding: 0, vkFormat: 38, offset: 4 },  // snorm8x4
        { location: 2, binding: 0, vkFormat: 83, offset: 8 },  // float16x2
        { location: 3, binding: 0, vkFormat: 97, offset: 12 }, // float16x4
        { location: 4, binding: 0, vkFormat: 99, offset: 20 }, // sint32
        { location: 5, binding: 0, vkFormat: 98, offset: 24 }, // uint32
      ],
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 30, vsModuleId: 1, fsModuleId: 2 },
  ]);

  assert.equal(configured[0].format, "bgra8unorm-srgb");
  const scTex = createdTextures.find((t) => t.format === "bgra8unorm-srgb");
  assert.ok(scTex);
  assert.deepEqual(scTex.viewFormats, ["bgra8unorm"]);

  assert.equal(createdViews[0].dimension, "cube");
  assert.equal(createdViews[0].format, "rgba8unorm");
  assert.equal(createdViews[0].baseMipLevel, 0);
  assert.equal(createdViews[0].baseArrayLayer, 0);
  assert.equal(createdViews[0].arrayLayerCount, 6);

  assert.equal(createdViews[1].dimension, "2d-array");
  assert.equal(createdViews[1].baseArrayLayer, 8);
  assert.equal(createdViews[1].arrayLayerCount, 4);

  assert.equal(createdViews[2].dimension, "2d");
  assert.equal(createdViews[2].baseArrayLayer, 2);
  assert.equal(createdViews[2].arrayLayerCount, 1);

  assert.deepEqual(
    createdPipelines[0].desc.vertex.buffers[0].attributes.map((a) => a.format),
    ["unorm8x4", "snorm8x4", "float16x2", "float16x4", "sint32", "uint32"],
  );
  assert.equal(vkVertexFormatToWebGpu(58), "unorm10-10-10-2");
  assert.equal(vkVertexFormatToWebGpu(64), "unorm10-10-10-2");
});

test("VulkanWebGPUExecutor sanitizes NaN/Infinity clearValue (color/depth/stencil) and clamps viewport minDepth/maxDepth [0, 1]", () => {
  const renderPasses = [];
  const vpCalls = [];

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: (x, y, w, h, minD, maxD) => vpCalls.push({ x, y, w, h, minD, maxD }),
          setScissorRect: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x15, flags: 0 },
    // NaN/Infinity color clear + negative mip/layer depth-stencil clear
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: Number.NaN, g: Number.POSITIVE_INFINITY, b: Number.NEGATIVE_INFINITY, a: Number.NaN, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 11, depth: Number.NaN, stencil: 0x12345678, baseMipLevel: -1, baseArrayLayer: -2 },
    // MRT pass with depth24plus-stencil8 + VK_CMD_CLEAR_ATTACHMENTS (depth + stencil + color)
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [10], depthImageId: 11, width: 64, height: 64, flags: 2, r: Number.NaN, g: 0.5, b: Number.POSITIVE_INFINITY, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 7, colorAttachment: 0, r: Number.POSITIVE_INFINITY, g: 0.25, b: Number.NaN, a: Number.NEGATIVE_INFINITY, depth: 2.5, stencil: 0xab },
    // Viewport minDepth/maxDepth clamping: [1.5, 0.2] -> [1, 1]; [NaN, Infinity] -> [0, 1]
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 64, height: 64, minDepth: 1.5, maxDepth: 0.2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 64, height: 64, minDepth: Number.NaN, maxDepth: Number.POSITIVE_INFINITY },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(renderPasses[0].colorAttachments[0].clearValue, { r: 0, g: 0, b: 0, a: 1 });
  assert.equal(renderPasses[1].depthStencilAttachment.depthClearValue, 1.0);
  assert.equal(renderPasses[1].depthStencilAttachment.stencilClearValue, 0x12345678);
  assert.deepEqual(renderPasses[2].colorAttachments[0].clearValue, { r: 0, g: 0.5, b: 0, a: 1 });
  assert.deepEqual(renderPasses[3].colorAttachments[0].clearValue, { r: 0, g: 0.25, b: 0, a: 1 });
  assert.equal(renderPasses[3].depthStencilAttachment.depthClearValue, 1.0);
  assert.equal(renderPasses[3].depthStencilAttachment.stencilClearValue, 0xab);
  assert.deepEqual(vpCalls, [
    { x: 0, y: 0, w: 64, h: 64, minD: 1, maxD: 1 },
    { x: 0, y: 0, w: 64, h: 64, minD: 0, maxD: 1 },
  ]);
});

test("VulkanWebGPUExecutor enforces 256B minUniform/StorageBufferOffsetAlignment, clamps out-of-bounds dynamicOffset, and guards Infinity indirect drawCount", () => {
  const boundDynOffsets = [];
  const indirectDraws = [];
  const indexedIndirectDraws = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<uniform> ubo: vec4<f32>;\n@group(0) @binding(1) var<storage, read> ssbo: array<u32>;\n@vertex fn main() -> @builtin(position) vec4<f32> { return ubo + vec4<f32>(f32(ssbo[0])); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    limits: { minUniformBufferOffsetAlignment: 256, minStorageBufferOffsetAlignment: 256 },
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createBindGroupLayout: () => ({}),
    createBindGroup: (desc) => desc,
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => ({ ...desc, getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: (_idx, _bg, dyn) => {
          if (dyn) boundDynOffsets.push(dyn[0]);
        },
        setIndexBuffer: () => {},
        drawIndirect: (_b, off) => indirectDraws.push(off),
        drawIndexedIndirect: (_b, off) => indexedIndirectDraws.push(off),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x10 }, // UBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 1024, usage: 0x20 }, // SSBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 40, usage: 0x100 },  // indirect
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 16, usage: 0x40 },   // IB
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 0, flags: 0, bufferId: 1, bufferOffset: 0, range: 256 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 1, flags: 4, bufferId: 2, bufferOffset: 0, range: 128 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 4, offsetBytes: 0, indexType: 0 },
    // dynamicOffset 300 -> 256B-aligned to 256; dynamicOffset 2048 -> clamped to 768 (1024 - 256)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 20, flags: 2, dynamicOffset: 300 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 20, flags: 2, dynamicOffset: 2048 },
    // Infinity drawCount skipped cleanly; valid drawIndirect (40B -> 2 draws) & drawIndexedIndirect (40B -> 2 draws)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 3, offset: 0, drawCount: Number.POSITIVE_INFINITY, stride: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 3, offset: 0, drawCount: 5, stride: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 3, offset: 0, drawCount: 5, stride: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(boundDynOffsets, [256, 768]);
  assert.deepEqual(indirectDraws, [0, 16]);
  assert.deepEqual(indexedIndirectDraws, [0, 20]);
});

test("VulkanWebGPUExecutor keeps depth32float/depth24plus-stencil8 stencil ops consistent and clamps 3D texture mip copy depth", () => {
  const renderPasses = [];
  const createdPipelines = [];
  const copyBufToTexCalls = [];
  const copyTexCalls = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, sz) => copyBufToTexCalls.push({ src, dst, sz }),
      copyTextureToTexture: (src, dst, sz) => copyTexCalls.push({ src, dst, sz }),
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    // Color + depth32float (126) + depth24plus-stencil8 (129)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x15, flags: 0 },

    // Pass 1: depth32float -> no stencilLoadOp/stencilStoreOp, pipeline depthStencil.format="depth32float"
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [10], depthImageId: 11, width: 64, height: 64, flags: 2, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // Pass 2: depth24plus-stencil8 -> stencilLoadOp="clear"/stencilStoreOp="store", pipeline depthStencil.format="depth24plus-stencil8"
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorImageIds: [10], depthImageId: 12, width: 64, height: 64, flags: 2, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },

    // 3D textures (16x16x8, mipLevels=3)
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, width: 16, height: 16, depthOrLayers: 8, mipLevels: 3, imageType: 2, vkFormat: 37, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 21, width: 16, height: 16, depthOrLayers: 8, mipLevels: 3, imageType: 2, vkFormat: 37, usage: 0x04, flags: 0 },
    // Mip 2 of 16x16x8 is 4x4x2: arrayLayer=5->1, depth=4->1
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, width: 8, height: 8, depth: 4, mipLevel: 2, arrayLayer: 5, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    // Mip 1 of 16x16x8 is 8x8x4: srcZ=2, dstZ=1, depth=8 -> clamped to depthOrArrayLayers=2
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 20, dstImageId: 21, width: 16, height: 16, depth: 8, srcX: 0, srcY: 0, srcZ: 2, dstX: 0, dstY: 0, dstZ: 1, srcMip: 1, dstMip: 1 },
  ]);

  assert.equal(renderPasses[0].depthStencilAttachment.stencilLoadOp, undefined);
  assert.equal(renderPasses[0].depthStencilAttachment.stencilStoreOp, undefined);
  assert.equal(createdPipelines[1].desc.depthStencil.format, "depth32float");

  assert.equal(renderPasses[1].depthStencilAttachment.stencilLoadOp, "clear");
  assert.equal(renderPasses[1].depthStencilAttachment.stencilStoreOp, "store");
  assert.equal(createdPipelines[2].desc.depthStencil.format, "depth24plus-stencil8");

  assert.equal(copyBufToTexCalls.length, 1);
  assert.equal(copyBufToTexCalls[0].dst.mipLevel, 2);
  assert.equal(copyBufToTexCalls[0].dst.origin.z, 1);
  assert.deepEqual(copyBufToTexCalls[0].sz, [4, 4, 1]);

  assert.equal(copyTexCalls.length, 1);
  assert.equal(copyTexCalls[0].src.mipLevel, 1);
  assert.equal(copyTexCalls[0].src.origin.z, 2);
  assert.equal(copyTexCalls[0].dst.origin.z, 1);
  assert.deepEqual(copyTexCalls[0].sz, { width: 8, height: 8, depthOrArrayLayers: 2 });
});

test("VulkanWebGPUExecutor handles all 5 primitive topologies, static/dynamic stripIndexFormat matching, and dynamic cull/frontFace switching", () => {
  const createdPipelines = [];
  const passPipes = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => passPipes.push(p),
        setViewport: () => {},
        setScissorRect: () => {},
        setIndexBuffer: () => {},
        drawIndexed: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    // Static triangle-strip pipeline (flags=2 -> topoBits=1)
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, flags: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
    // 1) Static triangle-strip + uint16 IB -> stripIndexFormat: "uint16"
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 4, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    // 2) Switch to uint32 IB -> stripIndexFormat: "uint32"
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, offsetBytes: 0, indexType: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 4, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    // 3) Dynamic line-strip (stateKind=2, value0=2) + cull=back (0,2) + frontFace=cw (1,1) -> stripIndexFormat: "uint32"
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 2, value0: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 0, value0: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 1, value0: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 4, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    // 4) Dynamic point-list (0), line-list (1), triangle-list (3) -> stripIndexFormat cleared
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 2, value0: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 2, value0: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 2, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 2, value0: 3 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 0, value0: 1 }, // cull=front
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 1, value0: 0 }, // frontFace=ccw
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(passPipes[1].desc.primitive.topology, "triangle-strip");
  assert.equal(passPipes[1].desc.primitive.stripIndexFormat, "uint16");
  assert.equal(passPipes[2].desc.primitive.topology, "triangle-strip");
  assert.equal(passPipes[2].desc.primitive.stripIndexFormat, "uint32");
  assert.equal(passPipes[3].desc.primitive.topology, "line-strip");
  assert.equal(passPipes[3].desc.primitive.stripIndexFormat, "uint32");
  assert.equal(passPipes[3].desc.primitive.cullMode, "back");
  assert.equal(passPipes[3].desc.primitive.frontFace, "cw");
  assert.equal(passPipes[4].desc.primitive.topology, "point-list");
  assert.equal(passPipes[4].desc.primitive.stripIndexFormat, undefined);
  assert.equal(passPipes[5].desc.primitive.topology, "line-list");
  assert.equal(passPipes[5].desc.primitive.stripIndexFormat, undefined);
  assert.equal(passPipes[6].desc.primitive.topology, "triangle-list");
  assert.equal(passPipes[6].desc.primitive.stripIndexFormat, undefined);
  assert.equal(passPipes[6].desc.primitive.cullMode, "front");
  assert.equal(passPipes[6].desc.primitive.frontFace, "ccw");
});

test("VulkanWebGPUExecutor sanitizes depthBias NaN/Infinity, isolates multisample cache key, and clears alphaToCoverage on 1x RT", () => {
  const createdPipelines = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    queue: { writeBuffer: () => {}, submit: () => {} },
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy: () => {} }),
    createShaderModule: (desc) => ({ code: desc.code }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(p);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    // 1) NaN/Infinity depthBias -> sanitized to 0
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: Number.NaN, clamp: Number.POSITIVE_INFINITY, slopeFactor: Number.NEGATIVE_INFINITY },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    // 2) Valid depthBias + MSAA 4x + mask 0x3 + alphaToCoverageEnabled
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: 2.6, clamp: 0.01, slopeFactor: 1.5 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 11, vsModuleId: 1, fsModuleId: 2, depthEnable: 1, sampleCount: 4, sampleMask: 0x3, alphaToCoverageEnable: 1 },
    // 3) Same shaders/depthBias but different sampleMask (0x1) -> must NOT hit pipeline 11 cache
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 12, vsModuleId: 1, fsModuleId: 2, depthEnable: 1, sampleCount: 4, sampleMask: 0x1, alphaToCoverageEnable: 1 },
    // 4) Draw MSAA 4x alphaToCoverage pipeline onto 1x swapchain RT -> overrides count: 1, alphaToCoverageEnabled: false
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 11 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines.length, 4);
  assert.equal(createdPipelines[0].desc.depthStencil.depthBias, 0);
  assert.equal(createdPipelines[0].desc.depthStencil.depthBiasClamp, 0);
  assert.equal(createdPipelines[0].desc.depthStencil.depthBiasSlopeScale, 0);

  assert.equal(createdPipelines[1].desc.depthStencil.depthBias, 3);
  assert.equal(createdPipelines[1].desc.depthStencil.depthBiasClamp, 0.01);
  assert.equal(createdPipelines[1].desc.depthStencil.depthBiasSlopeScale, 1.5);
  assert.deepEqual(createdPipelines[1].desc.multisample, { count: 4, mask: 0x3, alphaToCoverageEnabled: true });

  assert.deepEqual(createdPipelines[2].desc.multisample, { count: 4, mask: 0x1, alphaToCoverageEnabled: true });

  assert.equal(createdPipelines[3].desc.multisample.count, 1);
  assert.equal(createdPipelines[3].desc.multisample.alphaToCoverageEnabled, false);
});

test("VulkanWebGPUExecutor handles d3d11-cube --bcn 64x64 BC1_RGBA_UNORM (vkFormat=133) end-to-end and fallback", () => {
  const createdTextures = [];
  const createdViews = [];
  const writeTexCalls = [];
  const copyBufToTexCalls = [];

  const makeMockDevice = (hasBc) => ({
    features: new Set(hasBc ? ["texture-compression-bc"] : []),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => {
      const tex = {
        ...desc,
        createView: (vDesc) => {
          const view = { ...(vDesc || {}) };
          createdViews.push({ format: desc.format, viewDesc: vDesc });
          return view;
        },
        destroy: () => {},
      };
      createdTextures.push(tex);
      return tex;
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => {
        writeTexCalls.push({ format: dst.texture.format, dataLen: data.byteLength, layout, size });
      },
      submit: () => {},
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ format: dst.texture.format, src, size });
      },
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  });

  // 1) With texture-compression-bc: 64x64 BC1_RGBA_UNORM (133) -> 16x16 blocks * 8B = 2048B, bytesPerRow=128 (staging) / 256 (copyBufferToTexture)
  const exBc = createVulkanWebGPUExecutor({
    device: makeMockDevice(true),
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });
  const bc1Data = new Uint8Array(16 * 16 * 8); // 2048 bytes
  exBc.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 133, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 10, imageId: 10, viewType: 1, vkFormat: 133, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 10, width: 64, height: 64, mipLevel: 0, flags: 1, data: bc1Data },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 64, height: 64, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  const bc1Tex = createdTextures.find((t) => t.format === "bc1-rgba-unorm");
  assert.ok(bc1Tex);
  assert.deepEqual(bc1Tex.size, [64, 64, 1]);
  assert.equal(createdViews[0].viewDesc.format, "bc1-rgba-unorm");
  assert.equal(writeTexCalls.length, 1);
  assert.equal(writeTexCalls[0].format, "bc1-rgba-unorm");
  assert.equal(writeTexCalls[0].dataLen, 2048);
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 128);
  assert.equal(writeTexCalls[0].layout.rowsPerImage, 16);
  assert.deepEqual(writeTexCalls[0].size, [64, 64, 1]);

  assert.equal(copyBufToTexCalls.length, 1);
  assert.equal(copyBufToTexCalls[0].format, "bc1-rgba-unorm");
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[0].src.rowsPerImage, 16);
  assert.deepEqual(copyBufToTexCalls[0].size, [64, 64, 1]);

  // 2) Without texture-compression-bc: 133/134 degrade cleanly to rgba8unorm (no crash on upload)
  const exFallback = createVulkanWebGPUExecutor({
    device: makeMockDevice(false),
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });
  exFallback.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 133, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 11, imageId: 11, viewType: 1, vkFormat: 133, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 11, width: 64, height: 64, mipLevel: 0, flags: 1, data: bc1Data },
  ]);
  const fallbackTex = createdTextures.find((t) => t.format === "rgba8unorm");
  assert.ok(fallbackTex);
  assert.equal(createdViews[1].viewDesc.format, "rgba8unorm");
  assert.equal(writeTexCalls[1].format, "rgba8unorm");
  assert.equal(writeTexCalls[1].dataLen, 64 * 64 * 4);
  assert.equal(writeTexCalls[1].layout.bytesPerRow, 256);
  assert.equal(writeTexCalls[1].layout.rowsPerImage, 64);
});

test("VulkanWebGPUExecutor computes accurate texel strides and 256B copy alignment for r16float/rg16float/rgba16float/rgba32float", () => {
  const createdTextures = [];
  const writeTexCalls = [];
  const copyBufToTexCalls = [];
  const copyTexToBufCalls = [];

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => {
      const tex = { ...desc, createView: () => ({}), destroy: () => {} };
      createdTextures.push(tex);
      return tex;
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => {
        writeTexCalls.push({ format: dst.texture.format, dataLen: data.byteLength, layout, size });
      },
      submit: () => {},
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ format: dst.texture.format, src, size });
      },
      copyTextureToBuffer: (src, dst, size) => {
        copyTexToBufCalls.push({ format: src.texture.format, dst, size });
      },
      copyBufferToBuffer: () => {},
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  // 8x4 textures:
  // - r16float (vkFormat=76, 2B/texel -> 16B/row)
  // - rg16float (vkFormat=83, 4B/texel -> 32B/row)
  // - rgba16float (vkFormat=97, 8B/texel -> 64B/row)
  // - rgba32float (vkFormat=109, 16B/texel -> 128B/row)
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 8, height: 4, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 76, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 8, height: 4, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 83, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 8, height: 4, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 97, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 8, height: 4, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 109, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 1, width: 8, height: 4, mipLevel: 0, flags: 0, data: new Uint8Array(8 * 4 * 2) },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 2, width: 8, height: 4, mipLevel: 0, flags: 0, data: new Uint8Array(8 * 4 * 4) },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 3, width: 8, height: 4, mipLevel: 0, flags: 0, data: new Uint8Array(8 * 4 * 8) },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 4, width: 8, height: 4, mipLevel: 0, flags: 0, data: new Uint8Array(8 * 4 * 16) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 3, width: 8, height: 4, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 4, width: 8, height: 4, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 3, dstBufferId: 10, width: 8, height: 4, mipLevel: 0, arrayLayer: 0, dstOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 4, dstBufferId: 10, width: 8, height: 4, mipLevel: 0, arrayLayer: 0, dstOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  assert.equal(writeTexCalls.length, 4);
  assert.equal(writeTexCalls[0].format, "r16float");
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 16);
  assert.equal(writeTexCalls[1].format, "rg16float");
  assert.equal(writeTexCalls[1].layout.bytesPerRow, 32);
  assert.equal(writeTexCalls[2].format, "rgba16float");
  assert.equal(writeTexCalls[2].layout.bytesPerRow, 64);
  assert.equal(writeTexCalls[3].format, "rgba32float");
  assert.equal(writeTexCalls[3].layout.bytesPerRow, 128);

  assert.equal(copyBufToTexCalls.length, 2);
  assert.equal(copyBufToTexCalls[0].format, "rgba16float");
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[1].format, "rgba32float");
  assert.equal(copyBufToTexCalls[1].src.bytesPerRow, 256);

  assert.equal(copyTexToBufCalls.length, 2);
  assert.equal(copyTexToBufCalls[0].format, "rgba16float");
  assert.equal(copyTexToBufCalls[0].dst.bytesPerRow, 256);
  assert.equal(copyTexToBufCalls[1].format, "rgba32float");
  assert.equal(copyTexToBufCalls[1].dst.bytesPerRow, 256);
});

test("VulkanWebGPUExecutor clamps sampler minLod/maxLod, guards depth-stencil aspect views & mipLevelCount, and prevents depth RTT self-sampling", () => {
  const samplerDescs = [];
  const createdViews = [];
  const createdBindGroups = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var dTex: texture_depth_2d;\n@group(0) @binding(1) var dSmp: sampler_comparison;\n@fragment fn main() -> @location(0) vec4<f32> { let c = textureSampleCompare(dTex, dSmp, vec2<f32>(0.5), 0.5); return vec4<f32>(c); }\n`,
  );

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vDesc) => {
        const view = { ...(vDesc || {}), __texFmt: desc.format };
        createdViews.push({ texFmt: desc.format, viewDesc: vDesc });
        return view;
      },
      destroy: () => {},
    }),
    createSampler: (desc) => {
      samplerDescs.push(desc);
      return { ...desc };
    },
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: (desc) => {
      createdBindGroups.push(desc);
      return { desc };
    },
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // 1) Sampler minLod/maxLod clamping
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2, minLod: -2, maxLod: 1000 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 0, minFilter: 0, mipmapMode: 0, addressModeU: 2, addressModeV: 2, compareEnable: 1, compareOp: 3, minLod: 5, maxLod: 2 },
    // 2) depth24plus-stencil8 (129) with depth-only view (aspectMask=2) -> format: "depth24plus"
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x24, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 10, imageId: 10, viewType: 1, vkFormat: 129, aspectMask: 2, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    // 3) depth32float (126) with invalid stencil-only (aspectMask=4) -> clamped to depth-only; mipLevels=4, baseMipLevel=2, levelCount=10 -> mipLevelCount=2
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 4, imageType: 1, vkFormat: 126, usage: 0x24, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 11, imageId: 11, viewType: 1, vkFormat: 126, aspectMask: 4, baseMipLevel: 2, levelCount: 10, baseArrayLayer: 0, layerCount: 1 },
    // 4) MRT pass using image 10 as writable depth attachment while bindGroup 20 tries to sample viewId 10 -> RTT conflict falls back to dummy view
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 0, flags: 16, bufferId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 1, flags: 8, bufferOffset: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorCount: 1, colorImageIds: [12], depthImageId: 10, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 20, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(samplerDescs[0].lodMinClamp, 0);
  assert.equal(samplerDescs[0].lodMaxClamp, 32);
  assert.equal(samplerDescs[1].lodMinClamp, 5);
  assert.equal(samplerDescs[1].lodMaxClamp, 5);

  const v10 = createdViews.find((v) => v.texFmt === "depth24plus-stencil8");
  assert.equal(v10.viewDesc.aspect, "depth-only");
  assert.equal(v10.viewDesc.format, "depth24plus");

  const v11 = createdViews.find((v) => v.texFmt === "depth32float");
  assert.equal(v11.viewDesc.aspect, "depth-only");
  assert.equal(v11.viewDesc.baseMipLevel, 2);
  assert.equal(v11.viewDesc.mipLevelCount, 2);

  // Bind group bound during MRT pass must NOT bind view 10 (texFmt depth24plus-stencil8) while image 10 is writable depth attachment
  const boundTexEntry = createdBindGroups[0].entries.find((e) => e.binding === 0);
  assert.notEqual(boundTexEntry.resource.__texFmt, "depth24plus-stencil8");
});

test("VulkanWebGPUExecutor preserves compute pipeline, storageTexture bindGroups, and pushConstants across endCompute() and guards DISPATCH_INDIRECT", () => {
  const computeEvents = [];
  const csWgsl = new TextEncoder().encode(
    `// WGSL\n` +
      `@group(0) @binding(0) var outTex: texture_storage_2d<rgba8unorm, write>;\n` +
      `var<push_constant> pc: vec4<f32>;\n` +
      `@compute @workgroup_size(8, 8, 1) fn main() { textureStore(outTex, vec2<i32>(0, 0), pc); }\n`,
  );

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vDesc) => ({ ...(vDesc || {}), __texFmt: desc.format }),
      destroy: () => {},
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: (desc) => ({ desc }),
    createComputePipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {
        computeEvents.push("copyBufferToBuffer");
      },
      beginComputePass: () => {
        computeEvents.push("beginComputePass");
        return {
          setPipeline: () => computeEvents.push("setPipeline"),
          setBindGroup: (idx) => computeEvents.push(`setBindGroup:${idx}`),
          dispatchWorkgroups: (x, y, z) => computeEvents.push(`dispatch:${x},${y},${z}`),
          dispatchWorkgroupsIndirect: (_buf, off) => computeEvents.push(`dispatchIndirect:${off}`),
          end: () => computeEvents.push("endComputePass"),
        };
      },
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: csWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 10, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x08, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 5, imageId: 5, viewType: 1, vkFormat: 37, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 30, layoutId: 0, binding: 0, flags: 32, bufferId: 5 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x02 },
    // Bind compute group BEFORE binding pipeline -> must replay when pipeline binds
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 1, setIndex: 0, groupId: 30, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, stageFlags: 0x20, offset: 0, data: new Uint8Array(16) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 2, groupY: 2, groupZ: 1 },
    // Copy interrupts computePass via endCompute()
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
    // Subsequent indirect dispatch must re-open computePass, re-bind pipeline + pushConstants + set 0, and 4B-align offset
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 2, offset: 6 },
    // Out-of-bounds indirect dispatch (offset=60, 60+12=72 > 64) must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 2, offset: 60 },
  ]);

  assert.deepEqual(computeEvents, [
    "beginComputePass",
    "setPipeline",
    "setBindGroup:1",
    "setBindGroup:0",
    "dispatch:2,2,1",
    "endComputePass",
    "copyBufferToBuffer",
    "beginComputePass",
    "setPipeline",
    "setBindGroup:1",
    "setBindGroup:0",
    "dispatchIndirect:4",
    "endComputePass",
  ]);
});

test("VulkanWebGPUExecutor guards Query begin/end/writeTimestamp bounds & encoder-lock and aligns BC3/BC7 (137/138/145/146) 16B/block copies", () => {
  const queryEvents = [];
  const writeTexCalls = [];
  const copyBufToTexCalls = [];
  const copyTexToBufCalls = [];

  const mockDev = {
    features: new Set(["texture-compression-bc", "timestamp-query"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({
      ...desc,
      createView: () => ({}),
      destroy: () => {},
    }),
    createQuerySet: ({ type, count }) => ({ type, count, destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => {
        writeTexCalls.push({ format: dst.texture.format, dataLen: data.byteLength, layout, size });
      },
      submit: () => {},
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ format: dst.texture.format, src, size });
      },
      copyTextureToBuffer: (src, dst, size) => {
        copyTexToBufCalls.push({ format: src.texture.format, dst, size });
      },
      copyBufferToBuffer: () => {},
      writeTimestamp: (_qs, idx) => queryEvents.push(`writeTimestamp:${idx}`),
      resolveQuerySet: (_qs, first, count) => queryEvents.push(`resolveQuerySet:${first}+${count}`),
      beginRenderPass: () => ({
        setPipeline: () => {},
        draw: () => {},
        beginOcclusionQuery: (idx) => queryEvents.push(`beginOcclusion:${idx}`),
        endOcclusionQuery: () => queryEvents.push("endOcclusion"),
        end: () => queryEvents.push("endRenderPass"),
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // 1) Query pools: occlusion (pool 1, count=4) and timestamp (pool 2, count=2)
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 1, queryType: 0, queryCount: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 2, opKind: 1, queryType: 1, queryCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    // Valid beginQuery(1), duplicate beginQuery(2) ignored while active, Infinity/negative ignored
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 4, firstQuery: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 4, firstQuery: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 4, firstQuery: Number.POSITIVE_INFINITY },
    // writeTimestamp inside open renderPass must NOT call enc.writeTimestamp (encoder locked)
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 2, opKind: 6, firstQuery: 0, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 5, firstQuery: 1, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // writeTimestamp outside pass (valid index 1 vs out-of-range index 99 / negative)
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 2, opKind: 6, firstQuery: 1, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 2, opKind: 6, firstQuery: 99, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 2, opKind: 6, firstQuery: -1, queryCount: 1 },

    // 2) BC3 (137, 138) and BC7 (145, 146) 16x16 (4x4 blocks -> 4x4*16B = 256B, bytesPerRow=64 staging / 256 copy)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 137, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 138, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 145, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 13, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 146, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 10, width: 16, height: 16, mipLevel: 0, flags: 1, data: new Uint8Array(256) },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 13, width: 16, height: 16, mipLevel: 0, flags: 1, data: new Uint8Array(256) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 20, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 20, imageId: 11, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 20, imageId: 12, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 20, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, dstOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 12, dstBufferId: 20, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, dstOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  assert.deepEqual(queryEvents, [
    "beginOcclusion:1",
    "endOcclusion",
    "endRenderPass",
    "resolveQuerySet:1+1",
    "resolveQuerySet:0+1",
    "writeTimestamp:1",
    "resolveQuerySet:1+1",
  ]);

  assert.equal(writeTexCalls.length, 2);
  assert.equal(writeTexCalls[0].format, "bc3-rgba-unorm");
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 64);
  assert.equal(writeTexCalls[0].layout.rowsPerImage, 4);
  assert.equal(writeTexCalls[1].format, "bc7-rgba-unorm-srgb");
  assert.equal(writeTexCalls[1].layout.bytesPerRow, 64);
  assert.equal(writeTexCalls[1].layout.rowsPerImage, 4);

  assert.equal(copyBufToTexCalls.length, 2);
  assert.equal(copyBufToTexCalls[0].format, "bc3-rgba-unorm-srgb");
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[0].src.rowsPerImage, 4);
  assert.equal(copyBufToTexCalls[1].format, "bc7-rgba-unorm");
  assert.equal(copyBufToTexCalls[1].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[1].src.rowsPerImage, 4);

  assert.equal(copyTexToBufCalls.length, 2);
  assert.equal(copyTexToBufCalls[0].format, "bc3-rgba-unorm");
  assert.equal(copyTexToBufCalls[0].dst.bytesPerRow, 256);
  assert.equal(copyTexToBufCalls[0].dst.rowsPerImage, 4);
  assert.equal(copyTexToBufCalls[1].format, "bc7-rgba-unorm");
  assert.equal(copyTexToBufCalls[1].dst.bytesPerRow, 256);
  assert.equal(copyTexToBufCalls[1].dst.rowsPerImage, 4);
});

test("VulkanWebGPUExecutor handles stencil-only VK_CMD_CLEAR_ATTACHMENTS, empty rect/NaN clamping, and pipeline stencilOp/depthCompareOp", () => {
  const renderPasses = [];
  const createdPipelines = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { desc, getBindGroupLayout: () => ({}) };
    },
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return { setPipeline: () => {}, draw: () => {}, end: () => {} };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 1,
      vsModuleId: 1,
      fsModuleId: 2,
      depthEnable: 1,
      depthWriteEnable: 0,
      depthCompareOp: 4, // greater
      stencilTestEnable: 1,
      stencilFront: { compareOp: 2, failOp: 0, depthFailOp: 2, passOp: 3 }, // equal, keep, replace, increment-clamp
      stencilReadMask: 0xff,
      stencilWriteMask: 0x0f,
    },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x20, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorCount: 1, colorImageIds: [10], depthImageId: 11, width: 64, height: 64, flags: 2 },
    // Stencil-only clear (aspectMask=4) must clear stencil without clearing depth
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 4, stencil: 0x2a, depth: Number.NaN },
    // Empty rect clear must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: Number.NaN, rect: { width: 0, height: 10 }, clearR: 1, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createdPipelines[0].depthStencil.format, "depth24plus-stencil8");
  assert.equal(createdPipelines[0].depthStencil.depthWriteEnabled, false);
  assert.equal(createdPipelines[0].depthStencil.depthCompare, "greater");
  assert.deepEqual(createdPipelines[0].depthStencil.stencilFront, {
    compare: "equal",
    failOp: "keep",
    depthFailOp: "replace",
    passOp: "increment-clamp",
  });
  assert.equal(createdPipelines[0].depthStencil.stencilReadMask, 0xff);
  assert.equal(createdPipelines[0].depthStencil.stencilWriteMask, 0x0f);

  // renderPasses[0]: initial MRT pass; [1]: stencil-only clearPass; [2]: reopened pass (empty rect skipped -> no [3])
  assert.equal(renderPasses.length, 3);
  assert.equal(renderPasses[1].depthStencilAttachment.depthLoadOp, "load");
  assert.equal(renderPasses[1].depthStencilAttachment.stencilLoadOp, "clear");
  assert.equal(renderPasses[1].depthStencilAttachment.stencilClearValue, 0x2a);
});

test("VulkanWebGPUExecutor handles mipmapped cubemap/array BC4 (139/140) and BC5 (141/142) copies in COPY_BUFFER_TO_IMAGE and COPY_IMAGE_TO_BUFFER", () => {
  const writeTexCalls = [];
  const copyBufToTexCalls = [];
  const copyTexToBufCalls = [];

  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => {
        writeTexCalls.push({ format: dst.texture.format, mipLevel: dst.mipLevel, origin: dst.origin, dataLen: data.byteLength, layout, size });
      },
      submit: () => {},
    },
    createCommandEncoder: () => ({
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ format: dst.texture.format, mipLevel: dst.mipLevel, origin: dst.origin, src, size });
      },
      copyTextureToBuffer: (src, dst, size) => {
        copyTexToBufCalls.push({ format: src.texture.format, mipLevel: src.mipLevel, origin: src.origin, dst, size });
      },
      copyBufferToBuffer: () => {},
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  // 16x16 cubemap (6 layers, 4 mips) BC4_SNORM (140, 8B/block) and 16x16 2d-array (4 layers, 4 mips) BC5_SNORM (142, 16B/block)
  // Shadow buffer with enough bytes for multi-layer mip 3 (2x2 -> 4x4 physical, 1 block * 8B * 6 layers = 48B)
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 6, mipLevels: 4, imageType: 1, vkFormat: 140, usage: 0x04, flags: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 4, mipLevels: 4, imageType: 1, vkFormat: 142, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 4096, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 10, offset: 0, data: new Uint8Array(4096) },
    // Mip 3 (2x2) across 6 cubemap faces on BC4_SNORM -> shadow writeTexture path with 48B (8B/row * 1 row * 6 faces), copySize=[4,4,6]
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 1, width: 8, height: 8, mipLevel: 3, arrayLayer: 0, depth: 6, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    // Mip 1 (8x8) across 2 layers (layers 1..2) on BC5_SNORM -> 2*16B=32B/row * 2 rows * 2 layers = 128B, copySize=[8,8,2]
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 2, width: 8, height: 8, mipLevel: 1, arrayLayer: 1, depth: 2, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    // Readback mip 1 across 2 layers on BC5_SNORM (alignedBpr=256, rowsPerImage=2, copySize=[8,8,2])
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 2, dstBufferId: 10, width: 8, height: 8, mipLevel: 1, arrayLayer: 1, depth: 2, dstOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  assert.equal(writeTexCalls.length, 2);
  assert.equal(writeTexCalls[0].format, "bc4-r-snorm");
  assert.equal(writeTexCalls[0].mipLevel, 3);
  assert.equal(writeTexCalls[0].dataLen, 48);
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 8);
  assert.equal(writeTexCalls[0].layout.rowsPerImage, 1);
  assert.deepEqual(writeTexCalls[0].size, [4, 4, 6]);

  assert.equal(writeTexCalls[1].format, "bc5-rg-snorm");
  assert.equal(writeTexCalls[1].mipLevel, 1);
  assert.equal(writeTexCalls[1].origin.z, 1);
  assert.equal(writeTexCalls[1].dataLen, 128);
  assert.equal(writeTexCalls[1].layout.bytesPerRow, 32);
  assert.equal(writeTexCalls[1].layout.rowsPerImage, 2);
  assert.deepEqual(writeTexCalls[1].size, [8, 8, 2]);

  assert.equal(copyTexToBufCalls.length, 1);
  assert.equal(copyTexToBufCalls[0].format, "bc5-rg-snorm");
  assert.equal(copyTexToBufCalls[0].mipLevel, 1);
  assert.equal(copyTexToBufCalls[0].origin.z, 1);
  assert.equal(copyTexToBufCalls[0].dst.bytesPerRow, 256);
  assert.equal(copyTexToBufCalls[0].dst.rowsPerImage, 2);
  assert.deepEqual(copyTexToBufCalls[0].size, [8, 8, 2]);
});

test("VulkanWebGPUExecutor handles sRGB MSAA resolve, mip/array blit dstView, depth blit guard, and sRGB cross-format COPY_IMAGE", () => {
  const resolvePasses = [];
  const blitPasses = [];
  const copyTexCalls = [];
  const dstViewDescs = [];

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vDesc) => {
        if (vDesc) dstViewDescs.push({ fmt: desc.format, vDesc });
        return { ...(vDesc || {}), __texFmt: desc.format };
      },
      destroy: () => {},
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copyTexCalls.push({ src, dst, size }),
      beginRenderPass: (desc) => {
        if (desc.colorAttachments?.[0]?.resolveTarget) resolvePasses.push(desc);
        else blitPasses.push(desc);
        return { setPipeline: () => {}, setBindGroup: () => {}, draw: () => {}, end: () => {} };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // 1) MSAA 4x bgra8unorm-srgb (50) -> 1x bgra8unorm (44) resolve must pass format: "bgra8unorm-srgb" on dstView
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 50, samples: 4, usage: 0x14, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, samples: 1, usage: 0x14, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 1, dstImageId: 2, width: 32, height: 32, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
    // 2) depth32float (126) scaled blit must be skipped (never rendered as color attachment)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 32, height: 32, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x24, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 16, height: 16, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x24, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 3, dstImageId: 4, srcX0: 32, srcY0: 0, srcX1: 0, srcY1: 32, dstX0: 0, dstY0: 0, dstX1: 16, dstY1: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0, flags: 0 },
    // 3) COPY_IMAGE rgba8unorm (37) -> bgra8unorm (44) mip 1 layer 2 must blit via 2d single-mip/layer dstView instead of copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 32, height: 32, depthOrLayers: 4, mipLevels: 3, imageType: 1, vkFormat: 37, usage: 0x05, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 6, width: 32, height: 32, depthOrLayers: 4, mipLevels: 3, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 5, dstImageId: 6, srcX: 0, srcY: 0, srcZ: 0, dstX: 0, dstY: 0, dstZ: 2, width: 16, height: 16, srcMip: 1, dstMip: 1, depth: 1 },
  ]);

  assert.equal(resolvePasses.length, 1);
  assert.equal(resolvePasses[0].colorAttachments[0].resolveTarget.format, "bgra8unorm-srgb");

  // Depth scaled blit skipped; COPY_IMAGE sRGB mismatch used blitPasses[0] instead of copyTextureToTexture
  assert.equal(copyTexCalls.length, 0);
  assert.equal(blitPasses.length, 1);
  assert.equal(blitPasses[0].colorAttachments[0].view.baseMipLevel, 1);
  assert.equal(blitPasses[0].colorAttachments[0].view.baseArrayLayer, 2);
});

test("VulkanWebGPUExecutor repacks 64x64 BC1 (rawBpr=128) via GPU uploadScratch when bufferShadow is absent", () => {
  const copyBufToBufCalls = [];
  const copyBufToTexCalls = [];

  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, len) => {
        copyBufToBufCalls.push({ src, srcOff, dst, dstOff, len });
      },
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ src, dst, size });
      },
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  // Buffer 1 has NO bufferShadow (e.g. GPU-written or >64MiB or unshadowed staging), 64x64 BC1 (rawBpr = 128, 16 rows)
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 2048, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 133, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 1, width: 64, height: 64, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  assert.equal(copyBufToBufCalls.length, 16);
  for (let row = 0; row < 16; row++) {
    assert.equal(copyBufToBufCalls[row].srcOff, row * 128);
    assert.equal(copyBufToBufCalls[row].dstOff, row * 256);
    assert.equal(copyBufToBufCalls[row].len, 128);
  }
  assert.equal(copyBufToTexCalls.length, 1);
  assert.equal(copyBufToTexCalls[0].src.offset, 0);
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufToTexCalls[0].src.rowsPerImage, 16);
  assert.deepEqual(copyBufToTexCalls[0].size, [64, 64, 1]);
  ex.destroy();
});

test("VulkanWebGPUExecutor supports BC6H (143/144) + fallback, multi-draw indirect, and clamped dynamic vertex stride", () => {
  const createdTextures = [];
  const createdPipelines = [];
  const indirectCalls = [];
  const indexedIndirectCalls = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main(@location(0) pos: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(pos, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n`,
  );

  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    limits: { maxVertexBufferArrayStride: 2048 },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, createView: () => ({}), destroy: () => {} };
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { desc, getBindGroupLayout: () => ({}) };
    },
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        drawIndirect: (_b, off) => indirectCalls.push(off),
        drawIndexedIndirect: (_b, off) => indexedIndirectCalls.push(off),
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 143, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 144, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 256, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, attribMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 3, offset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offset: 0, indexType: 0 },
    // Dynamic vertex stride clamped to maxVertexBufferArrayStride (8192 -> 2048); invalid slot -1 ignored
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 7, value0: 0, value1: 8192 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 7, value0: -1, value1: 32 },
    // Multi-draw indirect (3 draws, stride=24) & indexed indirect (2 draws, stride=0 -> 20)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 1, offset: 0, drawCount: 3, stride: 24 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 1, offset: 80, drawCount: 2, stride: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.ok(createdTextures.some((t) => t.format === "bc6h-rgb-ufloat"));
  assert.ok(createdTextures.some((t) => t.format === "bc6h-rgb-float"));
  assert.equal(vkFormatToWebGpu(143, { features: new Set() }), "rgba8unorm");
  assert.equal(vkFormatToWebGpu(144, { features: new Set() }), "rgba8unorm");

  const dynPipe = createdPipelines.find((p) => p.vertex?.buffers?.[0]?.arrayStride === 2048);
  assert.ok(dynPipe);

  assert.deepEqual(indirectCalls, [0, 24, 48]);
  assert.deepEqual(indexedIndirectCalls, [80, 100]);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards negative dynamicOffset on unsized buffers and matches depth-only/stencil-only aspect views in MRT", () => {
  const boundDynOffsets = [];
  const renderPasses = [];

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<uniform> u: vec4<f32>;\n@fragment fn main() -> @location(0) vec4<f32> { return u; }\n`,
  );

  const mockDev = {
    features: new Set(),
    limits: { minUniformBufferOffsetAlignment: 256, minStorageBufferOffsetAlignment: 256 },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vDesc) => ({ ...(vDesc || {}), __texFmt: desc.format }),
      destroy: () => {},
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPasses.push(desc);
        return {
          setPipeline: () => {},
          setBindGroup: (_idx, _bg, dyn) => {
            if (dyn) boundDynOffsets.push(dyn[0]);
          },
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },
    // depth24plus-stencil8 image (10) with depth-only view (viewId=10) -> MRT depthStencilAttachment must NOT set stencilLoadOp
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 129, usage: 0x20, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 10, imageId: 10, viewType: 1, vkFormat: 129, aspectMask: 2, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    // stencil-only view (viewId=11) -> MRT must fall back to ensureDepthView instead of attaching stencil-only view
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 11, imageId: 10, viewType: 1, vkFormat: 129, aspectMask: 4, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x15, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 20, layoutId: 0, binding: 0, flags: 0, bufferId: 1, bufferOffset: 0, range: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorCount: 1, colorImageIds: [12], depthImageId: 10, width: 64, height: 64, flags: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    // Negative dynamicOffset (-256) must clamp to 0 (not wrap to 4294967040)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 20, flags: 2, dynamicOffset: -256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT, colorCount: 1, colorImageIds: [12], depthImageId: 11, width: 64, height: 64, flags: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(boundDynOffsets, [0]);
  assert.equal(renderPasses[0].depthStencilAttachment.view.aspect, "depth-only");
  assert.equal(renderPasses[0].depthStencilAttachment.stencilLoadOp, undefined);
  assert.notEqual(renderPasses[1].depthStencilAttachment.view.aspect, "stencil-only");
  ex.destroy();
});

test("VulkanWebGPUExecutor destroy() releases swapchain/scratch/blit/pipeline/bindGroup caches without leaks", () => {
  let destroyedBuffers = 0;
  let destroyedTextures = 0;
  let destroyedQueries = 0;

  const vsWgsl = new TextEncoder().encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsWgsl = new TextEncoder().encode(
    `// WGSL\n@group(0) @binding(0) var<uniform> u: vec4<f32>;\n@fragment fn main() -> @location(0) vec4<f32> { return u; }\n`,
  );

  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => { destroyedBuffers++; } }),
    createTexture: (desc) => ({
      ...desc,
      createView: () => ({}),
      destroy: () => { destroyedTextures++; },
    }),
    createQuerySet: ({ type, count }) => ({ type, count, destroy: () => { destroyedQueries++; } }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: () => {},
      copyTextureToTexture: () => {},
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 133, usage: 0x04, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 1, width: 64, height: 64, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, poolId: 1, opKind: 1, queryType: 0, queryCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, layoutId: 0, binding: 0, flags: 0, bufferId: 1, bufferOffset: 0, range: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, flags: 0, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1 },
  ]);

  ex.destroy();
  assert.ok(destroyedBuffers >= 1);
  assert.ok(destroyedTextures >= 2);
  assert.equal(destroyedQueries, 1);
  assert.equal(ex.state.swapchains.size, 0);
  assert.equal(ex.state.renderPipelineCache.size, 0);
  assert.equal(ex.state.bindGroupCache.size, 0);
  assert.equal(ex.state.shaderModuleCache.size, 0);
  assert.equal(ex.state.remappedShaderModules.size, 0);
  assert.equal(ex.state.blitBindGroupLayouts.size, 0);
  assert.equal(ex.state.uploadScratch, null);
  assert.equal(ex.state.readbackScratch, null);
  assert.equal(ex.state.depthTextureView, null);
});

test("VulkanWebGPUExecutor omits RENDER_ATTACHMENT on VK_CREATE_IMAGE BCn and clamps uploadScratch copyBufferToBuffer bounds", () => {
  const createdTextures = [];
  const copyBufToBufCalls = [];
  const copyBufToTexCalls = [];

  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, createView: () => ({}), destroy: () => {} };
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, len) => {
        copyBufToBufCalls.push({ srcOff, dstOff, len, srcSize: src.size });
      },
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ src, dst, size });
      },
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  // 1) VK_CREATE_IMAGE with BC1 (133) must NOT set RENDER_ATTACHMENT (0x10) or STORAGE_BINDING (0x08)
  // 2) Buffer size 512B for 64x64 BC1 (needs 2048B) must clamp copyBufferToBuffer to 4 rows (512B) without OOB
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 64, height: 64, mipLevels: 1, format: 133, usage: 0x0c },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 512, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 1, width: 64, height: 64, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ]);

  const bcTex = createdTextures.find((t) => t.format === "bc1-rgba-unorm");
  assert.ok(bcTex);
  assert.equal(bcTex.usage & 0x10, 0);
  assert.equal(bcTex.usage & 0x08, 0);
  assert.equal(copyBufToBufCalls.length, 4);
  for (const c of copyBufToBufCalls) {
    assert.ok(c.srcOff + c.len <= c.srcSize);
  }
  assert.equal(copyBufToTexCalls.length, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor handles BC1..BC7 (incl. bc3-rgba-unorm) NPOT mipmapped 4x4 block alignment and forbids RENDER_ATTACHMENT/STORAGE_BINDING/MSAA", () => {
  const createdTextures = [];
  const copyBufToTexCalls = [];

  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, createView: () => ({}), destroy: () => {} };
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ format: dst.texture.format, mipLevel: dst.mipLevel, src, size });
      },
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
  });

  // 1) All BC1..BC7 formats via VK_CREATE_IMAGE and VK_CREATE_IMAGE_EXT with usage=0x1f (incl. storage/render) and samples=4:
  //    must NEVER have RENDER_ATTACHMENT (0x10), STORAGE_BINDING (0x08), or sampleCount > 1
  const bcFormats = [131, 133, 135, 137, 139, 141, 143, 145];
  const cmds = [
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    ...bcFormats.map((fmt, i) => ({
      type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT,
      imageId: i + 1,
      width: 10,
      height: 10,
      depthOrLayers: 1,
      mipLevels: 10, // oversized -> clamped to floor(log2(12))+1 = 4
      imageType: 1,
      vkFormat: fmt,
      samples: 4,
      usage: 0x1f,
      flags: 0,
    })),
    // Also NPOT 10x10 bc3-rgba-unorm (137) via VK_CREATE_IMAGE + view + mip 0..3 COPY_BUFFER_TO_IMAGE
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 20, width: 10, height: 10, mipLevels: 10, samples: 4, format: 137, usage: 0x1f },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 20, imageId: 20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 4096, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, width: 10, height: 10, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, width: 5, height: 5, mipLevel: 1, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, width: 2, height: 2, mipLevel: 2, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 20, width: 1, height: 1, mipLevel: 3, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 0, rowsPerImage: 0 },
  ];
  ex.executeBatch(cmds);

  for (const t of createdTextures) {
    if (!t.format?.startsWith("bc")) continue;
    assert.deepEqual(t.size, [12, 12, 1]);
    assert.equal(t.mipLevelCount, 4);
    assert.equal(t.sampleCount, undefined);
    assert.equal(t.usage & 0x10, 0);
    assert.equal(t.usage & 0x08, 0);
  }

  assert.equal(copyBufToTexCalls.length, 4);
  assert.deepEqual(copyBufToTexCalls[0].size, [12, 12, 1]);
  assert.deepEqual(copyBufToTexCalls[1].size, [8, 8, 1]);
  assert.deepEqual(copyBufToTexCalls[2].size, [4, 4, 1]);
  assert.deepEqual(copyBufToTexCalls[3].size, [4, 4, 1]);
  ex.destroy();
});

test("VulkanWebGPUExecutor decodes and executes VK_CMD_BEGIN_RENDERING/END_RENDERING, SET_VIEWPORT_WITH_COUNT, SET_SCISSOR_WITH_COUNT, and PIPELINE_BARRIER2", () => {
  // 1) Binary decode checks for 0x136..0x13a
  const buf = new ArrayBuffer(64);
  const dv = new DataView(buf);
  const emptyStaging = new Uint8Array(0);
  const copyStaging = () => new Uint8Array(0);

  // VK_CMD_BEGIN_RENDERING (60B)
  dv.setUint32(8, 2, true); // colorCount
  dv.setUint32(12, 10, true); // color0
  dv.setUint32(16, 11, true); // color1
  dv.setUint32(28, 12, true); // depthImageId
  dv.setUint32(32, 320, true);
  dv.setUint32(36, 240, true);
  dv.setFloat32(40, 0.25, true);
  dv.setFloat32(44, 0.5, true);
  dv.setFloat32(48, 0.75, true);
  dv.setFloat32(52, 1.0, true);
  dv.setFloat32(56, 0.5, true); // depthClear
  const decBegin = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, 0x1e, 60, emptyStaging, copyStaging);
  assert.equal(decBegin.colorCount, 2);
  assert.deepEqual(decBegin.colorImageIds, [10, 11]);
  assert.equal(decBegin.depthImageId, 12);
  assert.equal(decBegin.depthClear, 0.5);

  const decEnd = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_END_RENDERING, 0, 8, emptyStaging, copyStaging);
  assert.equal(decEnd.type, WasmGpuVulkanOpcode.VK_CMD_END_RENDERING);

  // VK_CMD_SET_VIEWPORT_WITH_COUNT (36B)
  dv.setUint32(8, 2, true);
  dv.setFloat32(12, 4, true);
  dv.setFloat32(16, 100, true);
  dv.setFloat32(20, 120, true);
  dv.setFloat32(24, -80, true);
  dv.setFloat32(28, 0.1, true);
  dv.setFloat32(32, 0.9, true);
  const decVp = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT_WITH_COUNT, 0, 36, emptyStaging, copyStaging);
  assert.equal(decVp.count, 2);
  assert.equal(decVp.height, -80);

  // VK_CMD_SET_SCISSOR_WITH_COUNT (28B)
  dv.setUint32(8, 1, true);
  dv.setInt32(12, -10, true);
  dv.setInt32(16, 5, true);
  dv.setUint32(20, 500, true);
  dv.setUint32(24, 300, true);
  const decSc = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR_WITH_COUNT, 0, 28, emptyStaging, copyStaging);
  assert.equal(decSc.count, 1);
  assert.equal(decSc.x, -10);

  // VK_CMD_PIPELINE_BARRIER2 (24B)
  dv.setUint32(8, 1, true);
  dv.setUint32(12, 2, true);
  dv.setUint32(16, 3, true);
  dv.setUint32(20, 4, true);
  const decBar = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_PIPELINE_BARRIER2, 0, 24, emptyStaging, copyStaging);
  assert.equal(decBar.imageBarrierCount, 4);

  // 2) Execution + boundary guards
  const passLog = [];
  const viewports = [];
  const scissors = [];
  const renderPassDescs = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createComputePipeline: () => ({}),
    createRenderPipeline: () => ({}),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({ _texDesc: desc }),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginComputePass: () => {
        passLog.push("beginCompute");
        return {
          setPipeline: () => {},
          dispatchWorkgroups: () => passLog.push("dispatch"),
          end: () => passLog.push("endCompute"),
        };
      },
      beginRenderPass: (desc) => {
        renderPassDescs.push(desc);
        passLog.push("beginRender");
        return {
          setViewport: (...args) => viewports.push(args),
          setScissorRect: (...args) => scissors.push(args),
          setPipeline: () => {},
          draw: () => passLog.push("draw"),
          end: () => passLog.push("endRender"),
        };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 128, height: 128 },
    format: "bgra8unorm",
    nagaCompile: () => ({ wgsl: "@compute @workgroup_size(1) fn main() {}" }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 1, layoutId: 1, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 128, height: 128, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 128, height: 128, depthOrLayers: 1, vkFormat: 126, usage: 0x20, mipLevels: 1, imageType: 1, samples: 1 },
    // Compute dispatch -> PIPELINE_BARRIER2 must end compute pass before next dispatch
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PIPELINE_BARRIER2, flags: 0, dependencyFlags: 0, memoryBarrierCount: 1, bufferBarrierCount: 0, imageBarrierCount: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    // Dynamic rendering with color + depth, discard storeOps (flags: 2|8|16 = 0x1a), depthClear clamped
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING,
      flags: 0x1a,
      colorCount: 1,
      colorImageIds: [10],
      depthImageId: 11,
      width: 128,
      height: 128,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
      depthClear: 2.5,
    },
    // Valid viewport/scissor with count=2 (uses index 0, flips negative height, clamps negative/oversized)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT_WITH_COUNT, count: 2, x: 4, y: 100, width: 120, height: -80, minDepth: -1, maxDepth: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR_WITH_COUNT, count: 2, x: -10, y: 5, width: 500, height: 300 },
    // count=0 must be ignored without clobbering state or calling WebGPU
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT_WITH_COUNT, count: 0, x: 0, y: 0, width: 0, height: 0, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR_WITH_COUNT, count: 0, x: 0, y: 0, width: 0, height: 0 },
    // In-pass PIPELINE_BARRIER2 (flags=0) must NOT end active render pass
    { type: WasmGpuVulkanOpcode.VK_CMD_PIPELINE_BARRIER2, flags: 0, dependencyFlags: 1, memoryBarrierCount: 1, bufferBarrierCount: 0, imageBarrierCount: 0 },
    // Depth-only dynamic rendering auto-ends previous unclosed dynamic render pass
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING,
      flags: 2 | 4,
      colorCount: 0,
      colorImageIds: [],
      depthImageId: 11,
      width: 128,
      height: 128,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
      depthClear: 0.25,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.deepEqual(passLog, [
    "beginCompute",
    "dispatch",
    "endCompute",
    "beginCompute",
    "dispatch",
    "endCompute",
    "beginRender",
    "endRender",
    "beginRender",
    "endRender",
  ]);
  assert.equal(renderPassDescs.length, 2);
  assert.equal(renderPassDescs[0].colorAttachments[0].storeOp, "discard");
  assert.equal(renderPassDescs[0].depthStencilAttachment.depthClearValue, 1.0);
  assert.equal(renderPassDescs[0].depthStencilAttachment.depthStoreOp, "discard");
  assert.equal(renderPassDescs[1].colorAttachments.length, 0);
  assert.equal(renderPassDescs[1].depthStencilAttachment.depthLoadOp, "load");
  assert.equal(renderPassDescs[1].depthStencilAttachment.depthClearValue, 0.25);

  assert.equal(viewports.length, 2); // initial in rp0 + inherited in rp1
  assert.deepEqual(viewports[0], [4, 20, 120, 80, 0, 1]);
  assert.equal(scissors.length, 2);
  assert.deepEqual(scissors[0], [0, 5, 128, 123]);
  ex.destroy();
});

test("VulkanWebGPUExecutor syncs and invalidates bufferShadow across UPDATE_BUFFER, FILL_BUFFER, COPY_BUFFER, and COPY_IMAGE_TO_BUFFER for BC1/BC3/BC7", () => {
  // 1) Binary decode checks for VK_CMD_UPDATE_BUFFER (0x13b) and VK_CMD_FILL_BUFFER (0x13c)
  const cmdBuf = new ArrayBuffer(64);
  const dv = new DataView(cmdBuf);
  const staging = new Uint8Array([0xaa, 0xbb, 0xcc, 0xdd, 0x11, 0x22, 0x33, 0x44]);
  const copyStaging = (off, len) => staging.slice(off, off + len);

  dv.setUint32(8, 7, true); // bufferId
  dv.setBigUint64(16, 16n, true); // dstOffset
  dv.setUint32(24, 2, true); // stagingOffset
  dv.setUint32(28, 4, true); // dataBytes
  const decUpd = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, 0, 32, staging, copyStaging);
  assert.equal(decUpd.bufferId, 7);
  assert.equal(decUpd.dstOffset, 16);
  assert.deepEqual(Array.from(decUpd.data), [0xcc, 0xdd, 0x11, 0x22]);

  dv.setUint32(8, 7, true);
  dv.setBigUint64(16, 32n, true);
  dv.setBigUint64(24, 64n, true);
  dv.setUint32(32, 0x12345678, true);
  const decFill = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, 0, 36, staging, copyStaging);
  assert.equal(decFill.bufferId, 7);
  assert.equal(decFill.dstOffset, 32);
  assert.equal(decFill.sizeBytes, 64);
  assert.equal(decFill.data, 0x12345678);

  // 2) Execution: shadow sync on UPDATE_BUFFER + FILL_BUFFER -> BC3 writeTexture, then stale shadow invalidation on GPU COPY_BUFFER
  const writeTexCalls = [];
  const copyBufToBufCalls = [];
  const copyBufToTexCalls = [];
  const clearBufCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      clearBuffer: (buf, off, size) => clearBufCalls.push({ off, size }),
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => copyBufToBufCalls.push({ srcOff, dstOff, size }),
      copyBufferToTexture: (src, dst, size) => copyBufToTexCalls.push({ src, dst, size }),
      copyTextureToBuffer: () => {},
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => writeTexCalls.push({ data: new Uint8Array(data), layout, size }),
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  const stagingBytes = new Uint8Array(64).fill(0x55);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x05 }, // suballocated staging buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x05 }, // GPU-only buffer (no shadow)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 8, height: 8, depthOrLayers: 1, vkFormat: 137, usage: 0x04, mipLevels: 1, imageType: 1, samples: 1 }, // bc3-rgba-unorm (rawBpr=32)
    // Populate staging[0..64] via VK_UPLOAD_STAGING, overwrite [16..20] via VK_CMD_UPDATE_BUFFER, fill [20..36] via VK_CMD_FILL_BUFFER
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: stagingBytes },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 16, data: new Uint8Array([0xde, 0xad, 0xbe, 0xef]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 20, sizeBytes: 16, data: 0x04030201 },
    // Upload BC3 8x8 (rawBpr=32 % 256 !== 0) -> must hit updated shadow!
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 2 },
    // Now copy from GPU-only buffer 2 (no shadow) into staging buffer 1 -> MUST invalidate buffer 1's shadow!
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 2, dstBufferId: 1, srcOffset: 0, dstOffset: 0, sizeBytes: 64 },
    // Subsequent BC3 upload from buffer 1 must NOT hit stale shadow; must fall back to GPU uploadScratch copyBufferToBuffer + copyBufferToTexture!
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 2 },
    // Also test FILL_BUFFER with 0 uses clearBuffer and invalidates/updates shadow cleanly
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: stagingBytes },
    { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 0, sizeBytes: 0xffffffff, data: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 2 },
  ]);

  assert.equal(writeTexCalls.length, 2);
  assert.deepEqual(Array.from(writeTexCalls[0].data.subarray(16, 24)), [0xde, 0xad, 0xbe, 0xef, 0x01, 0x02, 0x03, 0x04]);
  assert.deepEqual(Array.from(writeTexCalls[1].data.subarray(0, 8)), [0, 0, 0, 0, 0, 0, 0, 0]);
  assert.equal(copyBufToTexCalls.length, 1); // middle upload bypassed stale shadow
  assert.equal(copyBufToBufCalls.length, 3); // 1 GPU COPY_BUFFER + 2 rows of BC3 uploadScratch repack
  assert.deepEqual(clearBufCalls, [{ off: 0, size: 256 }]);
  ex.destroy();
});

test("VulkanWebGPUExecutor isolates and resets BLEND_CONSTANTS, DEPTH_BIAS, DEPTH_BOUNDS, and STENCIL_REFERENCE across multi-object draws and submits", () => {
  // 1) Binary decode check for VK_CMD_SET_DEPTH_BOUNDS (0x13d)
  const buf = new ArrayBuffer(16);
  const dv = new DataView(buf);
  dv.setFloat32(8, -0.5, true);
  dv.setFloat32(12, 1.5, true);
  const decDb = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BOUNDS, 0, 16, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(decDb.minDepthBounds, -0.5);
  assert.equal(decDb.maxDepthBounds, 1.5);

  const createdPipelines = [];
  const blendCalls = [];
  const stencilCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { _desc: desc };
    },
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBlendConstant: (c) => blendCalls.push(c),
        setStencilReference: (r) => stencilCalls.push(r),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
    nagaCompile: () => ({ wgsl: "@vertex fn vs_main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); } @fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }" }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: validSpv, stageHint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: true, stencilTestEnable: true },
    // Submit 1: multi-object render pass with dynamic blend constants, stencil ref, depth bias, depth bounds
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: NaN, g: 0.25, b: Infinity, a: 0.75 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, faceMask: 3, reference: 0x123400ab },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: 2.6, clamp: 0.05, slopeFactor: 1.5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BOUNDS, minDepthBounds: -0.5, maxDepthBounds: 1.5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // Object 2 mid-pass updates
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: 1, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, faceMask: 3, reference: 7 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: 0, clamp: 0, slopeFactor: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    // Submit 2: creating a new pipeline after submit MUST NOT inherit stale depthBias from Submit 1,
    // and starting a new render pass MUST NOT re-apply Submit 1's blendConstant or stencilReference!
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 2, layoutId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: true },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.deepEqual(blendCalls, [
    { r: 0, g: 0.25, b: 0, a: 0.75 },
    { r: 1, g: 0, b: 0, a: 1 },
  ]);
  assert.deepEqual(stencilCalls, [0x123400ab, 7]);
  // Base pipeline 1, initial bind, Object 1 depthBias (3, 0.05, 1.5), Object 2 depthBias (0, 0, 0), and Submit 2 pipeline 2 (no depthBias!)
  assert.equal(createdPipelines.length, 5);
  assert.equal(createdPipelines[2].depthStencil.depthBias, 3);
  assert.equal(createdPipelines[2].depthStencil.depthBiasClamp, 0.05);
  assert.equal(createdPipelines[2].depthStencil.depthBiasSlopeScale, 1.5);
  assert.equal(createdPipelines[3].depthStencil.depthBias, 0);
  assert.equal(createdPipelines[4].depthStencil.depthBias, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor handles CLEAR_COLOR/DEPTH_STENCIL_IMAGE array/cube/stencil8 views and mid-pass SET_PRIMITIVE_TOPOLOGY/CULL_MODE/FRONT_FACE", () => {
  // 1) Binary decode checks for 0x13e..0x140
  const buf = new ArrayBuffer(16);
  const dv = new DataView(buf);
  dv.setUint32(8, 4, true); // triangle-strip
  const decTopo = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_PRIMITIVE_TOPOLOGY, 0, 12, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(decTopo.value, 4);
  dv.setUint32(8, 1, true); // front / cw
  const decCull = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_CULL_MODE, 0, 12, new Uint8Array(0), () => new Uint8Array(0));
  const decFf = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_SET_FRONT_FACE, 0, 12, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(decCull.value, 1);
  assert.equal(decFf.value, 1);

  const createViewCalls = [];
  const renderPassDescs = [];
  const createdPipelines = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { _desc: desc };
    },
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      dimension: desc.dimension || "2d",
      format: desc.format,
      createView: (vdesc) => {
        createViewCalls.push({ texFmt: desc.format, vdesc: vdesc || null });
        return { _vdesc: vdesc || null };
      },
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPassDescs.push(desc);
        return {
          setPipeline: () => {},
          setIndexBuffer: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
    nagaCompile: () => ({ wgsl: "@vertex fn vs_main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); } @fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }" }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: validSpv, stageHint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2 },
    // 2d-array color texture (6 layers) -> CLEAR_COLOR_IMAGE at mip=0, layer=0 must create 2d view (not reuse array view)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 6, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1, flags: 1 },
    // 2d-array depth24plus-stencil8 texture (2 layers) + stencil8 texture
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 32, height: 32, depthOrLayers: 2, vkFormat: 129, usage: 0x20, mipLevels: 1, imageType: 1, samples: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 32, height: 32, depthOrLayers: 1, vkFormat: 127, usage: 0x20, mipLevels: 1, imageType: 1, samples: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1, r: NaN, g: 0.5, b: 0.25, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 11, aspectMask: 3, depth: -1, stencil: 0x55, baseMipLevel: 0, baseArrayLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 12, aspectMask: 2, depth: 0.5, stencil: 0xaa, baseMipLevel: 0, baseArrayLayer: 0 },
    // Mid-pass dynamic topology, cullMode, frontFace switching WITHOUT re-binding pipeline
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_PRIMITIVE_TOPOLOGY, value: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_CULL_MODE, value: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_FRONT_FACE, value: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // Array color & depth clears forced 2d single-layer views
  assert.deepEqual(createViewCalls[0].vdesc, { dimension: "2d", baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1 });
  assert.deepEqual(createViewCalls[1].vdesc, { dimension: "2d", baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1 });
  // Clear render passes: color, depth24plus-stencil8 (clamped depth=0, stencil=0x55), stencil8 (no depthLoadOp)
  assert.equal(renderPassDescs[0].colorAttachments[0].clearValue.r, 0);
  assert.equal(renderPassDescs[1].depthStencilAttachment.depthClearValue, 0);
  assert.equal(renderPassDescs[1].depthStencilAttachment.stencilClearValue, 0x55);
  assert.equal(renderPassDescs[2].depthStencilAttachment.depthLoadOp, undefined);
  assert.equal(renderPassDescs[2].depthStencilAttachment.stencilClearValue, 0xaa);
  // Mid-pass dynamic state resolved final pipeline variant with triangle-strip, front, cw
  const lastPipe = createdPipelines[createdPipelines.length - 1];
  assert.equal(lastPipe.primitive.topology, "triangle-strip");
  assert.equal(lastPipe.primitive.cullMode, "front");
  assert.equal(lastPipe.primitive.frontFace, "cw");
  ex.destroy();
});

test("VulkanWebGPUExecutor clamps 3D texture depth>1, non-zero mipLevel/arrayLayer offsets, and OOB readback in COPY_BUFFER_TO_IMAGE / COPY_IMAGE_TO_BUFFER", () => {
  // 1) Binary decode checks for 48B depth + rowsPerImage
  const buf = new ArrayBuffer(48);
  const dv = new DataView(buf);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, 10, true);
  dv.setUint32(16, 64, true); // bufferOffset / dstOffset
  dv.setUint32(20, 32, true); // bytesPerRow
  dv.setUint32(24, 4, true);  // width
  dv.setUint32(28, 4, true);  // height
  dv.setUint32(32, 1, true);  // mipLevel
  dv.setUint32(36, 2, true);  // arrayLayer / z
  dv.setUint32(40, 3, true);  // depth
  dv.setUint32(44, 6, true);  // rowsPerImage
  const decC2i = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, 0, 48, new Uint8Array(0), () => new Uint8Array(0));
  const decI2b = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, 0, 48, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(decC2i.depth, 3);
  assert.equal(decC2i.rowsPerImage, 6);
  assert.equal(decI2b.depth, 3);
  assert.equal(decI2b.rowsPerImage, 6);

  const writeTexCalls = [];
  const copyBufToBufCalls = [];
  const copyBufToTexCalls = [];
  const copyTexToBufCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      depthOrArrayLayers: desc.size[2],
      dimension: desc.dimension || "2d",
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => copyBufToBufCalls.push({ srcOff, dstOff, size }),
      copyBufferToTexture: (src, dst, size) => copyBufToTexCalls.push({ src, dst, size }),
      copyTextureToBuffer: (src, dst, size) => copyTexToBufCalls.push({ src, dst, size }),
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: () => {},
      writeTexture: (dst, data, layout, size) => writeTexCalls.push({ dst, byteLength: data.byteLength, layout, size }),
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  // 3D rgba8unorm 16x16x8, 4 mips -> mip 1 is 8x8x4; mip 2 is 4x4x2
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 8, vkFormat: 37, usage: 0x07, mipLevels: 4, imageType: 2, samples: 1 },
    // 2D-array rgba8unorm 8x8 x 4 layers, 3 mips -> mip 2 is 2x2 x 4 layers (layers do NOT halve!)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 8, height: 8, depthOrLayers: 4, vkFormat: 37, usage: 0x07, mipLevels: 3, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x05 }, // tight readback buffer (256B)
    // Upload 3D mip 1 (8x8x4) starting at z=2, depth=5 -> clamped to z=2, copyD=2; exact shadow without trailing padding on last slice
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: new Uint8Array(32 * (8 * 1 + 8)) }, // rowsPerImage=8, totalRows=16 -> 512B
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 16, height: 16, depth: 5, mipLevel: 1, arrayLayer: 2, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 8 },
    // Uncompressed 3D mip 1 upload from GPU-only buffer 2 (no shadow, rawBpr=32 % 256 !== 0) -> must repack via uploadScratch
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 2, imageId: 10, width: 4, height: 2, depth: 2, mipLevel: 1, arrayLayer: 1, bufferOffset: 0, bytesPerRow: 16, rowsPerImage: 2 },
    // 2D-array mip 2 (2x2 x 4 layers): arrayLayer=3, depth=4 -> clamped to z=3, copyD=1 (array layers preserved!)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 11, dstBufferId: 2, dstOffset: 0, bytesPerRow: 256, width: 2, height: 2, depth: 4, mipLevel: 2, arrayLayer: 3 },
  ]);

  assert.equal(writeTexCalls.length, 1);
  assert.equal(writeTexCalls[0].dst.mipLevel, 1);
  assert.deepEqual(writeTexCalls[0].dst.origin, { x: 0, y: 0, z: 2 });
  assert.deepEqual(writeTexCalls[0].size, [8, 8, 2]);
  assert.equal(copyBufToTexCalls.length, 1);
  assert.deepEqual(copyBufToTexCalls[0].dst.origin, { x: 0, y: 0, z: 1 });
  assert.deepEqual(copyBufToTexCalls[0].size, [4, 2, 2]);
  assert.equal(copyBufToBufCalls.length, 5); // 4 rows uploadScratch (2x2 slices) + 1 in-bounds row readbackScratch (row 1 OOB on 256B buf skipped!)
  assert.equal(copyTexToBufCalls.length, 1);
  assert.equal(copyTexToBufCalls[0].src.mipLevel, 2);
  assert.deepEqual(copyTexToBufCalls[0].src.origin, { x: 0, y: 0, z: 3 });
  assert.deepEqual(copyTexToBufCalls[0].size, [2, 2, 1]);
  ex.destroy();
});

test("VulkanWebGPUExecutor attaches occlusionQuerySet, auto-closes unclosed queries, merges pendingResolve, and guards COPY_QUERY_POOL_RESULTS", () => {
  // 1) Binary decode checks for 0x141..0x145
  const buf = new ArrayBuffer(48);
  const dv = new DataView(buf);
  dv.setUint32(8, 3, true);  // poolId
  dv.setUint32(12, 1, true); // firstQuery
  dv.setUint32(16, 2, true); // queryCount
  dv.setUint32(20, 9, true); // dstBufferId
  dv.setBigUint64(24, 16n, true); // dstOffset
  dv.setBigUint64(32, 16n, true); // stride
  const decRst = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_RESET_QUERY_POOL, 0, 20, new Uint8Array(0), () => new Uint8Array(0));
  const decBeg = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, 0, 16, new Uint8Array(0), () => new Uint8Array(0));
  const decEnd = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_END_QUERY, 0, 16, new Uint8Array(0), () => new Uint8Array(0));
  const decTs = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_WRITE_TIMESTAMP, 0, 16, new Uint8Array(0), () => new Uint8Array(0));
  const decCopy = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CMD_COPY_QUERY_POOL_RESULTS, 0, 40, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(decRst.queryCount, 2);
  assert.equal(decBeg.firstQuery, 1);
  assert.equal(decEnd.poolId, 3);
  assert.equal(decTs.poolId, 3);
  assert.equal(decCopy.dstBufferId, 9);
  assert.equal(decCopy.dstOffset, 16);
  assert.equal(decCopy.stride, 16);

  const rpDescs = [];
  const occCalls = [];
  const resolveCalls = [];
  const copyBufCalls = [];
  const writeBufCalls = [];
  const fakeDevice = {
    features: new Set(["timestamp-query"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createQuerySet: (desc) => ({ type: desc.type, count: desc.count, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return {
          beginOcclusionQuery: (idx) => occCalls.push(`begin:${idx}`),
          endOcclusionQuery: () => occCalls.push("end"),
          end: () => occCalls.push("passEnd"),
        };
      },
      writeTimestamp: () => {},
      resolveQuerySet: (qs, first, count, dst, off) => resolveCalls.push({ type: qs.type, first, count, off }),
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => copyBufCalls.push({ srcOff, dstOff, size }),
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: (buf, off, data) => writeBufCalls.push({ off, byteLength: data.byteLength }),
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 1, queryType: 0, queryCount: 4 }, // occlusion
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 2, queryType: 1, queryCount: 4 }, // timestamp
    // Render pass with 2 occlusion queries: query 0 closed normally, query 1 left unclosed -> endRender() must auto-close!
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, poolId: 1, firstQuery: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_QUERY, poolId: 1, firstQuery: 0, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, poolId: 1, firstQuery: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_QUERY, poolId: 1, firstQuery: 1, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, poolId: 1, firstQuery: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // Copy strided results (stride=16) for queries 0..1 -> 2 copies of 8B at dstOff 0 and 16
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_QUERY_POOL_RESULTS, poolId: 1, firstQuery: 0, queryCount: 2, dstBufferId: 1, dstOffset: 0, stride: 16 },
    // Reset + OOB query index ignored
    { type: WasmGpuVulkanOpcode.VK_CMD_RESET_QUERY_POOL, poolId: 1, firstQuery: 0, queryCount: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, poolId: 1, firstQuery: 99 },
    // Timestamp write + copy
    { type: WasmGpuVulkanOpcode.VK_CMD_WRITE_TIMESTAMP, poolId: 2, firstQuery: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_QUERY_POOL_RESULTS, poolId: 2, firstQuery: 0, queryCount: 1, dstBufferId: 1, dstOffset: 32, stride: 8 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(rpDescs.length, 1);
  assert.equal(rpDescs[0].occlusionQuerySet?.type, "occlusion");
  assert.deepEqual(occCalls, ["begin:0", "end", "begin:1", "end", "begin:2", "end", "passEnd"]);
  // Merged pendingResolve resolved queries 0..1 together
  assert.deepEqual(resolveCalls[0], { type: "occlusion", first: 0, count: 2, off: 0 });
  // 2 strided occlusion copies (0, 16) + 1 packed timestamp copy (32)
  assert.deepEqual(copyBufCalls, [
    { srcOff: 0, dstOff: 0, size: 8 },
    { srcOff: 8, dstOff: 16, size: 8 },
    { srcOff: 0, dstOff: 32, size: 8 },
  ]);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards DRAW_INDIRECT/DRAW_INDEXED_INDIRECT stride/offset and 4B-aligns + grows PUSH_CONSTANTS", () => {
  const drawIndirectCalls = [];
  const drawIndexedIndirectCalls = [];
  const writeBufCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setIndexBuffer: () => {},
        draw: () => {},
        drawIndirect: (buf, off) => drawIndirectCalls.push(off),
        drawIndexedIndirect: (buf, off) => drawIndexedIndirectCalls.push(off),
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: (buf, off, data) => writeBufCalls.push({ off, byteLength: data.byteLength }),
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 128, usage: 0x10 }, // indirect buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x02 },  // index buffer
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, offsetBytes: 0, indexType: 0 },
    // Unaligned offset (10 -> 8) & unaligned stride (22 -> 20): bufSize=128 allows floor((128-8-16)/20)+1 = 6 draws
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDIRECT, bufferId: 1, offset: 10, stride: 22, drawCount: 10 },
    // Indexed indirect with stride=0 (defaults to 20) & offset=6 (aligned to 4): floor((128-4-20)/20)+1 = 6 draws
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 1, offset: 6, stride: 0, drawCount: 10 },
    // Unaligned 6B push constants -> writeBuffer must receive 4B-aligned 8B write on draw; large dstOffset (>256B) grows shadowPushData without TypeError
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 0, dataBytes: 6, data: new Uint8Array([1, 2, 3, 4, 5, 6]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 510, dataBytes: 5, data: new Uint8Array([7, 8, 9, 10, 11]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.deepEqual(drawIndirectCalls, [8, 28, 48, 68, 88, 108]);
  assert.deepEqual(drawIndexedIndirectCalls, [4, 24, 44, 64, 84, 104]);
  assert.equal(writeBufCalls[0].byteLength % 4, 0);
  assert.equal(writeBufCalls[0].byteLength, 8);
  assert.equal(writeBufCalls[1].byteLength % 4, 0);
  assert.equal(writeBufCalls[1].byteLength, 516);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards 3D mip z-clamping, cross-format 3D blit skip, and MSAA depth/stencil8 resolve in COPY_IMAGE/BLIT_IMAGE/RESOLVE_IMAGE", () => {
  const copyTexCalls = [];
  const resolvePasses = [];
  const blitPasses = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      depthOrArrayLayers: desc.size[2],
      dimension: desc.dimension || "2d",
      format: desc.format,
      createView: (vdesc) => ({ ...vdesc, format: vdesc?.format || desc.format }),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        if (desc.colorAttachments?.[0]?.resolveTarget) resolvePasses.push(desc);
        else blitPasses.push(desc);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      copyTextureToTexture: (src, dst, size) => copyTexCalls.push({ src, dst, size }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 3D rgba8unorm (37) 16x16x8, 4 mips -> mip 2 has depth 2
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 8, vkFormat: 37, usage: 0x07, mipLevels: 4, imageType: 2, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 8, vkFormat: 37, usage: 0x17, mipLevels: 4, imageType: 2, samples: 1 },
    // 3D bgra8unorm (44) -> cross-format 3D copy/blit must NOT call 2D blitTextureToTarget or invalid copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 16, height: 16, depthOrLayers: 8, vkFormat: 44, usage: 0x17, mipLevels: 4, imageType: 2, samples: 1 },
    // MSAA depth32float (126) & MSAA stencil8 (127) -> RESOLVE_IMAGE must be skipped
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 6, width: 16, height: 16, depthOrLayers: 1, vkFormat: 127, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 7, width: 16, height: 16, depthOrLayers: 1, vkFormat: 127, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    // Same-format 3D BLIT_IMAGE at mip 2 with srcLayer=5 -> clamped to z=1 (mip 2 depth=2)
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 1, dstImageId: 2, srcX0: 0, srcY0: 0, srcX1: 4, srcY1: 4, dstX0: 0, dstY0: 0, dstX1: 4, dstY1: 4, srcMip: 2, dstMip: 2, srcLayer: 5, dstLayer: 5, flags: 0 },
    // Cross-format 3D COPY_IMAGE & BLIT_IMAGE must be skipped cleanly
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 1, dstImageId: 3, srcX: 0, srcY: 0, srcZ: 0, dstX: 0, dstY: 0, dstZ: 0, width: 4, height: 4, srcMip: 2, dstMip: 2, depth: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 1, dstImageId: 3, srcX0: 0, srcY0: 0, srcX1: 4, srcY1: 4, dstX0: 0, dstY0: 0, dstX1: 4, dstY1: 4, srcMip: 2, dstMip: 2, srcLayer: 0, dstLayer: 0, flags: 0 },
    // MSAA depth & stencil8 resolve must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 4, dstImageId: 5, width: 16, height: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 6, dstImageId: 7, width: 16, height: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
  ]);

  assert.equal(copyTexCalls.length, 1);
  assert.equal(copyTexCalls[0].src.origin.z, 1);
  assert.equal(copyTexCalls[0].dst.origin.z, 1);
  assert.equal(blitPasses.length, 0);
  assert.equal(resolvePasses.length, 0);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards DISPATCH/DISPATCH_INDIRECT workgroups/offset and invalidates compute storage bufferShadow", () => {
  const dispatchCalls = [];
  const indirectCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: { maxComputeWorkgroupsPerDimension: 64 },
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createComputePipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        dispatchWorkgroups: (x, y, z) => dispatchCalls.push([x, y, z]),
        dispatchWorkgroupsIndirect: (buf, off) => indirectCalls.push(off),
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer: () => {}, submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
    nagaCompile: () => ({ wgsl: "@group(0) @binding(0) var<storage, read_write> data: array<u32>; @compute @workgroup_size(1) fn main() { data[0] = 1u; }" }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 1, layoutId: 1, csModuleId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 }, // storage buffer
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 32, usage: 0x40 }, // indirect buffer
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: new Uint8Array(16) },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP,
      groupId: 1,
      layoutId: 1,
      binding: 0,
      flags: 4,
      bufferId: 1,
      offset: 0,
      range: 64,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 1, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 1, setIndex: 0, groupId: 1 },
    // Zero/NaN/Infinity workgroup dimensions must be skipped cleanly; oversized clamped to 64
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 0, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: Infinity, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 100, groupY: 2, groupZ: 3 },
    // Indirect dispatch: unaligned offset (10 -> 8) allowed; OOB offset (24 on 32B buf -> needs 12B) skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 2, offset: 10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 2, offset: 24 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.deepEqual(dispatchCalls, [[64, 2, 3]]);
  assert.deepEqual(indirectCalls, [8]);
  // Compute storage buffer 1 shadow must be invalidated after compute dispatch
  assert.equal(ex.state.bufferShadow.has(1), false);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards MSAA/depth24plus readback, invalidates shadow on direct COPY_IMAGE_TO_BUFFER, and clears multi-mip/layer depth-stencil", () => {
  const copyTexToBufCalls = [];
  const depthClearPasses = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      depthOrArrayLayers: desc.size[2],
      dimension: desc.dimension || "2d",
      format: desc.format,
      createView: (vdesc) => ({ ...vdesc, format: desc.format }),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      copyTextureToBuffer: (src, dst, size) => copyTexToBufCalls.push({ src, dst, size }),
      beginRenderPass: (desc) => {
        depthClearPasses.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: { writeBuffer: () => {}, submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 4096, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: new Uint8Array(512) },
    // 1) MSAA color (samples=4) and depth24plus (129) must be skipped by COPY_IMAGE_TO_BUFFER
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x15, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 16, height: 16, depthOrLayers: 2, vkFormat: 129, usage: 0x25, mipLevels: 2, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 11, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0 },
    // 2) Direct 256B-aligned COPY_IMAGE_TO_BUFFER on 2D rgba8unorm with rowsPerImage=6 must succeed AND invalidate bufferShadow!
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 8, height: 4, depthOrLayers: 1, vkFormat: 37, usage: 0x05, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 12, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, rowsPerImage: 6, width: 8, height: 4, mipLevel: 0, arrayLayer: 0 },
    // 3) Multi-mip/layer depth-stencil clear (2 mips * 2 layers = 4 passes)
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, imageId: 11, aspectMask: 3, depth: 0.5, stencil: 1, baseMipLevel: 0, levelCount: 0xffffffff, baseArrayLayer: 0, layerCount: 0xffffffff },
  ]);

  assert.equal(copyTexToBufCalls.length, 1);
  assert.equal(copyTexToBufCalls[0].dst.bytesPerRow, 256);
  assert.equal(copyTexToBufCalls[0].dst.rowsPerImage, 6);
  assert.equal(ex.state.bufferShadow.has(1), false);
  assert.equal(depthClearPasses.length, 4);
  ex.destroy();
});

test("VulkanWebGPUExecutor handles d3d11-scene --bc3 --dynamic-vb multi-frame alpha-blended draws and BC3 256B repack", () => {
  const copyBufToBufCalls = [];
  const copyBufToTexCalls = [];
  const writeBufCalls = [];
  const drawIndexedCalls = [];
  let submitCalls = 0;
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      depthOrArrayLayers: desc.size[2],
      dimension: desc.dimension || "2d",
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => copyBufToBufCalls.push({ srcOff, dstOff, size }),
      copyBufferToTexture: (src, dst, size) => copyBufToTexCalls.push({ src, dst, size }),
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        drawIndexed: (ic, inst, fi, vo, finst) => drawIndexedCalls.push({ ic, inst, fi, vo, finst }),
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: (buf, off, data) => writeBufCalls.push({ off, byteLength: data.byteLength }),
      writeTexture: () => {},
      submit: () => submitCalls++,
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 256, height: 256 },
    format: "bgra8unorm",
    nagaCompile: () => ({
      wgsl: "@vertex fn vs_main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); } @fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }",
    }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: validSpv, stageHint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, blendEnable: 1, depthEnable: 1 },
    // 32x32 bc3-rgba-unorm (137) -> 8x8 blocks * 16B = 1024B, rawBpr=128 -> repacks to 256B via uploadScratch when shadow absent
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 1, vkFormat: 137, usage: 0x04, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x05 }, // GPU-only BC3 staging (no shadow)
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 512, usage: 0x02 },  // dynamic VB
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 128, usage: 0x02 },  // IB
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 32, height: 32, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 128, rowsPerImage: 8 },
    // Frame 1: dynamic VB update -> draw object 1 & object 2 -> present
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(128) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.06, g: 0.12, b: 0.25, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 36, vertexOffset: 24, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
    // Frame 2: dynamic VB update mid-batch -> flushes prior work if any, updates VB at offset 0, draws 2 objects again
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(128).fill(1) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.06, g: 0.12, b: 0.25, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: 36, vertexOffset: 24, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 1 },
  ]);

  assert.equal(copyBufToBufCalls.length, 8); // 8 block rows of BC3 32x32 repacked to 256B stride
  assert.equal(copyBufToTexCalls.length, 1);
  assert.equal(copyBufToTexCalls[0].src.bytesPerRow, 256);
  assert.equal(writeBufCalls.length, 2); // Frame 1 + Frame 2 dynamic VB writeBuffer
  assert.equal(drawIndexedCalls.length, 4);
  assert.equal(submitCalls, 2); // Frame 1 & 2 submits (non-conflicting dynamic VB upload skips mid-frame flush)
  ex.destroy();
});

test("VulkanWebGPUExecutor handles VK_CMD_FILL_BUFFER VK_WHOLE_SIZE inside active pass, 64-bit offset alignment, and UPDATE_BUFFER unaligned shadow", () => {
  const clearBufCalls = [];
  const writeBufCalls = [];
  let rpEnded = false;
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      clearBuffer: (buf, off, size) => {
        assert.equal(rpEnded, true);
        clearBufCalls.push({ off, size });
      },
      copyBufferToBuffer: () => {},
      beginRenderPass: () => ({
        end: () => {
          rpEnded = true;
        },
      }),
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: (buf, off, data) => writeBufCalls.push({ off, data: new Uint8Array(data) }),
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x05 },
    // Unaligned UPDATE_BUFFER (offset=2, len=3) -> 4B-aligned writeBuffer [0..8) with shadow preservation
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 2, data: new Uint8Array([0x11, 0x22, 0x33]) },
    // Start render pass, then FILL_BUFFER with VK_WHOLE_SIZE (0xffffffffffff) and unaligned dstOffset=6 -> 4, size=60 -> must endRender before clearBuffer!
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 6, sizeBytes: 0xffffffffffff, data: 0 },
  ]);

  assert.equal(writeBufCalls[0].off, 0);
  assert.deepEqual(Array.from(writeBufCalls[0].data), [0, 0, 0x11, 0x22, 0x33, 0, 0, 0]);
  assert.deepEqual(clearBufCalls, [{ off: 4, size: 60 }]);
  assert.deepEqual(Array.from(ex.state.bufferShadow.get(1).subarray(0, 8)), [0, 0, 0x11, 0x22, 0, 0, 0, 0]);
  ex.destroy();
});

test("VulkanWebGPUExecutor handles VK_CMD_NEXT_SUBPASS preserving loadOp=load, blendConstants, and stencilReference", () => {
  const rpDescs = [];
  const blendCalls = [];
  const stencilCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return {
          setBlendConstant: (c) => blendCalls.push(c),
          setStencilReference: (r) => stencilCalls.push(r),
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0.1, g: 0.2, b: 0.3, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_CONSTANTS, r: 0.5, g: 0.5, b: 0.5, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_STENCIL_REFERENCE, faceMask: 3, reference: 0x42 },
    { type: WasmGpuVulkanOpcode.VK_CMD_NEXT_SUBPASS, contents: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(rpDescs.length, 2);
  assert.equal(rpDescs[0].colorAttachments[0].loadOp, "clear");
  assert.equal(rpDescs[1].colorAttachments[0].loadOp, "load");
  assert.equal(blendCalls.length, 2);
  assert.deepEqual(stencilCalls, [0x42, 0x42]);
  ex.destroy();
});

test("VulkanWebGPUExecutor preserves occlusionQuerySet across CLEAR_ATTACHMENTS reopen, skips empty outside-pass stencil clear, and clamps negative RESOLVE_IMAGE mip/layer", () => {
  const rpDescs = [];
  const createViewCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createQuerySet: (desc) => ({ type: desc.type, count: desc.count, destroy: () => {} }),
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: (vdesc) => {
        createViewCalls.push(vdesc || null);
        return { _vdesc: vdesc || null };
      },
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return {
          beginOcclusionQuery: () => {},
          endOcclusionQuery: () => {},
          end: () => {},
        };
      },
      resolveQuerySet: () => {},
      copyBufferToBuffer: () => {},
      finish: () => ({}),
    }),
    queue: { writeBuffer: () => {}, submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_QUERY_OP, opKind: 1, poolId: 1, queryType: 0, queryCount: 2 },
    // Outside-pass stencil-only CLEAR_ATTACHMENTS must NOT call beginRenderPass({ colorAttachments: [] })!
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 4, stencil: 1 },
    // Render pass with occlusion query + mid-pass CLEAR_ATTACHMENTS -> reopened pass must preserve occlusionQuerySet
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: 0, r: 1, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_QUERY, poolId: 1, firstQuery: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_QUERY, poolId: 1, firstQuery: 0, queryCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    // COPY_QUERY_POOL_RESULTS with dstOffset >= bufSize must skip cleanly
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_QUERY_POOL_RESULTS, poolId: 1, firstQuery: 0, queryCount: 1, dstBufferId: 1, dstOffset: 128, stride: 8 },
    // RESOLVE_IMAGE with negative mip/layer -> clamped to 0 (never negative)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, vkFormat: 44, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 16, height: 16, depthOrLayers: 1, vkFormat: 44, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 10, dstImageId: 11, width: 16, height: 16, srcMip: -2, dstMip: -1, srcLayer: -3, dstLayer: -1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // 4 passes: initial, clearPass, reopenedPass, resolvePass (outside-pass stencil-only skipped!)
  assert.equal(rpDescs.length, 4);
  assert.equal(rpDescs[2].occlusionQuerySet?.type, "occlusion");
  // Resolve view mip/layer clamped to 0
  assert.equal(createViewCalls[0].baseMipLevel, 0);
  assert.equal(createViewCalls[0].baseArrayLayer, 0);
  assert.equal(createViewCalls[1].baseMipLevel, 0);
  assert.equal(createViewCalls[1].baseArrayLayer, 0);
  ex.destroy();
});

test("VulkanWebGPUExecutor enforces depthReadOnly/stencilReadOnly and NaN/clamp clearValue in VK_CMD_BEGIN_RENDERING and pass reopen", () => {
  const rpDescs = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: {},
    createTexture: (desc) => ({
      width: desc.size[0],
      height: desc.size[1],
      format: desc.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 37, usage: 0x14, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, vkFormat: 129, usage: 0x24, mipLevels: 1, imageType: 1, samples: 1 }, // depth24plus-stencil8
    // Dynamic rendering with depthReadOnly (32) + stencilReadOnly (64) + hasDepth (2) + NaN clear color & out-of-range depthClear
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING,
      flags: 2 | 32 | 64,
      colorCount: 1,
      colorImageIds: [10],
      depthImageId: 11,
      width: 64,
      height: 64,
      r: NaN,
      g: Infinity,
      b: -Infinity,
      a: 0.5,
      depthClear: -0.25,
    },
    // Reopen via NEXT_SUBPASS -> must NOT inject depthLoadOp/stencilLoadOp into read-only depthStencilAttachment!
    { type: WasmGpuVulkanOpcode.VK_CMD_NEXT_SUBPASS, contents: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(rpDescs.length, 2);
  assert.deepEqual(rpDescs[0].colorAttachments[0].clearValue, { r: 0, g: 0, b: 0, a: 0.5 });
  assert.equal(rpDescs[0].depthStencilAttachment.depthReadOnly, true);
  assert.equal(rpDescs[0].depthStencilAttachment.stencilReadOnly, true);
  assert.equal(rpDescs[0].depthStencilAttachment.depthLoadOp, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.depthStoreOp, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.depthClearValue, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.stencilLoadOp, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.stencilStoreOp, undefined);
  // Reopened pass preserves read-only without depthLoadOp/stencilLoadOp
  assert.equal(rpDescs[1].depthStencilAttachment.depthReadOnly, true);
  assert.equal(rpDescs[1].depthStencilAttachment.depthLoadOp, undefined);
  assert.equal(rpDescs[1].depthStencilAttachment.stencilLoadOp, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards COPY_IMAGE/BLIT_IMAGE depth/stencil aspectMask mismatches and forwards 3D origin.z/depthOrArrayLayers", () => {
  const copyTexCalls = [];
  const fakeDevice = {
    features: new Set(["depth32float-stencil8"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, extent) => {
        copyTexCalls.push({ src, dst, extent });
      },
      beginRenderPass: () => ({ end: () => {} }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 1: color rgba8unorm (37), 2: depth32float (126), 3: depth32float (126), 4: stencil8 (127), 5: stencil8 (127)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 16, height: 16, depthOrLayers: 1, vkFormat: 127, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 16, height: 16, depthOrLayers: 1, vkFormat: 127, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    // 6, 7: 3D rgba8unorm 16x16x8 (mip 1 -> 8x8x4)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 6, width: 16, height: 16, depthOrLayers: 8, vkFormat: 37, usage: 0x10, mipLevels: 2, imageType: 2, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 7, width: 16, height: 16, depthOrLayers: 8, vkFormat: 37, usage: 0x10, mipLevels: 2, imageType: 2, samples: 1 },
    // Invalid: depth <-> color, stencil aspect on depth32float, depth aspect on stencil8, color aspect on depth32float -> all skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 2, dstImageId: 1, width: 8, height: 8, srcX: 0, srcY: 0, dstX: 0, dstY: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 2, dstImageId: 1, srcX0: 0, srcY0: 0, srcX1: 8, srcY1: 8, dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 2, dstImageId: 3, width: 8, height: 8, srcX: 0, srcY: 0, dstX: 0, dstY: 0, aspectMask: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 4, dstImageId: 5, width: 8, height: 8, srcX: 0, srcY: 0, dstX: 0, dstY: 0, aspectMask: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 2, dstImageId: 3, srcX0: 0, srcY0: 0, srcX1: 8, srcY1: 8, dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8, aspectMask: 1 },
    // Valid: depth32float -> depth32float (aspectMask=2) and stencil8 -> stencil8 (aspectMask=4)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 2, dstImageId: 3, width: 8, height: 8, srcX: 0, srcY: 0, dstX: 0, dstY: 0, aspectMask: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 4, dstImageId: 5, srcX0: 0, srcY0: 0, srcX1: 8, srcY1: 8, dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8, aspectMask: 4 },
    // Valid: 3D BLIT_IMAGE with srcZ=1, dstZ=2, depth=3 at mip 1 (max depth=4 -> clamped to 2)
    { type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE, srcImageId: 6, dstImageId: 7, srcX0: 0, srcY0: 0, srcX1: 8, srcY1: 8, dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8, srcMip: 1, dstMip: 1, srcZ: 1, dstZ: 2, depth: 3 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(copyTexCalls.length, 3);
  assert.equal(copyTexCalls[0].src.texture.format, "depth32float");
  assert.equal(copyTexCalls[1].src.texture.format, "stencil8");
  assert.equal(copyTexCalls[2].src.origin.z, 1);
  assert.equal(copyTexCalls[2].dst.origin.z, 2);
  assert.equal(copyTexCalls[2].extent.depthOrArrayLayers, 2);
  ex.destroy();
});

test("VulkanWebGPUExecutor clamps sampler lodMinClamp <= lodMaxClamp <= 32 and guards maxAnisotropy with compare/unfilterable/unnormalized", () => {
  const samplerDescs = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({ width: d.size.width, height: d.size.height, createView: () => ({}), destroy: () => {} }),
    createSampler: (d) => {
      samplerDescs.push(d);
      return d;
    },
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({ beginRenderPass: () => ({ end: () => {} }), finish: () => ({}) }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // minLod=1000 (VK_LOD_CLAMP_NONE) must clamp to 32 so lodMinClamp <= lodMaxClamp
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 3, minLod: 1000, maxLod: 1000, maxAnisotropy: 32 },
    // compareEnable or unnormalizedCoordinates must suppress maxAnisotropy
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 1, minFilter: 1, mipmapMode: 1, compareEnable: true, compareOp: 1, maxAnisotropy: 8 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 3, magFilter: 1, minFilter: 1, mipmapMode: 1, unnormalizedCoordinates: true, maxAnisotropy: 8 },
  ]);

  assert.equal(samplerDescs.length, 3);
  assert.equal(samplerDescs[0].lodMinClamp, 32);
  assert.equal(samplerDescs[0].lodMaxClamp, 32);
  assert.equal(samplerDescs[0].addressModeU, "clamp-to-edge");
  assert.equal(samplerDescs[0].maxAnisotropy, 16);
  assert.equal(samplerDescs[1].compare, "less");
  assert.equal(samplerDescs[1].maxAnisotropy, undefined);
  assert.equal(samplerDescs[2].maxAnisotropy, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards CREATE_IMAGE_VIEW_EXT aspect/3D dimension and routes OOB 2D COPY_BUFFER_TO_IMAGE via uploadScratch", () => {
  const viewDescs = [];
  const copyBufToTexCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: (vd) => {
        viewDescs.push(vd);
        return vd || {};
      },
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: (src, dst, size) => {
        copyBufToTexCalls.push({ src, dst, size });
      },
      beginRenderPass: () => ({ end: () => {} }),
      finish: () => ({}),
    }),
    queue: { submit: () => {}, writeTexture: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 1: color rgba8unorm 2D, 2: stencil8 2D, 3: 3D rgba8unorm 8x8x4
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 1, vkFormat: 127, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 8, height: 8, depthOrLayers: 4, vkFormat: 37, usage: 0x10, mipLevels: 2, imageType: 2, samples: 1 },
    // stencil8 with depth aspectMask=2 -> clamped to "stencil-only", and viewType=1 (2d) on 3D texture (-> "3d")
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 12, imageId: 2, viewType: 1, vkFormat: 127, aspectMask: 2, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 13, imageId: 3, viewType: 1, vkFormat: 37, aspectMask: 1, baseMipLevel: 0, levelCount: 2, baseArrayLayer: 0, layerCount: 1 },
    // Undersized buffer (1024B) for 16x16 rgba8unorm (alignedBpr=256 * 16 = 4096B) -> routed via uploadScratch
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 20, sizeBytes: 1024, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 20, imageId: 1, bufferOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(viewDescs.length, 2);
  assert.equal(viewDescs[0].aspect, "stencil-only");
  assert.equal(viewDescs[1].dimension, "3d");
  assert.equal(viewDescs[1].baseArrayLayer, undefined);
  assert.equal(copyBufToTexCalls.length, 1);
  assert.equal(copyBufToTexCalls[0].src.buffer.size >= 4096, true);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards depth-stencil aspect in COPY_BUFFER_TO_IMAGE and COPY_IMAGE_TO_BUFFER (depth24plus-stencil8/depth32float-stencil8)", () => {
  const b2tCalls = [];
  const t2bCalls = [];
  const fakeDevice = {
    features: new Set(["depth32float-stencil8"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: (src, dst, size) => b2tCalls.push({ src, dst, size }),
      copyTextureToBuffer: (src, dst, size) => t2bCalls.push({ src, dst, size }),
      beginRenderPass: () => ({ end: () => {} }),
      finish: () => ({}),
    }),
    queue: { submit: () => {}, writeTexture: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16384, usage: 0x03 },
    // 10: depth24plus-stencil8 (129), 11: depth32float (126), 12: depth32float-stencil8 (130)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, vkFormat: 129, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 16, height: 16, depthOrLayers: 1, vkFormat: 130, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    // Skipped: depth32float B2T, depth24plus-stencil8 B2T without stencil aspectMask=4
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 11, bufferOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, bufferOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, aspectMask: 2 },
    // Allowed: depth32float-stencil8 B2T with stencil aspectMask=4
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 12, bufferOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, aspectMask: 4 },
    // Skipped: depth24plus-stencil8 T2B without stencil aspectMask=4
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, aspectMask: 2 },
    // Allowed: depth32float-stencil8 T2B (depth-only default and stencil-only)
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 12, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, aspectMask: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 12, dstBufferId: 1, dstOffset: 0, bytesPerRow: 256, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, aspectMask: 4 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(b2tCalls.length, 1);
  assert.equal(b2tCalls[0].dst.aspect, "stencil-only");
  assert.equal(t2bCalls.length, 2);
  assert.equal(t2bCalls[0].src.aspect, "depth-only");
  assert.equal(t2bCalls[1].src.aspect, "stencil-only");
  ex.destroy();
});

test("VulkanWebGPUExecutor omits depthLoadOp/depthStoreOp on stencil8 VK_CMD_BEGIN_RENDERING and skips empty render pass", () => {
  const rpDescs = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 32, height: 32, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 32, height: 32, depthOrLayers: 1, vkFormat: 127, usage: 0x20, mipLevels: 1, imageType: 1, samples: 1 }, // stencil8
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING,
      flags: 2,
      colorCount: 1,
      colorImageIds: [10],
      depthImageId: 11,
      width: 32,
      height: 32,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(rpDescs.length, 1);
  assert.equal(rpDescs[0].depthStencilAttachment.depthLoadOp, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.depthStoreOp, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.depthClearValue, undefined);
  assert.equal(rpDescs[0].depthStencilAttachment.stencilLoadOp, "clear");
  assert.equal(rpDescs[0].depthStencilAttachment.stencilStoreOp, "store");
  ex.destroy();
});

test("VulkanWebGPUExecutor strips blend on rgba32float target without float32-blendable and clamps viewport/scissor", () => {
  const pipeDescs = [];
  const viewports = [];
  const scissors = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (d) => {
      pipeDescs.push(d);
      return d;
    },
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setViewport: (...args) => viewports.push(args),
        setScissorRect: (...args) => scissors.push(args),
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "rgba32float",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0, blendEnable: true },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 109, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 }, // rgba32float
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [10], width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: -10, y: 0, width: 200, height: -32, minDepth: -0.5, maxDepth: 2.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: -8, y: 10, width: 100, height: 100 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(pipeDescs.length, 1);
  assert.equal(pipeDescs[0].fragment.targets[0].format, "rgba32float");
  assert.equal(pipeDescs[0].fragment.targets[0].blend, undefined);
  assert.deepEqual(viewports[0], [0, 0, 64, 32, 0, 1]);
  assert.deepEqual(scissors[0], [0, 10, 64, 54]);
  ex.destroy();
});

test("VulkanWebGPUExecutor hits fast GPUBindGroup cache inside RTT render pass when descriptor set has no RTT conflict and skips redundant setBindGroup", () => {
  let createBgCount = 0;
  const setBgCalls = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({
      getBindGroupLayout: () => ({}),
    }),
    createBindGroup: () => {
      createBgCount++;
      return { id: createBgCount };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: (setIdx, bg, dyn) => setBgCalls.push({ setIdx, bg, dyn: dyn ? [...dyn] : null }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
    nagaCompile: () => "@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x08 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, entries: [{ binding: 0, kind: "buffer", bufferId: 1, offset: 0, range: 64 }] },
    // Round 1 RTT pass: creates bind group once, binds once, second identical bind is skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [10], width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 1, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, groupId: 1, setIndex: 0, flags: 2, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, groupId: 1, setIndex: 0, flags: 2, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    // Round 2 RTT pass: hits fast bg.lastGpuBindGroup cache without calling createBindGroup again
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [10], width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 1, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, groupId: 1, setIndex: 0, flags: 2, dynamicOffset: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(createBgCount, 1);
  assert.equal(setBgCalls.length, 2);
  assert.equal(ex.getStats().bindGroupCacheHits >= 1, true);
  ex.destroy();
});

test("VulkanWebGPUExecutor skips MSAA VK_CMD_RESOLVE_IMAGE for non-resolvable uint/sint/32float formats", () => {
  const resolvePasses = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        resolvePasses.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 1,2: MSAA/1x rgba32float (109), 3,4: MSAA/1x rgba32uint (107), 5,6: MSAA/1x rgba8unorm (37)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 1, vkFormat: 109, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 1, vkFormat: 109, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 16, height: 16, depthOrLayers: 1, vkFormat: 107, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 16, height: 16, depthOrLayers: 1, vkFormat: 107, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 5, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 6, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 1, dstImageId: 2, width: 16, height: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 3, dstImageId: 4, width: 16, height: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_RESOLVE_IMAGE, srcImageId: 5, dstImageId: 6, width: 16, height: 16, srcMip: 0, dstMip: 0, srcLayer: 0, dstLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(resolvePasses.length, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor handles >65536B and unaligned VK_CMD_UPDATE_BUFFER and skips compressed/snorm VK_CMD_CLEAR_COLOR_IMAGE", () => {
  const writeBufCalls = [];
  const clearPasses = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        clearPasses.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: {
      submit: () => {},
      writeBuffer: (buf, off, data) => writeBufCalls.push({ buf, off, byteLength: data.byteLength }),
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  const bigPayload = new Uint8Array(70000);
  const unalignedPayload = new Uint8Array([1, 2, 3, 4, 5]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 80000, usage: 0x08 },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 0, data: bigPayload },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 2, data: unalignedPayload },
    // 10: bc4-r-snorm (140), 12: 2D rgba8unorm (37)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 16, height: 16, depthOrLayers: 1, vkFormat: 140, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 1, g: 0, b: 0, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 12, r: 0, g: 0, b: 1, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(writeBufCalls.length, 2);
  assert.equal(writeBufCalls[0].byteLength, 70000);
  assert.equal(writeBufCalls[1].off, 0);
  assert.equal(writeBufCalls[1].byteLength, 8);
  assert.equal(clearPasses.length, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor skips redundant VB/IB/compute-bindGroup calls and guards VK_CREATE_COMPUTE_PIPELINE errors", () => {
  const setVbCalls = [];
  const setIbCalls = [];
  const computeSetBgCalls = [];
  let computeCreateCalls = 0;
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createComputePipeline: () => {
      computeCreateCalls++;
      if (computeCreateCalls === 1) throw new Error("mock compute fail");
      return { getBindGroupLayout: () => ({}) };
    },
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setVertexBuffer: (slot, buf, off) => setVbCalls.push({ slot, off }),
        setIndexBuffer: (buf, fmt, off) => setIbCalls.push({ fmt, off }),
        drawIndexed: () => {},
        end: () => {},
      }),
      beginComputePass: () => ({
        setPipeline: () => {},
        setBindGroup: (idx) => computeSetBgCalls.push(idx),
        dispatchWorkgroups: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x20 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x08 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode("// WGSL\n@group(0) @binding(0) var<uniform> u: vec4<f32>;\n@compute @workgroup_size(1) fn main() {}\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0 },
    // First compute pipeline throws (guarded), second succeeds
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 2, csModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 3, csModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 1, entries: [{ binding: 0, kind: "buffer", bufferId: 2, offset: 0, range: 64 }] },
    // Graphics pass: repeated VB/IB binds skipped; offset change re-binds
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 0, colorImageIds: [], width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 1, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, offsetBytes: 16, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    // Compute pass: repeated bind group skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 3, bindPoint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, groupId: 1, setIndex: 0, bindPoint: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, groupId: 1, setIndex: 0, bindPoint: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH, groupX: 1, groupY: 1, groupZ: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(setVbCalls.length, 2);
  assert.equal(setVbCalls[0].off, 0);
  assert.equal(setVbCalls[1].off, 16);
  assert.equal(setIbCalls.length, 2);
  assert.equal(setIbCalls[0].off, 0);
  assert.equal(setIbCalls[1].off, 16);
  assert.equal(computeSetBgCalls.length, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor sanitizes BEGIN_RENDER_PASS clearValues, clamps PUSH_CONSTANTS & SET_DEPTH_BIAS, and surfaces SHADER_MODULE errors", () => {
  const rpDescs = [];
  const writeBufCalls = [];
  const pipeDescs = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (d) => {
      pipeDescs.push(d);
      return d;
    },
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        rpDescs.push(desc);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
    queue: {
      submit: () => {},
      writeBuffer: (buf, off, data) => writeBufCalls.push({ off, byteLength: data.byteLength }),
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    // Invalid SPIR-V increments shaderModuleErrors and does not crash
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new Uint8Array(8) },
    // Unaligned push constants -> 4-byte aligned writeBuffer
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 2, data: new Uint8Array([1, 2, 3]) },
    // NaN / Infinity depth bias -> sanitized to 0, slope=2.5 preserved
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: NaN, clamp: Infinity, slopeFactor: 2.5 },
    // NaN / Infinity clearColor in VK_CMD_BEGIN_RENDER_PASS -> sanitized to 0
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: NaN, g: Infinity, b: -Infinity, a: 0.75, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(ex.getStats().shaderModuleErrors, 1);
  assert.equal(writeBufCalls.length, 1);
  assert.equal(writeBufCalls[0].byteLength, 8);
  assert.equal(rpDescs.length, 1);
  assert.deepEqual(rpDescs[0].colorAttachments[0].clearValue, { r: 0, g: 0, b: 0, a: 0.75 });
  ex.destroy();
});

test("VulkanWebGPUExecutor deduplicates unchanged setViewport and setScissorRect calls inside a render pass", () => {
  let vpCount = 0;
  let scCount = 0;
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setViewport: () => { vpCount++; },
        setScissorRect: () => { scCount++; },
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [10], width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 64, height: 64, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 64, height: 64, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 64, height: 64 },
    // Changed viewport/scissor triggers re-emit
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 32, height: 32, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 32, height: 32 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(vpCount, 2);
  assert.equal(scCount, 2);
  ex.destroy();
});

test("VulkanWebGPUExecutor skips logGpuTrace string formatting when __fexGpuTrace is disabled", () => {
  const prevTrace = globalThis.__fexGpuTrace;
  const prevLog = globalThis.__fexGpuTraceLog;
  globalThis.__fexGpuTrace = false;
  globalThis.__fexGpuTraceLog = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  try {
    const ex = createVulkanWebGPUExecutor({
      device: fakeDevice,
      canvas: { width: 64, height: 64 },
      format: "bgra8unorm",
    });
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n") },
      { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 1, g: 0, b: 0, a: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1, width: 64, height: 64 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 1, bindPoint: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
      { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
    ]);
    assert.equal(globalThis.__fexGpuTraceLog.length, 0);
    ex.destroy();
  } finally {
    if (prevTrace === undefined) delete globalThis.__fexGpuTrace;
    else globalThis.__fexGpuTrace = prevTrace;
    if (prevLog === undefined) delete globalThis.__fexGpuTraceLog;
    else globalThis.__fexGpuTraceLog = prevLog;
  }
});

test("VulkanWebGPUExecutor VK_CMD_CLEAR_ATTACHMENTS respects depthReadOnly/stencilReadOnly and skips out-of-range colorAttachment", () => {
  const renderPassDescs = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        renderPassDescs.push(desc);
        return { end: () => {} };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, vkFormat: 129, usage: 0x20, mipLevels: 1, imageType: 1, samples: 1 },
    // Read-only depth (flag 32) + hasDepth (flag 2) + writable stencil pass
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 2 | 32, colorCount: 1, colorImageIds: [10], depthImageId: 11, stencilLoadOp: 1, stencilStoreOp: 1, width: 64, height: 64 },
    // Out-of-range colorAttachment (idx 2) on color-only clear should be a no-op (not split pass)
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 1, colorAttachment: 2, r: 1, g: 0, b: 0, a: 1 },
    // Stencil clear on depthReadOnly pass must not set depthLoadOp
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 4, stencil: 0x55 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // Initial pass + clearPass + reopenPass = 3 passes (out-of-range color clear did not split)
  assert.equal(renderPassDescs.length, 3);
  const clearDs = renderPassDescs[1].depthStencilAttachment;
  assert.equal(clearDs.depthLoadOp, undefined);
  assert.equal(clearDs.stencilLoadOp, "clear");
  assert.equal(clearDs.stencilClearValue, 0x55);
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_CMD_COPY_IMAGE skips 2D<->3D dimension mismatch and strips blend on dynamic rgba32float target", () => {
  const copies = [];
  const pipelines = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (desc) => {
      pipelines.push(desc);
      return {};
    },
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        draw: () => {},
        end: () => {},
      }),
      copyTextureToTexture: (src, dst, size) => {
        copies.push({ src, dst, size });
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 4, vkFormat: 37, usage: 0x3, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 4, vkFormat: 37, usage: 0x3, mipLevels: 1, imageType: 2, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 1, dstImageId: 2, width: 16, height: 16, depth: 1, aspectMask: 1 },
    // Dynamic blendEnable on rgba32float (vkFormat 109) without float32-blendable must omit blend
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 16, height: 16, depthOrLayers: 1, vkFormat: 109, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, blendEnable: true },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [3], width: 16, height: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_BLEND_ENABLE, blendEnable: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 1, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(copies.length, 0);
  const floatPipe = pipelines.find((p) => p.fragment?.targets?.[0]?.format === "rgba32float");
  assert.ok(floatPipe, "expected dynamic rgba32float pipeline variant");
  assert.equal(floatPipe.fragment.targets[0].blend, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_CMD_CLEAR_COLOR_IMAGE passes depthSlice for 3D mipmaps and VK_CMD_BEGIN_RENDERING sets depthSlice:0 for 3D attachment", () => {
  const passDescs = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        passDescs.push(desc);
        return {
          setViewport: () => {},
          setScissorRect: () => {},
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 3D texture: 8x8x4 with 2 mip levels (mip 0 has 4 slices, mip 1 has 2 slices)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 20, width: 8, height: 8, depthOrLayers: 4, vkFormat: 37, usage: 0x10, mipLevels: 2, imageType: 2, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 20, r: 0.25, g: 0.5, b: 0.75, a: 1, baseMipLevel: 0, levelCount: 2, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [20], width: 8, height: 8 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT_WITH_COUNT, count: 0, x: 0, y: 0, width: 4, height: 4, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR_WITH_COUNT, count: 0, x: 0, y: 0, width: 4, height: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_PRIMITIVE_TOPOLOGY, value: 4 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_CULL_MODE, value: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // 4 slices (mip 0) + 2 slices (mip 1) + 1 dynamic rendering pass = 7 passes
  assert.equal(passDescs.length, 7);
  assert.deepEqual(
    passDescs.slice(0, 6).map((d) => d.colorAttachments[0].depthSlice),
    [0, 1, 2, 3, 0, 1],
  );
  assert.equal(passDescs[6].colorAttachments[0].depthSlice, 0);
  ex.destroy();
});

test("VulkanWebGPUExecutor guards depth16unorm/depth32float buffer copies, dynamic MSAA resolveTarget, and DRAW_INDEXED bounds", () => {
  const passDescs = [];
  const b2tCalls = [];
  const t2bCalls = [];
  const drawIndexedCalls = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({ texFormat: d.format, samples: d.sampleCount ?? 1 }),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        passDescs.push(desc);
        return {
          setIndexBuffer: () => {},
          drawIndexed: (...args) => { drawIndexedCalls.push(args); },
          end: () => {},
        };
      },
      copyBufferToTexture: (src, dst, size) => { b2tCalls.push({ src, dst, size }); },
      copyTextureToBuffer: (src, dst, size) => { t2bCalls.push({ src, dst, size }); },
      finish: () => ({}),
    }),
    queue: { submit: () => {}, writeBuffer: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // depth16unorm (vkFormat 124) and depth32float (vkFormat 126)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 1, vkFormat: 124, usage: 0x3, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 1, vkFormat: 126, usage: 0x3, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, size: 1024, usage: 0x3 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 11, size: 2048, usage: 0x3 },
    // COPY_BUFFER_TO_IMAGE to depth16unorm & depth32float must be skipped
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 1, width: 16, height: 16, aspectMask: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 2, width: 16, height: 16, aspectMask: 2 },
    // COPY_IMAGE_TO_BUFFER from depth16unorm & depth32float is valid with depth-only aspect
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 1, dstBufferId: 11, width: 16, height: 16, bytesPerRow: 256, aspectMask: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 2, dstBufferId: 11, width: 16, height: 16, bytesPerRow: 256, aspectMask: 2 },
    // Dynamic rendering MSAA 4x -> 1x resolveTarget
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 32, height: 32, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 4, width: 32, height: 32, depthOrLayers: 1, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 1 },
    // Index buffer: 12 bytes = 6 uint16 indices
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 12, size: 12, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [3], resolveImageIds: [4], resolveMode: 1, width: 32, height: 32 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 12, indexType: 0, offsetBytes: 0 },
    // Negative vertexOffset (-2) and negative firstIndex (-5 -> clamped to 0)
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 6, instanceCount: 1, firstIndex: -5, vertexOffset: -2, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(b2tCalls.length, 0);
  assert.equal(t2bCalls.length, 2);
  assert.equal(t2bCalls[0].src.aspect, "depth-only");
  assert.equal(t2bCalls[1].src.aspect, "depth-only");
  assert.equal(passDescs.length, 1);
  assert.ok(passDescs[0].colorAttachments[0].resolveTarget, "expected MSAA resolveTarget");
  assert.equal(passDescs[0].colorAttachments[0].resolveTarget.samples, 1);
  assert.equal(drawIndexedCalls.length, 1);
  assert.deepEqual(drawIndexedCalls[0], [6, 1, 0, -2, 0]);
  ex.destroy();
});

test("VulkanWebGPUExecutor clamps vertexStride to maxVertexBufferArrayStride, guards COPY_IMAGE sRGB/DS, and checks DISPATCH_INDIRECT bounds", () => {
  const pipelines = [];
  const copies = [];
  const indirectDispatches = [];
  const fakeDevice = {
    features: new Set(),
    limits: { maxVertexBufferArrayStride: 2048, maxVertexBuffers: 8 },
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (desc) => {
      pipelines.push(desc);
      return {};
    },
    createComputePipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginComputePass: () => ({
        setPipeline: () => {},
        dispatchWorkgroupsIndirect: (buf, off) => {
          indirectDispatches.push({ size: buf.size, off });
        },
        end: () => {},
      }),
      copyTextureToTexture: (src, dst, size) => {
        copies.push({ srcFmt: src.texture.format, dstFmt: dst.texture.format, size });
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n") },
    // Oversized vertexStride (4099) must clamp to 2048
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0, attribMask: 1, vertexStride: 4099 },
    // Same-base sRGB copy (rgba8unorm -> rgba8unorm-srgb) is valid via copyTextureToTexture
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 16, height: 16, depthOrLayers: 1, vkFormat: 37, usage: 0x3, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 16, height: 16, depthOrLayers: 1, vkFormat: 43, usage: 0x3, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 1, dstImageId: 2, width: 16, height: 16, depth: 1, aspectMask: 1 },
    // DISPATCH_INDIRECT bounds: buffer size 24, unaligned offset 6 -> 4, OOB offset 16 -> skipped
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: new TextEncoder().encode("// WGSL\n@compute @workgroup_size(1) fn main() {}\n") },
    { type: WasmGpuVulkanOpcode.VK_CREATE_COMPUTE_PIPELINE, pipelineId: 2, csModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 2, bindPoint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 24, usage: 0x100 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 10, offset: 6 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DISPATCH_INDIRECT, bufferId: 10, offset: 16 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(pipelines.length, 1);
  assert.equal(pipelines[0].vertex.buffers[0].arrayStride, 2048);
  assert.equal(copies.length, 1);
  assert.equal(copies[0].srcFmt, "rgba8unorm");
  assert.equal(copies[0].dstFmt, "rgba8unorm-srgb");
  assert.deepEqual(indirectDispatches, [{ size: 24, off: 4 }]);
  ex.destroy();
});

test("VulkanWebGPUExecutor caches GPUSampler instances across identical VK_CREATE_SAMPLER descriptors", () => {
  let samplerCreateCount = 0;
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: (desc) => {
      samplerCreateCount++;
      return { id: samplerCreateCount, desc };
    },
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 1, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 0, addressModeV: 0, addressModeW: 0, maxAnisotropy: 4 },
    // Identical descriptor with different samplerId must hit samplerCache
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 2, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 0, addressModeV: 0, addressModeW: 0, maxAnisotropy: 4 },
    // Different compareEnable must create a new sampler
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 3, magFilter: 1, minFilter: 1, mipmapMode: 1, addressModeU: 2, addressModeV: 2, addressModeW: 2, compareEnable: true, compareOp: 3 },
  ]);

  assert.equal(samplerCreateCount, 2);
  ex.destroy();
});

test("VulkanWebGPUExecutor omits depthBias on line-list/point-list pipelines and dynamic topology overrides", () => {
  const pipelines = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: () => ({}),
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: (desc) => {
      pipelines.push(desc);
      return {};
    },
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n") },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: 2.0, clamp: 0.0, slopeFactor: 1.5 },
    // Line-list pipeline (flags bits 1..2 == 2 -> topoBits=2) must omit depthBias
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 0, flags: 4, depthEnable: true },
    // Triangle-list pipeline includes depthBias, but dynamic switch to line-list (value=1) strips it
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 2, vsModuleId: 1, fsModuleId: 0, flags: 0, depthEnable: true },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_PRIMITIVE_TOPOLOGY, value: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 2, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 2, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  assert.equal(pipelines.length, 3);
  assert.equal(pipelines[0].primitive.topology, "line-list");
  assert.equal(pipelines[0].depthStencil.depthBias, undefined);
  assert.equal(pipelines[1].depthStencil.depthBias, 2);
  assert.equal(pipelines[2].primitive.topology, "line-list");
  assert.equal(pipelines[2].depthStencil.depthBias, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor repacks unaligned multi-row mipmap COPY_BUFFER_TO_IMAGE via uploadScratch and shifts mip view dimensions", () => {
  const b2bCalls = [];
  const b2tCalls = [];
  const viewDescs = [];
  const passDescs = [];
  const fakeDevice = {
    features: new Set(),
    createShaderModule: () => ({}),
    createBuffer: (d) => ({ size: d.size, destroy: () => {} }),
    createTexture: (d) => ({
      width: d.size.width,
      height: d.size.height,
      depthOrArrayLayers: d.size.depthOrArrayLayers ?? 1,
      dimension: d.dimension ?? "2d",
      format: d.format,
      createView: (vd) => {
        if (vd) viewDescs.push(vd);
        return { vd };
      },
      destroy: () => {},
    }),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({}),
    createBindGroup: () => ({}),
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        passDescs.push(desc);
        return { end: () => {} };
      },
      copyBufferToBuffer: (src, soff, dst, doff, len) => {
        b2bCalls.push({ src, soff, dst, doff, len });
      },
      copyBufferToTexture: (src, dst, size) => {
        b2tCalls.push({ src, dst, size });
      },
      finish: () => ({}),
    }),
    queue: { submit: () => {} },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 64, height: 64 },
    format: "bgra8unorm",
  });

  ex.executeBatch([
    // 64x64 rgba8unorm with 4 mip levels, 6 layers; mip 2 is 16x16x2 (rawBpr = 64 != 256-aligned, copyD = 2)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 1, width: 64, height: 64, depthOrLayers: 6, vkFormat: 37, usage: 0x13, mipLevels: 4, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 16384, usage: 0x3 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 1, width: 16, height: 16, depth: 2, mipLevel: 2, bytesPerRow: 64, rowsPerImage: 16 },
    // MSAA 2d-array view request must clamp dimension to "2d"
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 32, height: 32, depthOrLayers: 2, vkFormat: 37, usage: 0x10, mipLevels: 1, imageType: 1, samples: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 101, imageId: 2, viewType: 5, vkFormat: 37, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 2 },
    // Mip 2 2D view (16x16) used in VK_CMD_BEGIN_RENDERING
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 100, imageId: 1, viewType: 1, vkFormat: 37, aspectMask: 1, baseMipLevel: 2, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, flags: 0, colorCount: 1, colorImageIds: [100], width: 16, height: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
  ]);

  // 2 layers * 16 rows = 32 rows repacked via copyBufferToBuffer with 256-byte dst stride
  assert.equal(b2bCalls.length, 32);
  assert.equal(b2bCalls[1].soff, 64);
  assert.equal(b2bCalls[1].doff, 256);
  assert.equal(b2tCalls.length, 1);
  assert.equal(b2tCalls[0].src.bytesPerRow, 256);
  assert.deepEqual(b2tCalls[0].size, [16, 16, 2]);
  // MSAA view clamped to "2d"
  assert.equal(viewDescs[0].dimension, "2d");
  // Mip 2 view has shifted 16x16 dimensions so BEGIN_RENDERING keeps it (not null)
  assert.equal(passDescs.length, 1);
  assert.ok(passDescs[0].colorAttachments[0], "expected mip 2 view to match 16x16 render pass");
  ex.destroy();
});

test("VulkanWebGPUExecutor updates clear color and dynamic VB offsets across Frame 0 and post-input interactive BC3 frames", () => {
  const passClearValues = [];
  const setVbCalls = [];
  const drawIndexedCalls = [];
  const createdTexFormats = [];
  const fakeDevice = {
    features: new Set(["texture-compression-bc"]),
    limits: { maxVertexBuffers: 8 },
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => {
      createdTexFormats.push(desc.format);
      return {
        width: desc.size[0],
        height: desc.size[1],
        depthOrArrayLayers: desc.size[2],
        dimension: desc.dimension || "2d",
        format: desc.format,
        createView: () => ({}),
        destroy: () => {},
      };
    },
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: () => {},
      beginRenderPass: (desc) => {
        passClearValues.push(desc.colorAttachments?.[0]?.clearValue ?? null);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          setVertexBuffer: (slot, buf, off) => setVbCalls.push({ slot, off }),
          setIndexBuffer: () => {},
          drawIndexed: (ic, inst, fi, vo, finst) => drawIndexedCalls.push({ ic, inst, fi, vo, finst }),
          end: () => {},
        };
      },
      finish: () => ({}),
    }),
    queue: {
      writeBuffer: () => {},
      writeTexture: () => {},
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({
    device: fakeDevice,
    canvas: { width: 256, height: 256 },
    format: "bgra8unorm",
    nagaCompile: () => ({
      wgsl: "@vertex fn vs_main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); } @fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }",
    }),
  });

  const validSpv = new Uint8Array(20);
  new DataView(validSpv.buffer).setUint32(0, 0x07230203, true);
  new DataView(validSpv.buffer).setUint32(4, 0x00010000, true);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: validSpv, stageHint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: validSpv, stageHint: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 1, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, blendEnable: 1, depthEnable: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, vkFormat: 137, usage: 0x04, mipLevels: 1, imageType: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 11, imageId: 10, viewType: 1, vkFormat: 137, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 1024, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 128, usage: 0x02 },
    // Frame 0: clear_bg + dynamic VB offset 0
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(128) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.0627, g: 0.1255, b: 0.251, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
    // Frame 1 (post-input active): clear_active + dynamic VB offset 128 -> 256 mid-pass
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 128, data: new Uint8Array(256).fill(2) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, loadOp: 1, r: 0.1, g: 0.75, b: 0.35, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 128 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, offsetBytes: 0, indexType: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 2, offsetBytes: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 1 },
  ]);

  assert.ok(createdTexFormats.includes("bc3-rgba-unorm"));
  assert.equal(passClearValues.length, 2);
  assert.ok(Math.abs(passClearValues[0].b - 0.251) < 1e-3);
  assert.ok(Math.abs(passClearValues[1].g - 0.75) < 1e-3);
  assert.deepEqual(
    setVbCalls.map((c) => [c.slot, c.off]),
    [
      [0, 0],
      [0, 128],
      [0, 256],
    ],
  );
  assert.equal(drawIndexedCalls.length, 3);
  ex.destroy();
});

test("VulkanWebGPUExecutor maps extended VkFormat/BCn/sRGB formats, reuses transferBuffer on undersized uploads, and deduplicates push-constant setBindGroup", () => {
  const bcDevice = { features: new Set(["texture-compression-bc"]) };
  const expected = {
    10: "r8snorm",
    13: "r8uint",
    14: "r8sint",
    17: "rg8snorm",
    20: "rg8uint",
    21: "rg8sint",
    38: "rgba8snorm",
    64: "rgb10a2unorm",
    68: "rgb10a2uint",
    74: "r16uint",
    75: "r16sint",
    81: "rg16uint",
    82: "rg16sint",
    95: "rgba16uint",
    96: "rgba16sint",
    101: "rg32uint",
    102: "rg32sint",
    123: "rgb9e5ufloat",
    125: "depth24plus",
    132: "bc1-rgba-unorm-srgb",
    136: "bc2-rgba-unorm-srgb",
    138: "bc3-rgba-unorm-srgb",
    146: "bc7-rgba-unorm-srgb",
  };
  for (const [vkFmt, wgpuFmt] of Object.entries(expected)) {
    assert.equal(vkFormatToWebGpu(Number(vkFmt), bcDevice), wgpuFmt);
  }

  const writeTexCalls = [];
  const mockDevice = {
    features: new Set(),
    limits: {},
    createTexture: (desc) => ({ desc, createView: () => ({}) }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ end: () => {} }),
      finish: () => ({}),
    }),
    queue: {
      writeTexture: (dst, data, layout, size) => {
        writeTexCalls.push({ dst, byteLength: data.byteLength, layout, size, buffer: data.buffer });
      },
      writeBuffer: () => {},
      submit: () => {},
    },
  };
  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 4, mipLevels: 1, format: 127, usage: 0x06 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 1, width: 16, height: 4, bytesPerRow: 0, rowsPerImage: 4, data: new Uint8Array(8) },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 1, width: 16, height: 4, bytesPerRow: 0, rowsPerImage: 4, data: new Uint8Array(8) },
  ]);
  assert.equal(writeTexCalls.length, 2);
  assert.equal(writeTexCalls[0].layout.bytesPerRow, 16); // stencil8 = 1 byte/texel
  assert.equal(writeTexCalls[0].byteLength, 64);
  assert.equal(writeTexCalls[0].buffer, writeTexCalls[1].buffer); // reused transferBuffer
  ex.destroy();
});

test("VulkanWebGPUExecutor caches blitBindGroups across frames and caches push-constant getBindGroupLayout", () => {
  let createBindGroupCalls = 0;
  let blitGetBglCalls = 0;
  let gfxGetBglCalls = 0;
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => {
      const view = { desc };
      return { desc, createView: () => view };
    },
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => {
      createBindGroupCalls++;
      return { desc };
    },
    createRenderPipeline: (desc) => {
      const isBlit = desc.vertex?.entryPoint === "vs_main";
      return {
        getBindGroupLayout: () => {
          if (isBlit) blitGetBglCalls++;
          else gfxGetBglCalls++;
          return {};
        },
      };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: {
      writeTexture: () => {},
      writeBuffer: () => {},
      submit: () => {},
    },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  // 1. Repeated VK_CMD_BLIT_IMAGE with same (srcImageId, dstFormat, filter) hits blitBindGroups
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x06 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 11, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x12 },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: 10,
      dstImageId: 11,
      srcX0: 0, srcY0: 0, srcX1: 16, srcY1: 16,
      dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8,
      filter: 1,
    },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: 10,
      dstImageId: 11,
      srcX0: 0, srcY0: 0, srcX1: 16, srcY1: 16,
      dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8,
      filter: 1,
    },
  ]);
  assert.equal(blitGetBglCalls, 1);
  assert.equal(createBindGroupCalls, 1);
  assert.equal(ex.getStats().bindGroupCacheHits, 1);

  // 2. Multiple push-constant slot rotations on a graphics pipeline call getBindGroupLayout once
  const vsPushWgsl = `// WGSL
var<push_constant> pc: vec4<f32>;
@vertex fn main() -> @builtin(position) vec4<f32> { return pc; }
`;
  const fsWgsl = `// WGSL
@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }
`;
  const enc = new TextEncoder();
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: enc.encode(vsPushWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: enc.encode(fsWgsl) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 20, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 16, height: 16, colorImageId: 11, clearColor: [0, 0, 0, 1] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 20, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, offset: 0, data: new Uint8Array(16) },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, offset: 0, data: new Uint8Array(16).fill(1) },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  assert.equal(gfxGetBglCalls, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor bounds blitBindGroups at 4096 and clears on destroy()", () => {
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => {
      const view = { desc };
      return { desc, createView: () => view };
    },
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: () => ({
      getBindGroupLayout: () => ({}),
    }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: {
      writeTexture: () => {},
      writeBuffer: () => {},
      submit: () => {},
    },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const cmds = [
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x12 },
  ];
  for (let id = 100; id < 100 + 4100; id++) {
    cmds.push({
      type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE,
      imageId: id,
      width: 16,
      height: 16,
      mipLevels: 1,
      format: 37,
      usage: 0x06,
    });
    cmds.push({
      type: WasmGpuVulkanOpcode.VK_CMD_BLIT_IMAGE,
      srcImageId: id,
      dstImageId: 1,
      srcX0: 0, srcY0: 0, srcX1: 16, srcY1: 16,
      dstX0: 0, dstY0: 0, dstX1: 8, dstY1: 8,
      filter: 1,
    });
  }
  ex.executeBatch(cmds);

  assert.equal(ex.state.blitBindGroups.size, 4096);
  const keys = Array.from(ex.state.blitBindGroups.keys());
  assert.equal(keys.length, 4096);

  ex.destroy();
  assert.equal(ex.state.blitBindGroups.size, 0);
  assert.equal(ex.state.blitBindGroupLayouts.size, 0);
});

test("VulkanWebGPUExecutor reuses batch scratch Maps and transferBuffer across UPDATE_BUFFER/FILL_BUFFER and clears caches on destroy()", () => {
  const OrigMap = globalThis.Map;
  const OrigUint8Array = globalThis.Uint8Array;
  const OrigUint32Array = globalThis.Uint32Array;
  const writes = [];
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => ({ desc, createView: () => ({ desc }), destroy: () => {} }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: {
      writeTexture: () => {},
      writeBuffer: (_buf, offset, data) => {
        const copy = new OrigUint8Array(data.byteLength);
        copy.set(new OrigUint8Array(data.buffer, data.byteOffset, data.byteLength));
        writes.push({ offset, bytes: copy });
      },
      submit: () => {},
    },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const payload = new OrigUint8Array([0x11, 0x22, 0x33]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 7, setLayoutIds: [] },
    { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 0, sizeBytes: 16, data: 0x01020304 },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 1, data: payload },
  ]);

  let mapCount = 0;
  let u8Count = 0;
  let u32Count = 0;
  globalThis.Map = class CountingMap extends OrigMap {
    constructor(...args) {
      mapCount += 1;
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
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 0, sizeBytes: 16, data: 0x05060708 },
      { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 1, data: payload },
    ]);
  } finally {
    globalThis.Map = OrigMap;
    globalThis.Uint8Array = OrigUint8Array;
    globalThis.Uint32Array = OrigUint32Array;
  }

  assert.equal(mapCount, 0);
  assert.equal(u8Count, 0);
  assert.equal(u32Count, 0); // reuses transferBufferU32 without allocating a Uint32Array view

  // Verify the second batch's FILL_BUFFER and unaligned UPDATE_BUFFER produced the expected bytes
  assert.equal(writes.length, 4);
  assert.deepEqual(Array.from(writes[2].bytes.subarray(0, 4)), [0x08, 0x07, 0x06, 0x05]);
  assert.equal(writes[3].offset, 0);
  assert.deepEqual(Array.from(writes[3].bytes), [0x08, 0x11, 0x22, 0x33]);

  ex.destroy();
  assert.equal(ex.state.pipelineLayouts.size, 0);
  assert.equal(ex.state.targetsCache.size, 0);
  assert.equal(ex.state.softBuffers.size, 0);
  assert.equal(ex.state.softFramebuffers.size, 0);
  assert.equal(ex.state.frameSwapchainTex, null);
  assert.equal(ex.state.frameSwapchainView, null);
  assert.equal(ex.state.depthBias, null);
});

test("VulkanWebGPUExecutor reuses viewport/scissor/VB scratch and guards out-of-range PUSH_CONSTANTS dstOffset", () => {
  const viewports = [];
  const scissors = [];
  const vbSets = [];
  const mockDevice = {
    features: new Set(),
    limits: { maxVertexBuffers: 8 },
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => ({ desc, createView: () => ({ desc }), destroy: () => {} }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: (x, y, w, h, minD, maxD) => viewports.push([x, y, w, h, minD, maxD]),
        setScissorRect: (x, y, w, h) => scissors.push([x, y, w, h]),
        setVertexBuffer: (slot, _buf, off) => vbSets.push([slot, off]),
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { writeTexture: () => {}, writeBuffer: () => {}, submit: () => {} },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const pcData = new Uint8Array(16).fill(0x2a);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 64, height: 64, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, colorImageId: 1, clearColor: [0, 0, 0, 1] },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 0, y: 0, width: 64, height: 64, minDepth: 0, maxDepth: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    // Out-of-range dstOffset >= 65536 must not grow shadowPushData to 64 KiB
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 70000, data: pcData },
    // In-range push constants without subarray allocation
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 0, data: pcData },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(ex.state.shadowPushData.byteLength, 256);
  assert.equal(ex.state.shadowPushData[0], 0x2a);
  assert.deepEqual(viewports, [[0, 0, 64, 64, 0, 1]]);
  assert.deepEqual(scissors, [[0, 0, 64, 64]]);

  // Repeated VB/viewport/scissor updates reuse cmdBoundVertexBuffers entry and scratch objects
  const OrigSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls += 1;
    return OrigSubarray.apply(this, args);
  };
  try {
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 64, height: 64, colorImageId: 1, clearColor: [0, 0, 0, 1] },
      { type: WasmGpuVulkanOpcode.VK_CMD_SET_VIEWPORT, x: 4, y: 4, width: 32, height: 32, minDepth: 0, maxDepth: 1 },
      { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 4, y: 4, width: 32, height: 32 },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 16 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    ]);
  } finally {
    Uint8Array.prototype.subarray = OrigSubarray;
  }

  assert.equal(subarrayCalls, 0);
  assert.deepEqual(viewports[1], [4, 4, 32, 32, 0, 1]);
  assert.deepEqual(scissors[1], [4, 4, 32, 32]);
  assert.deepEqual(vbSets, [[0, 0], [0, 16]]);
  ex.destroy();
});

test("VulkanWebGPUExecutor COPY_BUFFER_TO_IMAGE uses MRU buffer/image lookup and avoids subarray on full shadow", () => {
  const writeTexCalls = [];
  const copyTexToTexCalls = [];
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => ({ desc, createView: () => ({ desc }), destroy: () => {} }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => copyTexToTexCalls.push({ src, dst, size }),
      finish: () => ({}),
    }),
    queue: {
      writeTexture: (dst, data, layout, size) => writeTexCalls.push({ dst, byteLength: data.byteLength, layout, size }),
      writeBuffer: () => {},
      submit: () => {},
    },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const pixels = new Uint8Array(8 * 8 * 4).fill(0x77);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: pixels.byteLength, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 1, dstOffset: 0, data: pixels },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 37, usage: 0x16, samples: 1, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 8, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 43, usage: 0x16, samples: 1, flags: 0 },
  ]);

  const hitsBefore = ex.getStats().mruBufferHits;
  const OrigSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls += 1;
    return OrigSubarray.apply(this, args);
  };
  try {
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 10, width: 8, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 8 },
      { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 10, dstImageId: 11, width: 8, height: 8, srcX: 0, srcY: 0, dstX: 0, dstY: 0 },
    ]);
  } finally {
    Uint8Array.prototype.subarray = OrigSubarray;
  }

  assert.equal(subarrayCalls, 0);
  assert.ok(ex.getStats().mruBufferHits > hitsBefore);
  assert.equal(writeTexCalls.length, 1);
  assert.equal(writeTexCalls[0].byteLength, pixels.byteLength);
  // rgba8unorm (37) -> rgba8unorm-srgb (43) shares base format via stripSrgbSuffix and uses copyTextureToTexture
  assert.equal(copyTexToTexCalls.length, 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor bounds samplerCache at 1024 and deduplicates setIndexBuffer across DRAW_INDEXED and DRAW_INDEXED_INDIRECT", () => {
  let setIbCalls = 0;
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: (desc) => ({ desc }),
    createTexture: (desc) => ({ desc, createView: () => ({ desc }), destroy: () => {} }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setIndexBuffer: () => { setIbCalls += 1; },
        drawIndexed: () => {},
        drawIndexedIndirect: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { writeTexture: () => {}, writeBuffer: () => {}, submit: () => {} },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const cmds = [];
  for (let i = 0; i < 1030; i++) {
    cmds.push({
      type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER,
      samplerId: i + 1,
      magFilter: 1,
      minFilter: 1,
      mipmapMode: 1,
      minLod: 0,
      maxLod: i * 0.01,
    });
  }
  cmds.push(
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 256, usage: 0x05 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x08 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 16, height: 16, colorImageId: 1, clearColor: [0, 0, 0, 1] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 1, indexType: 0, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED_INDIRECT, bufferId: 2, offset: 0, drawCount: 1, stride: 20 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  );
  ex.executeBatch(cmds);

  assert.equal(ex.state.samplerCache.size, 1024);
  assert.equal(setIbCalls, 1);
  ex.destroy();
  assert.equal(ex.state.samplerCache.size, 0);
});

test("VulkanWebGPUExecutor avoids Set allocation in resolveDynamicGraphicsPipeline and bounds shaderModuleCache at 1024", () => {
  const mockDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createSampler: () => ({}),
    createTexture: (desc) => ({ desc, createView: () => ({ desc }), destroy: () => {} }),
    createBuffer: (desc) => ({ size: desc.size, destroy: () => {} }),
    createBindGroup: (desc) => ({ desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
    queue: { writeTexture: () => {}, writeBuffer: () => {}, submit: () => {} },
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDevice });
  const enc = new TextEncoder();
  const vsCode = enc.encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }\n");
  const fsCode = enc.encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n");

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2 },
  ]);

  const OrigSet = globalThis.Set;
  let setAllocs = 0;
  globalThis.Set = class CountingSet extends OrigSet {
    constructor(...args) {
      setAllocs += 1;
      super(...args);
    }
  };
  try {
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 16, height: 16, colorImageId: 1, clearColor: [0, 0, 0, 1] },
      { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 10, bindPoint: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    ]);
  } finally {
    globalThis.Set = OrigSet;
  }
  assert.equal(setAllocs, 0);

  // Verify shaderModuleCache is bounded at MAX_SHADER_CACHE (1024)
  const shaderCmds = [];
  for (let i = 0; i < 1030; i++) {
    shaderCmds.push({
      type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE,
      moduleId: 100 + i,
      code: enc.encode(`// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(${i}.0, 0.0, 0.0, 1.0); }\n`),
    });
  }
  ex.executeBatch(shaderCmds);
  assert.equal(ex.state.shaderModuleCache.size, 1024);

  ex.destroy();
  assert.equal(ex.state.shaderModuleCache.size, 0);
});

test("VulkanWebGPUExecutor destroys overwritten buffer/image IDs and unconfigures canvasContext + clears wgslCache on destroy()", () => {
  const destroyedBufferIds = [];
  const destroyedTextureIds = [];
  let nextBufTag = 0;
  let nextTexTag = 0;
  let unconfigureCount = 0;
  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => {
      const tag = ++nextBufTag;
      return { ...desc, tag, destroy: () => destroyedBufferIds.push(tag) };
    },
    createTexture: (desc) => {
      const tag = ++nextTexTag;
      return { ...desc, tag, createView: () => ({ tag }), destroy: () => destroyedTextureIds.push(tag) };
    },
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: () => {},
      copyBufferToTexture: () => {},
      copyTextureToTexture: () => {},
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvasContext: {
      configure: () => {},
      unconfigure: () => {
        unconfigureCount++;
      },
      getCurrentTexture: () => ({ width: 32, height: 32, createView: () => ({}) }),
    },
  });

  // Minimal valid SPIR-V header? Use // WGSL passthrough so wgslCache is populated cleanly.
  const wgsl = new TextEncoder().encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\n`,
  );
  ex.wgslCache.set("dummy-hash", "// WGSL cached");

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 10, dispHandle: 1, width: 32, height: 32, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 128, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 2, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 2, width: 32, height: 32, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 0, data: new Uint8Array(32) },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: wgsl },
  ]);

  // First buffer (tag=1) and first image (tag=3, after 2 swapchain images) must be destroyed on ID overwrite
  assert.deepEqual(destroyedBufferIds, [1]);
  assert.ok(destroyedTextureIds.includes(3));
  assert.ok(ex.wgslCache.size >= 1);

  ex.destroy();
  assert.equal(unconfigureCount, 1);
  assert.equal(ex.wgslCache.size, 0);
  assert.equal(ex.state.shadowPushData.byteLength, 0);
  assert.equal(ex.state.activeSwapchainId, 0);
  assert.equal(ex.state.inRenderPass, false);
  assert.equal(ex.state.lastDrawError, null);
  assert.equal(ex.state.stats.lastDrawError, null);
  assert.equal(ex.state.stats.lastClearColor, null);
  assert.equal(ex.state.buffers.size, 0);
  assert.equal(ex.state.images.size, 0);
});

test("VulkanWebGPUExecutor preserves >2GiB IB offsets, avoids copyNonShared alloc in PUSH_CONSTANTS, and uses MRU buffer in UPDATE_BUFFER", () => {
  const vbBinds = [];
  const ibBinds = [];
  const writeBuffers = [];
  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    queue: {
      writeBuffer: (buf, off, data) => writeBuffers.push({ buf, off, data: new Uint8Array(data) }),
      writeTexture: () => {},
      submit: () => {},
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setVertexBuffer: (slot, _buf, offset) => vbBinds.push({ slot, offset }),
        setIndexBuffer: (_buf, fmt, offset) => ibBinds.push({ fmt, offset }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDev });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 64, usage: 0x80 | 0x40 },
    // Repeated UPDATE_BUFFER hits getBufferFast MRU cache
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 10, dstOffset: 1, data: new Uint8Array([1, 2, 3]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_UPDATE_BUFFER, bufferId: 10, dstOffset: 4, data: new Uint8Array([4, 5, 6, 7]) },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 16, height: 16, colorImageId: 1, clearColor: [0, 0, 0, 1] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 10, offsetBytes: 17 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 10, indexType: 0, offsetBytes: 0x80000003 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 10, indexType: 1, offsetBytes: Infinity },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.deepEqual(vbBinds, [{ slot: 0, offset: 16 }]);
  assert.deepEqual(ibBinds, [
    { fmt: "uint16", offset: 0x80000002 },
    { fmt: "uint32", offset: 0 },
  ]);
  assert.ok(ex.state.stats.mruBufferHits >= 1);

  // PUSH_CONSTANTS writes from shadowPushData without allocating a fresh Uint8Array copy
  const OrigU8 = globalThis.Uint8Array;
  let u8Allocs = 0;
  globalThis.Uint8Array = function (...args) {
    u8Allocs++;
    return new OrigU8(...args);
  };
  const pushPayload = new OrigU8(16).fill(0xab);
  try {
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, width: 16, height: 16, colorImageId: 1, clearColor: [0, 0, 0, 1] },
      { type: WasmGpuVulkanOpcode.VK_CMD_PUSH_CONSTANTS, dstOffset: 0, data: pushPayload },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    ]);
  } finally {
    globalThis.Uint8Array = OrigU8;
  }
  // Note: mockDev.queue.writeBuffer above does `new Uint8Array(data)` (1 alloc), so executor itself made 0 Uint8Array allocs
  assert.equal(u8Allocs, 1);
  assert.equal(writeBuffers[writeBuffers.length - 1].data[0], 0xab);

  ex.destroy();
});

test("VulkanWebGPUExecutor bounds entry.variants at 256 and bounds layout caches at 1024", () => {
  const enc = new TextEncoder();
  const vsCode = enc.encode(
    `// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n`,
  );
  const fsCode = enc.encode(
    `// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\n`,
  );
  const mockDev = {
    features: new Set(),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setVertexBuffer: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDev, canvas: { width: 16, height: 16 } });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_VERTEX_LAYOUT, layoutId: 5, strideBytes: 12, attributes: [{ location: 0, format: 106, offset: 0 }] },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 10, vsModuleId: 1, fsModuleId: 2, vertexLayoutId: 5, depthEnable: true },
  ]);
  const entry = ex.state.pipelines.get(10);

  // >256 distinct dynamic depthBias values bound entry.variants at 256
  const varCmds = [
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 0, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 10 },
  ];
  for (let i = 1; i <= 260; i++) {
    varCmds.push(
      { type: WasmGpuVulkanOpcode.VK_CMD_SET_DEPTH_BIAS, constantFactor: i, clamp: 0, slopeFactor: 0 },
      { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    );
  }
  varCmds.push({ type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS });
  ex.executeBatch(varCmds);
  assert.equal(entry.variants.size, 256);

  // >1024 distinct descriptor set layouts / pipeline layouts bound caches at 1024
  const layoutCmds = [];
  for (let i = 0; i < 1030; i++) {
    layoutCmds.push(
      { type: WasmGpuVulkanOpcode.VK_CREATE_DESCRIPTOR_SET_LAYOUT, layoutId: 100 + i, bindingCount: i + 1, flags: 0 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 100 + i, setLayoutId: 100 + i, pushConstBytes: 16, flags: 0 },
    );
  }
  ex.executeBatch(layoutCmds);
  assert.equal(ex.state.bindGroupLayoutCache.size, 1024);
  assert.equal(ex.state.pipelineLayoutCache.size, 1024);

  ex.destroy();
});

test("VulkanWebGPUExecutor detects RTT self-sampling through imageViewId and repacks unaligned BC1 mipmap without shadow", () => {
  const enc = new TextEncoder();
  const vsCode = enc.encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsCode = enc.encode(
    `// WGSL\n@group(0) @binding(0) var tex0: texture_2d<f32>;\n@fragment fn main() -> @location(0) vec4<f32> { return textureLoad(tex0, vec2<i32>(0, 0), 0); }\n`,
  );
  const b2tCalls = [];
  const b2bCalls = [];
  const bgViews = [];
  const mockDev = {
    features: new Set(["texture-compression-bc"]),
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, tag: desc.size === 256 || desc.usage === (0x0008 | 0x0004) ? "scratch" : "src", destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vd) => ({ isDummy: desc.size?.[0] === 1 && desc.size?.[1] === 1, vd }),
      destroy: () => {},
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: (desc) => {
      bgViews.push(desc.entries[0]?.resource);
      return { desc };
    },
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, sOff, dst, dOff, len) => b2bCalls.push({ sOff, dOff, len }),
      copyBufferToTexture: (src, dst, size) => b2tCalls.push({ buf: src.buffer, bpr: src.bytesPerRow, size }),
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDev });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 11, width: 16, height: 16, mipLevels: 1, format: 133, usage: 0x04 },
    // Unaligned multi-row BC1 upload (16x16 -> rawBpr=32, 4 block rows, no bufferShadow) repacks via uploadScratch
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 1, imageId: 11, width: 16, height: 16, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 32, rowsPerImage: 4 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 16, height: 16, mipLevels: 1, format: 37, usage: 0x14 },
    // Create imageView 20 pointing to base imageId 10, bind base imageId 10 in group, and render to framebufferId 20
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 20, imageId: 10, viewType: 1, format: 37, aspectMask: 1, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 30, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 40, layoutId: 0, entries: [{ binding: 0, kind: 2, imageViewId: 10 }] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 20, width: 16, height: 16, loadOp: 1, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 30 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 40, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(b2bCalls.length, 4);
  assert.equal(b2tCalls.length, 1);
  assert.equal(b2tCalls[0].bpr, 256);
  // RTT conflict via imageViewId 20 -> base imageId 10 must substitute dummy view instead of real view
  assert.ok(bgViews.length >= 1);
  assert.equal(bgViews[bgViews.length - 1]?.isDummy, true);
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_CMD_BEGIN_RENDERING uses mip-shifted imageViewMeta size/sRGB format and tracks baseImageId for RTT", () => {
  const enc = new TextEncoder();
  const vsCode = enc.encode(
    `// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n`,
  );
  const fsCode = enc.encode(
    `// WGSL\n@group(0) @binding(0) var tex0: texture_2d<f32>;\n@fragment fn main() -> @location(0) vec4<f32> { return textureLoad(tex0, vec2<i32>(0, 0), 0); }\n`,
  );
  const pipelineDescs = [];
  const scissorCalls = [];
  const bgViews = [];
  const mockDev = {
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: (vd) => ({ isDummy: desc.size?.[0] === 1 && desc.size?.[1] === 1, vd }),
      destroy: () => {},
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: (desc) => {
      bgViews.push(desc.entries[0]?.resource);
      return { desc };
    },
    createRenderPipeline: (desc) => {
      pipelineDescs.push(desc);
      return { getBindGroupLayout: () => ({}) };
    },
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setBindGroup: () => {},
        setScissorRect: (x, y, w, h) => scissorCalls.push({ x, y, w, h }),
        draw: () => {},
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDev });
  ex.executeBatch([
    // Base 16x16 rgba8unorm (VkFormat 37) with 2 mip levels
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 16, height: 16, mipLevels: 2, format: 37, usage: 0x14 },
    // Mip-1 sRGB view (8x8 rgba8unorm-srgb, VkFormat 43)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW_EXT, viewId: 20, imageId: 10, viewType: 1, vkFormat: 43, aspectMask: 1, baseMipLevel: 1, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsCode },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 30, vsModuleId: 1, fsModuleId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 40, layoutId: 0, entries: [{ binding: 0, kind: 2, imageViewId: 10 }] },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, colorImageIds: [20], depthImageId: 0, width: 16, height: 16, flags: 0, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_SCISSOR, x: 0, y: 0, width: 16, height: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 30 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, bindPoint: 0, setIndex: 0, groupId: 40, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
  ]);

  // Scissor clamped to mip-1 8x8, pipeline target format is rgba8unorm-srgb, and RTT dummy view used
  assert.deepEqual(scissorCalls.at(-1), { x: 0, y: 0, w: 8, h: 8 });
  assert.equal(pipelineDescs.at(-1)?.fragment?.targets?.[0]?.format, "rgba8unorm-srgb");
  assert.equal(bgViews.at(-1)?.isDummy, true);
  ex.destroy();
});

test("VulkanWebGPUExecutor destroys previous swapchain offscreenTex/presentCopyTex/depthTex on VK_CREATE_SWAPCHAIN recreate", () => {
  let destroyedTexCount = 0;
  const mockDev = {
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createTexture: (desc) => ({
      ...desc,
      createView: () => ({}),
      destroy: () => {
        destroyedTexCount += 1;
      },
    }),
    createSampler: (desc) => ({ ...desc }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ end: () => {} }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({ device: mockDev });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 37, minImageCount: 2 },
  ]);
  const sc1 = ex.state.swapchains.get(1);
  sc1.offscreenTex = mockDev.createTexture({ size: [64, 64] });
  sc1.presentCopyTex = mockDev.createTexture({ size: [64, 64] });
  sc1.depthTex = mockDev.createTexture({ size: [64, 64] });

  // Recreate swapchain 1 at new size -> must destroy all 3 previous swapchain textures
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 128, height: 96, format: 37, minImageCount: 2 },
  ]);
  assert.equal(destroyedTexCount, 5);
  assert.equal(sc1.offscreenTex.destroyed, undefined);
  ex.destroy();
});

test("VulkanWebGPUExecutor includes GPUTextureUsage.COPY_SRC on swapchain canvasContext.configure and textures", () => {
  const configured = [];
  const createdTextures = [];
  const mockDev = {
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { createView: () => ({}), destroy: () => {} };
    },
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({ beginRenderPass: () => ({ end: () => {} }), finish: () => ({}) }),
  };
  const mockCanvas = { width: 0, height: 0 };
  const mockCanvasCtx = {
    configure: (desc) => configured.push(desc),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: mockCanvas,
    canvasContext: mockCanvasCtx,
    format: "bgra8unorm",
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 640, height: 480, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 640, height: 480, format: 44, usage: 0x10 },
  ]);

  assert.equal(configured.length, 1);
  assert.ok((configured[0].usage & 0x01) !== 0, "canvasContext.configure must include COPY_SRC (0x01)");
  assert.ok((configured[0].usage & 0x10) !== 0, "canvasContext.configure must include RENDER_ATTACHMENT (0x10)");
  assert.ok((configured[0].usage & 0x02) !== 0, "canvasContext.configure must include COPY_DST (0x02)");
  assert.ok(createdTextures.length >= 3);
  for (const desc of createdTextures) {
    assert.ok((desc.usage & 0x01) !== 0, "swapchain and created textures must include COPY_SRC (0x01)");
  }
  ex.destroy();
});

test("VulkanWebGPUExecutor handles d3d11-minigame color-only BGRA8 clear, non-indexed draw, copyImageToBuffer, and present", () => {
  const draws = [];
  const copyTexToTex = [];
  const copyTexToBuf = [];
  const clearColors = [];
  const presents = [];
  let submits = 0;

  const mockDev = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: {
      writeBuffer: () => {},
      writeTexture: () => {},
      submit: () => {
        submits++;
      },
    },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        clearColors.push(desc.colorAttachments[0].clearValue);
        return {
          setPipeline: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          setVertexBuffer: () => {},
          draw: (vc, ic, fv, fi) => draws.push({ vc, ic, fv, fi }),
          end: () => {},
        };
      },
      copyTextureToTexture: (src, dst, size) => copyTexToTex.push({ src, dst, size }),
      copyTextureToBuffer: (src, dst, size) => copyTexToBuf.push({ src, dst, size }),
      copyBufferToBuffer: () => {},
      finish: () => ({}),
    }),
  };

  const mockCanvas = { width: 0, height: 0 };
  const mockCanvasCtx = {
    configure: () => {},
    getCurrentTexture: () => ({
      width: 640,
      height: 480,
      createView: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: mockCanvas,
    canvasContext: mockCanvasCtx,
    format: "bgra8unorm",
    onPresent: (info) => presents.push(info),
  });

  const dummySpirv = new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 7, width: 640, height: 480, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 640, height: 480, format: 44, usage: 0x10 | 0x01 | 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, imageViewId: 11, imageId: 10, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 12, width: 640, height: 480, format: 44, usage: 0x01 | 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 20, size: 64 * 24, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 21, size: 640 * 480 * 4, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 30, code: dummySpirv },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 31, code: dummySpirv },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 40, setLayouts: [] },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 50,
      layoutId: 40,
      vsModuleId: 30,
      psModuleId: 31,
      vertexBindings: [{ binding: 0, stride: 24, inputRate: 0 }],
      vertexAttributes: [
        { location: 0, binding: 0, format: 103, offset: 0 },
        { location: 1, binding: 0, format: 109, offset: 8 },
      ],
      colorFormats: [44],
      depthFormat: 0,
      topology: 3,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 11, flags: 1, width: 640, height: 480, r: 0.06, g: 0.11, b: 0.22, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 50 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, buffers: [{ bufferId: 20, offset: 0 }] },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 66, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE, srcImageId: 10, dstImageId: 12, width: 640, height: 480 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 12, dstBufferId: 21, width: 640, height: 480, bytesPerRow: 2560, rowsPerImage: 480 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, srcImageId: 10, dispHandle: 7 },
  ]);

  assert.equal(clearColors.length, 1);
  assert.ok(Math.abs(clearColors[0].b - 0.22) < 1e-5);
  assert.equal(draws.length, 1);
  assert.equal(draws[0].vc, 66);
  assert.equal(copyTexToTex.length, 2); // VK_CMD_COPY_IMAGE + VK_QUEUE_PRESENT
  assert.equal(copyTexToBuf.length, 1);
  assert.deepEqual(copyTexToBuf[0].size, [640, 480, 1]);
  assert.equal(copyTexToBuf[0].dst.bytesPerRow, 2560);
  assert.equal(presents.length, 1);
  assert.ok(submits >= 1);
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_QUEUE_PRESENT enforces strict swapchain image identity and blits if copyTextureToTexture throws", () => {
  const copyCalls = [];
  const blitPasses = [];
  let shouldThrowCopy = false;
  let nextTexId = 1;
  const mockDev = {
    createTexture: (desc) => ({ id: nextTexId++, ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        blitPasses.push(desc);
        return {
          setPipeline: () => {},
          setBindGroup: () => {},
          setViewport: () => {},
          setScissorRect: () => {},
          draw: () => {},
          end: () => {},
        };
      },
      copyTextureToTexture: (src, dst, size) => {
        copyCalls.push({ srcTex: src.texture, dst, size });
        if (shouldThrowCopy) {
          throw new Error("copyTextureToTexture rejected");
        }
      },
      finish: () => ({}),
    }),
  };
  const mockCanvas = { width: 0, height: 0 };
  const mockCanvasCtx = {
    configure: () => {},
    getCurrentTexture: () => ({ width: 640, height: 480, createView: () => ({}) }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: mockCanvas,
    canvasContext: mockCanvasCtx,
    format: "bgra8unorm",
  });

  // Swapchain 1 has images 2 (slot 0) and 3 (slot 1).
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 640, height: 480, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 2, r: 1.0, g: 0.0, b: 0.0, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 3, r: 0.0, g: 0.0, b: 1.0, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  assert.equal(copyCalls.length, 1);
  assert.equal(copyCalls[0].srcTex, ex.state.images.get(2));
  assert.equal(ex.state.imageMeta.get(2).dirty, false);
  assert.equal(ex.state.imageMeta.get(3).dirty, true);

  // Present slot 1 -> presents image 3 (Blue).
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 1, dispHandle: 1 },
  ]);
  assert.equal(copyCalls.length, 2);
  assert.equal(copyCalls[1].srcTex, ex.state.images.get(3));
  assert.equal(ex.state.imageMeta.get(3).dirty, false);

  // Dirty slot 1 (image 3), then present unwritten slot 0 -> must NOT steal slot 1.
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 3, r: 0.0, g: 1.0, b: 0.0, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  assert.equal(copyCalls.length, 2);
  assert.equal(ex.state.imageMeta.get(3).dirty, true);

  // When copyTextureToTexture throws on a dirty slot, fallback to blitTextureToTarget.
  shouldThrowCopy = true;
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 2, r: 0.2, g: 0.4, b: 0.6, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  assert.equal(copyCalls.length, 3);
  assert.ok(blitPasses.length >= 1, "expected blit fallback when copyTextureToTexture throws");
  assert.equal(ex.state.imageMeta.get(2).dirty, false);
  ex.destroy();
});

test("VulkanWebGPUExecutor readBuffer copies GPU buffer via staging buffer and returns Uint8Array", async () => {
  const copyBufCalls = [];
  const stagingBytes = new Uint8Array([11, 22, 33, 44]);
  let stagingUnmapped = false;
  let stagingDestroyed = false;
  let stagingCreated = 0;
  const mockDev = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => {
      if ((desc.usage & 0x0001) !== 0) {
        stagingCreated++;
        return {
          ...desc,
          mapAsync: async () => {},
          getMappedRange: (off, len) => stagingBytes.buffer.slice(off, off + len),
          unmap: () => { stagingUnmapped = true; },
          destroy: () => { stagingDestroyed = true; },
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
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 0, height: 0 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
    format: "bgra8unorm",
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 16, usage: 0x80 },
  ]);
  const bytes = await ex.readBuffer(10, 4, 4);
  assert.equal(copyBufCalls.length, 1);
  assert.equal(copyBufCalls[0].srcOff, 4);
  assert.equal(copyBufCalls[0].size, 4);
  assert.deepEqual(Array.from(bytes), [11, 22, 33, 44]);
  assert.equal(stagingUnmapped, true);
  assert.equal(stagingDestroyed, false);
  const unaligned = await ex.readBuffer(10, 5n, 2);
  assert.equal(stagingCreated, 1);
  assert.equal(copyBufCalls.length, 2);
  assert.equal(copyBufCalls[1].srcOff, 4);
  assert.equal(copyBufCalls[1].size, 4);
  assert.deepEqual(Array.from(unaligned), [22, 33]);
  assert.equal(await ex.readBuffer(999, 0, 4), null);
  ex.destroy();
  assert.equal(stagingDestroyed, true);
});

test("VulkanWebGPUExecutor invokes onTrace on BEGIN_RENDERING, CLEAR_COLOR_IMAGE, DRAW, and QUEUE_PRESENT", () => {
  const traces = [];
  const mockDev = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setVertexBuffer: () => {},
        draw: () => {},
        end: () => {},
      }),
      copyTextureToTexture: () => {},
      finish: () => ({}),
    }),
  };
  const mockCanvas = { width: 0, height: 0 };
  const mockCanvasCtx = {
    configure: () => {},
    getCurrentTexture: () => ({ width: 640, height: 480, createView: () => ({}) }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: mockCanvas,
    canvasContext: mockCanvasCtx,
    format: "bgra8unorm",
    debugTrace: true,
    onTrace: (line) => traces.push(line),
  });

  const dummySpirv = new Uint32Array([0x07230203, 0x00010000, 0, 1, 0]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 640, height: 480, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 640, height: 480, format: 44, usage: 0x10 | 0x01 | 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, imageViewId: 11, imageId: 10, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 30, code: dummySpirv },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 31, code: dummySpirv },
    { type: WasmGpuVulkanOpcode.VK_CREATE_PIPELINE_LAYOUT, layoutId: 40, setLayouts: [] },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 50,
      layoutId: 40,
      vsModuleId: 30,
      psModuleId: 31,
      colorFormats: [44],
      depthFormat: 0,
      topology: 3,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 0.1, g: 0.2, b: 0.3, a: 1.0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, colorImageIds: [11], flags: 1, width: 640, height: 480 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 50 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, srcImageId: 10, dispHandle: 1 },
  ]);

  assert.ok(traces.some((l) => l.startsWith("clear img=")));
  assert.ok(traces.some((l) => l.startsWith("beginRendering rp=")));
  assert.ok(traces.some((l) => l.startsWith("draw pipe=")));
  const presentTrace = traces.find((l) => l.startsWith("present sc="));
  assert.ok(presentTrace);
  assert.match(presentTrace, /dirtyBeforePresent=false/);
  assert.match(presentTrace, /presentPath=(copyTextureToTexture|blitTextureToTarget)/);
  assert.match(presentTrace, /srcFmt=.*srcSize=.*srcUsage=.*canvasFmt=/);

  traces.length = 0;
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 2, r: 1, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  const scPresentTrace = traces.find((l) => l.startsWith("present sc="));
  assert.ok(scPresentTrace);
  assert.match(scPresentTrace, /dirtyBeforePresent=true/);
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_CMD_COPY_IMAGE_TO_BUFFER flushes work cleanly for subsequent readBuffer", async () => {
  const submitLog = [];
  const copyTexToBufCalls = [];
  const copyBufToBufCalls = [];
  const expected = new Uint8Array([0xff, 0x40, 0x80, 0xff]);
  const mockDev = {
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
    queue: {
      writeBuffer: () => {},
      writeTexture: () => {},
      submit: (cmds) => { submitLog.push(cmds); },
    },
    createCommandEncoder: () => ({
      copyTextureToBuffer: (src, dst, size) => {
        copyTexToBufCalls.push({ src, dst, size });
      },
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => {
        copyBufToBufCalls.push({ src, srcOff, dst, dstOff, size });
      },
      finish: () => ({ finished: true }),
    }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 64, height: 64 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
    format: "rgba8unorm",
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 7, width: 2, height: 2, format: 37, mipLevels: 1, arrayLayers: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 12, sizeBytes: 1024, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 7, dstBufferId: 12, dstOffset: 0, bytesPerRow: 256, width: 1, height: 1, mipLevel: 0, arrayLayer: 0 },
  ]);
  assert.equal(copyTexToBufCalls.length, 1);
  assert.equal(submitLog.length, 1, "executeBatch must flush/submit COPY_IMAGE_TO_BUFFER before readBuffer");
  const bytes = await ex.readBuffer(12, 0, 4);
  assert.equal(copyBufToBufCalls.length, 1);
  assert.equal(submitLog.length, 2);
  assert.deepEqual(Array.from(bytes), [0xff, 0x40, 0x80, 0xff]);
  ex.destroy();
});

test("VulkanWebGPUExecutor 4x4 bgra8unorm VK_CMD_CLEAR_COLOR_IMAGE -> VK_CMD_COPY_IMAGE_TO_BUFFER unpacks 256B-aligned rows into 64B dstBuf for readBuffer", async () => {
  const bufStore = new Map();
  const texStore = new Map();
  let nextBufId = 1;
  const mockDev = {
    createTexture: (desc) => {
      const tex = {
        ...desc,
        pixels: new Uint8Array(desc.size[0] * desc.size[1] * 4),
        createView: () => ({ tex }),
        destroy: () => {},
      };
      texStore.set(tex, tex);
      return tex;
    },
    createBuffer: (desc) => {
      const data = new Uint8Array(desc.size);
      const buf = {
        id: nextBufId++,
        ...desc,
        data,
        mapAsync: async () => {},
        getMappedRange: (off, len) => data.buffer.slice(off, off + len),
        unmap: () => {},
        destroy: () => {},
      };
      bufStore.set(buf, data);
      return buf;
    },
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: {
      writeBuffer: () => {},
      writeTexture: () => {},
      submit: () => {},
    },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => {
        const att = desc.colorAttachments[0];
        if (att.loadOp === "clear" && att.view?.tex?.format === "bgra8unorm") {
          const cv = att.clearValue;
          const r = Math.round(cv.r * 255) & 0xff;
          const g = Math.round(cv.g * 255) & 0xff;
          const b = Math.round(cv.b * 255) & 0xff;
          const a = Math.round(cv.a * 255) & 0xff;
          const px = att.view.tex.pixels;
          for (let i = 0; i < px.length; i += 4) {
            px[i + 0] = b;
            px[i + 1] = g;
            px[i + 2] = r;
            px[i + 3] = a;
          }
        }
        return { end: () => {} };
      },
      copyTextureToBuffer: (src, dst, size) => {
        const [w, h] = size;
        const bpr = dst.bytesPerRow;
        const dstData = bufStore.get(dst.buffer);
        const srcData = src.texture.pixels;
        for (let row = 0; row < h; row++) {
          dstData.set(srcData.subarray(row * w * 4, (row + 1) * w * 4), dst.offset + row * bpr);
        }
      },
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => {
        const srcData = bufStore.get(src);
        const dstData = bufStore.get(dst);
        dstData.set(srcData.subarray(srcOff, srcOff + size), dstOff);
      },
      finish: () => ({ finished: true }),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 64, height: 64 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
    format: "rgba8unorm",
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 10, width: 4, height: 4, format: 44, mipLevels: 1, arrayLayers: 1, samples: 1, usage: 0x03 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 20, sizeBytes: 64, usage: 0x02 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 10, r: 0x99 / 255, g: 0x66 / 255, b: 0x33 / 255, a: 1.0, baseMipLevel: 0, levelCount: 1, baseArrayLayer: 0, layerCount: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER, srcImageId: 10, dstBufferId: 20, dstOffset: 0, bytesPerRow: 16, width: 4, height: 4, mipLevel: 0, arrayLayer: 0 },
  ]);

  const bytes = await ex.readBuffer(20, 0, 64);
  assert.equal(bytes.byteLength, 64);
  for (let i = 0; i < 64; i += 4) {
    assert.deepEqual(Array.from(bytes.subarray(i, i + 4)), [0x33, 0x66, 0x99, 0xff]);
  }
  ex.destroy();
});

test("VulkanWebGPUExecutor handles high-bit uint32 handles (0x80000001+) without signed-32 truncation", () => {
  const copyCalls = [];
  const mockDev = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      copyTextureToTexture: (src, dst, size) => { copyCalls.push({ src, dst, size }); },
      finish: () => ({}),
    }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 64, height: 64 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, createView: () => ({}) }) },
    format: "bgra8unorm",
  });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 0x80000001, dispHandle: 1, width: 64, height: 64, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 0x80000002, width: 64, height: 64, format: 44, mipLevels: 1, arrayLayers: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 0x80000002, r: 1, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 0x80000001, imageIndex: 0, srcImageId: 0x80000002, dispHandle: 1 },
  ]);
  assert.equal(copyCalls.length, 1);
  assert.ok(ex.state.swapchains.has(0x80000001));
  assert.ok(ex.state.images.has(0x80000002));
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_QUEUE_PRESENT on same slot=0 scImg re-blits updated frame via blitTextureToTarget", () => {
  const blitDraws = [];
  const mockDev = {
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createBuffer: (desc) => ({ ...desc, destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: (desc) => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setBindGroup: () => {},
        draw: () => { blitDraws.push(desc); },
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };
  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 64, height: 64 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, format: "rgba8unorm", createView: () => ({}) }) },
    format: "rgba8unorm",
  });
  // Force blit path (bgra8unorm swapchain -> rgba8unorm canvas) across two presents of slot 0 (imageId 2).
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 2, r: 1, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_COLOR_IMAGE, imageId: 2, r: 0, g: 1, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0, dispHandle: 1 },
  ]);
  assert.equal(blitDraws.length, 2, "both presents on slot 0 must record blitTextureToTarget draw");
  ex.destroy();
});

test("VulkanWebGPUExecutor VK_CMD_FILL_BUFFER reuses transferBufferU32 and draw error path still catches throws", () => {
  const origUint32Array = globalThis.Uint32Array;
  const writes = [];
  const draws = [];
  const mockDev = {
    createBuffer: (desc) => ({ size: desc.size, usage: desc.usage, destroy: () => {} }),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy: () => {} }),
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: () => ({}),
    queue: {
      submit: () => {},
      writeBuffer: (_buf, offset, data) => {
        writes.push({ offset, len: data.byteLength, firstU32: new origUint32Array(data.buffer, data.byteOffset, 1)[0] });
      },
    },
    createCommandEncoder: () => ({
      clearBuffer: undefined,
      beginRenderPass: () => ({
        setPipeline: () => {},
        setViewport: () => {},
        setScissorRect: () => {},
        setVertexBuffer: () => {},
        setIndexBuffer: () => {},
        draw: (v, i, fv, fi) => {
          draws.push({ v, i, fv, fi });
          throw new Error("synthetic draw failure");
        },
        end: () => {},
      }),
      finish: () => ({}),
    }),
  };

  const ex = createVulkanWebGPUExecutor({
    device: mockDev,
    canvas: { width: 64, height: 64 },
    canvasContext: { configure: () => {}, getCurrentTexture: () => ({ width: 64, height: 64, format: "rgba8unorm", createView: () => ({}) }) },
    format: "rgba8unorm",
  });

  // Pre-grow transferBuffer to 8192 via VK_CMD_FILL_BUFFER
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 8192, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 0, sizeBytes: 8192, data: 0x12345678 },
  ]);
  assert.equal(writes.length, 1);
  assert.equal(writes[0].len, 8192);
  assert.equal(writes[0].firstU32, 0x12345678);

  // Second VK_CMD_FILL_BUFFER <= 8192 must perform zero Uint32Array allocations
  let uint32Allocs = 0;
  globalThis.Uint32Array = new Proxy(origUint32Array, {
    construct(target, args, newTarget) {
      uint32Allocs += 1;
      return Reflect.construct(target, args, newTarget);
    },
  });
  try {
    ex.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CMD_FILL_BUFFER, bufferId: 1, dstOffset: 0, sizeBytes: 4096, data: 0xdeadbeef },
    ]);
  } finally {
    globalThis.Uint32Array = origUint32Array;
  }
  assert.equal(uint32Allocs, 0, "VK_CMD_FILL_BUFFER must reuse transferBufferU32 without Uint32Array allocations");
  assert.equal(writes.length, 2);
  assert.equal(writes[1].firstU32, 0xdeadbeef);

  // Direct draw path must still catch draw throws via prepareDraw/recordDrawError
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 37, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, imageIndex: 0, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  assert.equal(draws.length, 1);
  assert.equal(ex.getStats().drawErrorCount, 1);
  assert.match(ex.getStats().lastDrawError, /synthetic draw failure/);
  ex.destroy();
});

test("VulkanWebGPUExecutor pools sparse vertex buffer and bind group slot records across batches and subpasses", () => {
  const setVbs = [];
  const passDraws = [];
  const makePass = () => ({
    setPipeline() {},
    setBindGroup() {},
    setVertexBuffer(slot, buf, off) {
      setVbs.push({ slot, bufId: buf.__id, off });
    },
    setViewport() {},
    setScissor() {},
    draw(v) {
      passDraws.push(v);
    },
    end() {},
  });
  let nextBufId = 1;
  const fakeDevice = {
    limits: { maxVertexBuffers: 8 },
    createBuffer: () => ({ __id: nextBufId++, destroy() {} }),
    createTexture: () => ({ createView: () => ({}), destroy() {} }),
    createSampler: () => ({}),
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createCommandEncoder: () => ({
      beginRenderPass: () => makePass(),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 37, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 11, sizeBytes: 256, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, imageIndex: 0, width: 64, height: 64 },
    // Sparse slot 1 (leaves slot 0 undefined in passVbPool)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 1, bufferId: 10, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_NEXT_SUBPASS },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 1, bufferId: 11, offsetBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 6, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  // Second batch exercises resetBatchScratch() on sparse pools
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, swapchainId: 1, imageIndex: 1, width: 64, height: 64 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 1, bufferId: 10, offsetBytes: 32 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 9, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  assert.deepEqual(passDraws, [3, 6, 9]);
  assert.equal(setVbs.length, 4);
  assert.deepEqual(setVbs.map((x) => [x.slot, x.off]), [[1, 0], [1, 0], [1, 16], [1, 32]]);
  ex.destroy();
});

test("VulkanWebGPUExecutor gates bgra8unorm STORAGE_BINDING on feature and repacks unaligned 2D buffer-to-image copies", () => {
  for (const hasBgraStorage of [false, true]) {
    const createdTextures = [];
    const copyB2B = [];
    const copyB2T = [];
    let nextBufId = 1;
    const fakeDevice = {
      features: new Set(hasBgraStorage ? ["bgra8unorm-storage"] : []),
      createBuffer: (desc) => ({ __id: nextBufId++, ...desc, destroy() {} }),
      createTexture: (desc) => {
        createdTextures.push(desc);
        return { ...desc, createView: () => ({}), destroy() {} };
      },
      createCommandEncoder: () => ({
        copyBufferToBuffer(src, srcOff, dst, dstOff, size) {
          copyB2B.push({ srcId: src.__id, srcOff, dstId: dst.__id, dstOff, size });
        },
        copyBufferToTexture(src, dst, size) {
          copyB2T.push({ srcId: src.buffer.__id, srcOff: src.offset, bytesPerRow: src.bytesPerRow, size });
        },
        finish: () => ({}),
      }),
      queue: { writeBuffer() {}, writeTexture() {}, submit() {} },
    };
    const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
    ex.executeBatch([
      // vkFormat=44 (bgra8unorm) with storage usage (0x08)
      { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 32, height: 8, format: 44, usage: 0x08, mipLevels: 1, samples: 1 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 32, height: 8, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x08, flags: 0 },
      // Buffer without bufferShadow (e.g. GPU-written buffer) copied to 32x8 bgra8unorm (rawBpr=128)
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 4096, usage: 0x04 },
      { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 1, width: 32, height: 8, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 128, rowsPerImage: 8 },
    ]);
    assert.equal(createdTextures.length, 2);
    for (const t of createdTextures) {
      assert.equal(t.format, "bgra8unorm");
      assert.equal((t.usage & 0x0008) !== 0, hasBgraStorage);
    }
    assert.equal(copyB2B.length, 8);
    assert.deepEqual(
      copyB2B.map((c) => [c.srcId, c.srcOff, c.dstOff, c.size]),
      Array.from({ length: 8 }, (_, r) => [1, r * 128, r * 256, 128]),
    );
    assert.equal(copyB2T.length, 1);
    assert.equal(copyB2T[0].bytesPerRow, 256);
    assert.notEqual(copyB2T[0].srcId, 1);
    ex.destroy();
  }
});

test("VulkanWebGPUExecutor unpacks 16-bit packed (A4R4G4B4, R5G6B5, A1R5G5B5, B4G4R4A4) and A8 textures to rgba8unorm", () => {
  // 1) Direct unit check on unpackEmulatedVkFormatToRgba8
  const dst = new Uint8Array(4);
  // A4R4G4B4 (1000340000): 0xF123 -> A=F(255), R=1(17), G=2(34), B=3(51)
  unpackEmulatedVkFormatToRgba8(1000340000, new Uint8Array([0x23, 0xf1]), 0, 2, 1, 1, dst);
  assert.deepEqual([...dst], [17, 34, 51, 255]);
  // B4G4R4A4 (3): 0x123F -> B=1(17), G=2(34), R=3(51), A=F(255)
  unpackEmulatedVkFormatToRgba8(3, new Uint8Array([0x3f, 0x12]), 0, 2, 1, 1, dst);
  assert.deepEqual([...dst], [51, 34, 17, 255]);
  // R5G6B5 (4): 0xF800 -> R=255, G=0, B=0, A=255
  unpackEmulatedVkFormatToRgba8(4, new Uint8Array([0x00, 0xf8]), 0, 2, 1, 1, dst);
  assert.deepEqual([...dst], [255, 0, 0, 255]);
  // A1R5G5B5 (8): 0x801F -> A=255, R=0, G=0, B=255; 0x7C00 -> A=0, R=255, G=0, B=0
  unpackEmulatedVkFormatToRgba8(8, new Uint8Array([0x1f, 0x80]), 0, 2, 1, 1, dst);
  assert.deepEqual([...dst], [0, 0, 255, 255]);
  unpackEmulatedVkFormatToRgba8(8, new Uint8Array([0x00, 0x7c]), 0, 2, 1, 1, dst);
  assert.deepEqual([...dst], [255, 0, 0, 0]);
  // A8 (1000470001): 0xA5 -> R=0, G=0, B=0, A=0xA5
  unpackEmulatedVkFormatToRgba8(1000470001, new Uint8Array([0xa5]), 0, 1, 1, 1, dst);
  assert.deepEqual([...dst], [0, 0, 0, 165]);

  // 2) End-to-end VK_CMD_COPY_BUFFER_TO_IMAGE (A4R4G4B4) and VK_UPLOAD_IMAGE_STAGING (R5G6B5, A1R5G5B5)
  const writeTex = [];
  const createdTextures = [];
  const fakeDevice = {
    features: new Set(),
    createBuffer: (desc) => ({ ...desc, destroy() {} }),
    createTexture: (desc) => {
      createdTextures.push(desc);
      return { ...desc, createView: () => ({}), destroy() {} };
    },
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: {
      writeBuffer() {},
      writeTexture(dstArg, data, layout, size) {
        writeTex.push({ dstArg, data: new Uint8Array(data), layout, size });
      },
      submit() {},
    },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  // 2x2 A4R4G4B4: [0xF123, 0x8456, 0x0ABC, 0xFFFF] -> LE bytes
  const a4r4g4b4Bytes = new Uint8Array([0x23, 0xf1, 0x56, 0x84, 0xbc, 0x0a, 0xff, 0xff]);
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 2, height: 2, format: 1000340000, usage: 0x06, mipLevels: 1, samples: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 64, usage: 0x04 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 10, dstOffset: 0, data: a4r4g4b4Bytes },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 10, imageId: 1, width: 2, height: 2, mipLevel: 0, arrayLayer: 0, bufferOffset: 0, bytesPerRow: 4, rowsPerImage: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 2, width: 1, height: 1, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 4, usage: 0x06, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 2, width: 1, height: 1, mipLevel: 0, bytesPerRow: 2, data: new Uint8Array([0xe0, 0x07]) }, // R5G6B5 green (0, 255, 0, 255)
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 3, width: 1, height: 1, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 8, usage: 0x06, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_IMAGE_STAGING, imageId: 3, width: 1, height: 1, mipLevel: 0, bytesPerRow: 2, data: new Uint8Array([0x00, 0xfc]) }, // A1R5G5B5 red (255, 0, 0, 255)
  ]);

  assert.equal(createdTextures[0].format, "rgba8unorm");
  assert.equal(createdTextures[1].format, "rgba8unorm");
  assert.equal(createdTextures[2].format, "rgba8unorm");
  assert.equal(writeTex.length, 3);
  assert.deepEqual(writeTex[0].layout, { bytesPerRow: 8, rowsPerImage: 2 });
  assert.deepEqual(writeTex[0].size, [2, 2, 1]);
  assert.deepEqual(
    [...writeTex[0].data],
    [17, 34, 51, 255, 68, 85, 102, 136, 170, 187, 204, 0, 255, 255, 255, 255],
  );
  assert.deepEqual([...writeTex[1].data], [0, 255, 0, 255]);
  assert.deepEqual([...writeTex[2].data], [255, 0, 0, 255]);
  ex.destroy();
});

test("decodeVulkanCommand 64B VK_CREATE_GRAPHICS_PIPELINE unpacks blend, depth/stencil, topology, and MSAA", () => {
  const buf = new ArrayBuffer(64);
  const dv = new DataView(buf);
  dv.setUint32(0, WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, true);
  dv.setUint32(4, 64, true);
  dv.setUint32(8, 77, true); // pipelineId
  dv.setUint32(12, 5, true); // layoutId
  dv.setUint32(16, 1, true); // vsModuleId
  dv.setUint32(20, 2, true); // fsModuleId
  dv.setUint32(24, 24, true); // vertexStride
  dv.setUint32(28, 0x1, true); // attribMask
  dv.setUint32(32, 1, true); // depthEnable
  dv.setUint32(36, 2, true); // cullMode=back

  // blendState: bit 31=1 (blendEnable), bit 30=1 (hasBlendState), writeMask=0xf,
  // srcColor=1 (one), dstColor=1 (one), colorOp=0 (add),
  // srcAlpha=1 (one), dstAlpha=1 (one), alphaOp=0 (add)
  const blendState =
    ((1 << 31) |
      (1 << 30) |
      (0xf << 26) |
      (0 << 23) |
      (1 << 18) |
      (1 << 13) |
      (0 << 10) |
      (1 << 5) |
      1) >>>
    0;
  dv.setUint32(40, blendState, true);

  // dsState: bit 5=1 (hasDsState), depthWriteEnable=0, depthCompareOp=6 (greater-equal),
  // stencilTestEnable=1, stencilReadMask=0xaa, stencilWriteMask=0x55
  const dsState = ((0x55 << 16) | (0xaa << 8) | (1 << 5) | (1 << 4) | (6 << 1) | 0) >>> 0;
  dv.setUint32(44, dsState, true);
  // stencilFront: failOp=1(zero), passOp=2(replace), depthFailOp=3(increment-clamp), compareOp=7(always)
  dv.setUint32(48, (7 << 12) | (3 << 8) | (2 << 4) | 1, true);
  // stencilBack: failOp=0(keep), passOp=4(decrement-clamp), depthFailOp=5(invert), compareOp=2(equal)
  dv.setUint32(52, (2 << 12) | (5 << 8) | (4 << 4) | 0, true);

  // rms: bit 17=1 (hasTopology), bit 16=1 (alphaToCoverageEnable), sampleCount=4, topology=0 (point-list)
  const rms = ((1 << 17) | (1 << 16) | (4 << 8) | 0) >>> 0;
  dv.setUint32(56, rms, true);

  // Pass pFlags with topoBits=1 (triangle-strip) to verify cmd.topology takes precedence
  const pFlags = 1 << 1;
  const cmd = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pFlags, 64, new Uint8Array(0), () => new Uint8Array(0));
  assert.equal(cmd.blendEnable, 1);
  assert.equal(cmd.srcColorBlendFactor, 1);
  assert.equal(cmd.dstColorBlendFactor, 1);
  assert.equal(cmd.colorBlendOp, 0);
  assert.equal(cmd.srcAlphaBlendFactor, 1);
  assert.equal(cmd.dstAlphaBlendFactor, 1);
  assert.equal(cmd.alphaBlendOp, 0);
  assert.equal(cmd.colorWriteMask, 0xf);
  assert.equal(cmd.depthWriteEnable, 0);
  assert.equal(cmd.depthCompareOp, 6);
  assert.equal(cmd.stencilTestEnable, 1);
  assert.equal(cmd.stencilReadMask, 0xaa);
  assert.equal(cmd.stencilWriteMask, 0x55);
  assert.deepEqual(cmd.stencilFront, { failOp: 1, passOp: 2, depthFailOp: 3, compareOp: 7 });
  assert.deepEqual(cmd.stencilBack, { failOp: 0, passOp: 4, depthFailOp: 5, compareOp: 2 });
  assert.equal(cmd.topology, 0);
  assert.equal(cmd.sampleCount, 4);
  assert.equal(cmd.alphaToCoverageEnable, true);

  // Execute decoded command + a line-strip variant and inspect generated GPURenderPipelineDescriptor
  const createdPipelines = [];
  const fakeDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createRenderPipeline: (desc) => {
      createdPipelines.push(desc);
      return { getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  const vsWgsl = new TextEncoder().encode("// WGSL\n@vertex fn main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\n");
  const fsWgsl = new TextEncoder().encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n");

  // Also decode a line-strip (topology=2) pipeline
  dv.setUint32(8, 78, true);
  dv.setUint32(56, ((1 << 17) | 2) >>> 0, true);
  const cmdLineStrip = decodeVulkanCommand(dv, 0, WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pFlags, 64, new Uint8Array(0), () => new Uint8Array(0));

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    cmd,
    cmdLineStrip,
  ]);

  assert.equal(createdPipelines.length, 2);
  const p0 = createdPipelines[0];
  assert.deepEqual(p0.fragment.targets[0].blend, {
    color: { srcFactor: "one", dstFactor: "one", operation: "add" },
    alpha: { srcFactor: "one", dstFactor: "one", operation: "add" },
  });
  assert.equal(p0.depthStencil.depthWriteEnabled, false);
  assert.equal(p0.depthStencil.depthCompare, "greater-equal");
  assert.equal(p0.depthStencil.stencilReadMask, 0xaa);
  assert.equal(p0.depthStencil.stencilWriteMask, 0x55);
  assert.deepEqual(p0.depthStencil.stencilFront, {
    compare: "always",
    failOp: "zero",
    depthFailOp: "increment-clamp",
    passOp: "replace",
  });
  assert.deepEqual(p0.depthStencil.stencilBack, {
    compare: "equal",
    failOp: "keep",
    depthFailOp: "invert",
    passOp: "decrement-clamp",
  });
  assert.equal(p0.primitive.topology, "point-list");
  assert.equal(p0.multisample.count, 4);
  assert.equal(p0.multisample.alphaToCoverageEnabled, true);
  assert.equal(createdPipelines[1].primitive.topology, "line-strip");
  ex.destroy();
});

test("resolveDynamicGraphicsPipeline matches depthStencil attachment on depth=true and depth=false passes", () => {
  const createdPipelines = [];
  const passPipelines = [];
  const fakeDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy() {} }),
    createRenderPipeline: (desc) => {
      const p = { desc, getBindGroupLayout: () => ({}) };
      createdPipelines.push(desc);
      return p;
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => passPipelines.push(p.desc),
        setViewport() {},
        setScissorRect() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  const vsWgsl = new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n");
  const fsWgsl = new TextEncoder().encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n");

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 44, usage: 0x10, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 100, imageId: 10, baseMip: 0, mipCount: 1, baseLayer: 0, layerCount: 1, aspect: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 64, height: 64, depthOrLayers: 1, mipLevels: 1, imageType: 1, vkFormat: 126, usage: 0x20, flags: 0 }, // D32_SFLOAT
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 101, imageId: 11, baseMip: 0, mipCount: 1, baseLayer: 0, layerCount: 1, aspect: 2 },
    // Pipeline 1: depthEnable=0 (2D UI draw)
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: 0 },
    // Pipeline 2: depthEnable=1 (3D draw)
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 2, vsModuleId: 1, fsModuleId: 2, depthEnable: 1 },

    // 1) depth=true pass: 2D UI draw (depthEnable=0) MUST keep depthStencil matching depth32float with depthWriteEnabled=false, depthCompare="always"
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, width: 64, height: 64, colorImageId: 100, depthImageId: 101, flags: 0x08, loadOp: 1, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // 2) depth=true pass: 3D pipeline with dynamic depthTestEnable=false MUST also keep depthStencil with depthWriteEnabled=false, depthCompare="always"
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 3, value0: 0, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 2 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },

    // 3) depth=false pass: even with dynamic depthTestEnable=true, depthWriteEnable=true, depthCompare=less, depthStencil MUST be undefined
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDERING, width: 64, height: 64, colorImageId: 100, depthImageId: 0, flags: 0, loadOp: 1, clearR: 0, clearG: 0, clearB: 0, clearA: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 3, value0: 1, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 4, value0: 1, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 5, value0: 1, value1: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDERING },
  ]);

  assert.equal(passPipelines.length, 3);
  assert.deepEqual(passPipelines[0].depthStencil, {
    format: "depth32float",
    depthWriteEnabled: false,
    depthCompare: "always",
  });
  assert.deepEqual(passPipelines[1].depthStencil, {
    format: "depth32float",
    depthWriteEnabled: false,
    depthCompare: "always",
  });
  assert.equal(passPipelines[2].depthStencil, undefined);
  ex.destroy();
});

test("unpackEmulatedVkFormatToRgba8 LUT matches reference across all 10 16-bit formats (aligned & unaligned)", () => {
  const expand4 = (v) => (v << 4) | v;
  const expand5 = (v) => (v << 3) | (v >>> 2);
  const expand6 = (v) => (v << 2) | (v >>> 4);
  const refPixel = (vkFormat, p) => {
    let r = 0, g = 0, b = 0, a = 255;
    switch (vkFormat) {
      case 2: r = expand4((p >>> 12) & 0xf); g = expand4((p >>> 8) & 0xf); b = expand4((p >>> 4) & 0xf); a = expand4(p & 0xf); break;
      case 3: b = expand4((p >>> 12) & 0xf); g = expand4((p >>> 8) & 0xf); r = expand4((p >>> 4) & 0xf); a = expand4(p & 0xf); break;
      case 1000340000: a = expand4((p >>> 12) & 0xf); r = expand4((p >>> 8) & 0xf); g = expand4((p >>> 4) & 0xf); b = expand4(p & 0xf); break;
      case 1000340001: a = expand4((p >>> 12) & 0xf); b = expand4((p >>> 8) & 0xf); g = expand4((p >>> 4) & 0xf); r = expand4(p & 0xf); break;
      case 4: r = expand5((p >>> 11) & 0x1f); g = expand6((p >>> 5) & 0x3f); b = expand5(p & 0x1f); break;
      case 5: b = expand5((p >>> 11) & 0x1f); g = expand6((p >>> 5) & 0x3f); r = expand5(p & 0x1f); break;
      case 6: r = expand5((p >>> 11) & 0x1f); g = expand5((p >>> 6) & 0x1f); b = expand5((p >>> 1) & 0x1f); a = (p & 1) !== 0 ? 255 : 0; break;
      case 7: b = expand5((p >>> 11) & 0x1f); g = expand5((p >>> 6) & 0x1f); r = expand5((p >>> 1) & 0x1f); a = (p & 1) !== 0 ? 255 : 0; break;
      case 8: a = (p & 0x8000) !== 0 ? 255 : 0; r = expand5((p >>> 10) & 0x1f); g = expand5((p >>> 5) & 0x1f); b = expand5(p & 0x1f); break;
      case 1000470000: a = (p & 0x8000) !== 0 ? 255 : 0; b = expand5((p >>> 10) & 0x1f); g = expand5((p >>> 5) & 0x1f); r = expand5(p & 0x1f); break;
    }
    return [r, g, b, a];
  };
  const samples = [0x0000, 0xffff, 0x1234, 0xabcd, 0x8000, 0x0001];
  const src = new Uint8Array(samples.length * 2);
  const sdv = new DataView(src.buffer);
  samples.forEach((v, i) => sdv.setUint16(i * 2, v, true));

  const formats = [2, 3, 4, 5, 6, 7, 8, 1000340000, 1000340001, 1000470000];
  for (const fmt of formats) {
    const expected = samples.flatMap((v) => refPixel(fmt, v));
    const alignedDst = new Uint8Array(samples.length * 4);
    unpackEmulatedVkFormatToRgba8(fmt, src, 0, samples.length * 2, samples.length, 1, alignedDst, 0);
    assert.deepEqual([...alignedDst], expected, `aligned mismatch for fmt=${fmt}`);

    const unalignedDst = new Uint8Array(samples.length * 4 + 3);
    unpackEmulatedVkFormatToRgba8(fmt, src, 0, samples.length * 2, samples.length, 1, unalignedDst, 1);
    assert.deepEqual([...unalignedDst.subarray(1, 1 + samples.length * 4)], expected, `unaligned mismatch for fmt=${fmt}`);
  }
});

test("dynamicStateEpoch O(1) cache reuses pipeline across repeated draws and invalidates on state change", () => {
  let createCount = 0;
  const boundPipelines = [];
  const fakeDevice = {
    features: new Set(),
    limits: {},
    createShaderModule: () => ({}),
    createRenderPipeline: (desc) => {
      createCount++;
      return { id: createCount, desc, getBindGroupLayout: () => ({}) };
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline: (p) => boundPipelines.push(p.id),
        setViewport() {},
        setScissorRect() {},
        draw() {},
        end() {},
      }),
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  const vsWgsl = new TextEncoder().encode("// WGSL\n@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n");
  const fsWgsl = new TextEncoder().encode("// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n");

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, pipelineId: 1, vsModuleId: 1, fsModuleId: 2, depthEnable: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, framebufferId: 0, width: 64, height: 64, flags: 0, loadOp: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_CULL_MODE, value: 2 }, // triggers variant creation (pipeline id 2)
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // Repeated draw with same dynamicStateEpoch -> O(1) hit
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    // Change dynamic state -> epoch increments, creates new variant (pipeline id 3)
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_CULL_MODE, value: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);

  assert.equal(createCount, 3);
  assert.deepEqual(boundPipelines, [2, 3]);
  ex.destroy();
});

test("VK_UPLOAD_STAGING skips bufferShadow on pure VB/IB/UBO/indirect buffers without TRANSFER_SRC", () => {
  const fakeDevice = {
    features: new Set(),
    limits: {},
    createBuffer: (desc) => ({ size: desc.size, destroy() {} }),
    createCommandEncoder: () => ({ finish: () => ({}) }),
    queue: { writeBuffer() {}, submit() {} },
  };
  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  const payload = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]);

  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x80 }, // VERTEX
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 16, usage: 0x40 }, // INDEX
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 16, usage: 0x10 }, // UNIFORM
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 16, usage: 0x100 }, // INDIRECT
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 5, sizeBytes: 16, usage: 0x81 }, // VERTEX | TRANSFER_SRC
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 6, sizeBytes: 16, usage: 0x01 }, // TRANSFER_SRC
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 7, sizeBytes: 16, usage: 0x04 }, // legacy/generic
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 8, sizeBytes: 16, usage: 0 }, // default
    ...[1, 2, 3, 4, 5, 6, 7, 8].map((id) => ({
      type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING,
      bufferId: id,
      dstOffset: 0,
      data: payload,
    })),
  ]);

  assert.equal(ex.state.bufferShadow.has(1), false);
  assert.equal(ex.state.bufferShadow.has(2), false);
  assert.equal(ex.state.bufferShadow.has(3), false);
  assert.equal(ex.state.bufferShadow.has(4), true);
  assert.equal(ex.state.bufferShadow.has(5), true); // TRANSFER_SRC keeps shadow even when combined with VERTEX
  assert.equal(ex.state.bufferShadow.has(6), true);
  assert.equal(ex.state.bufferShadow.has(7), true);
  assert.equal(ex.state.bufferShadow.has(8), true);
  ex.destroy();
});

test("readBuffer uses dedicated mapReadScratch (MAP_READ|COPY_DST) without colliding with copyImageToBuffer readbackScratch", async () => {
  const created = [];
  const fakeDevice = {
    features: new Set(),
    limits: {},
    createBuffer: (desc) => {
      const buf = {
        size: desc.size,
        usage: desc.usage,
        destroyed: false,
        mapAsync: async (mode) => {
          assert.equal(mode, 1);
          assert.equal((desc.usage & 0x0001) !== 0, true, "buffer must include MAP_READ");
          assert.equal((desc.usage & 0x0008) !== 0, true, "buffer must include COPY_DST");
        },
        getMappedRange: (_off, len) => new ArrayBuffer(len),
        unmap() {},
        destroy() {
          this.destroyed = true;
        },
      };
      created.push(buf);
      return buf;
    },
    createTexture: (desc) => ({ ...desc, width: desc.size[0], height: desc.size[1], createView: () => ({}), destroy() {} }),
    createCommandEncoder: () => ({
      copyTextureToBuffer() {},
      copyBufferToBuffer() {},
      finish: () => ({}),
    }),
    queue: { writeBuffer() {}, submit() {} },
  };

  const ex = createVulkanWebGPUExecutor({ device: fakeDevice });
  ex.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 16, height: 16, depth: 1, format: 37, mipLevels: 1, arrayLayers: 1, samples: 1, usage: 0x1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 4096, usage: 0x02 },
    // Unaligned width/row triggers state.readbackScratch with COPY_DST|COPY_SRC (0x0008|0x0004)
    {
      type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE_TO_BUFFER,
      srcImageId: 1,
      dstBufferId: 2,
      dstOffset: 0,
      width: 1,
      height: 1,
      bytesPerRow: 4,
      mipLevel: 0,
      arrayLayer: 0,
    },
  ]);

  assert.ok(ex.state.readbackScratch);
  const out = await ex.readBuffer(2, 0, 16);
  assert.equal(out.byteLength, 16);
  assert.ok(ex.state.mapReadScratch);
  assert.notEqual(ex.state.mapReadScratch, ex.state.readbackScratch);
  ex.destroy();
});
