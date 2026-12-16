#!/usr/bin/env node
// SPDX-License-Identifier: MIT

import fs from "node:fs";
import path from "node:path";
import process from "node:process";
import { performance } from "node:perf_hooks";

import { WasmAudioFormat, createAudioImports } from "@wasys-dev/web-devices/audio/audio-imports.js";
import { createDisplayImports } from "@wasys-dev/web-devices/display/display-imports.js";
import { createOpfsBlockDevice } from "@wasys-dev/web-devices/display/opfs-block-device.js";
import {
  WASM_GPU_RING_HEADER_BYTES,
  WASM_GPU_RING_MAGIC,
  WasmGpuOpcode,
  createGpuImports,
  createTraceBackend,
} from "@wasys-dev/web-devices/gpu/gpu-imports.js";
import {
  createNagaSpirvCompiler,
  lowerPushConstantsWgsl,
  splitCombinedImageSamplers,
} from "@wasys-dev/web-devices/gpu/naga-spirv-bridge.js";
import { translateSpirvToWgsl } from "@wasys-dev/web-devices/gpu/spirv-to-wgsl.js";
import { createVulkanWebGPUExecutor, WasmGpuVulkanOpcode } from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";
import { clearRgbaBuffer, drawTrianglesToRgbaBuffer } from "@wasys-dev/web-devices/gpu/software-rasterizer.js";
import { GeneratedCodeArena } from "@wasys-dev/code-arena/generated-code-arena";
import { createPersistentCodeCache } from "@wasys-dev/code-arena/persistent-code-cache";

function parseArgs(argv) {
  const args = {
    suite: "node",
    output: null,
    compare: null,
    summaryMarkdown: false,
    browserJson: null,
    samples: 5,
  };
  const requireValue = (flag, idx) => {
    const val = argv[idx];
    if (val === undefined || val.startsWith("--")) {
      throw new Error(`Missing value for ${flag}`);
    }
    return val;
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--suite") {
      args.suite = requireValue(a, ++i);
    } else if (a === "--output") {
      args.output = requireValue(a, ++i);
    } else if (a === "--compare") {
      const first = requireValue(a, ++i);
      const next = argv[i + 1];
      if (next !== undefined && !next.startsWith("--")) {
        args.compare = [first, argv[++i]];
      } else {
        args.compare = [first];
      }
    } else if (a === "--summary-markdown") {
      args.summaryMarkdown = true;
    } else if (a === "--browser-json") {
      args.browserJson = requireValue(a, ++i);
    } else if (a === "--samples") {
      const rawSamples = requireValue(a, ++i);
      if (!/^\d+$/.test(rawSamples)) {
        throw new Error(`Invalid --samples: ${rawSamples}`);
      }
      args.samples = Number.parseInt(rawSamples, 10);
    } else {
      throw new Error(`Unknown argument: ${a}`);
    }
  }
  if (!["all", "host", "node"].includes(args.suite)) {
    throw new Error(`Invalid --suite: ${args.suite}`);
  }
  if (!Number.isInteger(args.samples) || args.samples < 1 || args.samples > 101) {
    throw new Error(`Invalid --samples: ${args.samples}`);
  }
  return args;
}

async function sampleMedian(fn, samples) {
  await fn(); // warmup
  const runs = [];
  for (let i = 0; i < samples; i++) {
    runs.push(await fn());
  }
  const sorted = [...runs].sort((a, b) => a.value - b.value);
  const mid = Math.floor(sorted.length / 2);
  const chosen = sorted[mid];
  return {
    ...chosen,
    details: {
      ...(chosen.details || {}),
      medianOf: samples,
      samples: sorted.map((r) => r.value),
    },
  };
}

