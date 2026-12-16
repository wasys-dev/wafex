// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import { createVulkanWebGPUExecutor, WasmGpuVulkanOpcode } from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";
import { createIndexedDbWgslCache } from "@wasys-dev/web-devices/gpu/naga-spirv-bridge.js";

test("VulkanWebGPUExecutor readBuffer destroys staging buffer when mapAsync rejects", async () => {
  let destroyedCount = 0;
  let createdStagingCount = 0;
  const fakeDevice = {
    createBuffer(desc) {
      const isStaging = (desc.usage & 1) !== 0;
      if (isStaging) createdStagingCount++;
      return {
        size: desc.size,
        usage: desc.usage,
        async mapAsync() {
          throw new Error("simulated mapAsync failure");
        },
        getMappedRange() {
          return new ArrayBuffer(desc.size);
        },
        unmap() {},
        destroy() {
          if (isStaging) destroyedCount++;
        },
      };
    },
    createCommandEncoder() {
      return {
        copyBufferToBuffer() {},
        finish() {
          return {};
        },
      };
    },
    queue: {
      writeBuffer() {},
      submit() {},
    },
  };

  const exec = createVulkanWebGPUExecutor({ device: fakeDevice });
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, bufferId: 1, sizeBytes: 16, usage: 0x80 },
  ]);

  await assert.rejects(() => exec.readBuffer(1, 0, 16), /simulated mapAsync failure/);
  assert.equal(createdStagingCount, 1);
  assert.equal(destroyedCount, 1);
  exec.destroy();
});

test("createIndexedDbWgslCache get() enforces maxEntries cap on IndexedDB hit", async () => {
  const prevIdb = globalThis.indexedDB;
  const stored = new Map([
    ["h1", "fn f1() {}"],
    ["h2", "fn f2() {}"],
    ["h3", "fn f3() {}"],
  ]);

  globalThis.indexedDB = {
    open() {
      const req = {
        result: {
          objectStoreNames: { contains: () => true },
          transaction() {
            const tx = {
              objectStore() {
                return {
                  get(key) {
                    const getReq = { result: stored.has(key) ? { hash: key, wgsl: stored.get(key) } : undefined };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                };
              },
            };
            return tx;
          },
          close() {},
        },
      };
      queueMicrotask(() => req.onsuccess?.());
      return req;
    },
  };

  try {
    const cache = createIndexedDbWgslCache("test-w340-cap", { maxEntries: 2 });
    assert.equal(await cache.get("h1"), "fn f1() {}");
    assert.equal(await cache.get("h2"), "fn f2() {}");
    assert.equal(await cache.get("h3"), "fn f3() {}");
    assert.equal(cache.size(), 2);
    assert.equal(cache.getStats().evictions, 1);
    await cache.close();
  } finally {
    if (prevIdb === undefined) {
      delete globalThis.indexedDB;
    } else {
      globalThis.indexedDB = prevIdb;
    }
  }
});
