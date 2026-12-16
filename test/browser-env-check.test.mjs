// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import {
  RECOMMENDED_LINUX_CHROME_FLAGS,
  evaluateBrowserEnvironment,
  isAngleVulkanRenderer,
  isSoftwareRenderer,
  probeBrowserEnvironment,
  probeOpfs,
  probeWebGpu,
  renderEnvDiagnosticsBanner,
} from "@wasys-dev/web-devices/display/browser-env-check.js";

const LINUX_UA =
  "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/153.0.0.0 Safari/537.36";

function baseSnapshot(overrides = {}) {
  return {
    userAgent: LINUX_UA,
    crossOriginIsolated: true,
    hasSharedArrayBuffer: true,
    hasWasm64Shared: true,
    webgpu: {
      supported: true,
      hasAdapter: true,
      isFallbackAdapter: false,
      vendor: "nvidia",
      architecture: "lovelace",
      device: "0x2704",
      description: "NVIDIA GeForce RTX 4080",
    },
    webgl2: {
      supported: true,
      vendor: "WebKit",
      renderer: "WebKit WebGL",
      unmaskedVendor: "Google Inc. (NVIDIA)",
      unmaskedRenderer: "ANGLE (NVIDIA, Vulkan 1.4.329 (NVIDIA NVIDIA GeForce RTX 4080 (0x00002704)), NVIDIA)",
    },
    audio: {
      hasAudioContext: true,
      hasAudioWorklet: true,
      state: "running",
    },
    workerGpuBackend: null,
    ...overrides,
  };
}

test("renderer helpers classify software and ANGLE-Vulkan strings accurately", () => {
  assert.equal(isSoftwareRenderer("ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device (Subzero)), SwiftShader driver)"), true);
  assert.equal(isSoftwareRenderer("llvmpipe (LLVM 19.1.1, 256 bits)"), true);
  assert.equal(isSoftwareRenderer("ANGLE (NVIDIA, Vulkan 1.4.329 (NVIDIA NVIDIA GeForce RTX 4080))"), false);

  assert.equal(isAngleVulkanRenderer("ANGLE (NVIDIA, Vulkan 1.4.329 (NVIDIA GeForce RTX 4080), NVIDIA)"), true);
  assert.equal(isAngleVulkanRenderer("ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device (Subzero)), SwiftShader driver)"), false);
  assert.equal(isAngleVulkanRenderer("ANGLE (NVIDIA, OpenGL 4.6.0, NVIDIA)"), false);
});

test("ideal Linux Lovelace WebGPU + ANGLE-Vulkan WebGL2 passes cleanly", () => {
  const report = evaluateBrowserEnvironment(baseSnapshot(), {
    requireDisplay: true,
    requireGpu: true,
    requireAudio: true,
  });
  assert.equal(report.ok, true);
  assert.equal(report.severity, "ok");
  assert.equal(report.platform, "linux");
  assert.deepEqual(report.warnings, []);
  assert.deepEqual(report.errors, []);
});

test("default Linux Chrome without WebGPU flags and SwiftShader WebGL2 reports actionable warnings", () => {
  const report = evaluateBrowserEnvironment(
    baseSnapshot({
      webgpu: {
        supported: true,
        hasAdapter: false,
        isFallbackAdapter: false,
        vendor: "",
        architecture: "",
        device: "",
        description: "",
      },
      webgl2: {
        supported: true,
        vendor: "WebKit",
        renderer: "WebKit WebGL",
        unmaskedVendor: "Google Inc. (Google)",
        unmaskedRenderer: "ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device (Subzero)), SwiftShader driver)",
      },
    }),
    { requireDisplay: true, requireGpu: true, requireAudio: true },
  );
  assert.equal(report.ok, true);
  assert.equal(report.severity, "warn");
  const codes = report.warnings.map((w) => w.code);
  assert.ok(codes.includes("webgpu_unavailable"));
  assert.ok(codes.includes("webgl2_software"));
  assert.equal(codes.includes("linux_vulkan_angle_mismatch"), false);
  assert.equal(report.recommendedCommand, RECOMMENDED_LINUX_CHROME_FLAGS);
  assert.ok(report.recommendedCommand.includes("--use-gl=angle --use-angle=vulkan"));
});

test("Chrome 153 SwiftShader WebGPU with isFallbackAdapter=false is still caught as webgpu_software", () => {
  const report = evaluateBrowserEnvironment(
    baseSnapshot({
      webgpu: {
        supported: true,
        hasAdapter: true,
        isFallbackAdapter: false,
        vendor: "google",
        architecture: "swiftshader",
        device: "",
        description: "",
      },
    }),
    { requireDisplay: true, requireGpu: true },
  );
  assert.equal(report.severity, "warn");
  const codes = report.warnings.map((w) => w.code);
  assert.ok(codes.includes("webgpu_software"));
});