function formatDeltaTableFromReports(before, after) {
  const names = new Set([
    ...Object.keys(before.benchmarks || {}),
    ...Object.keys(after.benchmarks || {}),
  ]);
  const lines = [
    "| Benchmark | Metric | Before | After | Delta |",
    "| --- | --- | ---: | ---: | ---: |",
  ];
  for (const name of Array.from(names).sort()) {
    const b = before.benchmarks?.[name];
    const a = after.benchmarks?.[name];
    const metric = a?.metric ?? b?.metric ?? "-";
    const unit = a?.unit ?? b?.unit ?? "";
    const bVal = b?.value;
    const aVal = a?.value;
    const bOk = typeof bVal === "number" && Number.isFinite(bVal);
    const aOk = typeof aVal === "number" && Number.isFinite(aVal);
    let delta = "N/A";
    if (bOk && aOk && bVal !== 0) {
      const pct = ((aVal - bVal) / bVal) * 100;
      delta = `${pct >= 0 ? "+" : ""}${pct.toFixed(2)}%`;
    }
    lines.push(
      `| ${name} | ${metric} (${unit}) | ${bOk ? bVal.toFixed(2) : "N/A"} | ${aOk ? aVal.toFixed(2) : "N/A"} | ${delta} |`,
    );
  }
  return lines.join("\n");
}

function readJsonFile(filePath, label, { requireBenchmarks = false } = {}) {
  let raw;
  try {
    raw = fs.readFileSync(filePath, "utf8");
  } catch (err) {
    throw new Error(`Failed to read ${label} (${filePath}): ${err.message}`);
  }
  let parsed;
  try {
    parsed = JSON.parse(raw);
  } catch (err) {
    throw new Error(`Invalid JSON in ${label} (${filePath}): ${err.message}`);
  }
  if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) {
    throw new Error(`Invalid ${label} (${filePath}): expected JSON object`);
  }
  if (requireBenchmarks && (!parsed.benchmarks || typeof parsed.benchmarks !== "object" || Array.isArray(parsed.benchmarks))) {
    throw new Error(`Invalid ${label} (${filePath}): missing benchmarks object`);
  }
  return parsed;
}

function formatDeltaTable(beforePath, afterPath) {
  const before = readJsonFile(beforePath, "--compare baseline", { requireBenchmarks: true });
  const after = readJsonFile(afterPath, "--compare target", { requireBenchmarks: true });
  return formatDeltaTableFromReports(before, after);
}

function formatSummaryMarkdown(report) {
  const lines = [
    "| Benchmark | Metric | Value |",
    "| --- | --- | ---: |",
  ];
  for (const name of Object.keys(report.benchmarks || {}).sort()) {
    const entry = report.benchmarks[name];
    const val = typeof entry?.value === "number" && Number.isFinite(entry.value) ? entry.value.toFixed(2) : "N/A";
    lines.push(`| ${name} | ${entry?.metric ?? "-"} (${entry?.unit ?? ""}) | ${val} |`);
  }
  return lines.join("\n");
}

function createInMemoryOpfsRoot() {
  const files = new Map();
  return {
    async getFileHandle(name) {
      if (!files.has(name)) files.set(name, new Uint8Array(0));
      return {
        async getFile() {
          const data = files.get(name);
          return {
            size: data.byteLength,
            async arrayBuffer() {
              return data.slice().buffer;
            },
            slice(s = 0, e = data.byteLength) {
              return {
                async arrayBuffer() {
                  return data.slice(s, e).buffer;
                },
              };
            },
          };
        },
        async createWritable({ keepExistingData = false } = {}) {
          let buf = keepExistingData ? files.get(name).slice() : new Uint8Array(0);
          return {
            async truncate(sz) {
              const next = new Uint8Array(sz);
              next.set(buf.subarray(0, Math.min(buf.byteLength, sz)), 0);
              buf = next;
            },
            async write(chunk) {
              if (chunk?.type === "write") {
                const end = chunk.position + chunk.data.byteLength;
                if (end > buf.byteLength) {
                  const grown = new Uint8Array(end);
                  grown.set(buf, 0);
                  buf = grown;
                }
                buf.set(chunk.data, chunk.position);
              }
            },
            async close() {
              files.set(name, buf);
            },
          };
        },
      };
    },
  };
}

