// SPDX-License-Identifier: MIT
import { createGpuImports } from "./GpuImports.js";
import { createIndexedDbWgslCache, createNagaSpirvCompiler } from "./NagaSpirvBridge.js";

let prewarmedGpuDevice = null;
let prewarmedGpuAdapter = null;
let prewarmedGpuFormat = "bgra8unorm";
let prewarmedAdapterDetail = "";
let prewarmedNagaCompile;
let prewarmedWgslHydrated = 0;
let prewarmReason = "not-started";
let uncapturedErrorCount = 0;
let lastUncapturedError = "";
let deviceLostCount = 0;
let lastDeviceLostReason = "";
let lastDeviceLostMessage = "";
const prewarmedWgslCache = createIndexedDbWgslCache("fex-wgsl-cache-v1", { maxEntries: 1024 });
const onUncapturedError = (ev) => {
  uncapturedErrorCount++;
  const msg = ev?.error?.message || String(ev?.error || ev);
  lastUncapturedError = msg;
  console.warn("[fex-gpu-service] uncapturederror:", msg);
};

let gpuBridge = null;
let initPromise = null;
let shuttingDown = false;
let shutdownPromise = null;
let activeWebgpuCtx = null;
let activeWgpuCanvas = null;
let activeGlCanvas = null;
const attachedPorts = new Set();

async function prewarmResources() {
  const gNav = globalThis.navigator;
  const gpuTask = gNav?.gpu?.requestAdapter
    ? gNav.gpu
        .requestAdapter({ powerPreference: "high-performance" })
        .catch(() => null)
        .then(async (adapter) => adapter ?? (await gNav.gpu?.requestAdapter?.()))
        .then(async (adapter) => adapter ?? (await gNav.gpu?.requestAdapter?.({ forceFallbackAdapter: true })))
        .then(async (adapter) => {
          if (!adapter || shuttingDown) {
            prewarmReason = shuttingDown ? "closed" : "no-adapter";
            return;
          }
          prewarmedGpuAdapter = adapter;
          const wantFeatures = ["texture-compression-bc", "timestamp-query"].filter((f) =>
            Boolean(adapter.features?.has?.(f)),
          );
          let dev = null;
          if (wantFeatures.length > 0) {
            try {
              dev = await adapter.requestDevice?.({ requiredFeatures: wantFeatures });
            } catch {
              dev = null;
            }
          }
          if (!dev) {
            dev = await adapter.requestDevice?.();
          }
          if (!dev) {
            prewarmReason = "no-device";
            prewarmedGpuAdapter = null;
            return;
          }
          if (shuttingDown) {
            try {
              dev.destroy?.();
            } catch {}
            prewarmedGpuAdapter = null;
            return;
          }
          dev.addEventListener?.("uncapturederror", onUncapturedError);
          if (dev.lost && typeof dev.lost.then === "function") {
            dev.lost.then(
              (info) => {
                if (shuttingDown) return;
                deviceLostCount++;
                lastDeviceLostReason = String(info?.reason || "unknown");
                lastDeviceLostMessage = String(info?.message || "");
                if (prewarmedGpuDevice === dev) {
                  prewarmedGpuDevice = null;
                  prewarmReason = `lost:${lastDeviceLostReason}`;
                }
                try {
                  self.postMessage({
                    type: "gpu_device_lost",
                    reason: lastDeviceLostReason,
                    message: lastDeviceLostMessage,
                    deviceLostCount,
                  });
                } catch {}
              },
              () => {},
            );
          }
          prewarmedGpuDevice = dev;
          prewarmReason = "ready";
          prewarmedGpuFormat = gNav.gpu?.getPreferredCanvasFormat?.() || "bgra8unorm";
          prewarmedAdapterDetail = String(
            adapter.info?.description || adapter.info?.architecture || adapter.info?.vendor || "webgpu-adapter",
          );
        })
        .catch((err) => {
          prewarmReason = "error:" + String(err);
        })
    : ((prewarmReason = "no-navigator-gpu"), Promise.resolve());

  const fetchFn = globalThis.fetch;
  const nagaTask =
    typeof fetchFn === "function"
      ? fetchFn("/naga_spv_wgsl.wasm")
          .then(async (res) => {
            if (!res?.ok) return;
            const bytes = await res.arrayBuffer();
            if (bytes && bytes.byteLength > 0) {
              prewarmedNagaCompile = createNagaSpirvCompiler(bytes);
            }
          })
          .catch(() => {})
      : Promise.resolve();

  const idbTask = prewarmedWgslCache
    .loadAll()
    .then((count) => {
      prewarmedWgslHydrated = count;
    })
    .catch(() => {});

  let timeoutId = null;
  try {
    await Promise.race([
      Promise.allSettled([gpuTask, nagaTask, idbTask]).then(() => undefined),
      new Promise((resolve) => {
        timeoutId = setTimeout(() => {
          if (!prewarmedGpuDevice && prewarmReason === "not-started") {
            prewarmReason = "timeout-5000ms";
          }
          resolve();
        }, 5000);
      }),
    ]);
  } finally {
    if (timeoutId !== null) clearTimeout(timeoutId);
  }
}

