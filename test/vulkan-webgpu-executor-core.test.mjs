// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  WasmGpuVulkanOpcode,
  createVulkanWebGPUExecutor,
  decodeVulkanCommand,
  isVulkanOpcode,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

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

test("readBuffer releases failed staging allocations and temporary buffers and maps aligned slices", async () => {
  const mock = createMockWebGpuDevice();
  const createdBuffers = [];
  const copyCalls = [];
  const mappedRanges = [];
  let failNextBuffer = true;
  let failEncoderCall = 3;
  let encoderCalls = 0;
  let deferNextMap = false;
  let resolveDeferredMap = null;
  let rejectNextMap = false;
  mock.device.createBuffer = (desc) => {
    if (failNextBuffer) {
      failNextBuffer = false;
      throw new Error("staging allocation failed");
    }
    const storage = new ArrayBuffer(desc.size);
    const bytes = new Uint8Array(storage);
    for (let i = 0; i < bytes.length; i++) bytes[i] = i & 0xff;
    const buffer = {
      size: desc.size,
      destroyed: false,
      mapAsync() {
        if (deferNextMap) {
          deferNextMap = false;
          return new Promise((resolve) => { resolveDeferredMap = resolve; });
        }
        if (rejectNextMap) {
          rejectNextMap = false;
          return Promise.reject(new Error("mapAsync rejected"));
        }
        return Promise.resolve();
      },
      getMappedRange(offset, size) {
        mappedRanges.push([offset, size]);
        return storage.slice(offset, offset + size);
      },
      unmap() {},
      destroy() { this.destroyed = true; },
    };
    createdBuffers.push(buffer);
    return buffer;
  };
  mock.device.createCommandEncoder = () => {
    encoderCalls++;
    if (encoderCalls === failEncoderCall) throw new Error("command encoder failed");
    return {
      copyBufferToBuffer(...args) { copyCalls.push(args); },
      finish() { return {}; },
    };
  };
  const executor = createVulkanWebGPUExecutor({ device: mock.device });
  executor.state.buffers.set(7, { size: 16 });
  executor.state.bufferSizes.set(7, 16);

  let oldScratchDestroyed = false;
  executor.state.mapReadScratch = { destroy() { oldScratchDestroyed = true; } };
  executor.state.mapReadScratchSize = 2;
  await assert.rejects(executor.readBuffer(7, 1, 3), /staging allocation failed/);
  assert.equal(oldScratchDestroyed, true);
  assert.equal(executor.state.mapReadScratch, null);
  assert.equal(executor.state.mapReadScratchSize, 0);
  assert.equal(executor.state.readbackBusy, false);

  const alignedSlice = await executor.readBuffer(7, 1, 3);
  assert.deepEqual([...alignedSlice], [1, 2, 3]);
  assert.deepEqual(copyCalls[0].slice(1), [0, createdBuffers[0], 0, 4]);
  assert.deepEqual(mappedRanges[0], [0, 4]);
  assert.equal(executor.state.mapReadScratch, createdBuffers[0]);

  deferNextMap = true;
  const firstRead = executor.readBuffer(7, 0, 4);
  assert.equal(executor.state.readbackBusy, true);
  await assert.rejects(executor.readBuffer(7, 0, 4), /command encoder failed/);
  const temporary = createdBuffers[1];
  assert.equal(temporary.destroyed, true);
  assert.equal(executor.state.readbackBusy, true, "the overlapping persistent read still owns the busy flag");
  resolveDeferredMap();
  assert.deepEqual([...(await firstRead)], [0, 1, 2, 3]);
  assert.equal(executor.state.readbackBusy, false);

  rejectNextMap = true;
  await assert.rejects(executor.readBuffer(7, 0, 4), /mapAsync rejected/);
  assert.equal(executor.state.readbackBusy, false);
  assert.deepEqual([...(await executor.readBuffer(7, 0, 4))], [0, 1, 2, 3]);
  assert.equal(executor.state.readbackBusy, false);
  deferNextMap = true;
  const direct = executor.readBuffer(7, 1, 3, (bytes) => {
    assert.deepEqual([...bytes], [1, 2, 3]);
    assert.equal(executor.state.readbackBusy, true);
    return bytes.length;
  });
  assert.deepEqual([...(await executor.readBuffer(7, 0, 4))], [0, 1, 2, 3]);
  assert.equal(createdBuffers.at(-1).destroyed, true);
  resolveDeferredMap();
  assert.equal(await direct, 3);
  await assert.rejects(executor.readBuffer(7, 0, 4, () => { throw new Error("sink failed"); }), /sink failed/);
  assert.equal(executor.state.readbackBusy, false);
  assert.deepEqual([...(await executor.readBuffer(7, 0, 4))], [0, 1, 2, 3]);
  executor.destroy();
});

