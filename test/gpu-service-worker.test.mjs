// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import test from "node:test";
import { FEX_GPU_ABI_VERSION, FEX_GPU_RING_MAGIC } from "../runtime/private-gpu/GpuImports.js";
import { FexGpuVulkanOpcode } from "../runtime/private-gpu/VulkanWebGPUExecutor.js";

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

test("GpuServiceWorker reset and shutdown retire gpuBridge, release ring ctrl SABs, and destroy prewarmedGpuDevice", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  const posted = [];
  let deviceDestroyed = 0;
  let unconfigured = 0;
  let workerClosed = false;
  const createdTextures = [];
  const createdBuffers = [];

  const mockDevice = {
    features: new Set(["texture-compression-bc"]),
    lost: new Promise(() => {}),
    addEventListener() {},
    removeEventListener() {},
    createBuffer: (desc) => {
      const b = { ...desc, destroyed: false, destroy() { this.destroyed = true; } };
      createdBuffers.push(b);
      return b;
    },
    createTexture: (desc) => {
      const t = { ...desc, destroyed: false, createView: () => ({}), destroy() { this.destroyed = true; } };
      createdTextures.push(t);
      return t;
    },
    createSampler: (desc) => ({ ...desc }),
    createShaderModule: ({ code }) => ({ code }),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: () => ({}) }),
    queue: { writeBuffer: () => {}, writeTexture: () => {}, submit: () => {} },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ setPipeline: () => {}, draw: () => {}, end: () => {} }),
      finish: () => ({}),
    }),
    destroy() {
      deviceDestroyed++;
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
        configure() {},
        unconfigure() {
          unconfigured++;
        },
        getCurrentTexture: () => ({ width: 256, height: 256, createView: () => ({}) }),
      };
    }
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        requestAdapter: async () => ({
          features: new Set(["texture-compression-bc"]),
          info: { description: "Mock Reset Adapter" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {
      workerClosed = true;
    },
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w144b-reset=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));

    let portClosed = false;
    const port = {
      onmessage: null,
      start() {},
      close() { portClosed = true; },
    };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    assert.equal(typeof port.onmessage, "function");

    // Round 1 context_create + context_destroy via RPC port
    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new Int32Array(new SharedArrayBuffer(16));
    port.onmessage({
      data: {
        op: "context_create",
        dispHandle: 1,
        cmdRingPtr: 1024n,
        cmdRingBytes: 4096,
        stagingPtr: 8192n,
        stagingBytes: 4096,
        memory: mem,
        ctrl: ctrl.buffer,
      },
    });
    const ctxHandle = Atomics.load(ctrl, 1);
    assert.ok(ctxHandle > 0);
    Atomics.store(ctrl, 0, 0);
    port.onmessage({ data: { op: "context_destroy", ctxHandle, ctrl: ctrl.buffer } });
    assert.equal(Atomics.load(ctrl, 1), 0);

    // Multi-round reset retires gpuBridge without destroying prewarmedGpuDevice or closing worker
    await globalThis.self.onmessage({ data: { type: "reset" } });
    assert.equal(portClosed, true);
    assert.ok(unconfigured >= 1);
    assert.equal(deviceDestroyed, 0);
    assert.equal(workerClosed, false);
    assert.ok(posted.some((m) => m.type === "gpu_reset_done"));

    // Final shutdown destroys prewarmedGpuDevice and closes worker
    await globalThis.self.onmessage({ data: { type: "shutdown" } });
    assert.equal(deviceDestroyed, 1);
    assert.equal(workerClosed, true);
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker caches Int32Array ctrl views per SharedArrayBuffer across interleaved threads", async () => {
  const origSelf = globalThis.self;
  const origNav = Object.getOwnPropertyDescriptor(globalThis, "navigator")?.value;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  let attachedPort = null;
  globalThis.self = {
    location: { href: "http://127.0.0.1/runtime/private-gpu/GpuServiceWorker.js" },
    postMessage: () => {},
    close: () => {},
  };
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: { gpu: undefined } });
  globalThis.OffscreenCanvas = class {
    constructor(w, h) { this.width = w; this.height = h; }
    getContext() { return null; }
  };
  globalThis.fetch = async () => { throw new Error("no wasm"); };

  try {
    const modUrl = new URL(`../runtime/private-gpu/GpuServiceWorker.js?t=${Date.now()}_cache`, import.meta.url);
    await import(modUrl.href);

    const port = {
      onmessage: null,
      start: () => {},
      close: () => {},
    };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    attachedPort = port;

    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrlA = new Int32Array(new SharedArrayBuffer(16));
    const ctrlB = new Int32Array(new SharedArrayBuffer(16));

    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl: ctrlA.buffer },
    });
    const ctxHandle = Atomics.load(ctrlA, 1);
    assert.ok(ctxHandle > 0);

    // Interleaved empty submits from thread A and thread B
    for (let i = 0; i < 4; i++) {
      Atomics.store(ctrlA, 0, 0);
      port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 0, flags: 0, ctrl: ctrlA.buffer } });
      assert.equal(Atomics.load(ctrlA, 0), 1);
      assert.equal(Atomics.load(ctrlA, 1), 0);

      Atomics.store(ctrlB, 0, 0);
      port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 0, flags: 0, ctrl: ctrlB.buffer } });
      assert.equal(Atomics.load(ctrlB, 0), 1);
      assert.equal(Atomics.load(ctrlB, 1), 0);
    }

    port.onmessage({ data: { op: "context_destroy", ctxHandle, ctrl: ctrlA.buffer } });
    assert.equal(Atomics.load(ctrlA, 1), 0);
    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    if (attachedPort) attachedPort.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker reuses frameBitmapMsg/transferList on PRESENT and closes bitmap on postMessage failure", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  const posted = [];
  let failPostBitmap = false;
  let closedBitmaps = 0;
  let attachedPort = null;

  globalThis.fetch = undefined;
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: {} });
  globalThis.OffscreenCanvas = class MockSwapOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext(kind) {
      if (kind !== "webgl2") return null;
      return {
        getParameter: () => "mock-gl",
        flush: () => {},
        clearColor: () => {},
        clear: () => {},
        viewport: () => {},
      };
    }
    transferToImageBitmap() {
      return {
        close: () => {
          closedBitmaps += 1;
        },
      };
    }
  };
  globalThis.self = {
    postMessage(msg, transfer) {
      if (msg?.type === "gpu_frame_bitmap") {
        if (failPostBitmap) throw new Error("postMessage failed");
        posted.push({ msg, transfer, bitmap: msg.bitmap, transfer0: transfer?.[0] });
      }
    },
    close() {},
  };

  try {
    const modUrl = new URL(`../runtime/private-gpu/GpuServiceWorker.js?t=${Date.now()}_swap`, import.meta.url);
    await import(modUrl.href);

    const port = { onmessage: null, start: () => {}, close: () => {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    attachedPort = port;

    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new Int32Array(new SharedArrayBuffer(16));

    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl: ctrl.buffer },
    });
    const ctxHandle = Atomics.load(ctrl, 1);
    assert.ok(ctxHandle > 0);

    // Two SWAP_BUFFERS submits reuse the same message/transfer containers and clear bitmap ref after postMessage.
    const writeSwapPacket = (ringOffset) => {
      const p = 1024 + 32 + ringOffset;
      const pdv = new DataView(mem.buffer, p, 16);
      pdv.setUint16(0, 15, true); // FexGpuOpcode.SWAP_BUFFERS
      pdv.setUint16(2, 0, true);
      pdv.setUint32(4, 16, true);
      pdv.setInt32(8, 1, true);
      pdv.setUint32(12, 0, true);
    };
    writeSwapPacket(0);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 16, flags: 1, ctrl: ctrl.buffer } });
    writeSwapPacket(16);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 32, flags: 1, ctrl: ctrl.buffer } });
    assert.equal(posted.length, 2);
    assert.equal(posted[0].msg, posted[1].msg);
    assert.equal(posted[0].transfer, posted[1].transfer);
    assert.equal(posted[0].msg.bitmap, null);
    assert.equal(posted[0].transfer[0], null);
    assert.notEqual(posted[0].bitmap, null);

    // If postMessage throws, bitmap.close() is called cleanly.
    failPostBitmap = true;
    writeSwapPacket(32);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 48, flags: 1, ctrl: ctrl.buffer } });
    assert.equal(closedBitmaps, 1);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    if (attachedPort) attachedPort.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker MRU-caches lastCtrlView on consecutive submits", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const origWeakMapGet = WeakMap.prototype.get;
  let attachedPort = null;

  try {
    globalThis.self = {
      postMessage() {},
      close() {},
      onmessage: null,
    };
    Object.defineProperty(globalThis, "navigator", { configurable: true, value: undefined });
    globalThis.OffscreenCanvas = undefined;
    globalThis.fetch = undefined;

    await import(`../runtime/private-gpu/GpuServiceWorker.js?mru=${Date.now()}_${Math.random()}`);
    const port = { onmessage: null, start() {}, close() {} };
    attachedPort = port;
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });

    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new Int32Array(new SharedArrayBuffer(16));
    port.onmessage({
      data: {
        op: "context_create",
        dispHandle: 1,
        cmdRingPtr: 1024n,
        cmdRingBytes: 4096,
        stagingPtr: 0n,
        stagingBytes: 0,
        memory: mem,
        ctrl: ctrl.buffer,
      },
    });
    const ctxHandle = Atomics.load(ctrl, 1);
    assert.ok(ctxHandle > 0);

    // Consecutive submits on the same ctrl SAB hit the 1-entry MRU cache without WeakMap.get
    let weakMapGets = 0;
    WeakMap.prototype.get = function (...args) {
      weakMapGets++;
      return origWeakMapGet.apply(this, args);
    };
    try {
      port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 0, flags: 0, ctrl: ctrl.buffer } });
      port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 0, flags: 0, ctrl: ctrl.buffer } });
      assert.equal(weakMapGets, 0);
    } finally {
      WeakMap.prototype.get = origWeakMapGet;
    }

    // context_destroy clears MRU + WeakMap entry cleanly
    port.onmessage({ data: { op: "context_destroy", ctxHandle, ctrl: ctrl.buffer } });
    assert.equal(Atomics.load(ctrl, 1), 0);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    WeakMap.prototype.get = origWeakMapGet;
    if (attachedPort) attachedPort.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker detach_client destroys leaked GPU contexts and clears ctrlViewCache", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  let port1Closed = false;
  let port1 = null;
  let port2 = null;

  try {
    globalThis.self = {
      postMessage() {},
      close() {},
      onmessage: null,
    };
    Object.defineProperty(globalThis, "navigator", { configurable: true, value: undefined });
    globalThis.OffscreenCanvas = undefined;
    globalThis.fetch = undefined;

    await import(`../runtime/private-gpu/GpuServiceWorker.js?detach=${Date.now()}_${Math.random()}`);
    port1 = { onmessage: null, start() {}, close() { port1Closed = true; } };
    port2 = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port: port1 } });
    await globalThis.self.onmessage({ data: { type: "attach_client", port: port2 } });

    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);

    const ctrl1 = new Int32Array(new SharedArrayBuffer(16));
    port1.onmessage({
      data: {
        op: "context_create",
        dispHandle: 1,
        cmdRingPtr: 1024n,
        cmdRingBytes: 4096,
        stagingPtr: 0n,
        stagingBytes: 0,
        memory: mem,
        ctrl: ctrl1.buffer,
      },
    });
    const leakedHandle = Atomics.load(ctrl1, 1);
    assert.ok(leakedHandle > 0);

    // Detach port1 without calling context_destroy: leakedHandle must be destroyed
    await globalThis.self.onmessage({ data: { type: "detach_client", port: port1 } });
    assert.equal(port1Closed, true);
    assert.equal(port1.onmessage, null);

    // Submitting to leakedHandle from port2 returns -EBADF (-9)
    const ctrl2 = new Int32Array(new SharedArrayBuffer(16));
    port2.onmessage({ data: { op: "submit", ctxHandle: leakedHandle, writeOffset: 0, flags: 0, ctrl: ctrl2.buffer } });
    assert.equal(Atomics.load(ctrl2, 1), -9);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    if (port1) port1.onmessage = null;
    if (port2) port2.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker guards detach_client racing with attach_client init and rejects unaligned ctrl SABs", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  let racingPort = null;
  let normalPort = null;

  try {
    let resolveAdapter;
    globalThis.self = {
      postMessage() {},
      close() {},
      onmessage: null,
    };
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        gpu: {
          requestAdapter: () => new Promise((r) => { resolveAdapter = r; }),
        },
      },
    });
    globalThis.OffscreenCanvas = undefined;
    globalThis.fetch = undefined;

    await import(`../runtime/private-gpu/GpuServiceWorker.js?race=${Date.now()}_${Math.random()}`);

    let racingStarted = false;
    let racingClosed = false;
    racingPort = {
      onmessage: null,
      start() { racingStarted = true; },
      close() { racingClosed = true; },
    };
    normalPort = { onmessage: null, start() {}, close() {} };

    // Start attach_client while ensureInitialized() is pending, then detach before init finishes
    const attachPromise = globalThis.self.onmessage({ data: { type: "attach_client", port: racingPort } });
    await globalThis.self.onmessage({ data: { type: "detach_client", port: racingPort } });
    resolveAdapter(null);
    await attachPromise;

    assert.equal(racingStarted, false);
    assert.equal(racingClosed, true);
    assert.equal(racingPort.onmessage, null);

    // Attach normalPort and verify unaligned 9-byte ctrl buffer does not throw
    await globalThis.self.onmessage({ data: { type: "attach_client", port: normalPort } });
    const unalignedCtrl = new SharedArrayBuffer(9);
    assert.doesNotThrow(() => {
      normalPort.onmessage({ data: { op: "submit", ctxHandle: 1, writeOffset: 0, flags: 0, ctrl: unalignedCtrl } });
    });

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    if (racingPort) racingPort.onmessage = null;
    if (normalPort) normalPort.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker reuses prewarmedGpuDevice across reset/re-attach without leaking devices and rejects attach_client racing with reset", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  let requestAdapterCalls = 0;
  let requestDeviceCalls = 0;
  let deviceDestroyed = 0;
  let configureCalls = 0;
  let unconfigureCalls = 0;
  const posted = [];
  const ports = [];

  const mockDevice = {
    features: new Set(),
    lost: new Promise(() => {}),
    addEventListener() {},
    removeEventListener() {},
    destroy() {
      deviceDestroyed++;
    },
  };

  try {
    globalThis.fetch = async () => ({ ok: false });
    globalThis.OffscreenCanvas = class {
      constructor(w, h) {
        this.width = w;
        this.height = h;
      }
      getContext(kind) {
        if (kind !== "webgpu") return null;
        return {
          configure() {
            configureCalls++;
          },
          unconfigure() {
            unconfigureCalls++;
          },
        };
      }
    };
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        gpu: {
          getPreferredCanvasFormat: () => "bgra8unorm",
          requestAdapter: async () => {
            requestAdapterCalls++;
            return {
              features: new Set(),
              info: { description: "Mock Adapter" },
              requestDevice: async () => {
                requestDeviceCalls++;
                return mockDevice;
              },
            };
          },
        },
      },
    });
    globalThis.self = {
      postMessage(msg) {
        posted.push(msg);
      },
      close() {},
      onmessage: null,
    };

    await import(`../runtime/private-gpu/GpuServiceWorker.js?multiround=${Date.now()}_${Math.random()}`);
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(requestAdapterCalls, 1);
    assert.equal(requestDeviceCalls, 1);
    assert.equal(configureCalls, 1);

    // Round 1 attach -> reset -> Round 2 attach must reuse prewarmedGpuDevice and unconfigure/reconfigure cleanly
    const p1 = { onmessage: null, start() {}, close() {} };
    ports.push(p1);
    await globalThis.self.onmessage({ data: { type: "attach_client", port: p1 } });
    await globalThis.self.onmessage({ data: { type: "reset" } });
    assert.ok(unconfigureCalls >= 1);
    assert.equal(deviceDestroyed, 0);

    const p2 = { onmessage: null, start() {}, close() {} };
    ports.push(p2);
    await globalThis.self.onmessage({ data: { type: "attach_client", port: p2 } });
    assert.equal(requestAdapterCalls, 1);
    assert.equal(requestDeviceCalls, 1);
    assert.equal(configureCalls, 2);

    // Racing attach_client + reset: if reset runs while attach_client is awaiting init, stale port is closed
    await globalThis.self.onmessage({ data: { type: "reset" } });
    let raceStarted = false;
    let raceClosed = false;
    const racePort = {
      onmessage: null,
      start() { raceStarted = true; },
      close() { raceClosed = true; },
    };
    ports.push(racePort);
    const attachRace = globalThis.self.onmessage({ data: { type: "attach_client", port: racePort } });
    await globalThis.self.onmessage({ data: { type: "reset" } });
    await attachRace;
    assert.equal(raceStarted, false);
    assert.equal(raceClosed, true);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
    assert.equal(deviceDestroyed, 1);
  } finally {
    for (const p of ports) p.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker detaches listener on device.lost and re-acquires fresh GPUDevice after reset", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const posted = [];
  const ports = [];
  let requestAdapterCalls = 0;
  let requestDeviceCalls = 0;
  let removedListeners = 0;
  let resolveLost1 = null;

  try {
    globalThis.fetch = async () => ({ ok: false });
    globalThis.OffscreenCanvas = class MockOffscreenCanvas {
      constructor(w, h) {
        this.width = w;
        this.height = h;
      }
      getContext(kind) {
        if (kind === "webgpu") {
          return {
            configure() {},
            unconfigure() {},
            getCurrentTexture: () => ({ createView: () => ({}) }),
          };
        }
        return null;
      }
      transferToImageBitmap() {
        return { close() {} };
      }
    };
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        gpu: {
          getPreferredCanvasFormat: () => "bgra8unorm",
          requestAdapter: async () => {
            requestAdapterCalls++;
            return {
              features: new Set(),
              info: { description: `Adapter-${requestAdapterCalls}` },
              requestDevice: async () => {
                requestDeviceCalls++;
                const isFirst = requestDeviceCalls === 1;
                return {
                  features: new Set(),
                  limits: {},
                  lost: isFirst
                    ? new Promise((resolve) => {
                        resolveLost1 = resolve;
                      })
                    : new Promise(() => {}),
                  addEventListener() {},
                  removeEventListener() {
                    removedListeners++;
                  },
                  createCommandEncoder: () => ({ finish: () => ({}) }),
                  queue: { submit() {} },
                  destroy() {},
                };
              },
            };
          },
        },
      },
    });
    globalThis.self = {
      postMessage(msg) {
        posted.push(msg);
      },
      close() {},
      onmessage: null,
    };

    await import(`../runtime/private-gpu/GpuServiceWorker.js?devlost=${Date.now()}_${Math.random()}`);
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(requestDeviceCalls, 1);

    // Trigger device.lost on device 1
    resolveLost1({ reason: "destroyed", message: "mock gpu lost" });
    await new Promise((r) => setTimeout(r, 10));
    assert.equal(removedListeners, 1);
    assert.ok(posted.some((m) => m.type === "gpu_device_lost" && m.deviceLostCount === 1));

    // Reset + attach_client must acquire a fresh GPUDevice (requestDeviceCalls === 2)
    await globalThis.self.onmessage({ data: { type: "reset" } });
    const p2 = { onmessage: null, start() {}, close() {} };
    ports.push(p2);
    await globalThis.self.onmessage({ data: { type: "attach_client", port: p2 } });
    assert.equal(requestAdapterCalls, 2);
    assert.equal(requestDeviceCalls, 2);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    for (const p of ports) p.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker does not leak OffscreenCanvases or bridge when reset races with prewarmResources", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const canvases = [];
  const ports = [];
  let resolveAdapter1 = null;
  let requestAdapterCalls = 0;

  try {
    globalThis.fetch = async () => ({ ok: false });
    globalThis.OffscreenCanvas = class MockOffscreenCanvas {
      constructor(w, h) {
        this.width = w;
        this.height = h;
        canvases.push(this);
      }
      getContext(kind) {
        if (kind === "webgpu") {
          return {
            configure() {},
            unconfigure() {},
            getCurrentTexture: () => ({ createView: () => ({}) }),
          };
        }
        return null;
      }
      transferToImageBitmap() {
        return { close() {} };
      }
    };
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        gpu: {
          getPreferredCanvasFormat: () => "bgra8unorm",
          requestAdapter: () => {
            requestAdapterCalls++;
            if (requestAdapterCalls === 1) {
              return new Promise((resolve) => {
                resolveAdapter1 = resolve;
              });
            }
            return Promise.resolve({
              features: new Set(),
              info: { description: "Adapter-2" },
              requestDevice: async () => ({
                features: new Set(),
                limits: {},
                lost: new Promise(() => {}),
                addEventListener() {},
                removeEventListener() {},
                createCommandEncoder: () => ({ finish: () => ({}) }),
                queue: { submit() {} },
                destroy() {},
              }),
            });
          },
        },
      },
    });
    globalThis.self = {
      postMessage() {},
      close() {},
      onmessage: null,
    };

    await import(`../runtime/private-gpu/GpuServiceWorker.js?resetrace=${Date.now()}_${Math.random()}`);
    await new Promise((r) => setTimeout(r, 10));
    assert.equal(canvases.length, 0);

    // Reset while initial prewarmResources() is still pending
    await globalThis.self.onmessage({ data: { type: "reset" } });
    // Now resolve the stale first adapter request
    resolveAdapter1({
      features: new Set(),
      info: { description: "StaleAdapter" },
      requestDevice: async () => ({
        features: new Set(),
        limits: {},
        lost: new Promise(() => {}),
        addEventListener() {},
        removeEventListener() {},
        createCommandEncoder: () => ({ finish: () => ({}) }),
        queue: { submit() {} },
        destroy() {},
      }),
    });
    await new Promise((r) => setTimeout(r, 20));
    // Stale ensureInitialized must abort before allocating OffscreenCanvases
    assert.equal(canvases.length, 0);

    // Fresh attach_client succeeds cleanly
    const p2 = { onmessage: null, start() {}, close() {} };
    ports.push(p2);
    await globalThis.self.onmessage({ data: { type: "attach_client", port: p2 } });
    assert.equal(canvases.length, 2);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
    assert.ok(canvases.every((c) => c.width === 0 && c.height === 0));
  } finally {
    for (const p of ports) p.onmessage = null;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker posts rate-limited gpu_error messages on uncapturederror and configures COPY_SRC usage", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  const posted = [];
  const configureCalls = [];
  const listeners = new Map();
  const mockDevice = {
    features: new Set(),
    lost: new Promise(() => {}),
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, new Set());
      listeners.get(type).add(fn);
    },
    removeEventListener(type, fn) {
      listeners.get(type)?.delete(fn);
    },
    destroy() {},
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
          features: new Set(),
          info: { description: "Mock Err Adapter" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w252err=${Date.now()}`);
    await new Promise((r) => setTimeout(r, 30));

    assert.ok(configureCalls.length >= 1);
    assert.ok((configureCalls[0].usage & 0x01) !== 0, "expected GPUTextureUsage.COPY_SRC in configure()");

    const errHandlers = listeners.get("uncapturederror");
    assert.ok(errHandlers && errHandlers.size >= 1);
    for (let i = 1; i <= 25; i++) {
      for (const fn of errHandlers) fn({ error: { message: `err-${i}` } });
    }
    const gpuErrors = posted.filter((m) => m.type === "gpu_error");
    assert.equal(gpuErrors.length, 21);
    assert.equal(gpuErrors[0].count, 1);
    assert.match(gpuErrors[0].message, /uncapturederror: err-1/);
    assert.match(gpuErrors[20].message, /rate-limit reached/);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker init gpuTrace=true sets __fexGpuTrace and rate-limits gpu_trace posts at 200", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const origTrace = globalThis.__fexGpuTrace;
  const origCb = globalThis.__fexGpuTraceCallback;

  const posted = [];
  globalThis.fetch = async () => ({ ok: false });
  globalThis.OffscreenCanvas = undefined;
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: {} });
  globalThis.self = {
    postMessage(msg) {
      posted.push(msg);
    },
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w255trace=${Date.now()}`);
    await globalThis.self.onmessage({ data: { type: "init", gpuTrace: true } });
    assert.equal(globalThis.__fexGpuTrace, true);
    assert.equal(typeof globalThis.__fexGpuTraceCallback, "function");

    for (let i = 0; i < 210; i++) {
      globalThis.__fexGpuTraceCallback(`line-${i}`);
    }
    const traces = posted.filter((m) => m.type === "gpu_trace");
    assert.equal(traces.length, 200);
    assert.equal(traces[0].line, "line-0");
    assert.equal(traces[199].line, "line-199");

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.__fexGpuTrace = origTrace;
    globalThis.__fexGpuTraceCallback = origCb;
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker handles buffer_readback RPC and notifies ctrl with -38 when unimplemented", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  globalThis.fetch = async () => ({ ok: false });
  globalThis.OffscreenCanvas = undefined;
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: {} });
  globalThis.self = {
    postMessage() {},
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w256readback=${Date.now()}`);
    const port = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    assert.equal(typeof port.onmessage, "function");

    const ctrl = new SharedArrayBuffer(16);
    const ctrlView = new Int32Array(ctrl);
    port.onmessage({
      data: { op: "buffer_readback", ctxHandle: 1, bufferId: 10, offset: 0, size: 16, ctrl },
    });
    assert.equal(Atomics.load(ctrlView, 0), 1);
    assert.equal(Atomics.load(ctrlView, 1), -38);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker onSwapBuffers emits [fex-gpu-trace] for first 5 presents with canvas/bitmap/error info", async () => {
  const src = fs.readFileSync(new URL("../runtime/private-gpu/GpuServiceWorker.js", import.meta.url), "utf8");
  assert.match(src, /swapPresentTraceCount\s*<\s*5/);
  assert.match(src, /\[fex-gpu-trace\] present#\$\{swapPresentTraceCount\} backend=\$\{backendLabel\} canvasSize=\$\{canvasSize\} bitmapSize=\$\{bitmapSize\} bitmapValid=\$\{bitmapValid\} uncapturedErrorCount=\$\{uncapturedErrorCount\} lastUncapturedError=/);
  assert.match(src, /typeof bridge\?\.backend\?\.readBuffer === "function"/);
  assert.match(src, /isSwiftShader = Boolean\(webgpuCtx && \/swiftshader\/i\.test\(prewarmedAdapterDetail \|\| ""\)\)/);
  assert.match(src, /presentMode=swiftshader-readback/);
});

test("GpuServiceWorker swiftshader-readback handles non-256-aligned w=300,h=4, resize reallocation, and retire() during pending mapAsync", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const origCreateImageBitmap = globalThis.createImageBitmap;
  const origImageData = globalThis.ImageData;

  const posted = [];
  const createdTextures = [];
  const createdBuffers = [];
  let pendingMapResolvers = [];
  let canvasW = 300;
  let canvasH = 4;

  globalThis.fetch = async () => ({ ok: false });
  globalThis.ImageData = class MockImageData {
    constructor(data, width, height) {
      this.data = data;
      this.width = width;
      this.height = height;
    }
  };
  globalThis.createImageBitmap = async (imgData) => ({
    width: imgData.width,
    height: imgData.height,
    data: imgData.data,
    close() {},
  });
  globalThis.OffscreenCanvas = class MockOffscreenCanvas {
    constructor(w, h) {
      this.width = canvasW || w;
      this.height = canvasH || h;
    }
    getContext(kind) {
      if (kind !== "webgpu") return null;
      return { configure() {}, unconfigure() {}, getCurrentTexture() { return null; } };
    }
  };

  const mockDevice = {
    features: new Set(),
    addEventListener() {},
    removeEventListener() {},
    destroy() {},
    lost: new Promise(() => {}),
    createTexture(desc) {
      const tex = { ...desc, destroyed: false, createView: () => ({}), destroy() { this.destroyed = true; } };
      createdTextures.push(tex);
      return tex;
    },
    createBuffer(desc) {
      const bpr = Math.ceil((canvasW * 4) / 256) * 256;
      const buf = {
        ...desc,
        destroyed: false,
        unmapped: false,
        mapAsync() {
          return new Promise((resolve) => pendingMapResolvers.push(resolve));
        },
        getMappedRange(off, len) {
          const out = new Uint8Array(len);
          for (let row = 0; row < canvasH; row++) {
            out[row * bpr + 0] = 10 + row;
            out[row * bpr + 1] = 20 + row;
            out[row * bpr + 2] = 30 + row;
            out[row * bpr + 3] = 255;
            const last = row * bpr + (canvasW - 1) * 4;
            out[last + 0] = 99;
            out[last + 1] = 88;
            out[last + 2] = 77;
            out[last + 3] = 255;
          }
          return out.buffer;
        },
        unmap() { this.unmapped = true; },
        destroy() { this.destroyed = true; },
      };
      createdBuffers.push(buf);
      return buf;
    },
    createCommandEncoder() {
      return {
        copyTextureToBuffer() {},
        finish() { return {}; },
      };
    },
    queue: { submit() {} },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "rgba8unorm",
        requestAdapter: async () => ({
          features: new Set(),
          info: { vendor: "google", architecture: "swiftshader", description: "swiftshader" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) { posted.push({ ...msg }); },
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w260ss=${Date.now()}`);
    const port = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });

    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new SharedArrayBuffer(16);

    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl },
    });
    const ctxHandle = Atomics.load(new Int32Array(ctrl), 1);
    assert.ok(ctxHandle > 0);

    // Emit SWAP_BUFFERS (opcode 15, 16 bytes) at w=300, h=4 (non-256-aligned: bpr=1280).
    const cmdView = new DataView(mem.buffer, 1024 + 32, 64);
    cmdView.setUint16(0, 15, true); // SWAP_BUFFERS
    cmdView.setUint16(2, 0, true);
    cmdView.setUint32(4, 16, true);
    cmdView.setInt32(8, 1, true);
    cmdView.setUint32(12, 0, true);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 16, flags: 0, ctrl } });

    assert.equal(createdTextures.length, 1);
    assert.deepEqual(createdTextures[0].size, [300, 4, 1]);
    await new Promise((r) => setTimeout(r, 0));
    assert.equal(createdBuffers.length, 1);
    assert.equal(createdBuffers[0].size, 1280 * 4);
    assert.equal(pendingMapResolvers.length, 1);
    pendingMapResolvers.shift()();
    await new Promise((r) => setTimeout(r, 20));

    const bmps1 = posted.filter((m) => m.type === "gpu_frame_bitmap");
    assert.equal(bmps1.length, 1);
    assert.equal(bmps1[0].width, 300);
    assert.equal(bmps1[0].height, 4);
    assert.equal(bmps1[0].bitmap.data.length, 300 * 4 * 4);
    assert.deepEqual(Array.from(bmps1[0].bitmap.data.slice(0, 4)), [10, 20, 30, 255]);
    assert.deepEqual(Array.from(bmps1[0].bitmap.data.slice(300 * 4, 300 * 4 + 4)), [11, 21, 31, 255]);
    const lastRowPx0 = 3 * 300 * 4 + 299 * 4;
    assert.deepEqual(Array.from(bmps1[0].bitmap.data.slice(lastRowPx0, lastRowPx0 + 4)), [99, 88, 77, 255]);

    // Trigger a second present, then retire/reset during pending mapAsync; verify clean exit without posting bitmap.
    cmdView.setUint16(16 + 0, 15, true);
    cmdView.setUint16(16 + 2, 0, true);
    cmdView.setUint32(16 + 4, 16, true);
    cmdView.setInt32(16 + 8, 1, true);
    cmdView.setUint32(16 + 12, 0, true);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 32, flags: 0, ctrl } });
    await new Promise((r) => setTimeout(r, 0));
    assert.equal(pendingMapResolvers.length, 1);
    const pendingResolve = pendingMapResolvers.shift();
    await globalThis.self.onmessage({ data: { type: "reset" } });
    pendingResolve();
    await new Promise((r) => setTimeout(r, 20));
    const bmpsAfterReset = posted.filter((m) => m.type === "gpu_frame_bitmap");
    assert.equal(bmpsAfterReset.length, 1, "in-flight mapAsync resolved after reset must not post bitmap");
    assert.equal(createdTextures[0].destroyed, true);
    assert.equal(createdBuffers[0].destroyed, true);

    // Re-attach at 640x480 and verify reallocated offscreen texture & staging buffer.
    canvasW = 640;
    canvasH = 480;
    const port2 = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port: port2 } });
    hdr.setUint32(16, 0, true); // reset readOffset
    hdr.setUint32(20, 0, true);
    port2.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl },
    });
    const ctxHandle2 = Atomics.load(new Int32Array(ctrl), 1);
    assert.ok(ctxHandle2 > 0);
    port2.onmessage({ data: { op: "submit", ctxHandle: ctxHandle2, writeOffset: 16, flags: 0, ctrl } });
    assert.equal(createdTextures.length, 2);
    assert.deepEqual(createdTextures[1].size, [640, 480, 1]);
    await new Promise((r) => setTimeout(r, 0));
    assert.equal(createdBuffers.length, 2);
    assert.equal(createdBuffers[1].size, 2560 * 480);
    pendingMapResolvers.shift()();
    await new Promise((r) => setTimeout(r, 20));
    const bmps2 = posted.filter((m) => m.type === "gpu_frame_bitmap");
    assert.equal(bmps2.length, 2);
    assert.equal(bmps2[1].width, 640);
    assert.equal(bmps2[1].height, 480);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
    globalThis.createImageBitmap = origCreateImageBitmap;
    globalThis.ImageData = origImageData;
  }
});