async function benchWasmBoundary() {
  // Minimal Wasm module exporting `ping() -> i32` calling imported `js_pong() -> i32`.
  const wasmBytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,
    0x02, 0x0c, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x04, 0x70, 0x6f, 0x6e, 0x67, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00,
    0x07, 0x08, 0x01, 0x04, 0x70, 0x69, 0x6e, 0x67, 0x00, 0x01,
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b,
  ]);
  const { instance } = await WebAssembly.instantiate(wasmBytes, { env: { pong: () => 1 } });
  const ping = instance.exports.ping;
  const iterations = 100_000;
  for (let i = 0; i < 1000; i++) ping();
  const t0 = performance.now();
  let acc = 0;
  for (let i = 0; i < iterations; i++) acc += ping();
  const durationMs = Math.max(0.001, performance.now() - t0);
  return {
    metric: "boundary_latency",
    unit: "ns/call",
    value: (durationMs * 1e6) / iterations,
    iterations,
    durationMs,
    details: { acc },
  };
}

async function benchOpfsBlockDevice() {
  const storageRoot = createInMemoryOpfsRoot();
  const capacity = 4 * 1024 * 1024;
  const dev = await createOpfsBlockDevice({
    name: "bench.img",
    capacity,
    storageRoot,
    pageSize: 65536,
    maxCachedBytes: 2 * 1024 * 1024,
  });
  const block = new Uint8Array(4096).fill(0x5a);
  const out = new Uint8Array(4096);
  const iterations = 512; // 2 MiB sequential write + 2 MiB read
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    const res = dev.write(i * 4096, block);
    if (res instanceof Promise) await res;
  }
  await dev.flush();
  for (let i = 0; i < iterations; i++) {
    const res = dev.read(i * 4096, out);
    if (res instanceof Promise) await res;
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  const totalMiB = (iterations * 4096 * 2) / (1024 * 1024);
  const stats = dev.getStats();
  await dev.close();
  return {
    metric: "paged_io_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { cacheHits: stats.cacheHits, cacheMisses: stats.cacheMisses, evictions: stats.evictions },
  };
}

function benchGpuCommandRing() {
  const memory = new WebAssembly.Memory({ initial: 4 });
  const view = new DataView(memory.buffer);
  const cmdOffset = 4096;
  const packetCount = 128;
  const cmdBytes = WASM_GPU_RING_HEADER_BYTES + packetCount * 8;
  view.setUint32(cmdOffset + 0, WASM_GPU_RING_MAGIC, true);
  view.setUint32(cmdOffset + 4, 1, true);
  view.setUint32(cmdOffset + 8, packetCount * 8, true);
  view.setUint32(cmdOffset + 12, packetCount, true);
  for (let i = 0; i < packetCount; i++) {
    const off = cmdOffset + WASM_GPU_RING_HEADER_BYTES + i * 8;
    view.setUint16(off + 0, WasmGpuOpcode.NOP ?? 0, true);
    view.setUint16(off + 2, 0, true);
    view.setUint32(off + 4, 8, true);
  }
  const backend = createTraceBackend();
  const gpu = createGpuImports({ memory, backend });
  const fexGpu = gpu.imports.wasm_gpu;
  const ctx = fexGpu.context_create(0, 0);
  const iterations = 1000;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    fexGpu.submit(ctx, cmdOffset, cmdBytes, 0, 0);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  fexGpu.context_destroy(ctx);
  gpu.retire();
  return {
    metric: "packet_decode_rate",
    unit: "packets/s",
    value: (iterations * packetCount) / (durationMs / 1000),
    iterations,
    durationMs,
    details: { packetsPerBatch: packetCount },
  };
}