async function ensureInitialized() {
  if (gpuBridge) return gpuBridge;
  if (!initPromise) {
    initPromise = (async () => {
      try {
        await prewarmResources();
        if (shuttingDown) {
          try {
            prewarmedGpuDevice?.destroy?.();
          } catch {}
          prewarmedGpuDevice = null;
          return null;
        }
        const OffscreenCtor = globalThis.OffscreenCanvas;
      let wgpuCanvas;
      let glCanvas;
      let webgpuCtx = null;
      let webgl2Ctx = null;
      let glDetail = "";
      let webgpuFailReason = "";

      if (prewarmedGpuDevice && OffscreenCtor) {
        try {
          wgpuCanvas = new OffscreenCtor(256, 256);
          webgpuCtx = wgpuCanvas.getContext("webgpu");
          if (webgpuCtx?.configure) {
            const srgbViewFmt =
              prewarmedGpuFormat === "bgra8unorm" || prewarmedGpuFormat === "rgba8unorm"
                ? `${prewarmedGpuFormat}-srgb`
                : null;
            try {
              webgpuCtx.configure({
                device: prewarmedGpuDevice,
                format: prewarmedGpuFormat,
                alphaMode: "opaque",
                ...(srgbViewFmt ? { viewFormats: [srgbViewFmt] } : {}),
              });
            } catch {
              webgpuCtx.configure({
                device: prewarmedGpuDevice,
                format: prewarmedGpuFormat,
                alphaMode: "opaque",
              });
            }
            activeWebgpuCtx = webgpuCtx;
            activeWgpuCanvas = wgpuCanvas;
          } else {
            webgpuFailReason = "webgpuCtx.configure unavailable";
            webgpuCtx = null;
          }
        } catch (err) {
          webgpuFailReason = "configure threw: " + String(err);
          webgpuCtx = null;
        }
      } else {
        webgpuFailReason = !prewarmedGpuDevice
          ? "prewarmedGpuDevice is null (" + prewarmReason + ")"
          : "OffscreenCanvas unavailable";
      }

      if (OffscreenCtor) {
        try {
          glCanvas = new OffscreenCtor(256, 256);
          webgl2Ctx = glCanvas.getContext("webgl2", { preserveDrawingBuffer: true, antialias: false });
          if (webgl2Ctx) {
            glDetail = String(webgl2Ctx.getParameter?.(0x1f01) || "webgl2-offscreen");
            activeGlCanvas = glCanvas;
          }
        } catch {
          webgl2Ctx = null;
        }
      }

      if (!webgpuCtx) {
        console.warn(
          "[fex-gpu-service] webgpu unavailable, falling back:",
          webgpuFailReason || prewarmReason || "unknown",
        );
      }

      const workerWgslCache = {
        backend: prewarmedWgslCache.backend,
        get: (hash) => (shuttingDown ? undefined : prewarmedWgslCache.get(hash)),
        set: (hash, wgsl) => {
          if (shuttingDown) return Promise.resolve();
          try {
            self.postMessage({ type: "wgsl_cache_put", hash, wgsl });
          } catch {
            // Ignore postMessage failure if worker channel is closing.
          }
          return prewarmedWgslCache.set(hash, wgsl);
        },
        loadAll: (targetMap) => (shuttingDown ? Promise.resolve(0) : prewarmedWgslCache.loadAll(targetMap)),
        flush: () => prewarmedWgslCache.flush?.(),
        close: () => prewarmedWgslCache.close?.(),
        size: () => prewarmedWgslCache.size(),
        getStats: () =>
          typeof prewarmedWgslCache.getStats === "function"
            ? prewarmedWgslCache.getStats()
            : { backend: prewarmedWgslCache.backend, entries: prewarmedWgslCache.size() },
      };

      gpuBridge = createGpuImports({
        allowPerContextMemory: true,
        maxContexts: 64,
        gpuDevice: webgpuCtx ? prewarmedGpuDevice : undefined,
        canvasContext: webgpuCtx,
        canvas: wgpuCanvas,
        gl: webgl2Ctx,
        glCanvas,
        glDetail,
        format: prewarmedGpuFormat,
        detail: webgpuCtx ? prewarmedAdapterDetail || "webgpu" : glDetail || "trace",
        nagaCompile: prewarmedNagaCompile,
        persistentCache: workerWgslCache,
        onSwapBuffers(ev) {
          if (shuttingDown) return;
          if (ev.backend === "webgl2" && webgl2Ctx && glCanvas) {
            webgl2Ctx.flush?.();
            const bitmap = glCanvas.transferToImageBitmap();
            try {
              self.postMessage(
                {
                  type: "gpu_frame_bitmap",
                  bitmap,
                  backend: "webgl2",
                  detail: ev.detail || glDetail,
                  width: glCanvas.width,
                  height: glCanvas.height,
                },
                [bitmap],
              );
            } catch {
              bitmap.close?.();
            }
          } else if (wgpuCanvas) {
            const bitmap = wgpuCanvas.transferToImageBitmap();
            try {
              self.postMessage(
                {
                  type: "gpu_frame_bitmap",
                  bitmap,
                  backend: "webgpu",
                  detail: ev.detail || prewarmedAdapterDetail || "webgpu",
                  width: wgpuCanvas.width,
                  height: wgpuCanvas.height,
                },
                [bitmap],
              );
            } catch {
              bitmap.close?.();
            }
          }
        },
      });

      const wgslStats =
        typeof prewarmedWgslCache.getStats === "function"
          ? prewarmedWgslCache.getStats()
          : null;
      self.postMessage({
        type: "gpu_backend_info",
        backend: gpuBridge.backendInfo.kind,
        detail: gpuBridge.backendInfo.detail,
        shaderCompiler: gpuBridge.backendInfo.shaderCompiler,
        wgslCache: prewarmedWgslCache.backend,
        wgslCacheEntries: wgslStats?.entries ?? prewarmedWgslHydrated,
        wgslCacheMaxEntries: wgslStats?.maxEntries ?? 1024,
        wgslCacheHits: wgslStats?.hits ?? 0,
        wgslCacheMisses: wgslStats?.misses ?? 0,
        wgslCacheEvictions: wgslStats?.evictions ?? 0,
        wgslCacheErrors: wgslStats?.idbErrors ?? 0,
        uncapturedErrorCount,
        ...(lastUncapturedError ? { lastUncapturedError } : {}),
        deviceLostCount,
        ...(lastDeviceLostReason ? { lastDeviceLostReason } : {}),
      });
      return gpuBridge;
      } catch (err) {
        initPromise = null;
        const wgslStats =
          typeof prewarmedWgslCache.getStats === "function"
            ? prewarmedWgslCache.getStats()
            : null;
        try {
          self.postMessage({
            type: "gpu_backend_info",
            backend: "error",
            detail: err?.message || String(err),
            shaderCompiler: "none",
            wgslCache: prewarmedWgslCache.backend,
            wgslCacheEntries: wgslStats?.entries ?? prewarmedWgslHydrated,
            wgslCacheHits: wgslStats?.hits ?? 0,
            wgslCacheMisses: wgslStats?.misses ?? 0,
            wgslCacheErrors: wgslStats?.idbErrors ?? 0,
          });
        } catch {}
        throw err;
      }
    })();
  }
  return initPromise;
}