test("VK_DESTROY_BUFFER flushes ordered work and releases buffer references across reuse cycles", () => {
  const mock = createMockWebGpuDevice();
  const events = [];
  const liveBuffers = new Set();
  let maxLiveBuffers = 0;
  mock.device.createBuffer = (desc) => {
    const buffer = {
      size: desc.size,
      destroyed: false,
      destroy() {
        if (this.destroyed) return;
        this.destroyed = true;
        liveBuffers.delete(this);
        events.push(["destroy", this]);
      },
    };
    liveBuffers.add(buffer);
    maxLiveBuffers = Math.max(maxLiveBuffers, liveBuffers.size);
    return buffer;
  };
  mock.device.queue.submit = () => events.push(["submit"]);
  mock.device.createCommandEncoder = () => ({
    copyBufferToBuffer: () => events.push(["copy"]),
    finish: () => {
      events.push(["finish"]);
      return {};
    },
  });
  const executor = createVulkanWebGPUExecutor({ device: mock.device });

  const destroyPacket = new Uint8Array(16);
  const packetView = new DataView(destroyPacket.buffer);
  packetView.setUint16(0, 0x147, true);
  packetView.setUint32(4, destroyPacket.byteLength, true);
  packetView.setUint32(8, 1, true);
  packetView.setUint32(12, 9, true);
  assert.equal(isVulkanOpcode(0x146), true, "the existing highest Vulkan opcode stays in the range");
  assert.equal(isVulkanOpcode(0x147), true);
  const destroy = decodeVulkanCommand(packetView, 0, 0x147, 0, 16, new Uint8Array());
  assert.deepEqual(destroy, { type: 0x147, flags: 0, bufferId: 1, deviceId: 9 });
  assert.throws(() => decodeVulkanCommand(packetView, 0, 0x147, 0, 8, new Uint8Array()), /truncated VK_DESTROY_BUFFER/);

  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x80 },
  ]);
  const destroyedBuffer = executor.state.buffers.get(1);
  const group = {
    entriesByBinding: new Map([
      [0, { kind: "buffer", bufferId: 1 }],
      [1, { kind: "buffer", bufferId: 2 }],
    ]),
    gpuBindGroups: new WeakMap(),
    lastPipeline: {},
    lastSetIndex: 0,
    lastGpuBindGroup: {},
  };
  const oldGpuBindGroups = group.gpuBindGroups;
  executor.state.bindGroups.set(10, group);
  executor.state.bindGroupCache.set("pipeline:0:b:1:0:64", {});
  executor.state.bindGroupCache.set("pipeline:1:b:2:0:64", {});
  executor.state.bindGroupCache.set("pipeline:2:b:10:0:64", {});
  executor.state.bindGroupCache.set("unrelated", {});
  executor.state.bufferShadow.set(1, new Uint8Array(64));
  executor.state.softBuffers.set(1, new Uint8Array(64));
  executor.state.mruBufferId = 1;
  executor.state.mruBuffer = destroyedBuffer;
  events.length = 0;

  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 1, dstBufferId: 2, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 2, dstBufferId: 1, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
    destroy,
  ]);

  assert.deepEqual(events.map(([name]) => name), ["copy", "copy", "finish", "submit", "destroy"]);
  assert.equal(events[4][1], destroyedBuffer);
  assert.equal(executor.state.buffers.has(1), false);
  assert.equal(executor.state.bufferSizes.has(1), false);
  assert.equal(executor.state.bufferVkUsage.has(1), false);
  assert.equal(executor.state.bufferShadow.has(1), false);
  assert.equal(executor.state.softBuffers.has(1), false);
  assert.equal(executor.state.encoderReadBuffers.has(1), false);
  assert.equal(executor.state.mruBuffer, null);
  assert.equal(group.entriesByBinding.has(0), false);
  assert.equal(group.entriesByBinding.get(1).bufferId, 2, "other bindings in the group remain intact");
  assert.notEqual(group.gpuBindGroups, oldGpuBindGroups);
  assert.equal(group.lastGpuBindGroup, null);
  assert.equal(executor.state.bindGroupCache.has("pipeline:0:b:1:0:64"), false);
  assert.equal(executor.state.bindGroupCache.has("pipeline:1:b:2:0:64"), true);
  assert.equal(executor.state.bindGroupCache.has("pipeline:2:b:10:0:64"), true, "id 1 must not match the id 10 signature");
  assert.equal(executor.state.bindGroupCache.has("unrelated"), true);

  executor.executeBatch([{ type: WasmGpuVulkanOpcode.VK_DESTROY_BUFFER, bufferId: 2, deviceId: 9 }]);
  assert.equal(liveBuffers.size, 0);
  assert.equal(executor.state.bindGroupCache.has("pipeline:1:b:2:0:64"), false);
  assert.equal(executor.state.bindGroupCache.has("pipeline:2:b:10:0:64"), true);
  assert.equal(executor.state.bindGroupCache.has("unrelated"), true);
  for (let i = 0; i < 64; i++) {
    executor.executeBatch([
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 100, sizeBytes: 64, usage: 0x80 },
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 101, sizeBytes: 64, usage: 0x80 },
      { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 100, dstBufferId: 101, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
      { type: WasmGpuVulkanOpcode.VK_DESTROY_BUFFER, bufferId: 100, deviceId: 9 },
      { type: WasmGpuVulkanOpcode.VK_DESTROY_BUFFER, bufferId: 101, deviceId: 9 },
    ]);
    assert.equal(liveBuffers.size, 0);
    assert.equal(executor.state.buffers.size, 0);
  }
  assert.equal(maxLiveBuffers, 2);
  executor.destroy();
});