async function benchNagaSpirvBridge() {
  // Minimal valid GLCompute SPIR-V module (`main` returning void).
  const words = new Uint32Array([
    0x07230203, 0x00010000, 0x00080001, 6, 0,
    (2 << 16) | 17, 1,
    (3 << 16) | 14, 0, 1,
    (5 << 16) | 15, 5, 1, 0x6e69616d, 0,
    (6 << 16) | 16, 1, 17, 1, 1, 1,
    (2 << 16) | 19, 2,
    (3 << 16) | 33, 3, 2,
    (5 << 16) | 54, 2, 1, 0, 3,
    (2 << 16) | 248, 4,
    (1 << 16) | 253,
    (1 << 16) | 56,
  ]);
  const bytes = new Uint8Array(words.buffer);
  let naga = null;
  const nagaWasmPath = process.env.NAGA_SPV_WGSL_WASM;
  if (nagaWasmPath && fs.existsSync(nagaWasmPath) && fs.statSync(nagaWasmPath).isFile()) {
    naga = await createNagaSpirvCompiler(fs.readFileSync(nagaWasmPath));
  }
  const iterations = 500;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    const split = splitCombinedImageSamplers(bytes);
    const wgsl = translateSpirvToWgsl(split.spvBytes ?? bytes);
    lowerPushConstantsWgsl(wgsl);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  return {
    metric: "spirv_bridge_compile_latency",
    unit: "us/op",
    value: (durationMs * 1000) / iterations,
    iterations,
    durationMs,
    details: { hasNagaWasm: Boolean(naga) },
  };
}

function benchDisplayImportsBlit() {
  const width = 1280;
  const height = 720;
  const frameBytes = width * height * 4;
  const pages = Math.ceil((4096 + frameBytes) / 65536);
  const memory = new WebAssembly.Memory({ initial: pages });
  const pixels = new Uint8Array(memory.buffer, 4096, frameBytes);
  pixels.fill(0x7f);
  const disp = createDisplayImports({
    memory,
    onSurfaceCreate: () => {},
    onPresent: () => {},
    onSurfaceDestroy: () => {},
  });
  const fexDisp = disp.imports.wasm_display;
  const handle = fexDisp.surface_create(width, height, 1);
  const iterations = 120;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    fexDisp.surface_present(handle, 0, 0, width, height, 4096, width * 4, 0);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  fexDisp.surface_destroy(handle);
  disp.retire();
  const totalGiB = (iterations * frameBytes) / (1024 * 1024 * 1024);
  return {
    metric: "display_blit_throughput",
    unit: "GiB/s",
    value: totalGiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { width, height },
  };
}

async function benchOpfsCoalescedWriteIo() {
  const storageRoot = createInMemoryOpfsRoot();
  const capacity = 512 * 1024;
  const dev = await createOpfsBlockDevice({ name: "bench-coalesce.img", capacity, storageRoot });
  const page = new Uint8Array(4096).fill(0x5a);
  const pages = 32;
  const rounds = 20;
  const t0 = performance.now();
  for (let r = 0; r < rounds; r++) {
    for (let p = 0; p < pages; p++) {
      dev.write(p * 4096, page);
    }
    await dev.flush();
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  const stats = dev.getStats();
  await dev.close();
  const totalMiB = (rounds * pages * 4096) / (1024 * 1024);
  return {
    metric: "opfs_coalesced_write_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations: rounds * pages,
    durationMs,
    details: { flushes: stats.flushes, writes: stats.writes },
  };
}

function benchVulkanBindGroupCacheHit() {
  let bgCreates = 0;
  const mockDevice = {
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createBindGroup: (desc) => {
      bgCreates++;
      return { desc };
    },
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: (s) => ({ s }) }),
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
  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });
  const vsWgsl = new TextEncoder().encode(
    "// WGSL\n@group(0) @binding(0) var<uniform> u: vec4<f32>;\n@vertex fn main() -> @builtin(position) vec4<f32> { return u; }\n",
  );
  const fsWgsl = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, flags: 0, bufferId: 1, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, flags: 0, groupId: 1, layoutId: 1, binding: 0, bufferId: 1, bufferOffset: 0, range: 64 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 1, stageHint: 0, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 2, stageHint: 4, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, vertexStride: 0, attribMask: 0, depthEnable: 0, cullMode: 0 },
  ]);
  const drawBatch = [
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, swapchainId: 1, width: 64, height: 64, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, flags: 0, bindPoint: 0, setIndex: 0, groupId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, flags: 0 },
  ];
  const iterations = 1000;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    exec.executeBatch(drawBatch);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  exec.destroy();
  return {
    metric: "vulkan_bindgroup_cache_hit_rate",
    unit: "batches/s",
    value: iterations / (durationMs / 1000),
    iterations,
    durationMs,
    details: { bindGroupCreates: bgCreates },
  };
}