test("Linux Chrome with Vulkan WebGPU active (main or worker) + non-ANGLE-Vulkan WebGL2 triggers mismatch hazard", () => {
  const reportMain = evaluateBrowserEnvironment(
    baseSnapshot({
      webgl2: {
        supported: true,
        vendor: "WebKit",
        renderer: "WebKit WebGL",
        unmaskedVendor: "Google Inc. (NVIDIA)",
        unmaskedRenderer: "ANGLE (NVIDIA, OpenGL 4.6.0, NVIDIA)",
      },
    }),
    { requireDisplay: true, requireGpu: true },
  );
  assert.ok(reportMain.warnings.some((w) => w.code === "linux_vulkan_angle_mismatch"));

  const reportWorker = evaluateBrowserEnvironment(
    baseSnapshot({
      webgpu: { supported: true, hasAdapter: false, isFallbackAdapter: false, vendor: "", architecture: "", device: "", description: "" },
      webgl2: {
        supported: true,
        vendor: "WebKit",
        renderer: "WebKit WebGL",
        unmaskedVendor: "Google Inc. (Google)",
        unmaskedRenderer: "ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device (Subzero)), SwiftShader driver)",
      },
      workerGpuBackend: { backend: "webgpu", detail: "lovelace" },
    }),
    { requireDisplay: true, requireGpu: true },
  );
  const codes = reportWorker.warnings.map((w) => w.code);
  assert.ok(codes.includes("linux_vulkan_angle_mismatch"));
  assert.ok(codes.includes("webgl2_software"));
  assert.equal(codes.includes("webgpu_unavailable"), false);
});

test("missing crossOriginIsolated or Wasm64 shared memory triggers fatal errors", () => {
  const report = evaluateBrowserEnvironment(
    baseSnapshot({
      crossOriginIsolated: false,
      hasSharedArrayBuffer: false,
      hasWasm64Shared: false,
    }),
    { requireDisplay: false, requireGpu: false },
  );
  assert.equal(report.ok, false);
  assert.equal(report.severity, "error");
  assert.deepEqual(
    report.errors.map((e) => e.code),
    ["cross_origin_isolated", "wasm64_shared_memory"],
  );
});

test("worker degrading to software emits worker_gpu_software and CLI non-GPU mode suppresses GPU warnings", () => {
  const degraded = evaluateBrowserEnvironment(
    baseSnapshot({
      workerGpuBackend: { backend: "software", detail: "SoftwareRasterizer" },
    }),
    { requireDisplay: true, requireGpu: true },
  );
  assert.ok(degraded.warnings.some((w) => w.code === "worker_gpu_software"));

  const headlessCli = evaluateBrowserEnvironment(
    baseSnapshot({
      webgpu: { supported: false, hasAdapter: false, isFallbackAdapter: false, vendor: "", architecture: "", device: "", description: "" },
      webgl2: { supported: false, vendor: "", renderer: "", unmaskedVendor: "", unmaskedRenderer: "" },
      audio: { hasAudioContext: false, hasAudioWorklet: false, state: null },
    }),
    { requireDisplay: false, requireGpu: false, requireAudio: false },
  );
  assert.equal(headlessCli.severity, "ok");
  assert.deepEqual(headlessCli.warnings, []);
  assert.deepEqual(headlessCli.errors, []);
});

test("fex-browser-runner.html configures 4000-line console log ring and WebGPU #gpu-status summary", () => {
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const html = fs.readFileSync(path.join(repoRoot, "test/fex-browser-runner.html"), "utf8");
  assert.ok(html.includes("globalThis.__fexConsoleLog.length > 4000"));
  assert.ok(html.includes("globalThis.__fexGpuStatus = () => document.querySelector(\"#gpu-status\")?.textContent || \"\""));
  assert.ok(html.includes("gpu=webgpu:${adapterDetail} (idle)"));
});