// Start prewarming immediately on worker startup.
void ensureInitialized();

let lastCtrlSab = null;
let lastCtrlView = null;

function handleRpc(bridge, req) {
  if (!req || !req.ctrl || req.ctrl.byteLength < 8) return;
  let ctrl;
  if (req.ctrl === lastCtrlSab && lastCtrlView !== null) {
    ctrl = lastCtrlView;
  } else {
    ctrl = new Int32Array(req.ctrl);
    lastCtrlSab = req.ctrl;
    lastCtrlView = ctrl;
  }
  let rc = -22;
  try {
    const fns = bridge.imports.fex_gpu_v1;
    switch (req.op) {
      case "context_create":
        rc = fns.context_create(
          req.dispHandle,
          req.cmdRingPtr,
          req.cmdRingBytes,
          req.stagingPtr,
          req.stagingBytes,
          req.memory,
        );
        break;
      case "submit":
        rc = fns.submit(req.ctxHandle, req.writeOffset, req.flags);
        break;
      case "context_destroy":
        rc = fns.context_destroy(req.ctxHandle);
        lastCtrlSab = null;
        lastCtrlView = null;
        break;
      default:
        rc = -22;
        break;
    }
  } catch (err) {
    console.warn("[fex-gpu-service] rpc error:", err);
    rc = -22;
  }
  Atomics.store(ctrl, 1, rc | 0);
  Atomics.store(ctrl, 0, 1);
  Atomics.notify(ctrl, 0);
}