async function benchCodeArenaModuleCache() {
  const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 2n, shared: true });
  const codeCache = createPersistentCodeCache();
  const arena = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 65536, codeCache });
  const modBytes = (() => {
    const enc = new TextEncoder();
    const uleb = (v) => {
      const out = [];
      do {
        const b = v & 0x7f;
        v >>>= 7;
        out.push(b | (v ? 0x80 : 0));
      } while (v);
      return out;
    };
    const vec = (xs) => [...uleb(xs.length), ...xs.flat()];
    const str = (s) => vec(Array.from(enc.encode(s)));
    const sec = (id, payload) => [id, ...vec(payload)];
    return Uint8Array.from([
      0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
      ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
      ...sec(2, vec([
        [...str("env"), ...str("memory"), 2, 7, 0, 2],
        [...str("env"), ...str("__indirect_function_table"), 1, 0x70, 4, 0],
      ])),
      ...sec(3, vec([[0]])),
      ...sec(7, vec([[...str("b0"), 0, 0]])),
      ...sec(10, vec([vec([0, 0x20, 0, 0x0b])])),
    ]);
  })();
  const iterations = 200;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    const lease = arena.publish(modBytes, 1);
    arena.release(lease);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  const stats = codeCache.getStats();
  arena.close();
  await codeCache.close();
  return {
    metric: "code_arena_module_cache_rate",
    unit: "publishes/s",
    value: iterations / (durationMs / 1000),
    iterations,
    durationMs,
    details: { hits: stats.hits, misses: stats.misses, bytesSaved: stats.bytesSaved },
  };
}

function benchDisplayBufferReuse() {
  const width = 640;
  const height = 360;
  const frameBytes = width * height * 4;
  const pages = Math.ceil((4096 + frameBytes) / 65536);
  const memory = new WebAssembly.Memory({ initial: pages });
  new Uint8Array(memory.buffer, 4096, frameBytes).fill(0x55);
  let lastPixels = null;
  const disp = createDisplayImports({
    memory,
    onSurfaceCreate: () => {},
    onPresent: (ev) => {
      lastPixels = ev.pixels;
    },
    onSurfaceDestroy: () => {},
  });
  const fexDisp = disp.imports.wasm_display;
  const handle = fexDisp.surface_create(width, height, 1, 4096n, width * 4);
  const iterations = 60;

  const tReused0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    fexDisp.surface_present(handle, 0, 0, width, height, 0);
  }
  const reusedMs = Math.max(0.001, performance.now() - tReused0);

  const src = new Uint8Array(memory.buffer, 4096, frameBytes);
  const tFresh0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    const fresh = new Uint8ClampedArray(frameBytes);
    for (let p = 0; p < frameBytes; p += 4) {
      fresh[p] = src[p + 2];
      fresh[p + 1] = src[p + 1];
      fresh[p + 2] = src[p];
      fresh[p + 3] = src[p + 3];
    }
    lastPixels = fresh;
  }
  const freshMs = Math.max(0.001, performance.now() - tFresh0);
  fexDisp.surface_destroy(handle);
  disp.retire();
  void lastPixels;

  return {
    metric: "display_buffer_reuse_speedup",
    unit: "x",
    value: freshMs / reusedMs,
    iterations,
    durationMs: reusedMs,
    details: { reusedMs, freshMs },
  };
}

function benchDisplaySwizzleThroughput() {
  const width = 1280;
  const height = 720;
  const frameBytes = width * height * 4;
  const pages = Math.ceil((4096 + frameBytes) / 65536);
  const memory = new WebAssembly.Memory({ initial: pages });
  new Uint8Array(memory.buffer, 4096, frameBytes).fill(0x5a);
  const disp = createDisplayImports({
    memory,
    onSurfaceCreate: () => {},
    onPresent: () => {},
    onSurfaceDestroy: () => {},
  });
  const fexDisp = disp.imports.wasm_display;
  const handle = fexDisp.surface_create(width, height, 1, 4096n, width * 4);
  const iterations = 60;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    fexDisp.surface_present(handle, 0, 0, width, height, 0);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  fexDisp.surface_destroy(handle);
  disp.retire();
  const totalMiB = (iterations * frameBytes) / (1024 * 1024);
  return {
    metric: "display_swizzle_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { width, height },
  };
}