test("probeWebGpu prefers high-performance hardware adapter and falls back gracefully when null", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const setNavigator = (nav) =>
    Object.defineProperty(globalThis, "navigator", { value: nav, configurable: true, writable: true });

  try {
    const calls1 = [];
    setNavigator({
      gpu: {
        async requestAdapter(opts) {
          calls1.push(opts ?? null);
          if (opts?.powerPreference === "high-performance") {
            return {
              isFallbackAdapter: false,
              info: { vendor: "nvidia", architecture: "lovelace", device: "0x2704", description: "RTX 4080" },
            };
          }
          return {
            isFallbackAdapter: true,
            info: { vendor: "google", architecture: "swiftshader", device: "", description: "SwiftShader" },
          };
        },
      },
    });
    const hw = await probeWebGpu(100);
    assert.equal(hw.hasAdapter, true);
    assert.equal(hw.architecture, "lovelace");
    assert.equal(hw.isFallbackAdapter, false);
    assert.deepEqual(calls1, [{ powerPreference: "high-performance" }]);

    const calls2 = [];
    setNavigator({
      gpu: {
        async requestAdapter(opts) {
          calls2.push(opts ?? null);
          if (opts?.forceFallbackAdapter) {
            return {
              isFallbackAdapter: true,
              info: { vendor: "google", architecture: "swiftshader", device: "", description: "SwiftShader" },
            };
          }
          return null;
        },
      },
    });
    const fb = await probeWebGpu(100);
    assert.equal(fb.hasAdapter, true);
    assert.equal(fb.architecture, "swiftshader");
    assert.equal(fb.isFallbackAdapter, true);
    assert.deepEqual(calls2, [{ powerPreference: "high-performance" }, null, { forceFallbackAdapter: true }]);
  } finally {
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeWebGpu handles legacy requestAdapterInfo/rejections and probeOpfs handles missing or throwing storage", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const setNavigator = (nav) =>
    Object.defineProperty(globalThis, "navigator", { value: nav, configurable: true, writable: true });

  try {
    // WebGPU: rejection on high-performance falls back to default, legacy requestAdapterInfo() populates info
    setNavigator({
      gpu: {
        async requestAdapter(opts) {
          if (opts?.powerPreference === "high-performance") {
            throw new Error("high-performance rejected");
          }
          if (!opts) {
            return {
              isFallbackAdapter: false,
              async requestAdapterInfo() {
                return { vendor: "amd", architecture: "rdna3", device: "0x744c", description: "Radeon RX 7900" };
              },
            };
          }
          return null;
        },
      },
    });
    const legacyRes = await probeWebGpu(100);
    assert.equal(legacyRes.supported, true);
    assert.equal(legacyRes.hasAdapter, true);
    assert.equal(legacyRes.vendor, "amd");
    assert.equal(legacyRes.architecture, "rdna3");

    // WebGPU: missing navigator.gpu
    setNavigator({});
    const missingGpu = await probeWebGpu(50);
    assert.equal(missingGpu.supported, false);
    assert.equal(missingGpu.hasAdapter, false);

    // OPFS: missing storage.getDirectory
    const opfsMissing = await probeOpfs();
    assert.equal(opfsMissing.supported, false);
    assert.equal(opfsMissing.hasGetDirectory, false);

    // OPFS: getDirectory throws SecurityError
    setNavigator({
      storage: {
        async getDirectory() {
          throw new Error("SecurityError: OPFS blocked");
        },
      },
    });
    const opfsErr = await probeOpfs();
    assert.equal(opfsErr.supported, false);
    assert.equal(opfsErr.hasGetDirectory, true);
    assert.match(opfsErr.error, /SecurityError/);

    // OPFS: getDirectory succeeds
    setNavigator({
      storage: {
        async getDirectory() {
          return { name: "" };
        },
      },
    });
    const opfsOk = await probeOpfs();
    assert.equal(opfsOk.supported, true);
    assert.equal(opfsOk.hasGetDirectory, true);
    assert.equal(opfsOk.error, "");
  } finally {
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("evaluateBrowserEnvironment covers platform detection, partial COOP/COEP/SAB/Wasm64 failures, and audio notes", () => {
  // COOP/COEP present but SharedArrayBuffer missing
  const noSab = evaluateBrowserEnvironment(
    baseSnapshot({ crossOriginIsolated: true, hasSharedArrayBuffer: false }),
  );
  assert.equal(noSab.ok, false);
  assert.deepEqual(noSab.errors.map((e) => e.code), ["cross_origin_isolated"]);

  // crossOriginIsolated + SAB ok, only Wasm64 memory64 missing
  const noWasm64 = evaluateBrowserEnvironment(
    baseSnapshot({ hasWasm64Shared: false }),
  );
  assert.equal(noWasm64.ok, false);
  assert.deepEqual(noWasm64.errors.map((e) => e.code), ["wasm64_shared_memory"]);

  // Windows + macOS platform detection and no linux_vulkan_angle_mismatch
  const winReport = evaluateBrowserEnvironment(
    baseSnapshot({
      userAgent: "Mozilla/5.0 (Windows NT 10.0; Win64; x64) Chrome/153.0.0.0",
      webgl2: { supported: true, unmaskedRenderer: "ANGLE (NVIDIA, Direct3D11)" },
    }),
    { requireDisplay: true, requireGpu: true },
  );
  assert.equal(winReport.platform, "windows");
  assert.equal(winReport.warnings.some((w) => w.code === "linux_vulkan_angle_mismatch"), false);
  assert.equal(winReport.recommendedCommand.includes("--use-angle=vulkan"), false);

  const macReport = evaluateBrowserEnvironment(
    baseSnapshot({
      userAgent: "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) Chrome/153.0.0.0",
    }),
  );
  assert.equal(macReport.platform, "macos");

  // Audio suspended note + missing WebGL2 warning
  const audioSuspended = evaluateBrowserEnvironment(
    baseSnapshot({
      webgl2: { supported: false },
      audio: { hasAudioContext: true, hasAudioWorklet: true, state: "suspended" },
    }),
    { requireDisplay: true, requireAudio: true },
  );
  assert.ok(audioSuspended.warnings.some((w) => w.code === "webgl2_unavailable"));
  assert.ok(audioSuspended.notes.some((n) => n.code === "audio_autoplay_suspended"));
});

test("probeWebGpu times out hung requestAdapter calls cleanly", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    writable: true,
    value: {
      gpu: {
        requestAdapter() {
          return new Promise(() => {});
        },
      },
    },
  });
  try {
    const res = await probeWebGpu(15);
    assert.equal(res.supported, true);
    assert.equal(res.hasAdapter, false);
  } finally {
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeBrowserEnvironment detects Node Wasm64 SharedArrayBuffer/Memory64 and crossOriginIsolated state", async () => {
  const prevCoi = Object.getOwnPropertyDescriptor(globalThis, "crossOriginIsolated");
  const prevNav = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  Object.defineProperty(globalThis, "crossOriginIsolated", {
    configurable: true,
    writable: true,
    value: true,
  });
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    writable: true,
    value: { userAgent: LINUX_UA },
  });

  try {
    const { snapshot, report } = await probeBrowserEnvironment({
      timeoutMs: 10,
      requireDisplay: false,
      requireGpu: false,
      requireAudio: false,
    });
    assert.equal(snapshot.crossOriginIsolated, true);
    assert.equal(snapshot.hasSharedArrayBuffer, true);
    assert.equal(snapshot.hasWasm64Shared, true);
    assert.equal(report.ok, true);
    assert.equal(report.summary.crossOriginIsolated, true);
    assert.equal(report.summary.wasm64Shared, true);
  } finally {
    if (prevCoi) {
      Object.defineProperty(globalThis, "crossOriginIsolated", prevCoi);
    } else {
      delete globalThis.crossOriginIsolated;
    }
    if (prevNav) {
      Object.defineProperty(globalThis, "navigator", prevNav);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("renderEnvDiagnosticsBanner renders ENV OK and ENV ERROR DOM trees safely", () => {
  const prevDoc = Object.getOwnPropertyDescriptor(globalThis, "document");
  const makeEl = (tag) => {
    const el = {
      tagName: tag.toUpperCase(),
      style: {},
      textContent: "",
      children: [],
      listeners: {},
      appendChild(child) {
        this.children.push(child);
        return child;
      },
      replaceChildren() {
        this.children = [];
      },
      addEventListener(ev, fn) {
        this.listeners[ev] = fn;
      },
    };
    return el;
  };
  Object.defineProperty(globalThis, "document", {
    configurable: true,
    writable: true,
    value: { createElement: makeEl },
  });

  try {
    // Null guards
    renderEnvDiagnosticsBanner(null, null);

    const container = makeEl("div");
    const errReport = evaluateBrowserEnvironment(
      baseSnapshot({ crossOriginIsolated: false, hasWasm64Shared: false }),
    );
    renderEnvDiagnosticsBanner(container, errReport);
    assert.equal(container.children.length, 3); // header + ul + cmdWrap
    assert.equal(container.children[0].children[0].textContent, "ENV ERROR");
    assert.match(container.children[0].children[1].textContent, /Wasm64\+SAB: missing/);
    assert.equal(container.children[1].children.length, 2);
    const copyBtn = container.children[2].children[1];
    copyBtn.listeners.click();
    assert.equal(copyBtn.textContent, "Copy manually");

    const okReport = evaluateBrowserEnvironment(baseSnapshot(), {
      requireDisplay: true,
      requireGpu: true,
      requireAudio: true,
    });
    renderEnvDiagnosticsBanner(container, okReport);
    assert.equal(container.children.length, 1);
    assert.equal(container.children[0].children[0].textContent, "ENV OK");
    assert.match(container.children[0].children[1].textContent, /Wasm64\+SAB: ready/);
  } finally {
    if (prevDoc) {
      Object.defineProperty(globalThis, "document", prevDoc);
    } else {
      delete globalThis.document;
    }
  }
});

test("probeWebGpu handles Chrome 153 empty/throwing adapter.info and info.isFallbackAdapter=true", async () => {
  const prevNav = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  try {
    // 1. Empty adapter.info falls back to requestAdapterInfo(), and info.isFallbackAdapter=true overrides false
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      writable: true,
      value: {
        gpu: {
          async requestAdapter() {
            return {
              isFallbackAdapter: false,
              info: {},
              async requestAdapterInfo() {
                return {
                  isFallbackAdapter: true,
                  vendor: "google",
                  architecture: "swiftshader",
                  device: "0x0000",
                  description: "SwiftShader",
                };
              },
            };
          },
        },
      },
    });
    const fallbackRes = await probeWebGpu(50);
    assert.equal(fallbackRes.supported, true);
    assert.equal(fallbackRes.hasAdapter, true);
    assert.equal(fallbackRes.isFallbackAdapter, true);
    assert.equal(fallbackRes.vendor, "google");
    assert.equal(fallbackRes.architecture, "swiftshader");

    // 2. Throwing adapter.info getter still recovers Lovelace metadata via requestAdapterInfo()
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      writable: true,
      value: {
        gpu: {
          async requestAdapter() {
            return {
              get info() {
                throw new Error("blocked");
              },
              async requestAdapterInfo() {
                return {
                  vendor: "nvidia",
                  architecture: "lovelace",
                  device: "0x2704",
                  description: "NVIDIA GeForce RTX 4080",
                };
              },
            };
          },
        },
      },
    });
    const lovelaceRes = await probeWebGpu(50);
    assert.equal(lovelaceRes.hasAdapter, true);
    assert.equal(lovelaceRes.isFallbackAdapter, false);
    assert.equal(lovelaceRes.architecture, "lovelace");
    assert.equal(lovelaceRes.description, "NVIDIA GeForce RTX 4080");
  } finally {
    if (prevNav) {
      Object.defineProperty(globalThis, "navigator", prevNav);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeOpfs times out hung getDirectory and evaluateBrowserEnvironment reports OPFS, SAB, and worker software WebGPU", async () => {
  const prevNav = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  try {
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      writable: true,
      value: {
        storage: {
          getDirectory() {
            return new Promise(() => {});
          },
        },
      },
    });
    const opfsTimeout = await probeOpfs(15);
    assert.equal(opfsTimeout.supported, false);
    assert.equal(opfsTimeout.hasGetDirectory, true);
    assert.equal(opfsTimeout.error, "opfs-timeout");
  } finally {
    if (prevNav) {
      Object.defineProperty(globalThis, "navigator", prevNav);
    } else {
      delete globalThis.navigator;
    }
  }

  // OPFS ready vs unavailable (requireOpfs=false -> info, requireOpfs=true -> warn)
  const opfsReadyReport = evaluateBrowserEnvironment(
    baseSnapshot({ opfs: { supported: true, hasGetDirectory: true, hasSyncAccessHandle: true, error: "" } }),
  );
  assert.equal(opfsReadyReport.summary.opfs, "ready");
  assert.equal(opfsReadyReport.checks.find((c) => c.code === "opfs")?.level, "ok");

  const opfsInfoReport = evaluateBrowserEnvironment(
    baseSnapshot({ opfs: { supported: false, hasGetDirectory: true, hasSyncAccessHandle: false, error: "opfs-timeout" } }),
  );
  assert.equal(opfsInfoReport.summary.opfs, "unavailable");
  assert.equal(opfsInfoReport.warnings.length, 0);
  assert.equal(opfsInfoReport.notes.find((c) => c.code === "opfs_unavailable")?.level, "info");

  const opfsWarnReport = evaluateBrowserEnvironment(
    baseSnapshot({ opfs: { supported: false, hasGetDirectory: true, hasSyncAccessHandle: false, error: "opfs-timeout" } }),
    { requireOpfs: true },
  );
  assert.equal(opfsWarnReport.severity, "warn");
  assert.equal(opfsWarnReport.warnings.find((c) => c.code === "opfs_unavailable")?.level, "warn");

  // Worker software WebGPU emits webgpu_software even when main-thread WebGPU has no adapter
  const workerSwWebGpuReport = evaluateBrowserEnvironment(
    baseSnapshot({
      webgpu: {
        supported: true,
        hasAdapter: false,
        isFallbackAdapter: false,
        vendor: "",
        architecture: "",
        device: "",
        description: "",
      },
      workerGpuBackend: { backend: "webgpu", detail: "SwiftShader Device (Subzero)" },
    }),
    { requireGpu: true, requireDisplay: true },
  );
  assert.ok(workerSwWebGpuReport.warnings.some((w) => w.code === "webgpu_software"));
  assert.equal(workerSwWebGpuReport.warnings.some((w) => w.code === "webgpu_unavailable"), false);

  // SAB missing with crossOriginIsolated=true includes exact flags in error detail
  const sabMissingReport = evaluateBrowserEnvironment(
    baseSnapshot({ crossOriginIsolated: true, hasSharedArrayBuffer: false }),
  );
  const coiErr = sabMissingReport.errors.find((e) => e.code === "cross_origin_isolated");
  assert.ok(coiErr);
  assert.match(coiErr.detail, /crossOriginIsolated=true, SharedArrayBuffer=false/);
});