function buildGpuStatus() {
  const wgslStats =
    typeof prewarmedWgslCache.getStats === "function"
      ? prewarmedWgslCache.getStats()
      : null;
  return {
    backend: gpuBridge?.backendInfo?.kind ?? (shuttingDown ? "closed" : "pending"),
    detail: gpuBridge?.backendInfo?.detail ?? prewarmedAdapterDetail ?? "",
    shaderCompiler: gpuBridge?.backendInfo?.shaderCompiler ?? (prewarmedNagaCompile ? "naga" : "none"),
    wgslCache: prewarmedWgslCache.backend,
    wgslCacheEntries: wgslStats?.entries ?? prewarmedWgslHydrated,
    wgslCacheMaxEntries: wgslStats?.maxEntries ?? 1024,
    wgslCacheHits: wgslStats?.hits ?? 0,
    wgslCacheMisses: wgslStats?.misses ?? 0,
    wgslCacheEvictions: wgslStats?.evictions ?? 0,
    wgslCacheErrors: wgslStats?.idbErrors ?? 0,
    uncapturedErrorCount,
    ...(lastUncapturedError ? { lastUncapturedError } : {}),
    deviceLostCount,
    ...(lastDeviceLostReason ? { lastDeviceLostReason } : {}),
    attachedPorts: attachedPorts.size,
    shuttingDown,
  };
}

