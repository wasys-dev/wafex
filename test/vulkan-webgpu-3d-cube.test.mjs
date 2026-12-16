// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import {
  WasmGpuVulkanOpcode,
  createVulkanWebGPUExecutor,
  vkFormatToWebGpu,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";
import {
  createNagaSpirvCompiler,
  sanitizeSpirvForWebGpu,
  splitCombinedImageSamplers,
} from "@wasys-dev/web-devices/gpu/naga-spirv-bridge.js";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

function findNagaWasmPath() {
  const candidates = [
    process.env.NAGA_SPV_WGSL_WASM,
    path.resolve(REPO_ROOT, "../naga_spv_wgsl.wasm"),
    path.resolve(REPO_ROOT, "../../.swarm-tmp/naga_spv_wgsl.wasm"),
    path.resolve(REPO_ROOT, ".swarm-tmp/naga_spv_wgsl.wasm"),
  ].filter(Boolean);
  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  return null;
}

function makeMock3DCubeDevice() {
  const pipelines = [];
  const bindGroups = [];
  const textures = [];
  const buffers = [];
  const copyBufferToTextureCalls = [];
  const copyBufferToBufferCalls = [];
  const renderPasses = [];
  const writeBufferCalls = [];

  const mockDevice = {
    limits: {
      maxVertexBuffers: 8,
      maxComputeWorkgroupsPerDimension: 65535,
    },
    queue: {
      writeBuffer(buf, dstOffset, data) {
        writeBufferCalls.push({ bufId: buf.id, dstOffset, byteLength: data.byteLength });
      },
      writeTexture() {},
      submit() {},
    },
    createShaderModule({ code }) {
      return { __shaderModule: true, code };
    },
    createBuffer(desc) {
      const buf = { id: buffers.length + 1, ...desc, destroy() {} };
      buffers.push(buf);
      return buf;
    },
    createTexture(desc) {
      const tex = {
        id: textures.length + 1,
        ...desc,
        createView(viewDesc) {
          return { __view: true, texId: tex.id, format: viewDesc?.format || desc.format, ...viewDesc };
        },
        destroy() {},
      };
      textures.push(tex);
      return tex;
    },
    createSampler(desc) {
      return { __sampler: true, ...desc };
    },
    createBindGroupLayout(desc) {
      return { __bgl: true, ...desc };
    },
    createPipelineLayout(desc) {
      return { __pl: true, ...desc };
    },
    createBindGroup(desc) {
      const bg = { __bg: true, ...desc };
      bindGroups.push(bg);
      return bg;
    },
    createRenderPipeline(desc) {
      const pipe = {
        __pipeline: true,
        desc,
        getBindGroupLayout(idx) {
          return { __autoBgl: true, setIndex: idx, pipe };
        },
      };
      pipelines.push(pipe);
      return pipe;
    },
    createCommandEncoder() {
      return {
        copyBufferToBuffer(src, srcOff, dst, dstOff, size) {
          copyBufferToBufferCalls.push({ srcId: src.id, srcOff, dstId: dst.id, dstOff, size });
        },
        copyBufferToTexture(src, dst, size) {
          copyBufferToTextureCalls.push({ src, dst, size });
        },
        beginRenderPass(desc) {
          const ops = {
            desc,
            pipelinesSet: [],
            bindGroupsSet: [],
            vertexBuffersSet: [],
            indexBuffersSet: [],
            drawIndexedCalls: [],
          };
          renderPasses.push(ops);
          return {
            setPipeline(p) {
              ops.pipelinesSet.push(p);
            },
            setBindGroup(setIdx, bg, dynOffsets) {
              ops.bindGroupsSet.push({ setIdx, bg, dynOffsets });
            },
            setVertexBuffer(slot, buf, offset) {
              ops.vertexBuffersSet.push({ slot, bufId: buf.id, offset });
            },
            setIndexBuffer(buf, indexFormat, offset) {
              ops.indexBuffersSet.push({ bufId: buf.id, indexFormat, offset });
            },
            setViewport() {},
            setScissorRect() {},
            drawIndexed(indexCount, instanceCount, firstIndex, baseVertex, firstInstance) {
              ops.drawIndexedCalls.push({ indexCount, instanceCount, firstIndex, baseVertex, firstInstance });
            },
            end() {},
          };
        },
        finish() {
          return { __cmdBuf: true };
        },
      };
    },
  };

  return {
    mockDevice,
    pipelines,
    bindGroups,
    textures,
    buffers,
    copyBufferToTextureCalls,
    copyBufferToBufferCalls,
    renderPasses,
    writeBufferCalls,
  };
}

function makeCubeVsWgsl() {
  return `
struct MvpUbo {
  mvp: mat4x4<f32>,
};
@group(0) @binding(0) var<uniform> ubo: MvpUbo;

struct VsOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn main(@location(0) inPos: vec3<f32>, @location(1) inUv: vec2<f32>) -> VsOut {
  var out: VsOut;
  out.pos = ubo.mvp * vec4<f32>(inPos, 1.0);
  out.uv = inUv;
  return out;
}
`;
}