test("probeWebGpu recovers from synchronous requestAdapter throw, probeOpfs catches sync throw, and worker_gpu_error is reported", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  try {
    Object.defineProperty(globalThis, "navigator", {
      value: {
        gpu: {
          requestAdapter(opts) {
            if (opts?.powerPreference === "high-performance") {
              throw new Error("sync high-performance failure");
            }
            return Promise.resolve({
              isFallbackAdapter: false,
              info: { vendor: "nvidia", architecture: "lovelace", device: "0x2704", description: "RTX 4080" },
            });
          },
        },
        storage: {
          getDirectory() {
            throw new Error("sync opfs blocked");
          },
        },
      },
      configurable: true,
      writable: true,
    });

    const gpuRes = await probeWebGpu(100);
    assert.equal(gpuRes.supported, true);
    assert.equal(gpuRes.hasAdapter, true);
    assert.equal(gpuRes.vendor, "nvidia");

    const opfsRes = await probeOpfs(100);
    assert.equal(opfsRes.supported, false);
    assert.match(opfsRes.error, /sync opfs blocked/);

    const errReport = evaluateBrowserEnvironment(
      baseSnapshot({ workerGpuBackend: { backend: "error", detail: "device lost" } }),
      { requireGpu: true },
    );
    assert.equal(errReport.severity, "warn");
    const errWarn = errReport.warnings.find((w) => w.code === "worker_gpu_error");
    assert.ok(errWarn);
    assert.match(errWarn.detail, /device lost/);
  } finally {
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeWebGpu probes texture-compression-bc and timestamp-query features and surfaces them in summary and banner", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const prevDoc = globalThis.document;
  try {
    Object.defineProperty(globalThis, "navigator", {
      value: {
        gpu: {
          requestAdapter() {
            return Promise.resolve({
              isFallbackAdapter: false,
              features: new Set(["texture-compression-bc", "timestamp-query"]),
              info: { vendor: "nvidia", architecture: "lovelace", device: "0x2704", description: "RTX 4080" },
            });
          },
        },
      },
      configurable: true,
      writable: true,
    });

    const gpuFull = await probeWebGpu(100);
    assert.equal(gpuFull.hasTextureCompressionBc, true);
    assert.equal(gpuFull.hasTimestampQuery, true);

    const okReport = evaluateBrowserEnvironment(baseSnapshot({ webgpu: gpuFull }), { requireGpu: true });
    assert.equal(okReport.summary.webgpuFeatures, "bc=on,ts=on");
    assert.equal(okReport.notes.some((n) => n.code === "webgpu_bc_unavailable"), false);

    // Minimal DOM stub for renderEnvDiagnosticsBanner
    const makeEl = (tag) => {
      const el = {
        tagName: tag.toUpperCase(),
        style: {},
        children: [],
        textContent: "",
        appendChild(c) {
          this.children.push(c);
        },
        replaceChildren(...c) {
          this.children = c;
        },
        addEventListener() {},
      };
      return el;
    };
    globalThis.document = { createElement: makeEl };
    const banner = makeEl("div");
    renderEnvDiagnosticsBanner(banner, okReport);
    const headerText = banner.children[0].children[1].textContent;
    assert.match(headerText, /WebGPU:.*\(bc=on,ts=on\)/);

    // Missing features emit info notes without escalating severity to warn
    const noFeatReport = evaluateBrowserEnvironment(
      baseSnapshot({
        webgpu: { ...gpuFull, hasTextureCompressionBc: false, hasTimestampQuery: false },
      }),
      { requireGpu: true },
    );
    assert.equal(noFeatReport.severity, "ok");
    assert.equal(noFeatReport.summary.webgpuFeatures, "bc=off,ts=off");
    assert.ok(noFeatReport.notes.some((n) => n.code === "webgpu_bc_unavailable"));
    assert.ok(noFeatReport.notes.some((n) => n.code === "webgpu_timestamp_query_unavailable"));
  } finally {
    if (prevDoc === undefined) delete globalThis.document;
    else globalThis.document = prevDoc;
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeWebGpu short-circuits on timeout without 3x retry or late unhandledRejection, and banner handles sync clipboard throw", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const prevDoc = globalThis.document;
  let requestCalls = 0;
  let lateReject = null;

  try {
    Object.defineProperty(globalThis, "navigator", {
      value: {
        gpu: {
          requestAdapter() {
            requestCalls += 1;
            return new Promise((_, reject) => {
              lateReject = reject;
            });
          },
        },
        clipboard: {
          writeText() {
            throw new Error("sync clipboard denied");
          },
        },
      },
      configurable: true,
      writable: true,
    });

    const gpuRes = await probeWebGpu(10);
    assert.equal(gpuRes.supported, true);
    assert.equal(gpuRes.hasAdapter, false);
    assert.equal(requestCalls, 1);

    // Late rejection after timeout must not trigger unhandledRejection
    lateReject?.(new Error("late adapter rejection"));
    await new Promise((r) => setTimeout(r, 5));

    // Banner fallback when container lacks replaceChildren and clipboard.writeText throws synchronously
    const clickHandlers = [];
    const makeEl = (tag) => ({
      tagName: tag.toUpperCase(),
      style: {},
      children: [],
      textContent: "",
      appendChild(c) {
        this.children.push(c);
      },
      addEventListener(ev, fn) {
        if (ev === "click") clickHandlers.push({ el: this, fn });
      },
    });
    globalThis.document = { createElement: makeEl };
    const banner = makeEl("div");
    const warnReport = evaluateBrowserEnvironment(baseSnapshot({ webgpu: gpuRes }), { requireGpu: true });
    renderEnvDiagnosticsBanner(banner, warnReport);
    assert.equal(clickHandlers.length, 1);
    clickHandlers[0].fn();
    assert.equal(clickHandlers[0].el.textContent, "Copy failed");
  } finally {
    if (prevDoc === undefined) delete globalThis.document;
    else globalThis.document = prevDoc;
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("probeWebGpu and probeOpfs catch throwing navigator getters, and requireOpfs escalates null getDirectory to warn", async () => {
  const prevDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  try {
    Object.defineProperty(globalThis, "navigator", {
      value: {
        get gpu() {
          throw new Error("SecurityError: gpu getter blocked");
        },
        get storage() {
          throw new Error("SecurityError: storage getter blocked");
        },
      },
      configurable: true,
      writable: true,
    });

    const gpuBlocked = await probeWebGpu(50);
    assert.equal(gpuBlocked.supported, false);
    assert.equal(gpuBlocked.hasAdapter, false);

    const opfsBlocked = await probeOpfs(50);
    assert.equal(opfsBlocked.supported, false);
    assert.equal(opfsBlocked.hasGetDirectory, false);
    assert.match(opfsBlocked.error, /SecurityError/);

    // Null getDirectory() result + requireOpfs: true -> opfs_unavailable warning
    Object.defineProperty(globalThis, "navigator", {
      value: {
        storage: {
          getDirectory: async () => null,
        },
      },
      configurable: true,
      writable: true,
    });
    const opfsNull = await probeOpfs(50);
    assert.equal(opfsNull.supported, false);
    assert.equal(opfsNull.hasGetDirectory, true);
    assert.equal(opfsNull.error, "getDirectory returned null");

    const rep = evaluateBrowserEnvironment(baseSnapshot({ opfs: opfsNull }), { requireOpfs: true });
    assert.equal(rep.severity, "warn");
    assert.ok(rep.warnings.some((w) => w.code === "opfs_unavailable"));
  } finally {
    if (prevDesc) {
      Object.defineProperty(globalThis, "navigator", prevDesc);
    } else {
      delete globalThis.navigator;
    }
  }
});

test("BrowserEnvCheck handles crossOriginIsolated+!SharedArrayBuffer in banner, suspended AudioContext, and bound AudioContext", async () => {
  // 1. crossOriginIsolated=true but hasSharedArrayBuffer=false -> error + Wasm64+SAB: missing in banner
  const prevDoc = globalThis.document;
  const makeEl = (tag) => {
    const el = {
      tagName: tag.toUpperCase(),
      style: {},
      textContent: "",
      children: [],
      appendChild(child) {
        this.children.push(child);
        return child;
      },
      replaceChildren() {
        this.children.length = 0;
      },
      addEventListener() {},
    };
    return el;
  };
  globalThis.document = { createElement: makeEl };
  try {
    const rep = evaluateBrowserEnvironment(
      baseSnapshot({ crossOriginIsolated: true, hasSharedArrayBuffer: false, hasWasm64Shared: true }),
      { requireDisplay: false, requireGpu: false },
    );
    assert.equal(rep.ok, false);
    assert.equal(rep.severity, "error");
    assert.equal(rep.errors[0].code, "cross_origin_isolated");

    const banner = makeEl("div");
    renderEnvDiagnosticsBanner(banner, rep);
    const header = banner.children[0];
    assert.equal(header.children[0].textContent, "ENV ERROR");
    assert.match(header.children[1].textContent, /Wasm64\+SAB: missing/);
  } finally {
    if (prevDoc === undefined) delete globalThis.document;
    else globalThis.document = prevDoc;
  }

  // 2. Audio suspended -> info note, ok=true; missing AudioWorklet -> warn
  const suspendedRep = evaluateBrowserEnvironment(
    baseSnapshot({ audio: { hasAudioContext: true, hasAudioWorklet: true, state: "suspended" } }),
    { requireAudio: true },
  );
  assert.equal(suspendedRep.ok, true);
  assert.equal(suspendedRep.severity, "ok");
  assert.ok(suspendedRep.notes.some((n) => n.code === "audio_autoplay_suspended"));

  const noWorkletRep = evaluateBrowserEnvironment(
    baseSnapshot({ audio: { hasAudioContext: true, hasAudioWorklet: false, state: null } }),
    { requireAudio: true },
  );
  assert.equal(noWorkletRep.severity, "warn");
  assert.ok(noWorkletRep.warnings.some((w) => w.code === "audio_worklet_unavailable"));

  // 3. probeBrowserEnvironment with bound AudioContext (prototype === undefined) does not throw
  const prevAudioCtx = globalThis.AudioContext;
  globalThis.AudioContext = (() => {}).bind(null);
  try {
    const { snapshot } = await probeBrowserEnvironment({ timeoutMs: 20 });
    assert.equal(snapshot.audio.hasAudioContext, true);
  } finally {
    if (prevAudioCtx === undefined) delete globalThis.AudioContext;
    else globalThis.AudioContext = prevAudioCtx;
  }
});

test("probeBrowserEnvironment handles throwing navigator/AudioContext getters and renderEnvDiagnosticsBanner is safe without document", async () => {
  const prevNavDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const prevAudioDesc = Object.getOwnPropertyDescriptor(globalThis, "AudioContext");
  const prevDoc = globalThis.document;
  try {
    Object.defineProperty(globalThis, "navigator", {
      get() {
        throw new Error("SecurityError: navigator blocked");
      },
      configurable: true,
    });
    Object.defineProperty(globalThis, "AudioContext", {
      get() {
        throw new Error("SecurityError: AudioContext blocked");
      },
      configurable: true,
    });
    delete globalThis.document;

    const { snapshot, report } = await probeBrowserEnvironment({ timeoutMs: 20 });
    assert.equal(snapshot.userAgent, "");
    assert.deepEqual(snapshot.audio, { hasAudioContext: false, hasAudioWorklet: false, state: null });
    assert.equal(snapshot.webgpu.supported, false);
    assert.equal(snapshot.opfs.supported, false);

    // Must be a no-op rather than throwing ReferenceError when document is absent.
    const dummyContainer = { style: {}, textContent: "untouched" };
    renderEnvDiagnosticsBanner(dummyContainer, report);
    assert.equal(dummyContainer.textContent, "untouched");
  } finally {
    if (prevDoc !== undefined) globalThis.document = prevDoc;
    if (prevNavDesc) Object.defineProperty(globalThis, "navigator", prevNavDesc);
    else delete globalThis.navigator;
    if (prevAudioDesc) Object.defineProperty(globalThis, "AudioContext", prevAudioDesc);
    else delete globalThis.AudioContext;
  }
});