test("GpuServiceWorker buffer_readback forwards ctxHandle to bridge.backend.readBuffer and traces first 5 calls", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;

  const posted = [];
  const copyBufCalls = [];
  const expected = new Uint8Array([0x33, 0x66, 0x99, 0xff]);
  let onMap;
  let onUnmap;
  globalThis.fetch = async () => ({ ok: false });
  globalThis.OffscreenCanvas = class MockOffscreenCanvas {
    constructor(w, h) { this.width = w; this.height = h; }
    getContext(kind) {
      if (kind !== "webgpu") return null;
      return { configure() {}, unconfigure() {}, getCurrentTexture() { return { width: 64, height: 64, createView: () => ({}) }; } };
    }
  };
  const mockDevice = {
    features: new Set(),
    addEventListener() {},
    removeEventListener() {},
    destroy() {},
    lost: new Promise(() => {}),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy() {} }),
    createBuffer: (desc) => {
      if ((desc.usage & 0x0001) !== 0) {
        return {
          ...desc,
          mapAsync: async () => { onMap?.(); },
          getMappedRange: (off, len) => expected.buffer.slice(off, off + len),
          unmap() { onUnmap?.(); },
          destroy() {},
        };
      }
      return { ...desc, destroy() {} };
    },
    createShaderModule: () => ({}),
    createPipelineLayout: () => ({}),
    createBindGroupLayout: () => ({}),
    createBindGroup: () => ({}),
    createRenderPipeline: () => ({ getBindGroupLayout: () => ({}) }),
    createSampler: (desc) => ({ ...desc }),
    queue: { writeBuffer() {}, writeTexture() {}, submit() {} },
    createCommandEncoder: () => ({
      copyBufferToBuffer: (src, srcOff, dst, dstOff, size) => {
        copyBufCalls.push({ src, srcOff, dst, dstOff, size });
      },
      finish: () => ({}),
    }),
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "bgra8unorm",
        requestAdapter: async () => ({
          features: new Set(),
          info: { vendor: "mock", architecture: "mock", description: "mock-hw" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) { posted.push({ ...msg }); },
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w262rb=${Date.now()}`);
    const port = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });

    const mem = new WebAssembly.Memory({ initial: 2, maximum: 3, shared: true });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new SharedArrayBuffer(16);
    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl },
    });
    const ctxHandle = Atomics.load(new Int32Array(ctrl), 1);
    assert.ok(ctxHandle > 0);

    const cmd = new DataView(mem.buffer, 1024 + 32, 32);
    cmd.setUint16(0, FexGpuVulkanOpcode.VK_CREATE_BUFFER, true);
    cmd.setUint32(4, 32, true);
    cmd.setUint32(8, 9, true);
    cmd.setUint32(12, 1, true);
    cmd.setBigUint64(16, 16n, true);
    hdr.setUint32(20, 32, true);
    const submit = new Int32Array(new SharedArrayBuffer(16));
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 32, flags: 0, ctrl: submit.buffer } });
    assert.equal(Atomics.load(submit, 0), 1);
    assert.equal(Atomics.load(submit, 1), 0);

    async function read(dstPtr, offset = 0n, size = 4) {
      const rbCtrl = new SharedArrayBuffer(16);
      port.onmessage({
        data: { op: "buffer_readback", ctxHandle, bufferId: 9, offset, size, dstPtr, memory: mem, ctrl: rbCtrl },
      });
      await new Promise((r) => setImmediate(r));
      assert.equal(Atomics.load(new Int32Array(rbCtrl), 0), 1);
      return Atomics.load(new Int32Array(rbCtrl), 1);
    }
    const dst = new Uint8Array(mem.buffer, 16384, 4);
    let atUnmap;
    onUnmap = () => { atUnmap = dst.slice(); };
    assert.equal(await read(16384n), 4);
    assert.deepEqual(atUnmap, expected);
    onUnmap = undefined;
    dst.fill(0);
    assert.equal(await read(16385n, 1n, 2), 2);
    assert.deepEqual([...dst], [0, 0x66, 0x99, 0]);
    const end = BigInt(mem.buffer.byteLength);
    assert.equal(await read(end - 1n), -22);
    assert.equal(await read(0n), -22);
    assert.equal(await read(1n << 60n), -22);
    onMap = () => { mem.grow(1); };
    assert.equal(await read(end), 4);
    assert.deepEqual(new Uint8Array(mem.buffer, Number(end), 4), expected);
    onMap = undefined;
    assert.equal(await read(16384n), 4);
    assert.equal(copyBufCalls.length, 6);
    // Transferring the owned copy detaches the sender's buffer synchronously.
    let reply;
    port.postMessage = (message, transfer) => { reply = structuredClone(message, { transfer }); };
    const transferCtrl = new Int32Array(new SharedArrayBuffer(16));
    port.onmessage({
      data: { op: "buffer_readback", id: 27, ctxHandle, bufferId: 9, offset: 1n, size: 2, ctrl: transferCtrl.buffer },
    });
    await new Promise((resolve) => setImmediate(resolve));
    assert.deepEqual(reply, { type: "buffer_readback_done", id: 27, data: expected.slice(1, 3) });
    assert.equal(Atomics.load(transferCtrl, 0), 1);
    assert.equal(Atomics.load(transferCtrl, 1), reply.data.byteLength);
    const traces = posted.filter((m) => m.type === "gpu_trace" && String(m.line).includes("buffer_readback#"));
    assert.equal(traces.length, 5);
    assert.match(traces[0].line, /buffer_readback#1 buf=9 off=0 size=4 bytes=4 dstAddr=16384/);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
  }
});

test("GpuServiceWorker swiftshader-readback coalesces overlapping presents while preserving latest frame", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const origCreateImageBitmap = globalThis.createImageBitmap;
  const origImageData = globalThis.ImageData;

  const posted = [];
  const createdBuffers = [];
  const pendingMapResolvers = [];
  let copyCount = 0;

  globalThis.fetch = async () => ({ ok: false });
  globalThis.ImageData = class MockImageData {
    constructor(data, width, height) { this.data = data; this.width = width; this.height = height; }
  };
  globalThis.createImageBitmap = async (imgData) => ({
    width: imgData.width, height: imgData.height, data: imgData.data, close() {},
  });
  globalThis.OffscreenCanvas = class MockOffscreenCanvas {
    constructor() { this.width = 64; this.height = 64; }
    getContext(kind) {
      if (kind !== "webgpu") return null;
      return { configure() {}, unconfigure() {}, getCurrentTexture() { return null; } };
    }
  };
  const mockDevice = {
    features: new Set(),
    addEventListener() {},
    removeEventListener() {},
    destroy() {},
    lost: new Promise(() => {}),
    createTexture: (desc) => ({ ...desc, createView: () => ({}), destroy() {} }),
    createBuffer: (desc) => {
      const buf = {
        ...desc,
        mapAsync: () => new Promise((resolve) => pendingMapResolvers.push(resolve)),
        getMappedRange: (off, len) => new Uint8Array(len).fill(copyCount).buffer,
        unmap() {},
        destroy() {},
      };
      createdBuffers.push(buf);
      return buf;
    },
    createCommandEncoder: () => ({
      copyTextureToBuffer() { copyCount++; },
      finish() { return {}; },
    }),
    queue: { submit() {} },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "rgba8unorm",
        requestAdapter: async () => ({
          features: new Set(),
          info: { vendor: "google", architecture: "swiftshader", description: "swiftshader" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage(msg) { posted.push({ ...msg }); },
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w264coalesce=${Date.now()}`);
    const port = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new SharedArrayBuffer(16);
    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl },
    });
    const ctxHandle = Atomics.load(new Int32Array(ctrl), 1);

    // Queue 3 back-to-back SWAP_BUFFERS while #1's mapAsync is pending.
    const cmdView = new DataView(mem.buffer, 1024 + 32, 64);
    for (let i = 0; i < 3; i++) {
      cmdView.setUint16(i * 16 + 0, 15, true);
      cmdView.setUint16(i * 16 + 2, 0, true);
      cmdView.setUint32(i * 16 + 4, 16, true);
      cmdView.setInt32(i * 16 + 8, 1, true);
      cmdView.setUint32(i * 16 + 12, 0, true);
    }
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 16, flags: 0, ctrl } });
    await new Promise((r) => setTimeout(r, 0));
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 32, flags: 0, ctrl } });
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 48, flags: 0, ctrl } });

    assert.equal(createdBuffers.length, 1, "coalescing must reuse 1 staging buffer without ephemeral allocs");
    assert.equal(copyCount, 1, "overlapping presents must coalesce while mapAsync is in flight");
    assert.equal(pendingMapResolvers.length, 1);

    pendingMapResolvers.shift()();
    await new Promise((r) => setTimeout(r, 10));
    assert.equal(copyCount, 2, "latest pending frame must be read back after first completes");
    assert.equal(pendingMapResolvers.length, 1);
    pendingMapResolvers.shift()();
    await new Promise((r) => setTimeout(r, 20));

    const bmps = posted.filter((m) => m.type === "gpu_frame_bitmap");
    assert.equal(bmps.length, 2, "3 overlapping presents coalesce to first + latest (2 bitmaps)");
    assert.equal(bmps[0].bitmap.data[0], 1, "first bitmap reflects copyCount=1");
    assert.equal(bmps[1].bitmap.data[0], 2, "second bitmap reflects updated copyCount=2");

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
    globalThis.createImageBitmap = origCreateImageBitmap;
    globalThis.ImageData = origImageData;
  }
});