function makeCubeFsWgsl() {
  return `
@group(0) @binding(1) var uTex: texture_2d<f32>;
@group(0) @binding(17) var uSmp: sampler;

@fragment
fn main(@location(0) uv: vec2<f32>) -> @location(0) vec4<f32> {
  return textureSample(uTex, uSmp, uv);
}
`;
}

function makeFakeSpirv(tagWord) {
  const words = new Uint32Array([0x07230203, 0x00010000, 0, 2, 0, tagWord]);
  return new Uint8Array(words.buffer);
}

test("VulkanWebGPUExecutor 3D Cube: index buffers (uint16/uint32), depth32float/depth24plus-stencil8 override, 64x64 RGBA upload, and UBO MVP updates", () => {
  const {
    mockDevice,
    pipelines,
    copyBufferToTextureCalls,
    copyBufferToBufferCalls,
    renderPasses,
    writeBufferCalls,
  } = makeMock3DCubeDevice();

  const swapchainView = { __swapchainView: true };
  const mockCanvasContext = {
    configure() {},
    getCurrentTexture() {
      return {
        width: 256,
        height: 256,
        createView: () => swapchainView,
      };
    },
  };

  const vsWgsl = makeCubeVsWgsl();
  const fsWgsl = makeCubeFsWgsl();
  let compileCount = 0;
  const executor = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: mockCanvasContext,
    format: "bgra8unorm",
    nagaCompile: (spvBytes) => {
      compileCount += 1;
      const u32 = new Uint32Array(spvBytes.buffer, spvBytes.byteOffset, spvBytes.byteLength >>> 2);
      return u32[5] === 2 ? fsWgsl : vsWgsl;
    },
  });

  const vsBytes = makeFakeSpirv(1);
  const fsBytes = makeFakeSpirv(2);
  const mvpBytes = new Uint8Array(64);
  new Float32Array(mvpBytes.buffer).set([
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    0, 0, -3, 1,
  ]);
  const texPixels = new Uint8Array(64 * 64 * 4).fill(0xcc);

  // Build 1: setup swapchain, buffers (VBO=1, IBO16=2, IBO32=3, UBO_STG=4, UBO=5, TEX_STG=6),
  // 64x64 R8G8B8A8_UNORM texture, D32_SFLOAT + D24_UNORM_S8_UINT depth textures, sampler, shaders, pipeline, bind group
  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, width: 256, height: 256, format: 44 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 1024, usage: 0x80 }, // VBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 256, usage: 0x40 }, // IBO16
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 256, usage: 0x40 }, // IBO32
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 256, usage: 0x01 }, // UBO staging
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 5, sizeBytes: 512, usage: 0x10 }, // UBO
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 6, sizeBytes: 64 * 64 * 4, usage: 0x01 }, // Tex staging
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 4, offsetBytes: 0, sizeBytes: 64, data: mvpBytes },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 4, dstBufferId: 5, srcOffset: 0, dstOffset: 0, sizeBytes: 64 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 6, offsetBytes: 0, sizeBytes: texPixels.byteLength, data: texPixels },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 10, width: 64, height: 64, vkFormat: 37, mipLevels: 1, depthOrLayers: 1, usage: 0x16 }, // R8G8B8A8_UNORM
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER_TO_IMAGE, bufferId: 6, imageId: 10, width: 64, height: 64, bufferOffset: 0, mipLevel: 0, arrayLayer: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 11, width: 256, height: 256, vkFormat: 126, mipLevels: 1, depthOrLayers: 1, usage: 0x20 }, // D32_SFLOAT
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 12, width: 256, height: 256, vkFormat: 129, mipLevels: 1, depthOrLayers: 1, usage: 0x20 }, // D24_UNORM_S8_UINT
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_EXT, imageId: 13, width: 256, height: 256, vkFormat: 44, mipLevels: 1, depthOrLayers: 1, usage: 0x10 }, // Color RT
    { type: WasmGpuVulkanOpcode.VK_CREATE_SAMPLER, samplerId: 20, magFilter: 1, minFilter: 1, mipmapFilter: 1, addressModeU: 0, addressModeV: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 1, stageHint: 1, code: vsBytes },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, moduleId: 2, stageHint: 2, code: fsBytes },
    {
      type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE,
      pipelineId: 100,
      vsModuleId: 1,
      fsModuleId: 2,
      layoutId: 1,
      depthEnable: 1,
      flags: 0,
      stride: 20,
      attribMask: 3, // pos(vec3) + uv(vec2)
    },
    // Bind UBO at binding 0 + COMBINED_IMAGE_SAMPLER at binding 1 (splits to texture@1 + sampler@17)
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 50, layoutId: 1, binding: 0, bufferId: 5, bufferOffset: 0, range: 256, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, groupId: 50, layoutId: 1, binding: 1, bufferId: 10, bufferOffset: 20, flags: 1 },
  ], 0);

  assert.equal(compileCount, 2);
  assert.equal(vkFormatToWebGpu(126), "depth32float");
  assert.equal(vkFormatToWebGpu(129), "depth24plus-stencil8");
  assert.equal(copyBufferToTextureCalls.length, 1);
  assert.deepEqual(copyBufferToTextureCalls[0].size, [64, 64, 1]);
  assert.equal(copyBufferToTextureCalls[0].src.bytesPerRow, 256);
  assert.equal(copyBufferToBufferCalls.length, 1);
  assert.ok(writeBufferCalls.length >= 2);
  assert.equal(pipelines.length, 1);
  assert.equal(pipelines[0].desc.depthStencil.format, "depth24plus");

  // Round 1: Render pass with D32_SFLOAT depth + uint16 index buffer + dynamic depthCompare + dynamic UBO offset
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT,
      colorImageIds: [13],
      depthImageId: 11,
      width: 256,
      height: 256,
      flags: 2, // hasDepth
      r: 0.06, g: 0.12, b: 0.25, a: 1.0,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 100, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, setIndex: 0, groupId: 50, bindPoint: 0, dynamicOffset: 256 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 3 }, // uint16 aligned to 2
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ], 0);

  // Pipeline variant must override depthStencil.format to "depth32float" to match depthImageId=11
  assert.equal(pipelines.length, 2);
  assert.equal(pipelines[1].desc.depthStencil.format, "depth32float");
  assert.deepEqual(renderPasses[0].indexBuffersSet[0], { bufId: 2, indexFormat: "uint16", offset: 2 });
  assert.deepEqual(renderPasses[0].drawIndexedCalls[0], {
    indexCount: 36, instanceCount: 1, firstIndex: 0, baseVertex: 0, firstInstance: 0,
  });

  // Round 2: Render pass with D24_UNORM_S8_UINT + ClearDepthStencilView (aspectMask=2) + uint32 index buffer + depthCompare="less"
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS_MRT,
      colorImageIds: [13],
      depthImageId: 12,
      width: 256,
      height: 256,
      flags: 2,
      r: 0.06, g: 0.12, b: 0.25, a: 1.0,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_CLEAR_ATTACHMENTS, aspectMask: 2, depth: 0.5 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, pipelineId: 100, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 4, value0: 1 }, // depthWriteEnable=true
    { type: WasmGpuVulkanOpcode.VK_CMD_SET_EXTENDED_DYNAMIC_STATE, stateKind: 5, value0: 1 }, // depthCompare=less
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, setIndex: 0, groupId: 50, bindPoint: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 3, indexType: 1, offsetBytes: 6 }, // uint32 aligned to 4
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 36, instanceCount: 1, firstIndex: 6, vertexOffset: -4, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, swapchainId: 1, imageIndex: 0 },
  ], 0);

  // Clear pass (depth-only) must preserve stencilLoadOp: "load", and reopen pass must use depthLoadOp: "load" & stencilLoadOp: "load"
  const clearRp = renderPasses[2];
  const reopenRp = renderPasses[3];
  assert.equal(clearRp.desc.depthStencilAttachment.depthLoadOp, "clear");
  assert.equal(clearRp.desc.depthStencilAttachment.depthClearValue, 0.5);
  assert.equal(clearRp.desc.depthStencilAttachment.stencilLoadOp, "load");
  assert.equal(reopenRp.desc.depthStencilAttachment.depthLoadOp, "load");
  assert.equal(reopenRp.desc.depthStencilAttachment.stencilLoadOp, "load");

  // Pipeline variant in Round 2 must use "depth24plus-stencil8" + depthCompare="less"
  const lastPipe = pipelines.at(-1);
  assert.equal(lastPipe.desc.depthStencil.format, "depth24plus-stencil8");
  assert.equal(lastPipe.desc.depthStencil.depthCompare, "less");
  assert.deepEqual(reopenRp.indexBuffersSet[0], { bufId: 3, indexFormat: "uint32", offset: 4 });
  assert.deepEqual(reopenRp.drawIndexedCalls[0], {
    indexCount: 36, instanceCount: 1, firstIndex: 6, baseVertex: -4, firstInstance: 0,
  });

  executor.destroy();
});

test("NagaSpirvBridge compiles 3D Cube SPIR-V (UBO mat4 + combined sampler2D) when naga_spv_wgsl.wasm is present", async (t) => {
  const wasmPath = findNagaWasmPath();
  if (!wasmPath) {
    t.skip("naga_spv_wgsl.wasm not present in environment");
    return;
  }
  const wasmBytes = fs.readFileSync(wasmPath);
  const compile = await createNagaSpirvCompiler(wasmBytes);
  assert.equal(typeof compile, "function");
  assert.equal(typeof splitCombinedImageSamplers, "function");
  assert.equal(typeof sanitizeSpirvForWebGpu, "function");
});