test("VK_DESTROY_IMAGE_VIEW and VK_DESTROY_IMAGE release only owned image state after submitted work", () => {
  const mock = createMockWebGpuDevice();
  const events = [];
  let nextView = 1;
  mock.device.createTexture = (desc) => {
    const texture = {
      width: desc.size[0],
      height: desc.size[1],
      dimension: desc.dimension || "2d",
      format: desc.format,
      destroyed: false,
      createView: () => ({ id: nextView++ }),
      destroy() {
        if (!this.destroyed) events.push(["destroy-texture", this]);
        this.destroyed = true;
      },
    };
    return texture;
  };
  mock.device.queue.submit = () => events.push(["submit"]);
  mock.device.createCommandEncoder = () => ({
    copyTextureToTexture: () => events.push(["copy-image"]),
    finish: () => {
      events.push(["finish"]);
      return {};
    },
  });
  const executor = createVulkanWebGPUExecutor({ device: mock.device });
  const destroyViewPacket = new Uint8Array(16);
  const packetView = new DataView(destroyViewPacket.buffer);
  packetView.setUint16(0, 0x149, true);
  packetView.setUint32(4, 16, true);
  packetView.setUint32(8, 101, true);
  packetView.setUint32(12, 9, true);
  assert.equal(isVulkanOpcode(0x149), true);
  assert.deepEqual(
    decodeVulkanCommand(packetView, 0, 0x149, 0, 16, new Uint8Array()),
    { type: 0x149, flags: 0, viewId: 101, deviceId: 9 },
  );
  assert.throws(
    () => decodeVulkanCommand(packetView, 0, 0x149, 0, 8, new Uint8Array()),
    /truncated VK_DESTROY_IMAGE_VIEW/,
  );
  const destroyImagePacket = new Uint8Array(16);
  const destroyImageView = new DataView(destroyImagePacket.buffer);
  destroyImageView.setUint16(0, 0x148, true);
  destroyImageView.setUint32(4, 16, true);
  destroyImageView.setUint32(8, 1, true);
  destroyImageView.setUint32(12, 9, true);
  assert.equal(isVulkanOpcode(0x148), true);
  assert.deepEqual(
    decodeVulkanCommand(destroyImageView, 0, 0x148, 0, 16, new Uint8Array()),
    { type: 0x148, flags: 0, imageId: 1, deviceId: 9 },
  );
  assert.throws(
    () => decodeVulkanCommand(destroyImageView, 0, 0x148, 0, 8, new Uint8Array()),
    /truncated VK_DESTROY_IMAGE/,
  );

  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 1, width: 4, height: 4, format: 37, usage: 0x14 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE, imageId: 2, width: 4, height: 4, format: 37, usage: 0x14 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 101, imageId: 1, format: 37, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 102, imageId: 1, format: 37, aspectMask: 1 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_IMAGE_VIEW, viewId: 110, imageId: 2, format: 37, aspectMask: 1 },
  ]);
  const image1 = executor.state.images.get(1);
  const image2 = executor.state.images.get(2);
  const group = {
    entriesByBinding: new Map([
      [0, { kind: "textureView", viewId: 101 }],
      [1, { kind: "storageTextureView", viewId: 102 }],
      [2, { kind: "textureView", viewId: 110 }],
      [3, { kind: "textureView", viewId: 1 }],
    ]),
    gpuBindGroups: new WeakMap(),
    lastPipeline: {},
    lastSetIndex: 0,
    lastGpuBindGroup: {},
    texImageIds: [1, 1, 2, 1],
  };
  const originalGroupCache = group.gpuBindGroups;
  executor.state.bindGroups.set(1, group);
  executor.state.bindGroupCache.set("set|0:v:101|layout", {});
  executor.state.bindGroupCache.set("set|1:v:102|layout", {});
  executor.state.bindGroupCache.set("set|2:v:110|layout", {});
  executor.state.bindGroupCache.set("set|0:v:1010|layout", {});
  executor.state.bindGroupCache.set("set|0:v:1010|4:v:101|layout", {});
  executor.state.bindGroupCache.set("set|3:v:1|layout", {});
  executor.state.bindGroupCache.set("unrelated", {});
  executor.state.blitBindGroups.set("view-101", { imageId: 1, viewId: 101 });
  executor.state.blitBindGroups.set("view-102", { imageId: 1, viewId: 102 });
  executor.state.blitBindGroups.set("view-110", { imageId: 2, viewId: 110 });
  executor.state.blitBindGroups.set("default-view-1", { imageId: 1, viewId: 0 });

  events.length = 0;
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CMD_COPY_IMAGE,
      srcImageId: 1,
      dstImageId: 2,
      width: 4,
      height: 4,
      srcX: 0,
      srcY: 0,
      dstX: 0,
      dstY: 0,
    },
    decodeVulkanCommand(packetView, 0, 0x149, 0, 16, new Uint8Array()),
  ]);
  assert.deepEqual(events.map(([name]) => name), ["copy-image", "finish", "submit"]);
  assert.equal(image1.destroyed, false, "destroying a view leaves its source image alive");
  assert.equal(executor.state.imageViews.has(101), false);
  assert.equal(executor.state.imageViewMeta.has(101), false);
  assert.equal(executor.state.imageViews.has(102), true, "other views of the image remain live");
  assert.equal(executor.state.imageViews.has(110), true, "views on other images remain live");
  assert.equal(group.entriesByBinding.has(0), false);
  assert.equal(group.entriesByBinding.get(1).viewId, 102);
  assert.equal(group.entriesByBinding.get(2).viewId, 110);
  assert.equal(group.entriesByBinding.get(3).viewId, 1, "default image views remain while their image is alive");
  assert.notEqual(group.gpuBindGroups, originalGroupCache);
  assert.deepEqual(group.texImageIds, [1, 2, 1]);
  assert.equal(executor.state.bindGroupCache.has("set|0:v:101|layout"), false);
  assert.equal(executor.state.bindGroupCache.has("set|1:v:102|layout"), true);
  assert.equal(executor.state.bindGroupCache.has("set|2:v:110|layout"), true);
  assert.equal(executor.state.bindGroupCache.has("set|0:v:1010|layout"), true, "view IDs are matched exactly");
  assert.equal(executor.state.bindGroupCache.has("set|0:v:1010|4:v:101|layout"), false, "later exact matches are invalidated too");
  assert.equal(executor.state.bindGroupCache.has("set|3:v:1|layout"), true);
  assert.equal(executor.state.bindGroupCache.has("unrelated"), true);
  assert.equal(executor.state.blitBindGroups.has("view-101"), false);
  assert.equal(executor.state.blitBindGroups.has("view-102"), true);
  assert.equal(executor.state.blitBindGroups.has("default-view-1"), true);

  events.length = 0;
  executor.executeBatch([decodeVulkanCommand(destroyImageView, 0, 0x148, 0, 16, new Uint8Array())]);
  assert.deepEqual(events.map(([name]) => name), ["destroy-texture"]);
  assert.equal(events[0][1], image1);
  assert.equal(executor.state.images.has(1), false);
  assert.equal(executor.state.imageMeta.has(1), false);
  assert.equal(executor.state.imageViews.has(102), false, "destroying an image releases its remaining views");
  assert.equal(executor.state.imageViews.has(110), true, "destroying one image preserves other image views");
  assert.equal(executor.state.bindGroupCache.has("set|1:v:102|layout"), false);
  assert.equal(executor.state.bindGroupCache.has("set|2:v:110|layout"), true);
  assert.equal(executor.state.bindGroupCache.has("set|3:v:1|layout"), false, "the image's implicit default view is removed");
  assert.equal(executor.state.blitBindGroups.has("view-102"), false);
  assert.equal(executor.state.blitBindGroups.has("view-110"), true);
  assert.equal(executor.state.blitBindGroups.has("default-view-1"), false);
  assert.deepEqual(group.texImageIds, [2]);
  assert.equal(executor.state.images.get(2), image2);
  assert.equal(image2.destroyed, false);

  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 700, width: 8, height: 8, format: 44, minImageCount: 2 },
  ]);
  const swapchainImage = executor.state.images.get(701);
  events.length = 0;
  executor.executeBatch([decodeVulkanCommand(destroyImageView, 0, 0x148, 0, 16, new Uint8Array())]);
  assert.equal(executor.state.images.get(701), swapchainImage, "swapchain images stay owned by their swapchain");
  assert.equal(swapchainImage.destroyed, false);
  assert.deepEqual(events, []);

  const softwareExecutor = createVulkanWebGPUExecutor({ device: null, display: {} });
  let softwareDestroyed = false;
  softwareExecutor.state.images.set(99, { destroy() { softwareDestroyed = true; } });
  softwareExecutor.state.imageMeta.set(99, { width: 1, height: 1 });
  softwareExecutor.executeBatch([{ type: WasmGpuVulkanOpcode.VK_DESTROY_IMAGE, imageId: 99, deviceId: 9 }]);
  assert.equal(softwareDestroyed, true);
  assert.equal(softwareExecutor.state.images.has(99), false);
  softwareExecutor.destroy();
  executor.destroy();
});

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
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, width: 16, height: 16, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 1, dstOffset: 0, data: new Uint8Array(64) },
  ]);
  mock.resetSubmitCount();

  // Record a render pass + draw reading buffer 1, then upload to unrelated buffer 2.
  // Should NOT flush mid-frame; only 1 queue.submit at end of executeBatch.
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 1,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(32) },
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
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, swapchainId: 1, width: 16, height: 16, format: 44, minImageCount: 2 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 64, usage: 0x80 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 2, sizeBytes: 64, usage: 0x40 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 3, sizeBytes: 64, usage: 0x01 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 4, sizeBytes: 64, usage: 0x02 },
  ]);

  // Case 1: upload to bound index buffer (buffer 2) after drawIndexed
  mock.resetSubmitCount();
  executor.executeBatch([
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 1,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_VERTEX_BUFFERS, firstBinding: 0, bufferId: 1, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_INDEX_BUFFER, bufferId: 2, indexType: 0, offsetBytes: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 2, dstOffset: 0, data: new Uint8Array(16) },
    {
      type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS,
      swapchainId: 1,
      imageIndex: 0,
      flags: 0,
      loadOp: 0,
      r: 0,
      g: 0,
      b: 0,
      a: 1,
    },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW_INDEXED, indexCount: 3, instanceCount: 1, firstIndex: 0, vertexOffset: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS },
  ]);
  assert.equal(mock.getSubmitCount(), 2);

  // Case 2: upload to copyBufferToBuffer src (buffer 3) after copyBufferToBuffer
  mock.resetSubmitCount();
  executor.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 3, dstBufferId: 4, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
    { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 3, dstOffset: 0, data: new Uint8Array(16) },
    { type: WasmGpuVulkanOpcode.VK_CMD_COPY_BUFFER, srcBufferId: 3, dstBufferId: 4, srcOffset: 0, dstOffset: 0, sizeBytes: 16 },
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
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 10, sizeBytes: 256, usage: 0x01 | 0x80 },
      { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 10, dstOffset: 0, data: new Uint8Array(64).fill(0x55) },
      // Pure vertex buffer (0x80 only) still skips shadow
      { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 11, sizeBytes: 256, usage: 0x80 },
      { type: WasmGpuVulkanOpcode.VK_UPLOAD_STAGING, bufferId: 11, dstOffset: 0, data: new Uint8Array(64).fill(0x77) },
    ]);
    assert.equal(executor.state.bufferShadow.has(10), true);
    assert.equal(executor.state.bufferShadow.has(11), false);
    executor.destroy();
  } finally {
    globalThis.__fexGpuTrace = prevTrace;
  }
});