function benchGpuSubmitBatchLatency() {
  const mockDevice = {
    queue: { submit: () => {}, writeBuffer: () => {} },
    createShaderModule: ({ code }) => ({ code }),
    createBuffer: (desc) => ({ desc, destroy() {} }),
    createBindGroup: (desc) => ({ desc }),
    createRenderPipeline: (desc) => ({ desc, getBindGroupLayout: (s) => ({ __id: s }) }),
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
  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    canvasContext: { getCurrentTexture: () => ({ createView: () => ({}) }) },
    canvas: { width: 64, height: 64 },
  });
  const vsWgsl = new TextEncoder().encode(
    "// WGSL\n@group(0) @binding(0) var<uniform> u: vec4<f32>;\n@vertex fn main() -> @builtin(position) vec4<f32> { return u; }\n",
  );
  const fsWgsl = new TextEncoder().encode(
    "// WGSL\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n",
  );
  exec.executeBatch([
    { type: WasmGpuVulkanOpcode.VK_CREATE_SWAPCHAIN, flags: 0, swapchainId: 1, dispHandle: 1, width: 64, height: 64, format: 37 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BUFFER, flags: 0, bufferId: 1, sizeBytes: 64, usage: 0x10 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_BIND_GROUP, flags: 0, groupId: 1, layoutId: 1, binding: 0, bufferId: 1, bufferOffset: 0, range: 64 },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 1, stageHint: 0, code: vsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_SHADER_MODULE, flags: 0, moduleId: 2, stageHint: 4, code: fsWgsl },
    { type: WasmGpuVulkanOpcode.VK_CREATE_GRAPHICS_PIPELINE, flags: 0, pipelineId: 1, layoutId: 1, vsModuleId: 1, fsModuleId: 2, vertexStride: 0, attribMask: 0, depthEnable: 0, cullMode: 0 },
  ]);
  const batch = [
    { type: WasmGpuVulkanOpcode.VK_CMD_BEGIN_RENDER_PASS, flags: 0, swapchainId: 1, width: 64, height: 64, r: 0, g: 0, b: 0, a: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_PIPELINE, flags: 0, bindPoint: 0, pipelineId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_BIND_BIND_GROUP, flags: 0, bindPoint: 0, setIndex: 0, groupId: 1 },
    { type: WasmGpuVulkanOpcode.VK_CMD_DRAW, flags: 0, vertexCount: 3, instanceCount: 1, firstVertex: 0, firstInstance: 0 },
    { type: WasmGpuVulkanOpcode.VK_CMD_END_RENDER_PASS, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_SUBMIT, flags: 0 },
    { type: WasmGpuVulkanOpcode.VK_QUEUE_PRESENT, flags: 0, swapchainId: 1, imageIndex: 0 },
  ];
  const iterations = 500;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    exec.executeBatch(batch);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  const stats = exec.getStats();
  exec.destroy();
  return {
    metric: "gpu_submit_batch_latency",
    unit: "us/batch",
    value: (durationMs * 1000) / iterations,
    iterations,
    durationMs,
    details: {
      pipelineCacheHits: stats.pipelineCacheHits,
      bindGroupCacheHits: stats.bindGroupCacheHits,
    },
  };
}