test("GpuServiceWorker reset destroys SwiftShader offscreen texture and staging buffer", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origOffscreen = globalThis.OffscreenCanvas;
  const origFetch = globalThis.fetch;
  const origCreateImageBitmap = globalThis.createImageBitmap;
  const origImageData = globalThis.ImageData;

  let texDestroyed = 0;
  let bufDestroyed = 0;
  let rawUnconfigureCalls = 0;
  const mockDevice = {
    addEventListener() {},
    removeEventListener() {},
    destroy() {},
    createTexture() {
      return { createView: () => ({}), destroy: () => { texDestroyed++; } };
    },
    createBuffer() {
      return {
        mapAsync: async () => {},
        getMappedRange: () => new Uint8Array(256 * 256 * 4).buffer,
        unmap() {},
        destroy: () => { bufDestroyed++; },
      };
    },
    createCommandEncoder() {
      return {
        copyTextureToBuffer() {},
        finish: () => ({}),
      };
    },
    queue: { submit() {} },
  };
  globalThis.OffscreenCanvas = class {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext(kind) {
      if (kind === "webgpu") {
        return {
          configure() {},
          unconfigure() { rawUnconfigureCalls++; },
        };
      }
      return null;
    }
  };
  globalThis.fetch = undefined;
  globalThis.ImageData = class {
    constructor(data, w, h) {
      this.data = data;
      this.width = w;
      this.height = h;
    }
  };
  globalThis.createImageBitmap = async (img) => ({ width: img.width, height: img.height, close() {} });
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      gpu: {
        getPreferredCanvasFormat: () => "rgba8unorm",
        requestAdapter: async () => ({
          features: new Set(),
          info: { vendor: "google", architecture: "swiftshader", description: "swiftshader" },
          requestDevice: async () => mockDevice,
        }),
      },
    },
  });
  globalThis.self = {
    postMessage() {},
    close() {},
    onmessage: null,
  };

  try {
    await import(`../runtime/private-gpu/GpuServiceWorker.js?w354reset=${Date.now()}`);
    const port = { onmessage: null, start() {}, close() {} };
    await globalThis.self.onmessage({ data: { type: "attach_client", port } });
    const mem = new WebAssembly.Memory({ initial: 2 });
    const hdr = new DataView(mem.buffer, 1024, 32);
    hdr.setUint32(0, FEX_GPU_RING_MAGIC, true);
    hdr.setUint32(4, FEX_GPU_ABI_VERSION, true);
    hdr.setUint32(8, 32, true);
    hdr.setUint32(12, 4096 - 32, true);
    const ctrl = new SharedArrayBuffer(16);
    port.onmessage({
      data: { op: "context_create", dispHandle: 1, cmdRingPtr: 1024n, cmdRingBytes: 4096, stagingPtr: 8192n, stagingBytes: 4096, memory: mem, ctrl },
    });
    const ctxHandle = Atomics.load(new Int32Array(ctrl), 1);

    const cmdView = new DataView(mem.buffer, 1024 + 32, 16);
    cmdView.setUint16(0, 15, true); // SWAP_BUFFERS
    cmdView.setUint16(2, 0, true);
    cmdView.setUint32(4, 16, true);
    cmdView.setInt32(8, 1, true);
    cmdView.setUint32(12, 0, true);
    port.onmessage({ data: { op: "submit", ctxHandle, writeOffset: 16, flags: 0, ctrl } });
    await new Promise((r) => setTimeout(r, 20));

    assert.equal(texDestroyed, 0);
    assert.equal(bufDestroyed, 0);

    await globalThis.self.onmessage({ data: { type: "reset" } });
    assert.equal(texDestroyed, 1);
    assert.equal(bufDestroyed, 1);
    assert.equal(rawUnconfigureCalls, 1);

    await globalThis.self.onmessage({ data: { type: "shutdown" } });
  } finally {
    globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    globalThis.OffscreenCanvas = origOffscreen;
    globalThis.fetch = origFetch;
    globalThis.createImageBitmap = origCreateImageBitmap;
    globalThis.ImageData = origImageData;
  }
});