self.onmessage = async (event) => {
  const msg = event.data;
  if (!msg || typeof msg !== "object") return;
  if (msg.type === "get_status") {
    const status = { type: "gpu_status", ...buildGpuStatus() };
    try {
      if (msg.port && typeof msg.port.postMessage === "function") {
        msg.port.postMessage(status);
      } else {
        self.postMessage(status);
      }
    } catch {}
    return;
  }
  if (msg.type === "attach_client" && msg.port) {
    if (shuttingDown) {
      try {
        msg.port.close();
      } catch {}
      return;
    }
    let bridge = null;
    try {
      bridge = await ensureInitialized();
    } catch (err) {
      console.warn("[fex-gpu-service] attach_client init failed:", err);
      try {
        msg.port.close();
      } catch {}
      return;
    }
    if (shuttingDown || !bridge) {
      try {
        msg.port.close();
      } catch {}
      return;
    }
    attachedPorts.add(msg.port);
    msg.port.onmessage = (ev) => {
      if (!ev.data) return;
      if (shuttingDown || !gpuBridge) {
        if (ev.data.ctrl) {
          const ctrl =
            ev.data.ctrl === lastCtrlSab && lastCtrlView !== null
              ? lastCtrlView
              : new Int32Array(ev.data.ctrl);
          Atomics.store(ctrl, 1, -19);
          Atomics.store(ctrl, 0, 1);
          Atomics.notify(ctrl, 0);
        }
        return;
      }
      handleRpc(bridge, ev.data);
    };
    msg.port.start();
  } else if (msg.type === "detach_client" && msg.port) {
    attachedPorts.delete(msg.port);
    try {
      msg.port.onmessage = null;
      msg.port.close();
    } catch {}
  } else if (msg.type === "reset") {
    for (const port of attachedPorts) {
      try {
        port.onmessage = null;
        port.close();
      } catch {}
    }
    attachedPorts.clear();
    lastCtrlSab = null;
    lastCtrlView = null;
    initPromise = null;
    try {
      activeWebgpuCtx?.unconfigure?.();
    } catch {}
    activeWebgpuCtx = null;
    if (activeWgpuCanvas) {
      try {
        activeWgpuCanvas.width = 0;
        activeWgpuCanvas.height = 0;
      } catch {}
      activeWgpuCanvas = null;
    }
    if (activeGlCanvas) {
      try {
        activeGlCanvas.width = 0;
        activeGlCanvas.height = 0;
      } catch {}
      activeGlCanvas = null;
    }
    try {
      gpuBridge?.retire();
    } catch {}
    gpuBridge = null;
    try {
      await prewarmedWgslCache.flush?.();
    } catch {}
    uncapturedErrorCount = 0;
    lastUncapturedError = "";
    try {
      self.postMessage({ type: "gpu_reset_done" });
    } catch {}
  } else if (msg.type === "shutdown") {
    if (shutdownPromise) return shutdownPromise;
    shutdownPromise = (async () => {
      shuttingDown = true;
      for (const port of attachedPorts) {
        try {
          port.onmessage = null;
          port.close();
        } catch {}
      }
      attachedPorts.clear();
      lastCtrlSab = null;
      lastCtrlView = null;
      initPromise = null;
      prewarmedNagaCompile = undefined;
      try {
        activeWebgpuCtx?.unconfigure?.();
      } catch {}
      activeWebgpuCtx = null;
      if (activeWgpuCanvas) {
        try {
          activeWgpuCanvas.width = 0;
          activeWgpuCanvas.height = 0;
        } catch {}
        activeWgpuCanvas = null;
      }
      if (activeGlCanvas) {
        try {
          activeGlCanvas.width = 0;
          activeGlCanvas.height = 0;
        } catch {}
        activeGlCanvas = null;
      }
      try {
        gpuBridge?.retire();
      } catch {}
      gpuBridge = null;
      try {
        await prewarmedWgslCache.flush?.();
      } catch {}
      try {
        await prewarmedWgslCache.close?.();
      } catch {}
      try {
        prewarmedGpuDevice?.removeEventListener?.("uncapturederror", onUncapturedError);
        prewarmedGpuDevice?.destroy?.();
      } catch {}
      prewarmedGpuDevice = null;
      prewarmedGpuAdapter = null;
      prewarmReason = "closed";
      prewarmedAdapterDetail = "";
      prewarmedWgslHydrated = 0;
      uncapturedErrorCount = 0;
      lastUncapturedError = "";
      deviceLostCount = 0;
      lastDeviceLostReason = "";
      lastDeviceLostMessage = "";
      self.close();
    })();
    return shutdownPromise;
  }
};