function benchAudioPcmRingThroughput() {
  const memory = new WebAssembly.Memory({ initial: 4 });
  const ringOffset = 4096;
  const capacityBytes = 32768; // 8192 stereo S16LE frames
  const chunkBytes = 4096; // 1024 stereo S16LE frames per notify
  let totalSamples = 0;
  const audio = createAudioImports({
    memory,
    onPcmChunk: (chunk) => {
      totalSamples += chunk.samples.length;
    },
  });
  const api = audio.imports.wasm_audio;
  const handle = api.stream_open(48000, 2, WasmAudioFormat.S16LE, BigInt(ringOffset), capacityBytes);
  const hdr = new DataView(memory.buffer, ringOffset, 32);
  const ringData = new Int16Array(memory.buffer, ringOffset + 32, capacityBytes / 2);
  for (let i = 0; i < ringData.length; i++) {
    ringData[i] = (i & 0x3fff) - 8192;
  }
  const iterations = 1000;
  let writePos = 0;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    writePos = (writePos + chunkBytes) >>> 0;
    hdr.setUint32(0, writePos, true);
    api.stream_write_notify(handle, chunkBytes);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  audio.retire();
  const totalMiB = (iterations * chunkBytes) / (1024 * 1024);
  return {
    metric: "audio_pcm_ring_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { chunkBytes, totalSamples },
  };
}

function benchAudioPcmRingWrapThroughput() {
  const memory = new WebAssembly.Memory({ initial: 4 });
  const ringOffset = 4096;
  const capacityBytes = 8192;
  const chunkBytes = 3072; // non-divisor of 8192 -> frequent wraparound
  let totalSamples = 0;
  const audio = createAudioImports({
    memory,
    onPcmChunk: (chunk) => {
      totalSamples += chunk.samples.length;
    },
  });
  const api = audio.imports.wasm_audio;
  const handle = api.stream_open(48000, 2, WasmAudioFormat.S16LE, BigInt(ringOffset), capacityBytes);
  const hdr = new DataView(memory.buffer, ringOffset, 32);
  const ringData = new Int16Array(memory.buffer, ringOffset + 32, capacityBytes / 2);
  for (let i = 0; i < ringData.length; i++) {
    ringData[i] = (i & 0x3fff) - 8192;
  }
  const iterations = 1000;
  let writePos = 0;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    writePos = (writePos + chunkBytes) >>> 0;
    hdr.setUint32(0, writePos, true);
    api.stream_write_notify(handle, chunkBytes);
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  audio.retire();
  const totalMiB = (iterations * chunkBytes) / (1024 * 1024);
  return {
    metric: "audio_pcm_ring_wrap_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { chunkBytes, capacityBytes, totalSamples },
  };
}

