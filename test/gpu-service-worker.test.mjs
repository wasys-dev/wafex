// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

test("GpuServiceWorker requests BCn/timestamp features, sRGB viewFormats, tracks uncapturederror & device.lost, and cleans up on shutdown", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  const posted = [];
  const requestDeviceArgs = [];
  const configureCalls = [];
  const listeners = new Map();
  let resolveLost;
  const lostPromise = new Promise((r) => {
    resolveLost = r;
  });
  let destroyed = false;
  let closed = false;

  const mockDevice = {
    features: new Set(["texture-compression-bc"]),
    lost: lostPromise,
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, new Set());
      listeners.get(type).add(fn);
    },
    removeEventListener(type, fn) {
      listeners.get(type)?.delete(fn);
    },
    destroy() {
      destroyed = true;
    },
  };

  globalThis.fetch = async () => ({ ok: false });
  globalThis.OffscreenCanvas = class {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext(kind) {
      if (kind !== "webgpu") return null;
      return {
        configure(desc) {
          configureCalls.push(desc);
        },
        unconfigure() {},
      };
    }
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        requestAdapter: async () => ({
          features: new Set(["texture-compression-bc", "timestamp-query"]),
          info: { description: "Mock BCn Adapter" },
          requestDevice: async (opts) => {
            requestDeviceArgs.push(opts);
            return mockDevice;
          },
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {
      closed = true;
    },
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w142b=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));

    assert.equal(requestDeviceArgs.length, 1);
    assert.deepEqual(requestDeviceArgs[0], {
      requiredFeatures: ["texture-compression-bc", "timestamp-query"],
    });
    assert.equal(configureCalls.length, 1);
    assert.deepEqual(configureCalls[0].viewFormats, ["bgra8unorm-srgb"]);

    // Fire uncapturederror and check get_status reporting
    const errHandlers = listeners.get("uncapturederror");
    assert.ok(errHandlers && errHandlers.size >= 1);
    for (const fn of errHandlers) fn({ error: { message: "bad-shader-op" } });

    await globalThis.self.onmessage({ data: { type: "get_status" } });
    const status1 = posted.find((m) => m.type === "gpu_status");
    assert.ok(status1);
    assert.equal(status1.uncapturedErrorCount, 1);
    assert.equal(status1.lastUncapturedError, "bad-shader-op");
    assert.equal(status1.deviceLostCount, 0);

    // Fire device.lost before shutdown
    resolveLost({ reason: "destroyed", message: "gpu reset" });
    await new Promise((r) => setTimeout(r, 10));
    const lostMsg = posted.find((m) => m.type === "gpu_device_lost");
    assert.ok(lostMsg);
    assert.equal(lostMsg.reason, "destroyed");
    assert.equal(lostMsg.deviceLostCount, 1);

    // Idempotent shutdown
    await Promise.all([
      globalThis.self.onmessage({ data: { type: "shutdown" } }),
      globalThis.self.onmessage({ data: { type: "shutdown" } }),
    ]);
    assert.equal(closed, true);
    assert.equal(destroyed, false); // already cleared on device.lost
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});