async function benchPersistentCodeCacheSabHydrate() {
  const rowCount = 2000;
  const abiKey = "bench-abi-v1";
  const enc = new TextEncoder();
  const abiBytes = enc.encode(abiKey);
  const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const hashes = Array.from({ length: rowCount }, (_, i) => enc.encode(`h${i.toString(16).padStart(14, "0")}`));
  let totalBytes = 16;
  for (let i = 0; i < rowCount; i++) {
    totalBytes = (totalBytes + 12 + hashes[i].byteLength + abiBytes.byteLength + wasmBytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, rowCount, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (let i = 0; i < rowCount; i++) {
    const h = hashes[i];
    dv.setUint32(off, h.byteLength, true);
    dv.setUint32(off + 4, abiBytes.byteLength, true);
    dv.setUint32(off + 8, wasmBytes.byteLength, true);
    off += 12;
    u8.set(h, off);
    off += h.byteLength;
    u8.set(abiBytes, off);
    off += abiBytes.byteLength;
    u8.set(wasmBytes, off);
    off = (off + wasmBytes.byteLength + 3) & ~3;
  }

  const iterations = 10;
  let totalHydrated = 0;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    const cache = createPersistentCodeCache({
      abiKey,
      maxEntries: rowCount + 64,
      hydrateFromHost: async () => ({ sharedBuffer: sab, count: rowCount }),
    });
    await cache.ready;
    totalHydrated += cache.getStats().hydratedEntries;
    await cache.close();
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  return {
    metric: "sab_hydrate_rate",
    unit: "entries/s",
    value: totalHydrated / (durationMs / 1000),
    iterations,
    durationMs,
    details: { rowCount, sabBytes: totalBytes, totalHydrated },
  };
}

function benchSoftwareRasterizerThroughput() {
  const width = 256;
  const height = 256;
  const fb = new Uint8Array(width * height * 4);
  const viewport = { x: 0, y: 0, width, height };
  const iterations = 40;
  const t0 = performance.now();
  for (let i = 0; i < iterations; i++) {
    clearRgbaBuffer(fb, width, height, viewport, 0.1, 0.2, 0.3, 1.0);
    drawTrianglesToRgbaBuffer(fb, width, height, viewport, { count: 3 });
  }
  const durationMs = Math.max(0.001, performance.now() - t0);
  const totalMiB = (iterations * fb.byteLength) / (1024 * 1024);
  return {
    metric: "software_rasterizer_throughput",
    unit: "MiB/s",
    value: totalMiB / (durationMs / 1000),
    iterations,
    durationMs,
    details: { width, height },
  };
}

async function main() {
  const args = parseArgs(process.argv.slice(2));
  if (args.compare && args.compare.length === 2) {
    console.log(formatDeltaTable(args.compare[0], args.compare[1]));
    return;
  }
  const baseline = args.compare && args.compare.length === 1
    ? readJsonFile(args.compare[0], "--compare baseline", { requireBenchmarks: true })
    : null;
  if (args.output && fs.existsSync(args.output) && fs.statSync(args.output).isDirectory()) {
    throw new Error(`Invalid --output (${args.output}): path is a directory`);
  }
  const browser = args.browserJson
    ? readJsonFile(args.browserJson, "--browser-json")
    : null;

  const benchmarks = {
    wasm_js_boundary_latency: await sampleMedian(benchWasmBoundary, args.samples),
    opfs_block_device_io: await sampleMedian(benchOpfsBlockDevice, args.samples),
    gpu_command_ring_throughput: await sampleMedian(benchGpuCommandRing, args.samples),
    naga_spirv_bridge_compile: await sampleMedian(benchNagaSpirvBridge, args.samples),
    display_imports_blit: await sampleMedian(benchDisplayImportsBlit, args.samples),
    opfs_coalesced_write_io: await sampleMedian(benchOpfsCoalescedWriteIo, args.samples),
    vulkan_bindgroup_cache_hit: await sampleMedian(benchVulkanBindGroupCacheHit, args.samples),
    code_arena_module_cache: await sampleMedian(benchCodeArenaModuleCache, args.samples),
    display_buffer_reuse: await sampleMedian(benchDisplayBufferReuse, args.samples),
    display_swizzle_throughput: await sampleMedian(benchDisplaySwizzleThroughput, args.samples),
    gpu_submit_batch_latency: await sampleMedian(benchGpuSubmitBatchLatency, args.samples),
    audio_pcm_ring_throughput: await sampleMedian(benchAudioPcmRingThroughput, args.samples),
    audio_pcm_ring_wrap_throughput: await sampleMedian(benchAudioPcmRingWrapThroughput, args.samples),
    persistent_code_cache_sab_hydrate: await sampleMedian(benchPersistentCodeCacheSabHydrate, args.samples),
    software_rasterizer_throughput: await sampleMedian(benchSoftwareRasterizerThroughput, args.samples),
  };

  const report = {
    schemaVersion: 1,
    suite: args.suite,
    samples: args.samples,
    timestamp: new Date().toISOString(),
    nodeVersion: process.version,
    platform: process.platform,
    arch: process.arch,
    benchmarks,
    browser,
  };

  const jsonText = JSON.stringify(report, null, 2);
  if (args.output) {
    const resolvedOut = path.resolve(args.output);
    const outDir = path.dirname(resolvedOut);
    fs.mkdirSync(outDir, { recursive: true });
    const tmpOut = path.join(outDir, `.${path.basename(resolvedOut)}.tmp.${process.pid}`);
    try {
      fs.writeFileSync(tmpOut, jsonText + "\n", "utf8");
      fs.renameSync(tmpOut, resolvedOut);
    } catch (err) {
      fs.rmSync(tmpOut, { force: true });
      throw err;
    }
  }
  if (args.summaryMarkdown || baseline !== null) {
    if (baseline !== null) {
      console.log(formatDeltaTableFromReports(baseline, report));
    } else {
      console.log(formatSummaryMarkdown(report));
    }
  } else {
    console.log(jsonText);
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
