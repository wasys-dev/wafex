// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath, pathToFileURL } from "node:url";
import { createPersistentCodeCache } from "../Source/Interface/Utils/PersistentCodeCache.mjs";
import {
  FexDispPixelFormat,
  FexDispPresentFlags,
  createDisplayImports,
} from "@wasys-dev/web-devices/display/DisplayImports.js";
import { handleCodeCacheHostMessage } from "@wasys-dev/code-arena/CodeCacheHost.mjs";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const BUILD_SCRIPT = path.join(REPO_ROOT, "scripts", "build-private-code-arena-runtime.py");
const RUNNER_HTML = path.join(REPO_ROOT, "test", "fex-browser-runner.html");

function runPython(code) {
  return execFileSync("python3", ["-c", code], { encoding: "utf8" });
}

function createCodeCacheHostDispatcher(host, indexedDB, round) {
  const context = { host, round };
  if (arguments.length >= 2) context.indexedDB = indexedDB;
  return async (message) => handleCodeCacheHostMessage(message, context);
}

test("patch_compiled_index_js and patch_compiled_worker_js are idempotent and wire growable SAB + compiledModules", () => {
  const out = runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

idx_stub = 'switch (message.type) {\\n                        case "code_cache_stats": {\\n                            break;\\n                        }\\n                    }'
p1, ch1 = m.patch_compiled_index_js(idx_stub)
p2, ch2 = m.patch_compiled_index_js(p1)
host = m.code_cache_host_module_source()

w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
'''
w1, wch1 = m.patch_compiled_worker_js(w_stub)
w2, wch2 = m.patch_compiled_worker_js(w1)

print(json.dumps({
    "ch1": ch1, "ch2": ch2,
    "wch1": wch1, "wch2": wch2,
    "hasMaxByteLength": "maxByteLength" in host,
    "hasCompiledModules": "__fexCodeCacheHostCompiledModules" in host,
    "hasModuleShare": "code_cache_module_share" in host,
    "hasFallback": "compiledModuleFallbacks" in host,
    "hasSupportsCompiled": "supportsCompiledModules" in w1,
}));
`);
  const parsed = JSON.parse(out.trim());
  assert.equal(parsed.ch1, true);
  assert.equal(parsed.ch2, false);
  assert.equal(parsed.wch1, true);
  assert.equal(parsed.hasMaxByteLength, true);
  assert.equal(parsed.hasCompiledModules, true);
  assert.equal(parsed.hasModuleShare, true);
  assert.equal(parsed.hasFallback, true);
  assert.equal(parsed.hasSupportsCompiled, true);
});

test("generic Worker messages stay on the provider callback path", () => {
  const out = runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
worker = '''import { loadWorkerImportProviders } from "./worker-imports.js";
const worker_import_providers = init.worker_import_providers;
postMessage({ type: "worker_extension", provider: "code-arena", message });
'''
w1, changed = m.patch_compiled_worker_js(worker)
index = '''const message = raw;
switch (message.type) {
  case "worker_extension": break;
                        case "worker_exit": { break; }
}'''
i1, index_changed = m.patch_compiled_index_js(index)
i2, index_changed_again = m.patch_compiled_index_js(i1)
try:
  m.patch_compiled_index_js(index.replace("const message = raw;", 'const message = raw?.type === "worker_extension" && raw.provider === "code-arena" ? raw.message : raw;'))
  legacy_rejected = False
except ValueError:
  legacy_rejected = True
print(json.dumps({
  "workerChanged": changed,
  "workerHasDirectArenaPatch": "createGeneratedCodeImports" in w1 or "createPersistentCodeCache" in w1,
  "indexChanged": index_changed,
  "indexChangedAgain": index_changed_again,
  "normalizes": 'raw?.type === "worker_extension" && raw.provider === "code-arena"' in i1,
  "routesCache": 'case "code_cache_put":' in i1,
  "legacyRejected": legacy_rejected,
}))
`);
  const result = JSON.parse(out.trim());
  assert.equal(result.workerChanged, false);
  assert.equal(result.workerHasDirectArenaPatch, false);
  assert.equal(result.indexChanged, false);
  assert.equal(result.indexChangedAgain, false);
  assert.equal(result.normalizes, false);
  assert.equal(result.routesCache, false);
  assert.equal(result.legacyRejected, true);
});

test("generic Worker runtime compatibility setup retains display hooks and narrows old termination messages", () => {
  const out = runPython(`
import importlib.util, json, tempfile
from pathlib import Path
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp)
    (source / "dylink_process.ts").write_text("workerImportHostFunctions?: unknown;\\n")
    (source / "worker.ts").write_text('''    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {\\n        userPoll:\\n          poll2 && poll_thread ? { checkpoint, threadPointer: poll_thread.global } : undefined,\\n''')
    m.ensure_dylink_extra_host_functions(source)
    (source / "index.ts").write_text('unknown machine termination reason: \${message.reason}')
    m.patch_termination_reason_compatibility(source)
    print(json.dumps({
      "displayProvider": "let getDisplayForGpu: (() => unknown) | undefined;" in (source / "worker.ts").read_text(),
      "hostFunctionMap": "extraHostFunctions.size > 0" in (source / "worker.ts").read_text(),
      "reasonNarrowed": "message.reason" not in (source / "index.ts").read_text(),
    }))
`);
  const result = JSON.parse(out.trim());
  assert.equal(result.displayProvider, true);
  assert.equal(result.hostFunctionMap, true);
  assert.equal(result.reasonNarrowed, true);
});

test("private browser runner opts into the staged public Worker provider", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(html, /workerImportProviders:\s*\[\s*\{\s*id:\s*"code-arena"/);
  assert.match(html, /private-code-arena\/WorkerImportProvider\.js/);
  assert.match(html, /onWorkerMessage\(provider, message\)/);
  assert.match(html, /privateCodeCacheHost\.handleCodeCacheHostMessage\(message, \{ round \}\)/);
  assert.match(html, /private-code-arena\/CodeCacheHost\.js/);
  assert.match(html, /globalThis\.__fexCodeCacheSink = \(message, roundNum\)/);
});

test("private Node entry wires the provider and isolates compiled modules by machine", async () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "node-code-arena-"));
  try {
    const arena = path.join(tmp, "private-code-arena");
    fs.mkdirSync(arena);
    fs.writeFileSync(path.join(tmp, "package.json"), '{"type":"module"}');
    fs.writeFileSync(path.join(tmp, "index.js"), `
      export function bootMachine(options) {
        const { promise: closed, resolve: close } = Promise.withResolvers();
        return { options, closed, close };
      }
      export const device = 12;
    `);
    const source = path.join(REPO_ROOT, "runtime/code-arena");
    const entry = path.join(tmp, "node-code-arena.js");
    fs.copyFileSync(path.join(source, "NodeKernel.mjs"), entry);
    fs.copyFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), path.join(arena, "CodeCacheHost.js"));
    const kernel = await import(pathToFileURL(entry));
    assert.equal(kernel.device, 12);
    const events = [];
    const options = {
      workerImportProviders: [{ id: "other", module: "file:///other.js" }],
      onWorkerMessage(id, msg) { events.push([id, msg]); },
    };
    const a = await kernel.bootMachine(options);
    const b = await kernel.bootMachine(options);
    const provider = { id: "code-arena", module: pathToFileURL(path.join(arena, "WorkerImportProvider.js")).href };
    assert.deepEqual(a.options.workerImportProviders, [...options.workerImportProviders, provider]);
    a.options.onWorkerMessage("other", "hello");
    const module = new WebAssembly.Module(Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0));
    a.options.onWorkerMessage(provider.id, { type: "code_cache_module_share", hash: "k", module });
    function request(machine) {
      const replies = [];
      machine.options.onWorkerMessage(provider.id, {
        type: "code_cache_hydrate_req", supportsPacked: true, supportsCompiledModules: true,
        port: { postMessage(reply) { replies.push(reply); } },
      });
      return replies;
    }
    assert.deepEqual(request(a), [{ rows: null, compiledModules: [["k", module]] }]);
    assert.deepEqual(request(b), [{ rows: null }]);
    assert.deepEqual(events, [["other", "hello"]]);
    a.close();
    b.close();
    await Promise.all([a.closed, b.closed]);
    assert.deepEqual(request(a), []);
    const explicit = { workerImportProviders: [provider] };
    const c = await kernel.bootMachine(explicit);
    assert.equal(c.options, explicit);
    c.close();
    await c.closed;
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("private CodeCacheHost routes provider cache messages, transferred ports, and round-scoped stats", async () => {
  const source = runPython(
    "import importlib.util\n" +
    "spec = importlib.util.spec_from_file_location('b', " + JSON.stringify(BUILD_SCRIPT) + ")\n" +
    "m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n" +
    "print(m.code_cache_host_module_source())\n"
  );
  assert.equal(source.trim(), fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8").trim());
  const host = {
    __fexCodeCacheHostCompiledModules: new Map(),
  };
  const stats = [];
  let indexedDBReads = 0;
  Object.defineProperty(host, "indexedDB", {
    get() {
      indexedDBReads++;
      throw new DOMException("IndexedDB is blocked for this origin", "SecurityError");
    },
  });
  host.__fexCodeCacheSink = (message, round) => stats.push({ message, round });
  const dispatch = createCodeCacheHostDispatcher(host, undefined, 2);
  assert.equal(await dispatch({ type: "unhandled" }), false);
  assert.equal(indexedDBReads, 0);
  const wasm = new WebAssembly.Module(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]));
  assert.equal(await dispatch({
    type: "code_cache_module_share",
    dbName: "adapter-test",
    hash: "wasm-hash",
    module: wasm,
  }), true);
  assert.equal(host.__fexCodeCacheHostCompiledModules.get("adapter-test").get("wasm-hash"), wasm);
  assert.equal(indexedDBReads, 0);

  let response;
  let closed = false;
  const transferredPort = {
    postMessage(message) { response = message; },
    close() { closed = true; },
  };
  assert.equal(await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "adapter-test",
    port: transferredPort,
  }), true);
  assert.deepEqual(response, { rows: null });
  assert.equal(closed, true);
  assert.equal(indexedDBReads, 1);

  assert.equal(await dispatch({
    type: "code_cache_put",
    batch: { dbName: "adapter-test", ops: [] },
  }), true);
  assert.equal(indexedDBReads, 2);

  const statsMessage = { type: "code_cache_stats", stats: { compiled: 17 } };
  assert.equal(await dispatch(statsMessage), true);
  assert.deepEqual(stats, [{ message: statsMessage, round: 2 }]);
  assert.equal(indexedDBReads, 2);
  const modules = host.__fexCodeCacheHostCompiledModules.get("adapter-test");
  host.__fexCloseHostCodeCache();
  assert.equal(modules.size, 0);
  assert.equal(modules.__hits.size, 0);
  assert.equal(host.__fexCodeCacheHostCompiledModules.size, 0);
  assert.equal(indexedDBReads, 2);
});

test("patch_compiled_index_js growable SAB packing, compiledModules LRU sharing, and structured-clone fallback", async () => {
  // Minimal valid 8-byte Wasm module (\0asm + version 1)
  const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const wasmMod = new WebAssembly.Module(wasmBytes);

  const g = {
    SharedArrayBuffer,
    Uint8Array,
    DataView,
    WebAssembly,
    Map,
    Set,
    Promise,
    Array,
    Math,
    Number,
    String,
    Date,
    TextEncoder,
    setTimeout,
    clearTimeout,
    __fexCodeCacheHostMaxCompiledModules: 2,
    __fexCodeCacheHostHydratePromises: new Map([["db1", Promise.resolve([])]]),
    __fexCodeCacheHostHydrateStats: { requests: 0, sharedHits: 0, idbReads: 0, ttlEvictions: 0, packedRebuilds: 0 },
    __fexCodeCacheHostMirror: new Map([
      ["db1", { rows: new Map([["h1", { hash: "h1", abiKey: "abi", bytes: wasmBytes }]]), totalBytes: 8 }],
    ]),
  };

  const dispatch = createCodeCacheHostDispatcher(g, { open: () => ({}) });

  // 1. Share 3 modules -> bounded LRU of 2 keeps h2, h3
  dispatch({ type: "code_cache_module_share", dbName: "db1", hash: "h1", module: wasmMod });
  dispatch({ type: "code_cache_module_share", dbName: "db1", hash: "h2", module: wasmMod });
  dispatch({ type: "code_cache_module_share", dbName: "db1", hash: "h3", module: wasmMod });
  const modMap = g.__fexCodeCacheHostCompiledModules.get("db1");
  assert.deepEqual(Array.from(modMap.keys()), ["h2", "h3"]);

  // The production fallback cap is 32768. Fill past it to verify eviction at
  // the configured size, rather than only at the small test override above.
  delete g.__fexCodeCacheHostMaxCompiledModules;
  const actualCapEntries = Array.from({ length: 32769 }, (_, i) => ["cap-" + i, wasmMod]);
  await dispatch({
    type: "code_cache_module_share",
    dbName: "default-cap",
    modules: actualCapEntries,
  });
  const actualCapMap = g.__fexCodeCacheHostCompiledModules.get("default-cap");
  assert.equal(actualCapMap.size, 32768);
  assert.equal(actualCapMap.has("cap-0"), false);
  assert.equal(actualCapMap.has("cap-1"), true);
  assert.equal(actualCapMap.has("cap-32768"), true);
  assert.equal(actualCapMap.__hits.size, 32768);

  // 2. Hydrate request with supportsCompiledModules + structured-clone success
  const posted = [];
  g.__fexCodeCacheHostHydratePromises.set("db1", Promise.resolve([{ hash: "h1", abiKey: "abi", bytes: wasmBytes }]));
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db1",
    supportsPacked: true,
    supportsCompiledModules: true,
    port: { postMessage: (msg) => posted.push(msg) },
  });
  // Wait a microtask for hydratePromise.then
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(posted.length, 1);
  assert.ok(posted[0].sharedBuffer instanceof SharedArrayBuffer);
  assert.equal(posted[0].compiledModules.length, 2);
  assert.equal(g.__fexCodeCacheHostHydrateStats.compiledModuleShares, 1);

  // 3. Fast-path with structured-clone failure on compiledModules -> falls back cleanly to bytes-only
  const fallbackPosted = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db1",
    supportsPacked: true,
    supportsCompiledModules: true,
    port: {
      postMessage: (msg) => {
        if (msg.compiledModules) throw new Error("DataCloneError");
        fallbackPosted.push(msg);
      },
    },
  });
  assert.equal(fallbackPosted.length, 1);
  assert.equal(fallbackPosted[0].compiledModules, undefined);
  assert.ok(fallbackPosted[0].sharedBuffer instanceof SharedArrayBuffer);
  assert.equal(g.__fexCodeCacheHostHydrateStats.compiledModuleFallbacks, 1);
});

test("fex-browser-runner.html forwards gcStats in codeCacheStats snapshots", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(html, /msg\.stats\.gcStats\s*\?\s*\{\s*gcStats:\s*\{\s*\.\.\.msg\.stats\.gcStats\s*\}\s*\}\s*:\s*\{\}/);
});

test("fex-browser-runner.html #audio-status handles audio_open, audio_error, and audio_stats with intact prefix", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  const start = html.indexOf("if (audioPlayer) {");
  const end = html.indexOf("globalThis.__fexMultiWindowInfo");
  assert.ok(start > 0 && end > start, "expected audioPlayer block in fex-browser-runner.html");
  const block = html.slice(start, end);

  const audioStatus = { textContent: "" };
  let resumeCalls = 0;
  const audioPlayer = {
    enqueuePcm: () => {},
    setPaused: () => {},
    resume: () => { resumeCalls++; },
    closeStream: () => {},
    getStats: () => ({
      backend: "audioworklet",
      streams: 1,
      chunksReceived: 4,
      framesEnqueued: 1024,
      peakRms: 0.25,
    }),
  };
  const g = {};
  const listeners = new Map();
  const browserWindow = {
    addEventListener: (type, listener) => listeners.set(type, listener),
    removeEventListener: (type) => listeners.delete(type),
  };
  const resumeAudioOnGesture = (event) => {
    if (event.isTrusted) void audioPlayer.resume?.();
  };
  new Function("audioPlayer", "audioStatus", "globalThis", "window", "resumeAudioOnGesture", block)(
    audioPlayer,
    audioStatus,
    g,
    browserWindow,
    resumeAudioOnGesture,
  );
  assert.deepEqual(Array.from(listeners.keys()), ["pointerdown", "keydown"]);
  listeners.get("pointerdown")({ isTrusted: true });
  listeners.get("keydown")({ isTrusted: false });
  assert.equal(resumeCalls, 1);

  g.__fexAudioSink({ type: "audio_pcm", handle: 1, sampleRate: 48000, channels: 2, samples: new ArrayBuffer(16) });
  assert.equal(audioStatus.textContent, "audio=audioworklet streams=1 chunks=4 frames=1024 rms=0.250");

  g.__fexAudioSink({ type: "audio_open", handle: 1, stats: { streamOpenCalls: 2, streamOpenFailures: 0, lastOpenError: null } });
  assert.equal(audioStatus.textContent, "audio=audioworklet streams=1 chunks=4 frames=1024 rms=0.250 open=2/0");

  g.__fexAudioSink({ type: "audio_error", op: "stream_open", errno: -22, reason: "invalid_ring" });
  assert.equal(audioStatus.textContent, "audio=audioworklet streams=1 chunks=4 frames=1024 rms=0.250 open=2/1 err=invalid_ring");

  g.__fexAudioSink({ type: "audio_stats", stats: { streamOpenCalls: 3, streamOpenFailures: 1, lastOpenError: "invalid_ring" } });
  assert.equal(audioStatus.textContent, "audio=audioworklet streams=1 chunks=4 frames=1024 rms=0.250 open=3/1 err=invalid_ring");
  assert.deepEqual(g.__fexAudioStats(), {
    backend: "audioworklet",
    streams: 1,
    chunksReceived: 4,
    framesEnqueued: 1024,
    peakRms: 0.25,
    openCalls: 3,
    openFail: 1,
    lastOpenError: "invalid_ring",
  });
});

test("builder display present transfers full frames then replaces scratch and copies partial views", () => {
  const buildSource = fs.readFileSync(BUILD_SCRIPT, "utf8");
  assert.match(
    buildSource,
    /pixelBuffer instanceof ArrayBuffer[\s\S]*?ev\.pixels\.byteOffset === 0[\s\S]*?ev\.pixels\.byteLength === pixelBuffer\.byteLength[\s\S]*?ev\.pixels\.byteLength > 0[\s\S]*?buffer = pixelBuffer[\s\S]*?owned\.set\(ev\.pixels\)[\s\S]*?buffer = owned\.buffer/,
  );

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 });
  const sourceBuffers = [];
  const delivered = [];
  const display = createDisplayImports({
    memory,
    onPresent(ev) {
      // Mirror the generated worker bridge and real MessagePort transfer.
      const pixelBuffer = ev.pixels.buffer;
      let buffer;
      if (
        pixelBuffer instanceof ArrayBuffer &&
        ev.pixels.byteOffset === 0 &&
        ev.pixels.byteLength === pixelBuffer.byteLength &&
        ev.pixels.byteLength > 0
      ) {
        buffer = pixelBuffer;
      } else {
        const owned = new Uint8Array(ev.pixels.byteLength);
        owned.set(ev.pixels);
        buffer = owned.buffer;
      }
      sourceBuffers.push(pixelBuffer);
      delivered.push(structuredClone({ pixels: buffer }, { transfer: [buffer] }));
    },
  });
  const api = display.imports.wasm_display;
  const handle = api.surface_create(4, 4, FexDispPixelFormat.ABGR8888, 0n, 16);
  assert.ok(handle > 0);
  const guestPixels = new Uint8Array(memory.buffer, 0, 4 * 4 * 4);
  guestPixels.fill(0x11);
  guestPixels.set([0x44, 0x55, 0x66, 0x77], (1 * 4 + 1) * 4);

  assert.equal(api.surface_present(handle, 1, 1, 1, 1, FexDispPresentFlags.NONE), 0);
  assert.equal(delivered[0].pixels.byteLength, 4, "partial subview transfers only its exact pixel length");
  assert.deepEqual(Array.from(new Uint8Array(delivered[0].pixels)), [0x44, 0x55, 0x66, 0x77]);
  assert.equal(sourceBuffers[0].byteLength, 4 * 4 * 4, "partial view leaves the reusable backing buffer attached");

  assert.equal(api.surface_present(handle, 0, 0, 4, 4, FexDispPresentFlags.FULL), 0);
  assert.equal(delivered[1].pixels.byteLength, 4 * 4 * 4);
  assert.equal(sourceBuffers[1], sourceBuffers[0]);
  assert.equal(sourceBuffers[1].byteLength, 0, "full-frame transfer detaches the reusable scratch buffer");

  assert.equal(api.surface_present(handle, 0, 0, 4, 4, FexDispPresentFlags.FULL), 0);
  assert.notEqual(sourceBuffers[2], sourceBuffers[1]);
  assert.equal(delivered[2].pixels.byteLength, 4 * 4 * 4);
  assert.equal(sourceBuffers[2].byteLength, 0);
});

test("patch_compiled_worker_js hydrateFromHost forwards compiledModules and rehydrate opts", async () => {
  const patchedWorker = runPython(`
import importlib.util
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
assert ch1
w2, _ = m.patch_compiled_worker_js(w1)
assert w2 == w1
print(w1)
`);

  // Extract the get_shared_code_cache block from patchedWorker
  const startIdx = patchedWorker.indexOf("let shared_code_cache;");
  const endIdx = patchedWorker.indexOf("// Eagerly start IndexedDB hydration");
  assert.ok(startIdx >= 0 && endIdx > startIdx);
  const block = patchedWorker.slice(startIdx, endIdx);

  let capturedOpts = null;
  const hydratedCalls = [];
  const mockCache = {
    hydrateCompiledModules: (mods) => hydratedCalls.push(mods),
  };
  let nextPort1 = null;
  const postedReqs = [];
  class MockMessageChannel {
    constructor() {
      this.port1 = { onmessage: null, close() {} };
      this.port2 = {};
      nextPort1 = this.port1;
    }
  }
  const fn = new Function(
    "createPersistentCodeCache",
    "postMessage",
    "MessageChannel",
    `${block}\nreturn get_shared_code_cache();`,
  );
  const cache = fn(
    (opts) => {
      capturedOpts = opts;
      return mockCache;
    },
    (msg) => postedReqs.push(msg),
    MockMessageChannel,
  );
  assert.equal(cache, mockCache);
  assert.equal(typeof capturedOpts.hydrateFromHost, "function");

  // 1. sharedBuffer + compiledModules (applied downstream by PersistentCodeCache.applyHostResult)
  const p1 = capturedOpts.hydrateFromHost({ rehydrate: true, hydratedEntries: 399 });
  assert.equal(postedReqs[0].supportsCompiledModules, true);
  assert.equal(postedReqs[0].rehydrate, true);
  assert.equal(postedReqs[0].knownCount, 399);
  nextPort1.onmessage({
    data: { sharedBuffer: "sab", count: 2, deltaRows: ["d"], compiledModules: [["h1", "m1"]] },
  });
  const r1 = await p1;
  assert.deepEqual(r1, {
    sharedBuffer: "sab",
    count: 2,
    deltaRows: ["d"],
    compiledModules: [["h1", "m1"]],
  });
  assert.equal(hydratedCalls.length, 0);

  // 2. rows + compiledModules (no sharedBuffer)
  const p2 = capturedOpts.hydrateFromHost();
  nextPort1.onmessage({
    data: { rows: [{ hash: "h2" }], compiledModules: [["h2", "m2"]] },
  });
  const r2 = await p2;
  assert.deepEqual(r2, { rows: [{ hash: "h2" }], compiledModules: [["h2", "m2"]] });
  assert.equal(hydratedCalls.length, 0);

  // 3. rows only (no compiledModules)
  const p3 = capturedOpts.hydrateFromHost();
  nextPort1.onmessage({ data: { rows: [{ hash: "h3" }] } });
  const r3 = await p3;
  assert.deepEqual(r3, [{ hash: "h3" }]);
  assert.equal(hydratedCalls.length, 0);

  // 4. compiledModules only
  const p4 = capturedOpts.hydrateFromHost();
  nextPort1.onmessage({ data: { compiledModules: [["h4", "m4"]] } });
  const r4 = await p4;
  assert.deepEqual(r4, { compiledModules: [["h4", "m4"]] });
  assert.equal(hydratedCalls.length, 0);
});

test("patch_compiled_worker_js onModuleCompiled batches code_cache_module_share, deduplicates, and catches clone errors", async () => {
  const patchedWorker = runPython(`
import importlib.util
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
assert ch1
print(w1)
`);

  const startIdx = patchedWorker.indexOf("let shared_code_cache;");
  const endIdx = patchedWorker.indexOf("// Eagerly start IndexedDB hydration");
  assert.ok(startIdx >= 0 && endIdx > startIdx);
  const block = patchedWorker.slice(startIdx, endIdx);

  let capturedOpts = null;
  const posted = [];
  let shouldThrow = false;
  const fn = new Function(
    "createPersistentCodeCache",
    "postMessage",
    "MessageChannel",
    `${block}\nreturn { cache: get_shared_code_cache(), flush: flush_shared_compiled_modules };`,
  );
  const { flush } = fn(
    (opts) => {
      capturedOpts = opts;
      return {};
    },
    (msg) => {
      if (shouldThrow) throw new Error("DataCloneError");
      posted.push(msg);
    },
    class MockMessageChannel {
      constructor() {
        this.port1 = { onmessage: null, close() {} };
        this.port2 = {};
      }
    },
  );

  assert.equal(typeof capturedOpts.onModuleCompiled, "function");

  // 1. Valid compile -> queues and flushes via timer as batched code_cache_module_share
  capturedOpts.onModuleCompiled("hash-a", "mod-a");
  // 2. Duplicate hash -> deduplicated
  capturedOpts.onModuleCompiled("hash-a", "mod-a");
  // 3. Invalid inputs -> ignored
  capturedOpts.onModuleCompiled("", "mod-b");
  capturedOpts.onModuleCompiled("hash-b", null);
  await new Promise((r) => setTimeout(r, 45));
  assert.equal(posted.length, 1);
  assert.deepEqual(posted[0], {
    type: "code_cache_module_share",
    dbName: "wafex-code-cache",
    modules: [["hash-a", "mod-a"]],
  });

  // 4. 64th item triggers immediate batch flush without waiting for timer
  for (let i = 0; i < 64; i++) {
    capturedOpts.onModuleCompiled(`batch-${i}`, `mod-${i}`);
  }
  assert.equal(posted.length, 2);
  assert.equal(posted[1].modules.length, 64);

  // 5. postMessage throws DataCloneError -> swallowed cleanly on flush
  shouldThrow = true;
  assert.doesNotThrow(() => {
    capturedOpts.onModuleCompiled("hash-c", "mod-c");
    flush();
  });
});

test("end-to-end 2-worker host round-trip shares WebAssembly.Module via code_cache_module_share -> code_cache_hydrate_req", async () => {
  const { workerPatched } = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
'''
w_p, ch_w = m.patch_compiled_worker_js(w_stub)
assert ch_w
print(json.dumps({"workerPatched": w_p}))
`),
  );

  // Build the host dispatcher from the private runtime source module.
  const hostGlobals = {
    indexedDB: {
      open: () => {
        const req = { result: null, error: null, onupgradeneeded: null, onsuccess: null, onerror: null };
        queueMicrotask(() => {
          const store = {
            getAll: () => {
              const gReq = { result: [], onsuccess: null, onerror: null };
              queueMicrotask(() => gReq.onsuccess?.());
              return gReq;
            },
            put: () => {},
            delete: () => {},
          };
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction: () => ({
              objectStore: () => store,
              oncomplete: null,
              onerror: null,
              onabort: null,
              set oncomplete_hook(v) {},
            }),
            close: () => {},
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  };
  const dispatchHost = createCodeCacheHostDispatcher(hostGlobals, hostGlobals.indexedDB);

  // Helper to instantiate a worker's PersistentCodeCache using patched worker.js logic
  const wStart = workerPatched.indexOf("let shared_code_cache;");
  const wEnd = workerPatched.indexOf("// Eagerly start IndexedDB hydration");
  const wBlock = workerPatched.slice(wStart, wEnd);

  function spawnWorkerCache() {
    class LocalChannel {
      constructor() {
        this.port1 = { onmessage: null, close() {} };
        this.port2 = {
          postMessage: (msg) => {
            queueMicrotask(() => this.port1.onmessage?.({ data: msg }));
          },
        };
      }
    }
    let lastOpts = null;
    const seenHashes = [];
    const postToHost = (msg) => {
      if (msg?.type === "code_cache_put" && Array.isArray(msg.batch?.ops)) {
        for (const op of msg.batch.ops) {
          if (op?.hash) seenHashes.push(op.hash);
        }
      }
      void dispatchHost(msg);
    };
    const fn = new Function(
      "createPersistentCodeCache",
      "postMessage",
      "MessageChannel",
      `${wBlock}\nreturn get_shared_code_cache();`,
    );
    const cache = fn(
      (opts) => {
        lastOpts = opts;
        return createPersistentCodeCache(opts);
      },
      postToHost,
      LocalChannel,
    );
    return { cache, getOpts: () => lastOpts, seenHashes };
  }

  const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const w1 = spawnWorkerCache();
  const cache1 = w1.cache;
  await cache1.ready;
  const mod1 = await cache1.getOrCompile(wasmBytes);
  assert.ok(mod1 instanceof WebAssembly.Module);
  await cache1.flush();

  // Wait for async host code_cache_put / batched 32ms code_cache_module_share handling
  await new Promise((r) => setTimeout(r, 50));
  if (!hostGlobals.__fexCodeCacheHostCompiledModules?.get("wafex-code-cache")?.size) {
    assert.ok(w1.seenHashes.length >= 1);
    w1.getOpts().onModuleCompiled(w1.seenHashes[0], mod1);
    await new Promise((r) => setTimeout(r, 50));
  }

  // Worker 2 hydrates from host and receives the compiled WebAssembly.Module
  const w2 = spawnWorkerCache();
  const cache2 = w2.cache;
  await cache2.ready;
  const mod2 = await cache2.getOrCompile(wasmBytes);
  assert.ok(mod2 instanceof WebAssembly.Module);
  const stats2 = cache2.getStats();
  assert.equal(stats2.hits, 1);
  assert.equal(stats2.lazyMaterializations, 0);
  assert.ok(hostGlobals.__fexCodeCacheHostHydrateStats.compiledModuleShares >= 1);

  await cache1.close();
  await cache2.close();
  hostGlobals.__fexCloseHostCodeCache?.();
});

test("patch_compiled_index_js background precompiles top-N IDB rows and aborts cleanly on __fexCloseHostCodeCache", async () => {


  const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const seedRows = [
    { hash: "h-old", abiKey: "abi1", bytes: wasmBytes },
    { hash: "h-mid", abiKey: "abi1", bytes: wasmBytes },
    { hash: "h-new", abiKey: "abi1", bytes: wasmBytes },
  ];

  const hostGlobals = {
    __fexCodeCacheHostPrecompileMax: 2,
    indexedDB: {
      open: () => {
        const req = { result: null, onsuccess: null };
        queueMicrotask(() => {
          const store = {
            getAll: () => {
              const g = { result: seedRows, onsuccess: null };
              queueMicrotask(() => g.onsuccess?.());
              return g;
            },
            put: () => {},
            delete: () => {},
          };
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction: () => ({ objectStore: () => store }),
            close: () => {},
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  };

  const dispatchHost = createCodeCacheHostDispatcher(hostGlobals, hostGlobals.indexedDB);

  // 1. Trigger hydration -> background precompile compiles top 2 entries ("h-mid", "h-new")
  const posted1 = [];
  await dispatchHost({
    type: "code_cache_hydrate_req",
    dbName: "pre-db",
    supportsPacked: true,
    supportsCompiledModules: true,
    port: { postMessage: (msg) => posted1.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 40));

  const modMap = hostGlobals.__fexCodeCacheHostCompiledModules?.get("pre-db");
  assert.ok(modMap instanceof Map);
  assert.equal(modMap.size, 2);
  assert.equal(modMap.has("abi1:h-old"), false);
  assert.ok(modMap.get("abi1:h-mid") instanceof WebAssembly.Module);
  assert.ok(modMap.get("abi1:h-new") instanceof WebAssembly.Module);
  assert.equal(hostGlobals.__fexCodeCacheHostHydrateStats.precompiledModules, 2);
  assert.equal(typeof hostGlobals.__fexCodeCacheHostHydrateStats.precompileMs, "number");
  assert.ok(hostGlobals.__fexCodeCacheHostHydrateStats.precompileMs >= 0);

  // 2. Subsequent hydrate_req gets compiledModules with compiledModuleShares >= 1
  const posted2 = [];
  await dispatchHost({
    type: "code_cache_hydrate_req",
    dbName: "pre-db",
    supportsPacked: true,
    supportsCompiledModules: true,
    port: { postMessage: (msg) => posted2.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(posted2.length, 1);
  assert.equal(posted2[0].compiledModules.length, 2);
  assert.ok(hostGlobals.__fexCodeCacheHostHydrateStats.compiledModuleShares >= 1);

  // 3. Closing host cache mid-precompile aborts cleanly without populating modMap
  const genBefore = hostGlobals.__fexCodeCacheHostPrecompileGen || 0;
  hostGlobals.__fexCloseHostCodeCache();
  assert.equal(hostGlobals.__fexCodeCacheHostPrecompileGen, genBefore + 1);
  assert.equal(hostGlobals.__fexCodeCacheHostCompiledModules.size, 0);
});

test("sync_runtime_dir copies SnapshotCodec.js (and SnapshotStore.js if present) into temp runtime dir", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "sync-runtime-snap-"));
  try {
    const runtimeDir = path.join(tmpDir, "rt");
    const kernelDist = path.join(runtimeDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const mirroredArena = path.join(runtimeDir, "runtime", "private-code-arena");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(mirroredArena, { recursive: true });

    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      `import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
`,
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'switch (message.type) {\n                        case "code_cache_stats": {\n                            break;\n                        }\n                    }\n',
    );

    const cpp = fs.readFileSync(path.join(REPO_ROOT, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
    const helpers = [...new Set([...cpp.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
    fs.writeFileSync(
      path.join(runtimeDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "0".repeat(40), helpers }),
    );

    execFileSync("python3", [BUILD_SCRIPT, "--sync-runtime-dir", runtimeDir], { stdio: "pipe" });

    assert.equal(fs.existsSync(path.join(arenaDir, "SnapshotCodec.js")), true);
    assert.equal(fs.existsSync(path.join(mirroredArena, "SnapshotCodec.js")), true);
    for (const modName of ["SnapshotCodec", "SnapshotStore", "SnapshotManager"]) {
      const mjsExists = fs.existsSync(path.join(REPO_ROOT, `Source/Interface/Utils/${modName}.mjs`));
      assert.equal(mjsExists, true, `${modName}.mjs should exist`);
      const outPath = path.join(arenaDir, `${modName}.js`);
      assert.equal(fs.existsSync(outPath), true, `${modName}.js should be synced`);
      assert.equal(fs.existsSync(path.join(mirroredArena, `${modName}.js`)), true);
      execFileSync(process.execPath, ["--check", outPath], { stdio: "pipe" });
    }
    const syncedMgr = fs.readFileSync(path.join(arenaDir, "SnapshotManager.js"), "utf8");
    assert.match(syncedMgr, /"\.\/SnapshotCodec\.js"/);
    assert.match(syncedMgr, /"\.\/SnapshotStore\.js"/);
    assert.doesNotMatch(syncedMgr, /"\.\/Snapshot(?:Codec|Store)\.mjs"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("--check-sync verifies private-display/audio/gpu byte-for-byte and runs node --check read-only", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "check-sync-runtime-"));
  try {
    const runtimeDir = path.join(tmpDir, "rt");
    const kernelDist = path.join(runtimeDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    fs.mkdirSync(arenaDir, { recursive: true });
    for (const sub of ["private-display", "private-audio", "private-gpu"]) {
      fs.mkdirSync(path.join(kernelDist, sub), { recursive: true });
      fs.mkdirSync(path.join(runtimeDir, "runtime", sub), { recursive: true });
    }
    fs.mkdirSync(path.join(runtimeDir, "runtime", "private-code-arena"), { recursive: true });

    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      `import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
`,
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'switch (message.type) {\n                        case "code_cache_stats": {\n                            break;\n                        }\n                    }\n',
    );
    const cpp = fs.readFileSync(path.join(REPO_ROOT, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
    const helpers = [...new Set([...cpp.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
    fs.writeFileSync(
      path.join(runtimeDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "0".repeat(40), helpers }),
    );

    execFileSync("python3", [BUILD_SCRIPT, "--sync-runtime-dir", runtimeDir], { stdio: "pipe" });

    // 1. Clean synced runtime passes --check-sync
    const okOut = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--check-sync", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(okOut.ok, true);
    assert.deepEqual(okOut.mismatches, []);
    assert.deepEqual(okOut.syntaxErrors, []);
    assert.ok(okOut.checkedFiles > 0);
    assert.ok(okOut.jsSyntaxChecked > 0);

    // An older embedded responder is valid JavaScript but drops Node hydration requests.
    const indexPath = path.join(kernelDist, "index.js");
    const current = fs.readFileSync(indexPath, "utf8");
    const old = 'switch(message.type) { case "code_cache_hydrate_req": break; }';
    fs.writeFileSync(indexPath, old);
    assert.throws(
      () => execFileSync("python3", [BUILD_SCRIPT, "--check-sync", runtimeDir], { stdio: "pipe" }),
      error => JSON.parse(error.stdout).mismatches.some(m => m.reason === "stale-cache-dispatch"),
    );
    assert.equal(fs.readFileSync(indexPath, "utf8"), old);
    fs.writeFileSync(indexPath, current);

    // 2. Content mismatch in private-display fails --check-sync without modifying file
    const dispPath = path.join(kernelDist, "private-display", "DisplayImports.js");
    const origDisp = fs.readFileSync(dispPath, "utf8");
    const staleDisp = `${origDisp}\n// stale-edit\n`;
    fs.writeFileSync(dispPath, staleDisp);
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--check-sync", runtimeDir], { stdio: "pipe" });
    });
    assert.equal(fs.readFileSync(dispPath, "utf8"), staleDisp);
    fs.writeFileSync(dispPath, origDisp);

    // 3. Syntax error in private-code-arena/*.js fails --check-sync
    const brokenPath = path.join(arenaDir, "broken.js");
    fs.writeFileSync(brokenPath, "const x = (;");
    assert.throws(() => {
      execFileSync("python3", [BUILD_SCRIPT, "--check-sync", runtimeDir], { stdio: "pipe" });
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("patch_compiled_worker_js wires rate-limited onPublishError (first 10 per worker) idempotently", () => {
  const py = `
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
async function start() {
    let generatedCode;
    const generatedImports = () => {
        if (!generatedCode) {
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
        }
        return generatedCode.imports.wasm_code_arena;
    };
    const { module } = await init();
}
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
w2, ch2 = m.patch_compiled_worker_js(w1)
# Also test upgrading an earlier already-patched worker that has codeCache but no onPublishError
w_old = w_stub.replace("maxArenas: 4,", "maxArenas: 4,\\n                    codeCache: get_shared_code_cache(),")
w3, ch3 = m.patch_compiled_worker_js(w_old)
print(json.dumps({"ch1": ch1, "ch2": ch2, "ch3": ch3, "same12": w1 == w2, "hasOnPublishError": "onPublishError" in w1, "w3HasOnPublishError": "onPublishError" in w3, "w1": w1}))
`;
  const res = JSON.parse(execFileSync("python3", ["-c", py], { encoding: "utf8" }));
  assert.equal(res.ch1, true);
  assert.equal(res.ch3, true);
  assert.equal(res.same12, true);
  assert.equal(res.hasOnPublishError, true);
  assert.equal(res.w3HasOnPublishError, true);

  // Extract the onPublishError factory from patched worker.js and verify rate limit of 10.
  const match = res.w1.match(/onPublishError:\s*(\(\(\)\s*=>\s*\{[\s\S]*?\}\)\(\))/);
  assert.ok(match, "expected onPublishError IIFE in patched worker.js");
  const errors = [];
  const origConsoleError = console.error;
  console.error = (...args) => errors.push(args);
  try {
    const fn = new Function(`return (${match[1]});`)();
    for (let i = 0; i < 15; i++) {
      fn(new RangeError(`bad-${i}`), { id: 1, generation: i, size: 16n, count: 1 });
    }
  } finally {
    console.error = origConsoleError;
  }
  assert.equal(errors.length, 10);
  assert.equal(errors[0][0], "[fex-code-arena] publish failed:");
  assert.equal(errors[0][1], "RangeError");
  assert.equal(errors[0][2], "bad-0");
  assert.deepEqual(errors[9][3], { id: 1, generation: 9, size: 16n, count: 1 });
});

test("patch_compiled_index_js prioritizes IDB precompile candidates by hit count then byte size", async () => {


  const makeSizedWasm = (extraBytes) => {
    const base = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
    if (extraBytes <= 0) return base;
    const out = new Uint8Array(base.length + 2 + 2 + extraBytes);
    out.set(base, 0);
    out[base.length] = 0; // custom section
    out[base.length + 1] = 2 + extraBytes;
    out[base.length + 2] = 1;
    out[base.length + 3] = 0x78;
    return out;
  };

  // Seed in non-optimal IDB order: hottest/largest are NOT at the end of rows.
  const seedRows = [
    { hash: "hot-small", abiKey: "abi1", hits: 10, bytes: makeSizedWasm(2) },
    { hash: "hottest", abiKey: "abi1", hits: 50, bytes: makeSizedWasm(4) },
    { hash: "cold-large", abiKey: "abi1", hits: 0, bytes: makeSizedWasm(20) },
    { hash: "hot-large", abiKey: "abi1", hitCount: 10, bytes: makeSizedWasm(12) },
    { hash: "cold-small", abiKey: "abi1", hits: 0, bytes: makeSizedWasm(0) },
  ];

  const hostGlobals = {
    __fexCodeCacheHostPrecompileMax: 3,
    indexedDB: {
      open: () => {
        const req = { result: null, onsuccess: null };
        queueMicrotask(() => {
          const store = {
            getAll: () => {
              const g = { result: seedRows, onsuccess: null };
              queueMicrotask(() => g.onsuccess?.());
              return g;
            },
            put: () => {},
            delete: () => {},
          };
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction: () => ({ objectStore: () => store }),
            close: () => {},
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  };

  const dispatchHost = createCodeCacheHostDispatcher(hostGlobals, hostGlobals.indexedDB);

  await dispatchHost({
    type: "code_cache_hydrate_req",
    dbName: "rank-db",
    supportsPacked: true,
    supportsCompiledModules: true,
    port: { postMessage: () => {} },
  });
  await new Promise((r) => setTimeout(r, 40));

  const modMap = hostGlobals.__fexCodeCacheHostCompiledModules?.get("rank-db");
  assert.ok(modMap instanceof Map);
  assert.equal(modMap.size, 3);
  assert.equal(modMap.has("abi1:hottest"), true);
  assert.equal(modMap.has("abi1:hot-large"), true);
  assert.equal(modMap.has("abi1:hot-small"), true);
  assert.equal(modMap.has("abi1:cold-large"), false);
  assert.equal(modMap.has("abi1:cold-small"), false);

  // When cap=2, tie between hot-small (10 hits) and hot-large (10 hits) must pick hot-small first
  const compileOrder = [];
  const origCompile = WebAssembly.compile;
  WebAssembly.compile = async (bytes) => {
    compileOrder.push(bytes.byteLength);
    return origCompile(bytes);
  };
  try {
    const tieGlobals = {
      __fexCodeCacheHostPrecompileMax: 2,
      indexedDB: hostGlobals.indexedDB,
    };
    const dispatchTie = createCodeCacheHostDispatcher(tieGlobals, tieGlobals.indexedDB);
    await dispatchTie({
      type: "code_cache_hydrate_req",
      dbName: "rank-tie-db",
      supportsPacked: true,
      supportsCompiledModules: true,
      port: { postMessage: () => {} },
    });
    await new Promise((r) => setTimeout(r, 40));
    const tieMap = tieGlobals.__fexCodeCacheHostCompiledModules?.get("rank-tie-db");
    assert.ok(tieMap instanceof Map);
    assert.equal(tieMap.size, 2);
    assert.equal(tieMap.has("abi1:hottest"), true);
    assert.equal(tieMap.has("abi1:hot-small"), true);
    assert.equal(tieMap.has("abi1:hot-large"), false);
    assert.deepEqual(compileOrder, [seedRows[1].bytes.byteLength, seedRows[0].bytes.byteLength]);
  } finally {
    WebAssembly.compile = origCompile;
  }
});

test("patch_compiled_worker_js upgrades already-hoisted worker.js with supportsCompiledModules, compiledModules, and onModuleCompiled", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_hoisted = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
let shared_code_cache;
const get_shared_code_cache = () => {
    if (!shared_code_cache) {
        shared_code_cache = createPersistentCodeCache({
            dbName: "wafex-code-cache",
            maxEntries: 24576,
            maxTotalBytes: 192 * 1024 * 1024,
            hydrateFromHost: () => new Promise((resolve) => {
                let ch = null;
                let timer;
                const finish = (rows) => {};
                ch = new MessageChannel();
                timer = setTimeout(() => finish(null), 30000);
                ch.port1.onmessage = (ev) => {
                                const d = ev?.data;
                                finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows } : Array.isArray(d?.rows) ? d.rows : null);
                            };
                postMessage({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", port: ch.port2 }, [ch.port2]);
            }),
            onPersist: (batch) => {
                    try {
                        if (typeof postMessage === "function") {
                            postMessage({ type: "code_cache_put", batch }, transfer);
                        }
                    }
                    catch { }
                },
        });
    }
    return shared_code_cache;
};
const module_requests_code_cache = (mod) => true;
const await_shared_code_cache_ready = async (mod) => {
    const cache = get_shared_code_cache();
    await Promise.race([cache?.ready, new Promise((resolve) => setTimeout(resolve, 25000))]);
    shared_code_cache = undefined;
    cache.flushSync?.();
    emit_code_cache_stats(cache);
};
// deferred until wasm_code_arena: void get_shared_code_cache();
function emit_code_cache_stats(cache) {}
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                    codeCache: get_shared_code_cache(),
                });
'''
w1, ch1 = m.patch_compiled_worker_js(w_hoisted)
w2, ch2 = m.patch_compiled_worker_js(w1)
anchor = '                                if (d?.sharedBuffer) {'
legacy_install = '''                                if (compiledModules && typeof shared_code_cache?.hydrateCompiledModules === "function") {
                                    shared_code_cache.hydrateCompiledModules(compiledModules);
                                }
'''
assert anchor in w1 and 'shared_code_cache.hydrateCompiledModules(compiledModules)' not in w1
repaired, changed = m.patch_compiled_worker_js(w1.replace(anchor, legacy_install + anchor, 1))
assert changed and repaired == w1
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same12": w1 == w2,
    "hasSupportsCompiled": "supportsCompiledModules: true" in w1,
    "hasCompiledExtract": "const compiledModules = d?.compiledModules ?? null;" in w1,
    "hasOnModuleCompiled": "onModuleCompiled:" in w1,
    "hasModuleShare": "code_cache_module_share" in w1,
    "hasSharedSet": "const shared_compiled_modules = new Set();" in w1,
    "hasMaxEntries65536": "maxEntries: 65536," in w1,
    "hasMaxTotalBytes512": "maxTotalBytes: 512 * 1024 * 1024," in w1,
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same12, true);
  assert.equal(res.hasSupportsCompiled, true);
  assert.equal(res.hasCompiledExtract, true);
  assert.equal(res.hasOnModuleCompiled, true);
  assert.equal(res.hasModuleShare, true);
  assert.equal(res.hasSharedSet, true);
  assert.equal(res.hasMaxEntries65536, true);
  assert.equal(res.hasMaxTotalBytes512, true);
});

test("legacy cache switches migrate to the standalone host module and preserve delete thresholds", async () => {
  const upgraded = JSON.parse(runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
old = '''const message = raw;
switch (message.type) {
                        case "code_cache_put": {
                            globalThis.__fexCodeCacheHostDbs = new Map();
                        }
                        case "code_cache_stats": {
                            break;
                        }
                        case "worker_exit": { break; }
}'''
p1, ch1 = m.patch_compiled_index_js(old)
p2, ch2 = m.patch_compiled_index_js(p1)
print(json.dumps({"ch1":ch1, "ch2":ch2, "same":p1 == p2, "oldBodyRemoved":"__fexCodeCacheHostDbs" not in p1, "usesHost":"handleCodeCacheHostMessage(message);" in p1}))
`));
  assert.equal(upgraded.ch1, true);
  assert.equal(upgraded.ch2, false);
  assert.equal(upgraded.same, true);
  assert.equal(upgraded.oldBodyRemoved, true);
  assert.equal(upgraded.usesHost, true);

  const cacheHostSource = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.match(cacheHostSource, /rawDirtyThresh\s*:\s*16384/);
  assert.match(cacheHostSource, /Math\.floor\(rawMaxPre\) : 2048/);
  assert.match(cacheHostSource, /Math\.floor\(rawMaxMods\) : 32768/);
  assert.match(cacheHostSource, /deletedHashes\?\.size \|\| 0\) >= 8192/);
  assert.match(cacheHostSource, /packed\.count < 4096/);
  assert.match(cacheHostSource, /a\.len - b\.len/);

  // Verify < 4096 deletes do NOT set forceRebuild or trigger packedRebuilds.
  const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const seedRows = [
    { hash: "k-1", abiKey: "abi1", bytes: wasmBytes },
    { hash: "k-2", abiKey: "abi1", bytes: wasmBytes },
  ];
  const hostGlobals = {
    indexedDB: {
      open: () => {
        const req = { result: null, onsuccess: null };
        queueMicrotask(() => {
          const store = {
            getAll: () => {
              const g = { result: seedRows, onsuccess: null };
              queueMicrotask(() => g.onsuccess?.());
              return g;
            },
            put: () => {},
            delete: () => {},
          };
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction: () => ({ objectStore: () => store }),
            close: () => {},
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  };
  const dispatchHost = createCodeCacheHostDispatcher(hostGlobals, hostGlobals.indexedDB);

  await dispatchHost({
    type: "code_cache_hydrate_req",
    dbName: "del-db",
    supportsPacked: true,
    port: { postMessage: () => {} },
  });
  await new Promise((r) => setTimeout(r, 20));
  const rebuildsBefore = hostGlobals.__fexCodeCacheHostHydrateStats.packedRebuilds;
  const packedEntry = hostGlobals.__fexCodeCacheHostPacked.get("del-db");
  assert.equal(packedEntry.forceRebuild, false);

  await dispatchHost({
    type: "code_cache_put",
    batch: {
      dbName: "del-db",
      ops: Array.from({ length: 10 }, (_, i) => ({ op: "delete", hash: `k-${i + 1}` })),
    },
  });
  assert.equal(packedEntry.deletedHashes.size, 10);
  assert.equal(packedEntry.forceRebuild, false);

  await dispatchHost({
    type: "code_cache_hydrate_req",
    dbName: "del-db",
    supportsPacked: true,
    port: { postMessage: () => {} },
  });
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(hostGlobals.__fexCodeCacheHostHydrateStats.packedRebuilds, rebuildsBefore);
});

test("patch_compiled_worker_js upgrades audio bridge with onStreamOpen and onError idempotently", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_audio = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
let shared_code_cache;
const shared_compiled_modules = new Set();
const get_shared_code_cache = () => {
    if (!shared_code_cache) {
        shared_code_cache = createPersistentCodeCache({
            dbName: "wafex-code-cache",
            maxEntries: 24576,
            maxTotalBytes: 192 * 1024 * 1024,
            hydrateFromHost: () => new Promise((resolve) => {
                let ch = null;
                let timer;
                const finish = (rows) => {};
                ch = new MessageChannel();
                timer = setTimeout(() => finish(null), 30000);
                ch.port1.onmessage = (ev) => {
                    const d = ev?.data;
                    const compiledModules = d?.compiledModules ?? null;
                    finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows, compiledModules } : Array.isArray(d?.rows) ? d.rows : null);
                };
                postMessage({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);
            }),
            onPersist: (batch) => {
                try {
                    if (typeof postMessage === "function") {
                        postMessage({ type: "code_cache_put", batch }, transfer);
                    }
                } catch {}
            },
            onModuleCompiled: (hash, module) => {},
        });
    }
    return shared_code_cache;
};
const module_requests_code_cache = (mod) => true;
const await_shared_code_cache_ready = async (mod) => {
    const cache = get_shared_code_cache();
    await Promise.race([cache?.ready, new Promise((resolve) => setTimeout(resolve, 25000))]);
    shared_code_cache = undefined;
    cache.flushSync?.();
    emit_code_cache_stats(cache);
};
// deferred until wasm_code_arena: void get_shared_code_cache();
function emit_code_cache_stats(cache) {}
audioBridge = createAudioImports({
    memory: context.memory,
    onPcmChunk(chunk) {
        const owned = chunk.samples.slice();
        const buf = owned.buffer;
    },
    onStreamClose(ev) {
        postMessage({ type: "audio_close", handle: ev.handle });
    },
});
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                    codeCache: get_shared_code_cache(),
                });
'''
w1, ch1 = m.patch_compiled_worker_js(w_audio)
w2, ch2 = m.patch_compiled_worker_js(w1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same12": w1 == w2,
    "hasOnStreamOpen": "onStreamOpen(ev)" in w1,
    "hasAudioOpen": "audio_open" in w1,
    "hasOnError": "onError(ev)" in w1,
    "hasAudioError": "audio_error" in w1,
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same12, true);
  assert.equal(res.hasOnStreamOpen, true);
  assert.equal(res.hasAudioOpen, true);
  assert.equal(res.hasOnError, true);
  assert.equal(res.hasAudioError, true);
});

test("patch_compiled_worker_js and patch_compiled_index_js wire fex_audio_registry_sab idempotently", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("bpc", "scripts/build-private-code-arena-runtime.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

w_in = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
const endpoint = platform.worker_endpoint();
function start_with_shared_ack(init) {
    try {
        start(init);
        retire_active_dynamic_worker();
    }
    catch (error) {
        if (!init.shared_user_prepare || !init.user_copy_status) {
            retire_active_dynamic_worker();
            throw error;
        }
    }
}
const module_requests_code_cache = (mod) => true;
const await_shared_code_cache_ready = async (mod) => {
    const cache = get_shared_code_cache();
    await Promise.race([cache?.ready, new Promise((resolve) => setTimeout(resolve, 25000))]);
};
let audioBridge;
const ensureAudioBridge = () => {
    if (!audioBridge) {
        audioBridge = createAudioImports({
            memory: context.memory,
            onStreamClose(ev) { postMessage({ type: "audio_close", handle: ev.handle }); },
        });
    }
    return audioBridge;
};
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
listen_endpoint(endpoint, {
    message(raw) {
        const message = raw;
        start_with_shared_ack(message);
    }
});
'''
w1, wc1 = m.patch_compiled_worker_js(w_in)
w2, wc2 = m.patch_compiled_worker_js(w1)

i_in = '''    const workers = new Set();
                post_worker_init(workers, worker, copy_fault || memoryGrants
                    ? {
                        ...init,
                        ...(copy_fault ? { copy_fault } : {}),
                        ...(memoryGrants ? { dylink_memory_grants: memoryGrants } : {}),
                    }
                    : init, init.type === "forwarded_init" ? [init.port] : undefined);
                        case "audio_pcm":
                        case "audio_pause":
                        case "audio_close": {
                            const sink = globalThis.__fexAudioSink;
                            sink?.(message);
                            break;
                        }
                        case "worker_exit": {
                            break;
                        }
'''
i1, ic1 = m.patch_compiled_index_js(i_in)
i2, ic2 = m.patch_compiled_index_js(i1)

print(json.dumps({
    "wc1": wc1, "wc2": wc2, "wsame": w1 == w2,
    "wHasSab": "shared_audio_registry_sab" in w1 and "sharedRegistrySab: shared_audio_registry_sab" in w1,
    "ic1": ic1, "ic2": ic2, "isame": i1 == i2,
    "iHasSab": "fexAudioRegistrySab" in i1 and "fex_audio_registry_sab: fexAudioRegistrySab" in i1,
    "iHasAudioCases": 'case "audio_open":' in i1 and 'case "audio_error":' in i1 and 'case "audio_stats":' in i1,
}))
`),
  );
  assert.equal(res.wc1, true);
  assert.equal(res.wsame, true);
  assert.equal(res.wHasSab, true);
  assert.equal(res.ic1, true);
  assert.equal(res.isame, true);
  assert.equal(res.iHasSab, true);
  assert.equal(res.iHasAudioCases, true);
});

test("patch_compiled_index_js upgrades arbitrarily indented audio_close switch cases idempotently", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
stub = '''switch (message.type) {
            case "audio_close": {
                break;
            }
                        case "code_cache_stats": {
                            break;
                        }
                    }'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same12": i1 == i2,
    "hasAudioOpen": '            case "audio_open":' in i1,
    "hasAudioError": '            case "audio_error":' in i1,
    "hasAudioStats": '            case "audio_stats":' in i1,
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same12, true);
  assert.equal(res.hasAudioOpen, true);
  assert.equal(res.hasAudioError, true);
  assert.equal(res.hasAudioStats, true);
});

test("fex-browser-runner.html cleans up host code cache, presenter, compositor, and audio resources on machine.close() and between rounds", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  // runRound finally must close host code cache and drop machine/device refs even if round throws
  const runRoundStart = html.indexOf("async function runRound(");
  const runRoundEnd = html.indexOf("function setupDisplayBridge(");
  assert.ok(runRoundStart > 0 && runRoundEnd > runRoundStart, "expected runRound in fex-browser-runner.html");
  const runRoundBody = html.slice(runRoundStart, runRoundEnd);
  assert.match(runRoundBody, /devices\.length = 0;/);
  assert.match(runRoundBody, /machine = null;/);
  assert.match(runRoundBody, /globalThis\.__fexCloseHostCodeCache\?\.\(\);/);

  // setupDisplayBridge must define __fexCleanupRoundResources and wire it into __fexResetRoundFps + final cleanup
  assert.match(html, /globalThis\.__fexCleanupRoundResources = \(\{ final = false \} = \{\}\) => \{/);
  assert.match(html, /presenter\.destroy\?\.\(\);\s*\} catch \{\}\s*presenter = null;/);
  assert.match(html, /compositor\.destroy\?\.\(\);/);
  assert.match(html, /audioPlayer\.close\?\.\(\);/);
  assert.match(html, /globalThis\.__fexCleanupRoundResources\?\.\(\{ final: false \}\);/);
  assert.match(html, /globalThis\.__fexCleanupRoundResources\?\.\(\{ final: true \}\);/);
});

test("CodeCacheHost clears ranked precompile arrays and releases hydrated rows after respond", () => {
  const source = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.equal((source.match(/ranked\.length = 0;/g) || []).length, 2);
  assert.match(source, /baseRows = null;/);
  assert.match(source, /effectiveBase = null;/);
});

test("CodeCacheHost invalidates compacted hydration on clear", () => {
  const source = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.match(source, /host\.__fexCodeCacheHostHydratePromises\?\.delete\(dbName\)/);
});

test("CodeCacheHost closes databases before nudging GC on supported engines", (t) => {
  const events = [];
  const host = { __fexCodeCacheHostDbs: new Map([["db", { db: { close() { events.push("close"); } } }]]) };
  const supportsTransfer = typeof ArrayBuffer.prototype.transfer === "function";
  if (supportsTransfer) {
    t.mock.method(ArrayBuffer.prototype, "transfer", function (size) {
      events.push([this.byteLength, size]);
    });
  }
  createCodeCacheHostDispatcher(host)({ type: "code_cache_module_share", modules: [] });
  host.__fexCloseHostCodeCache();
  assert.equal(host.__fexCodeCacheHostDbs.size, 0);
  assert.deepEqual(events, supportsTransfer ? ["close", [64 * 1024 * 1024, 0]] : ["close"]);
});

test("fex-browser-runner.html forwards msg.stats (including hydrateDebug) in codeCacheStats snapshots", () => {
  const runnerHtml = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(runnerHtml, /code_cache_stats/);
  assert.match(runnerHtml, /\.\.\.msg\.stats/);
});

test("patch_compiled_worker_js emit_code_cache_stats forwards rehydrateAttempts and rehydrateHits idempotently", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
const retire_active_generated_code = () => {
    active_generated_code_retires.clear();
};
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
                    publish: (id, generation, bytes, size, count) => generatedImports().publish(id, generation, bytes, size, count),
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
w2, ch2 = m.patch_compiled_worker_js(w1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": w1 == w2,
    "hasAttempts": "rehydrateAttempts: st.rehydrateAttempts ?? 0," in w1,
    "hasHits": "rehydrateHits: st.rehydrateHits ?? 0," in w1,
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasAttempts, true);
  assert.equal(res.hasHits, true);
});

test("build-private-code-arena-runtime.py routes gpuTrace, gpu_error, and gpu_trace to __fexDisplaySink", () => {
  const script = fs.readFileSync(BUILD_SCRIPT, "utf8");
  assert.match(script, /gpuWorkerUrl\.searchParams\.set\("gpuTrace", "1"\)/);
  assert.match(script, /gpuServiceWorker\.postMessage\(\{ type: "init", gpuTrace: gpuTraceEnabled \}\)/);
  assert.match(script, /message\.type === "gpu_error" \|\|\s*message\.type === "gpu_trace"/);
  assert.match(script, /case "gpu_error":\s*case "gpu_trace":/);
});

test("patch_compiled_index_js idempotently upgrades gpuServiceWorker gpuTrace and gpu_error/gpu_trace routing", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
stub = '''    let gpuServiceWorker = null;
    if (typeof Worker === "function") {
        gpuServiceWorker = new Worker(new URL("./private-gpu/GpuServiceWorker.js", import.meta.url), {
            type: "module",
            name: "fex-gpu-service",
        });
        gpuServiceWorker.onmessage = ({ data: message }) => {
            if (!message || typeof message !== "object")
                return;
            if (message.type === "wgsl_cache_put") {
                void mainWgslCache.set(message.hash, message.wgsl);
            }
            else if (message.type === "gpu_backend_info" || message.type === "gpu_frame_bitmap") {
                const sink = globalThis.__fexDisplaySink;
                sink?.(message);
            }
        };
    }
                        case "gpu_backend_info":
                        case "gpu_frame_bitmap": {
                            const sink = globalThis.__fexDisplaySink;
                            sink?.(message);
                            break;
                        }
                        case "worker_exit": {
                            break;
                        }
'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": i1 == i2,
    "hasGpuTraceParam": 'gpuWorkerUrl.searchParams.set("gpuTrace", "1")' in i1,
    "hasInitMsg": 'gpuServiceWorker.postMessage({ type: "init", gpuTrace: gpuTraceEnabled })' in i1,
    "hasOnmessageTrace": 'message.type === "gpu_error" || message.type === "gpu_trace"' in i1,
    "hasSwitchError": 'case "gpu_error":' in i1,
    "hasSwitchTrace": 'case "gpu_trace": {' in i1,
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasGpuTraceParam, true);
  assert.equal(res.hasInitMsg, true);
  assert.equal(res.hasOnmessageTrace, true);
  assert.equal(res.hasSwitchError, true);
  assert.equal(res.hasSwitchTrace, true);
});

test("build-private-code-arena-runtime.py wires wasm_gpu.buffer_readback in source and patch_compiled_worker_js", () => {
  const script = fs.readFileSync(BUILD_SCRIPT, "utf8");
  assert.match(script, /GPU_IMPORTS = \("context_create", "context_destroy", "submit", "buffer_readback"\)/);
  assert.match(script, /GPU_NAMESPACES = \(GPU_NAMESPACE,\)/);
  assert.match(script, /\["\{ns\}", "buffer_readback", \[i, i, w, w, i\], i\]/);
  assert.match(script, /op: "buffer_readback"/);

  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
const retire_active_generated_code = () => {
    active_generated_code_retires.clear();
};
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
                    publish: (id, generation, bytes, size, count) => generatedImports().publish(id, generation, bytes, size, count),
let gpuRpcImports;
gpuRpcImports = {
    context_create: (d, r, rb, s, sb) => callGpuRpc({ op: "context_create", d, r, rb, s, sb }),
    context_destroy: (ctxHandle) => callGpuRpc({ op: "context_destroy", ctxHandle }),
    submit: (ctxHandle, writeOffset, flags) => callGpuRpc({ op: "submit", ctxHandle, writeOffset, flags }),
};
extraHostFunctions.set("wasm_gpu", new Map([
    ["context_create", (d, r, rb, s, sb) => gpuImports().context_create(d, r, rb, s, sb)],
    ["context_destroy", (ctxHandle) => gpuImports().context_destroy(ctxHandle)],
    ["submit", (ctxHandle, writeOffset, flags) => gpuImports().submit(ctxHandle, writeOffset, flags)],
]));
created = new WebAssembly.Instance(context.module, {
    wasm_gpu: {
        context_create: (d, r, rb, s, sb) => gpuImports().context_create(d, r, rb, s, sb),
        context_destroy: (ctxHandle) => gpuImports().context_destroy(ctxHandle),
        submit: (ctxHandle, writeOffset, flags) => gpuImports().submit(ctxHandle, writeOffset, flags),
    },
});
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
w2, ch2 = m.patch_compiled_worker_js(w1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": w1 == w2,
    "rpcCount": w1.count('op: "buffer_readback"'),
    "hostFnCount": w1.count('"buffer_readback"'),
    "instanceCount": w1.count('gpuImports().buffer_readback('),
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.rpcCount, 1);
  assert.equal(res.hostFnCount, 2);
  assert.equal(res.instanceCount, 2);
});

test("CodeCacheHost rebuilds packed SAB from existing packed state and mirror rows", () => {
  const source = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.match(source, /hasRows \|\| packed\?\.sharedBuffer/);
  assert.match(source, /mergedMap\.set\(mh, mr\)/);
});

test("patch_compiled_worker_js injects (info) and rehydrate/knownCount into supportsCompiledModules worker.js idempotently", () => {
  const res = JSON.parse(
    runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
import { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";
const active_generated_code_retires = new Set();
let shared_code_cache;
const shared_compiled_modules = new Set();
const get_shared_code_cache = () => {
    if (!shared_code_cache) {
        try {
            shared_code_cache = createPersistentCodeCache({
                dbName: "wafex-code-cache",
                maxEntries: 24576,
                maxTotalBytes: 192 * 1024 * 1024,
                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? () => new Promise((resolve) => {
                        let ch = null;
                        let timer;
                        let settled = false;
                        const finish = (rows) => { resolve(rows); };
                        try {
                            ch = new MessageChannel();
                            timer = setTimeout(() => finish(null), 30000);
                            ch.port1.onmessage = (ev) => {
                                const d = ev?.data;
                                const compiledModules = d?.compiledModules ?? null;
                                finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer } : null);
                            };
                            postMessage({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);
                        } catch { finish(null); }
                    })
                    : null,
                onPersist: (batch) => { postMessage({ type: "code_cache_put", batch }, []); },
                onModuleCompiled: (hash, module) => { },
            });
        } catch { return null; }
    }
    return shared_code_cache;
};
// deferred until wasm_code_arena: void get_shared_code_cache();
const module_requests_code_cache = (mod) => false;
const await_shared_code_cache_ready = async (mod) => { setTimeout(resolve, 25000); };
let code_cache_rehydrated_once = false;
const maybe_rehydrate_shared_code_cache = (cache) => {
    const hd = cache.getStats?.()?.hydrateDebug;
    if (!hd || (hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024 && (hd.modCount || 0) >= 1024))
        return;
    postMessage({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);
};
let code_cache_publish_count = 0;
let code_cache_total_publish_ms = 0;
const emit_code_cache_stats = (cache) => {
    const st = cache.getStats();
    const stats = { ...st, totalInstantiateMs: st.totalInstantiateMs ?? 0, rehydrateAttempts: st.rehydrateAttempts ?? 0, rehydrateHits: st.rehydrateHits ?? 0 };
    postMessage({ type: "code_cache_stats", stats });
};
const retire_active_generated_code = () => { active_generated_code_retires.clear(); };
function start_with_shared_ack(init) {
    try { start(init); retire_active_generated_code(); } finally { }
}
generatedCode = createGeneratedCodeImports({
    memory: context.memory,
    helpers,
    codeCache: get_shared_code_cache(),
});
'''
w1, ch1 = m.patch_compiled_worker_js(w_stub)
w2, ch2 = m.patch_compiled_worker_js(w1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": w1 == w2,
    "hasInfoSig": "? (info) => new Promise((resolve) => {" in w1,
    "rehydrateCount": w1.count("rehydrate: Boolean(info?.rehydrate)"),
    "knownCountCount": w1.count("knownCount: Number.isFinite(info?.hydratedEntries) ? info.hydratedEntries : 0"),
}))
`),
  );
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasInfoSig, true);
  assert.equal(res.rehydrateCount, 1);
  assert.equal(res.knownCountCount, 1);
});

test("--patch-runtime-dir patches index.js + worker.js, copies PersistentCodeCache.js + private-gpu/*.js, runs node --check, and is idempotent", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "patch-runtime-dir-"));
  try {
    const runtimeDir = path.join(tmpDir, "rt");
    const kernelDist = path.join(runtimeDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const gpuDir = path.join(kernelDist, "private-gpu");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(gpuDir, { recursive: true });

    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      `import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
`,
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'switch (message.type) {\n                        case "code_cache_stats": {\n                            break;\n                        }\n                    }\n',
    );

    const runtimeSub = path.join(runtimeDir, "runtime");
    fs.mkdirSync(runtimeSub, { recursive: true });
    fs.writeFileSync(path.join(runtimeSub, "fex-browser-runner.html"), "<html>stale 24576</html>", "utf8");
    fs.writeFileSync(
      path.join(runtimeDir, "private-code-arena-build.json"),
      JSON.stringify({ codeCacheMaxEntries: 24576, codeCacheMaxTotalBytes: 192 * 1024 * 1024 }, null, 2) + "\n",
      "utf8",
    );

    const first = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(first.ok, true);
    assert.equal(first.indexPatched, true);
    assert.equal(first.workerPatched, true);
    assert.equal(first.runnerSynced, true);
    assert.equal(first.manifestUpdated, true);
    assert.ok(first.copiedFiles.includes(path.join(arenaDir, "PersistentCodeCache.js")));
    assert.ok(first.copiedFiles.includes(path.join(gpuDir, "GpuImports.js")));
    assert.ok(first.copiedFiles.includes(path.join(runtimeSub, "fex-browser-runner.html")));
    assert.ok(first.checkedFiles >= 9);
    const runnerAfter = fs.readFileSync(path.join(runtimeSub, "fex-browser-runner.html"), "utf8");
    assert.match(runnerAfter, /maxEntries:\s*65536/);
    assert.match(runnerAfter, /maxTotalBytes:\s*512 \* 1024 \* 1024/);
    const manifestAfter = JSON.parse(fs.readFileSync(path.join(runtimeDir, "private-code-arena-build.json"), "utf8"));
    assert.equal(manifestAfter.codeCacheMaxEntries, 65536);
    assert.equal(manifestAfter.codeCacheMaxTotalBytes, 512 * 1024 * 1024);

    const second = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(second.ok, true);
    assert.equal(second.indexPatched, false);
    assert.equal(second.workerPatched, false);
    assert.equal(second.runnerSynced, false);
    assert.equal(second.manifestUpdated, false);
    assert.deepEqual(second.copiedFiles, []);
    assert.equal(second.checkedFiles, first.checkedFiles);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("--patch-runtime-dir upgrades stale 40960 / 320 MiB worker.js, index.js, runner, and manifest to 65536 / 512 MiB idempotently", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "patch-runtime-40k-"));
  try {
    const runtimeDir = path.join(tmpDir, "rt");
    const kernelDist = path.join(runtimeDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const gpuDir = path.join(kernelDist, "private-gpu");
    const runtimeSub = path.join(runtimeDir, "runtime");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(gpuDir, { recursive: true });
    fs.mkdirSync(runtimeSub, { recursive: true });

    const { workerStale, indexStale } = JSON.parse(
      runPython(`
import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(BUILD_SCRIPT)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
w_cur, _ = m.patch_compiled_worker_js(
    'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";\\n'
    'const active_generated_code_retires = new Set();\\n'
    '                generatedCode = createGeneratedCodeImports({\\n'
    '                    memory: context.memory,\\n'
    '                    helpers,\\n'
    '                    maxSlots: 16384,\\n'
    '                    maxBytes: 128 * 1024 * 1024,\\n'
    '                    maxArenas: 4,\\n'
    '                });\\n'
)
i_stale = """const message = raw;
switch (message.type) {
                        case "code_cache_put": {
                            globalThis.__fexCodeCacheHostDbs = new Map();
                        }
                        case "code_cache_stats": {
                            break;
                        }
                        case "worker_exit": { break; }
}"""
print(json.dumps({
    "workerStale": w_cur.replace("maxEntries: 65536,", "maxEntries: 40960,").replace("maxTotalBytes: 512 * 1024 * 1024,", "maxTotalBytes: 320 * 1024 * 1024,"),
    "indexStale": i_stale,
}))
`),
    );

    fs.writeFileSync(path.join(kernelDist, "worker.js"), workerStale, "utf8");
    fs.writeFileSync(path.join(kernelDist, "index.js"), indexStale, "utf8");
    fs.writeFileSync(path.join(runtimeSub, "fex-browser-runner.html"), "<html>maxEntries: 40960, maxTotalBytes: 320 * 1024 * 1024</html>", "utf8");
    fs.writeFileSync(
      path.join(runtimeDir, "private-code-arena-build.json"),
      JSON.stringify({ codeCacheSynced: true, codeCacheDbName: "wafex-code-cache", codeCacheMaxEntries: 40960, codeCacheMaxTotalBytes: 320 * 1024 * 1024 }, null, 2) + "\n",
      "utf8",
    );

    const first = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(first.ok, true);
    assert.equal(first.indexPatched, true);
    assert.equal(first.workerPatched, true);
    assert.equal(first.runnerSynced, true);
    assert.equal(first.manifestUpdated, true);

    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /maxEntries:\s*65536/);
    assert.match(workerAfter, /maxTotalBytes:\s*512 \* 1024 \* 1024/);
    const manifestAfter = JSON.parse(fs.readFileSync(path.join(runtimeDir, "private-code-arena-build.json"), "utf8"));
    assert.equal(manifestAfter.codeCacheMaxEntries, 65536);
    assert.equal(manifestAfter.codeCacheMaxTotalBytes, 512 * 1024 * 1024);

    const second = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(second.ok, true);
    assert.equal(second.indexPatched, false);
    assert.equal(second.workerPatched, false);
    assert.equal(second.runnerSynced, false);
    assert.equal(second.manifestUpdated, false);
    assert.deepEqual(second.copiedFiles, []);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("patch_compiled_index_js handles >= 25000 entries cleanly with 1 packedRebuild and fast-path sharedHits", async () => {


  const g = {
    __fexCodeCacheHostHydratePromises: new Map(),
    __fexCodeCacheHostHydrateStats: { requests: 0, sharedHits: 0, idbReads: 0, ttlEvictions: 0, packedRebuilds: 0 },
    __fexCodeCacheHostMirror: new Map(),
    __fexCodeCacheHostPacked: new Map(),
  };

  const dispatch = createCodeCacheHostDispatcher(g, { open: () => ({}) });

  const sampleBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const rows = Array.from({ length: 26000 }, (_, i) => ({
    hash: `h-${i}`,
    abiKey: "abi",
    bytes: sampleBytes,
  }));
  g.__fexCodeCacheHostHydratePromises.set("db26k", Promise.resolve(rows));

  const posted1 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db26k",
    supportsPacked: true,
    port: { postMessage: (msg) => posted1.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 20));

  assert.equal(posted1.length, 1);
  assert.ok(posted1[0].sharedBuffer instanceof SharedArrayBuffer);
  assert.equal(posted1[0].count, 26000);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.lastRowCount, 26000);

  // Add 500 dirty delta ops (< 1024 threshold) and request with rehydrate: true -> fast-path sharedHit, no extra rebuild
  const mirror = g.__fexCodeCacheHostMirror.get("db26k") ?? { rows: new Map(), totalBytes: 0 };
  g.__fexCodeCacheHostMirror.set("db26k", mirror);
  const packed = g.__fexCodeCacheHostPacked.get("db26k");
  for (let i = 0; i < 500; i++) {
    const h = `delta-${i}`;
    mirror.rows.set(h, { hash: h, abiKey: "abi", bytes: sampleBytes });
    mirror.totalBytes += sampleBytes.byteLength;
    packed.deltaHashes.add(h);
    packed.dirtyOps += 1;
  }

  const posted2 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db26k",
    supportsPacked: true,
    rehydrate: true,
    port: { postMessage: (msg) => posted2.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 10));

  assert.equal(posted2.length, 1);
  assert.equal(posted2[0].count, 26000);
  assert.equal(posted2[0].deltaRows.length, 500);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.sharedHits, 2);

  // Add 1500 more dirty delta ops (total 2000: >= 1024 but < 4096 steady-state rebuild threshold)
  for (let i = 500; i < 2000; i++) {
    const h = `delta-${i}`;
    mirror.rows.set(h, { hash: h, abiKey: "abi", bytes: sampleBytes });
    mirror.totalBytes += sampleBytes.byteLength;
    packed.deltaHashes.add(h);
    packed.dirtyOps += 1;
  }

  const posted3 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db26k",
    supportsPacked: true,
    rehydrate: true,
    port: { postMessage: (msg) => posted3.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 10));

  assert.equal(posted3.length, 1);
  assert.equal(posted3[0].count, 26000);
  assert.equal(posted3[0].deltaRows.length, 2000);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.sharedHits, 3);

  // Force a packed rebuild and verify superseded packed.sharedBuffer + mirrorEntry are explicitly released
  const oldPacked = g.__fexCodeCacheHostPacked.get("db26k");
  assert.ok(oldPacked.sharedBuffer instanceof SharedArrayBuffer);
  oldPacked.forceRebuild = true;
  const posted4 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "db26k",
    supportsPacked: true,
    port: { postMessage: (msg) => posted4.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 10));

  const newPacked = g.__fexCodeCacheHostPacked.get("db26k");
  assert.notEqual(newPacked, oldPacked);
  assert.equal(oldPacked.sharedBuffer, null);
  assert.equal(oldPacked.deltaHashes.size, 0);
  assert.equal(oldPacked.deletedHashes.size, 0);
  assert.equal(mirror.rows.size, 0);
  assert.equal(mirror.totalBytes, 0);
  assert.equal(newPacked.count, 28000);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);

  // __fexCloseHostCodeCache must explicitly null newPacked.sharedBuffer and clear inner Maps (including modMap.__hits)
  const modMap = new Map([["h1", {}]]);
  modMap.__hits = new Map([["h1", 3]]);
  g.__fexCodeCacheHostCompiledModules = new Map([["db26k", modMap]]);
  g.__fexCloseHostCodeCache();
  assert.equal(newPacked.sharedBuffer, null);
  assert.equal(modMap.size, 0);
  assert.equal(modMap.__hits.size, 0);
  assert.equal(g.__fexCodeCacheHostPacked.size, 0);
  assert.equal(g.__fexCodeCacheHostMirror.size, 0);
  assert.equal(g.__fexCodeCacheHostCompiledModules.size, 0);
});

test("CodeCacheHost reuses packed deltaRows and invalidates snapshots on writes, deletes, rebuild, and clear", async () => {
  const dbName = "delta-snapshot";
  const sampleBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  let rowLookups = 0;
  class CountingRows extends Map {
    get(key) {
      rowLookups += 1;
      return super.get(key);
    }
  }
  const mirror = { rows: new CountingRows(), totalBytes: 0 };
  const rows = Array.from({ length: 4 }, (_, i) => ({
    hash: `base-${i}`,
    abiKey: "abi",
    bytes: sampleBytes,
  }));
  const hostDatabase = {
    objectStoreNames: { contains: () => true },
    transaction: () => ({
      objectStore: () => ({
        put() {},
        delete() {},
        clear() {},
        getAll: () => {
          const request = {};
          queueMicrotask(() => {
            request.result = [];
            request.onsuccess?.();
          });
          return request;
        },
      }),
      commit() {},
    }),
    close() {},
  };
  const indexedDB = {
    open: () => {
      const request = {};
      queueMicrotask(() => {
        request.result = hostDatabase;
        request.onsuccess?.();
      });
      return request;
    },
  };
  const host = {
    __fexCodeCacheHostHydratePromises: new Map([[dbName, Promise.resolve(rows)]]),
    __fexCodeCacheHostHydrateStats: {
      requests: 0,
      sharedHits: 0,
      idbReads: 0,
      ttlEvictions: 0,
      packedRebuilds: 0,
    },
    __fexCodeCacheHostMirror: new Map([[dbName, mirror]]),
    __fexCodeCacheHostPacked: new Map(),
  };
  const dispatch = createCodeCacheHostDispatcher(host, indexedDB);
  const hydrate = async () => {
    const posted = [];
    await dispatch({
      type: "code_cache_hydrate_req",
      dbName,
      supportsPacked: true,
      port: { postMessage: (message) => posted.push(message) },
    });
    await new Promise((resolve) => setTimeout(resolve, 10));
    assert.equal(posted.length, 1);
    return posted[0];
  };

  await hydrate();
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  const deltaCount = 16;
  await dispatch({
    type: "code_cache_put",
    batch: {
      dbName,
      ops: Array.from({ length: deltaCount }, (_, i) => ({
        op: "put",
        hash: `delta-${i}`,
        abiKey: "abi",
        bytes: new Uint8Array(sampleBytes),
      })),
    },
  });

  const firstLookups = rowLookups;
  const first = await hydrate();
  assert.equal(first.deltaRows.length, deltaCount);
  assert.equal(rowLookups - firstLookups, deltaCount);
  const repeatedRequests = 3;
  for (let i = 1; i < repeatedRequests; i++) {
    const repeated = await hydrate();
    assert.strictEqual(repeated.deltaRows, first.deltaRows);
  }
  assert.equal(rowLookups - firstLookups, deltaCount);

  host.__fexCodeCacheHostHydratePromises.delete(dbName);
  const beforeIdbHydrate = rowLookups;
  const idbHydrate = await hydrate();
  assert.strictEqual(idbHydrate.deltaRows, first.deltaRows);
  assert.equal(rowLookups, beforeIdbHydrate);

  host.__fexCodeCacheHostSeen.delete("delta-0");
  const updatedBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x7f]);
  await dispatch({
    type: "code_cache_put",
    batch: { dbName, ops: [{ op: "put", hash: "delta-0", abiKey: "abi", bytes: updatedBytes }] },
  });
  const beforeUpdateHydrate = rowLookups;
  const updated = await hydrate();
  assert.notStrictEqual(updated.deltaRows, first.deltaRows);
  assert.strictEqual(updated.deltaRows[0].bytes, updatedBytes);
  assert.equal(rowLookups - beforeUpdateHydrate, deltaCount);

  await dispatch({
    type: "code_cache_put",
    batch: { dbName, ops: [{ op: "delete", hash: "delta-0" }] },
  });
  const beforeDeleteHydrate = rowLookups;
  const deleted = await hydrate();
  assert.notStrictEqual(deleted.deltaRows, updated.deltaRows);
  assert.equal(deleted.deltaRows.length, deltaCount - 1);
  assert.equal(deleted.deltaRows.some((row) => row.hash === "delta-0"), false);
  assert.equal(rowLookups - beforeDeleteHydrate, deltaCount);

  const oldPacked = host.__fexCodeCacheHostPacked.get(dbName);
  oldPacked.forceRebuild = true;
  await hydrate();
  const rebuiltPacked = host.__fexCodeCacheHostPacked.get(dbName);
  assert.notStrictEqual(rebuiltPacked, oldPacked);
  assert.equal(oldPacked.sharedBuffer, null);
  assert.equal(oldPacked.deltaRowsCache, undefined);

  await dispatch({
    type: "code_cache_put",
    batch: { dbName, ops: [{ op: "put", hash: "post-rebuild", abiKey: "abi", bytes: sampleBytes }] },
  });
  const afterRebuild = await hydrate();
  assert.equal(afterRebuild.deltaRows.length, 1);
  assert.equal(rebuiltPacked.deltaRowsCache, afterRebuild.deltaRows);

  await dispatch({ type: "code_cache_put", batch: { dbName, clear: true, ops: [] } });
  assert.equal(host.__fexCodeCacheHostPacked.has(dbName), false);
  assert.equal(rebuiltPacked.sharedBuffer, null);
  assert.equal(rebuiltPacked.deltaRowsCache, undefined);
  assert.equal(rebuiltPacked.deltaHashes.size, 0);
  const cleanupPacked = {
    sharedBuffer: new SharedArrayBuffer(16),
    deltaRowsCache: afterRebuild.deltaRows,
    deltaRowsCacheSize: 1,
    deltaHashes: new Set(["cleanup-row"]),
  };
  host.__fexCodeCacheHostPacked.set("cleanup", cleanupPacked);
  host.__fexCloseHostCodeCache();
  assert.equal(cleanupPacked.sharedBuffer, null);
  assert.equal(cleanupPacked.deltaRowsCache, undefined);
  assert.equal(cleanupPacked.deltaHashes.size, 0);
});

test("ordinary Worker hydration packs a large delta once before MessageChannel replies", async () => {
  const dbName = "ordinary-large-delta";
  const sampleBytes = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
  const baseRows = Array.from({ length: 2048 }, (_, i) => ({
    hash: `base-${i}`,
    abiKey: "abi",
    bytes: sampleBytes,
  }));
  const host = {
    __fexCodeCacheHostHydratePromises: new Map([[dbName, Promise.resolve(baseRows)]]),
    __fexCodeCacheHostHydrateStats: { requests: 0, sharedHits: 0, idbReads: 0, ttlEvictions: 0, packedRebuilds: 0, packedAppends: 0 },
    __fexCodeCacheHostMirror: new Map([[dbName, { rows: new Map(), totalBytes: 0 }]]),
    __fexCodeCacheHostPacked: new Map(),
  };
  const indexedDB = { open() { throw new Error("seeded hydrate should not open IndexedDB"); } };
  const decodePackedRows = (sharedBuffer) => {
    const view = new DataView(sharedBuffer);
    const rowCount = view.getUint32(8, true);
    const decoder = new TextDecoder();
    const rows = new Map();
    let offset = 16;
    for (let i = 0; i < rowCount; i++) {
      const hashLength = view.getUint32(offset, true);
      const abiLength = view.getUint32(offset + 4, true);
      const bytesLength = view.getUint32(offset + 8, true);
      offset += 12;
      const hash = decoder.decode(new Uint8Array(sharedBuffer, offset, hashLength));
      offset += hashLength;
      const abiKey = decoder.decode(new Uint8Array(sharedBuffer, offset, abiLength));
      offset = (offset + abiLength + bytesLength + 3) & ~3;
      rows.set(hash, abiKey);
    }
    return rows;
  };
  const hydrateThroughMessageChannel = async () => {
    const channel = new MessageChannel();
    const reply = new Promise((resolve, reject) => {
      channel.port1.onmessage = ({ data }) => resolve(data);
      channel.port1.onmessageerror = reject;
    });
    try {
      handleCodeCacheHostMessage({
        type: "code_cache_hydrate_req",
        dbName,
        supportsPacked: true,
        port: channel.port2,
      }, { host, indexedDB });
      return await reply;
    } finally {
      channel.port1.close();
      channel.port2.close();
    }
  };
  const addDeltaRows = (packed, mirror, prefix, start, count) => {
    for (let i = start; i < start + count; i++) {
      const hash = `${prefix}-${i}`;
      const bytes = new Uint8Array(128);
      bytes.set(sampleBytes);
      bytes[127] = i & 0xff;
      mirror.rows.set(hash, { hash, abiKey: "abi", bytes });
      mirror.totalBytes += bytes.byteLength;
      packed.deltaHashes.add(hash);
    }
  };

  const initial = await hydrateThroughMessageChannel();
  assert.equal(initial.count, baseRows.length);
  const packed = host.__fexCodeCacheHostPacked.get(dbName);
  const mirror = host.__fexCodeCacheHostMirror.get(dbName);
  const deltaCount = 2048;
  const smallDeltaCount = 16;
  for (let i = 0; i < smallDeltaCount; i++) {
    const hash = `delta-${i}`;
    const bytes = new Uint8Array(128);
    mirror.rows.set(hash, { hash, abiKey: "abi", bytes });
    mirror.totalBytes += bytes.byteLength;
    packed.deltaHashes.add(hash);
  }
  const mirrorOnlyCount = 1024;
  for (let i = 0; i < mirrorOnlyCount; i++) {
    const hash = `mirror-only-${i}`;
    mirror.rows.set(hash, { hash, abiKey: "abi", bytes: sampleBytes });
    mirror.totalBytes += sampleBytes.byteLength;
  }
  packed.dirtyOps = 8192;
  const smallDeltaReply = await hydrateThroughMessageChannel();
  assert.equal(smallDeltaReply.deltaRows.length, smallDeltaCount);
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedAppends, 0);
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  for (let i = 0; i < mirrorOnlyCount; i++) {
    const hash = `mirror-only-${i}`;
    mirror.rows.delete(hash);
    mirror.totalBytes -= sampleBytes.byteLength;
  }

  addDeltaRows(packed, mirror, "delta", smallDeltaCount, deltaCount - smallDeltaCount);
  packed.dirtyOps += deltaCount - smallDeltaCount;

  const replies = [];
  for (let i = 0; i < 4; i++) replies.push(await hydrateThroughMessageChannel());
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedAppends, 1);
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(mirror.rows.size, 0);
  assert.equal(packed.deltaHashes.size, 0);
  assert.equal(packed.count, baseRows.length + deltaCount);
  for (const reply of replies) {
    assert.equal(reply.count, baseRows.length + deltaCount);
    assert.equal(reply.deltaRows, undefined);
    assert.ok(reply.sharedBuffer instanceof SharedArrayBuffer);
  }
  let packedRows = decodePackedRows(packed.sharedBuffer);
  assert.equal(packedRows.size, baseRows.length + deltaCount);
  assert.equal(packedRows.get(`delta-${deltaCount - 1}`), "abi");

  const growFailurePacked = host.__fexCodeCacheHostPacked.get(dbName);
  Object.defineProperty(growFailurePacked.sharedBuffer, "grow", {
    value() { throw new RangeError("simulated SharedArrayBuffer growth failure"); },
  });
  addDeltaRows(growFailurePacked, mirror, "grow-fallback", 0, deltaCount);
  growFailurePacked.dirtyOps = deltaCount;
  const growFallback = await hydrateThroughMessageChannel();
  assert.equal(growFallback.deltaRows, undefined);
  assert.equal(growFallback.count, baseRows.length + deltaCount * 2);
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedAppends, 1);
  assert.equal(host.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);
  assert.notStrictEqual(host.__fexCodeCacheHostPacked.get(dbName), growFailurePacked);
  packedRows = decodePackedRows(growFallback.sharedBuffer);
  assert.equal(packedRows.get(`grow-fallback-${deltaCount - 1}`), "abi");
  host.__fexCloseHostCodeCache();
});

test("patch_compiled_index_js avoids cold-boot packedRebuilds when mirrorEntry.rows.size < 256", async () => {

  const sampleBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const g = {
    indexedDB: {
      open: () => {
        const req = { result: null, onsuccess: null };
        queueMicrotask(() => {
          const store = {
            getAll: () => {
              const gr = {
                result: [{ hash: "seed-0", abiKey: "", bytes: sampleBytes }],
                onsuccess: null,
              };
              queueMicrotask(() => gr.onsuccess?.());
              return gr;
            },
          };
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction: () => ({ objectStore: () => store }),
            close: () => {},
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  };
  const dispatch = createCodeCacheHostDispatcher(g, g.indexedDB);

  // Initial empty IDB hydration -> packed.count === 0, packedRebuilds === 1
  const posted1 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "cold-boot-db",
    supportsPacked: true,
    port: { postMessage: (msg) => posted1.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 20));
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);

  // Add 100 delta rows (< 256 floor, even though 100 > packed.count * 2 = 2) -> stays on fast-path sharedHit!
  const mirror = g.__fexCodeCacheHostMirror.get("cold-boot-db") ?? { rows: new Map(), totalBytes: 0 };
  g.__fexCodeCacheHostMirror.set("cold-boot-db", mirror);
  const packed = g.__fexCodeCacheHostPacked.get("cold-boot-db");
  for (let i = 0; i < 100; i++) {
    const h = `cold-${i}`;
    mirror.rows.set(h, { hash: h, abiKey: "", bytes: sampleBytes });
    mirror.totalBytes += sampleBytes.byteLength;
    packed.deltaHashes.add(h);
    packed.dirtyOps += 1;
  }

  const posted2 = [];
  await dispatch({
    type: "code_cache_hydrate_req",
    dbName: "cold-boot-db",
    supportsPacked: true,
    port: { postMessage: (msg) => posted2.push(msg) },
  });
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(posted2.length, 1);
  assert.equal(posted2[0].deltaRows.length, 100);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.sharedHits, 1);
});

test("patch_runtime_dir syncs private-display, private-audio, private-gpu, and private-wayland so --check-sync passes", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-patch-runtime-sync-"));
  try {
    const runtimeDir = path.join(tmpDir, "rt");
    const kernelDist = path.join(runtimeDir, "kernel", "dist");
    const mirroredRuntime = path.join(runtimeDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    for (const sub of ["private-display", "private-audio", "private-gpu", "private-wayland"]) {
      fs.mkdirSync(path.join(kernelDist, sub), { recursive: true });
      fs.mkdirSync(path.join(mirroredRuntime, sub), { recursive: true });
    }
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'switch (message.type) {\n                        case "code_cache_stats": {\n                            break;\n                        }\n                    }\n',
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      `import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
`,
      "utf8",
    );
    // Seed stale files in private-display, private-audio, private-gpu, and private-wayland
    fs.writeFileSync(path.join(kernelDist, "private-display", "DisplayImports.js"), "// stale\n", "utf8");
    fs.writeFileSync(path.join(mirroredRuntime, "private-display", "DisplayImports.js"), "// stale\n", "utf8");
    fs.writeFileSync(path.join(kernelDist, "private-audio", "AudioImports.js"), "// stale\n", "utf8");
    fs.writeFileSync(path.join(mirroredRuntime, "private-audio", "AudioImports.js"), "// stale\n", "utf8");
    fs.writeFileSync(path.join(kernelDist, "private-gpu", "GpuImports.js"), "// stale\n", "utf8");
    fs.writeFileSync(path.join(mirroredRuntime, "private-wayland", "WaylandCompositor.js"), "// stale\n", "utf8");

    const patchOut = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(patchOut.ok, true);
    assert.ok(patchOut.copiedFiles.some((p) => p.endsWith("private-display/DisplayImports.js")));
    assert.ok(patchOut.copiedFiles.some((p) => p.endsWith("private-audio/AudioImports.js")));
    assert.ok(patchOut.copiedFiles.some((p) => p.endsWith("private-gpu/GpuImports.js")));
    assert.ok(patchOut.copiedFiles.some((p) => p.endsWith("private-wayland/WaylandCompositor.js")));

    const syncOut = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--check-sync", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(syncOut.ok, true);
    assert.deepEqual(syncOut.mismatches, []);
    assert.deepEqual(syncOut.syntaxErrors, []);

    const waylandDst = fs.readFileSync(path.join(mirroredRuntime, "private-wayland", "WaylandCompositor.js"));
    const waylandSrc = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/wayland/WaylandCompositor.js")));
    assert.equal(waylandDst.equals(waylandSrc), true);
    const workerPatchedText = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerPatchedText, /maxSlots:\s*32768,/);
    assert.match(workerPatchedText, /maxBytes:\s*192 \* 1024 \* 1024,/);
    const patchOut2 = JSON.parse(
      execFileSync("python3", [BUILD_SCRIPT, "--patch-runtime-dir", runtimeDir], { encoding: "utf8" }),
    );
    assert.equal(patchOut2.workerPatched, false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-private-code-arena-runtime.py clears gpuServiceWorker.onmessage and closes mainWgslCache on teardown", () => {
  const buildSrc = fs.readFileSync(BUILD_SCRIPT, "utf8");
  assert.match(buildSrc, /gpuServiceWorker\.onmessage = null;/);
  assert.match(buildSrc, /void mainWgslCache\.close\(\)\.catch\(\(\) => \{\}\);/);
});

test("memory-only workers receive compiled modules and subsequent invalidations", async () => {
  const host = { __fexCodeCacheHostHydrateStats: {} };
  const dispatch = message => handleCodeCacheHostMessage(message, { host });
  const module = new WebAssembly.Module(Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0));
  const share = hash => dispatch({ type: "code_cache_module_share", hash, module });
  const hydrate = async () => {
    const { port1, port2 } = new MessageChannel();
    const reply = new Promise((resolve, reject) => {
      port1.onmessage = ({ data }) => resolve(data);
      port1.onclose = () => reject(new Error("hydration port closed without a reply"));
    });
    try {
      dispatch({ type: "code_cache_hydrate_req", supportsPacked: true, supportsCompiledModules: true, port: port2 });
      return await reply;
    } finally {
      port1.close();
      port2.close();
    }
  };
  share("first");
  const received = await hydrate();
  assert.ok(new WebAssembly.Instance(received.compiledModules[0][1]));
  const modules = host.__fexCodeCacheHostCompiledModules.get("wafex-code-cache");
  const cached = modules.__cachedEntries;
  await hydrate();
  assert.ok(cached);
  assert.equal(modules.__cachedEntries, cached);
  assert.equal(host.__fexCodeCacheHostHydrateStats.compiledModuleShares, 2);
  share("second");
  assert.deepEqual((await hydrate()).compiledModules.map(pair => pair[0]), ["first", "second"]);
  dispatch({ type: "code_cache_put", batch: { ops: [{ op: "delete", hash: "first" }] } });
  assert.deepEqual((await hydrate()).compiledModules.map(pair => pair[0]), ["second"]);
  dispatch({ type: "code_cache_put", batch: { clear: true } });
  assert.deepEqual(await hydrate(), { rows: null });
  host.__fexCloseHostCodeCache();
});

test("patch_compiled_index_js appends in-place via SharedArrayBuffer.grow and falls back on overwrite or maxByteLength overflow", async () => {


  const g = {
    __fexCodeCacheHostHydratePromises: new Map(),
    __fexCodeCacheHostHydrateStats: { requests: 0, sharedHits: 0, idbReads: 0, ttlEvictions: 0, packedRebuilds: 0, packedAppends: 0 },
    __fexCodeCacheHostMirror: new Map(),
    __fexCodeCacheHostPacked: new Map(),
    __fexCodeCacheHostPackedDirtyThreshold: 2,
    __fexCodeCacheHostPackedMaxBytes: 4096,
  };

  const dispatch = createCodeCacheHostDispatcher(g, { open: () => ({}) });

  const wasm0 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const wasm1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x01]);
  const wasm2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x02]);
  const wasm3 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x03]);
  g.__fexCodeCacheHostHydratePromises.set("db-grow", Promise.resolve([
    { hash: "h0", abiKey: "abi", bytes: wasm0 },
    { hash: "h1", abiKey: "abi", bytes: wasm1 },
  ]));

  const posted1 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-grow", supportsPacked: true, port: { postMessage: (msg) => posted1.push(msg) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.equal(posted1.length, 1);
  const sab1 = posted1[0].sharedBuffer;
  assert.equal(sab1.growable, true);
  assert.equal(posted1[0].count, 2);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 0);

  // Add 2 new delta entries (>= dirtyThreshold=2) -> must append in-place on the SAME SharedArrayBuffer!
  const mirror = g.__fexCodeCacheHostMirror.get("db-grow") ?? { rows: new Map(), totalBytes: 0 };
  g.__fexCodeCacheHostMirror.set("db-grow", mirror);
  const packed = g.__fexCodeCacheHostPacked.get("db-grow");
  mirror.rows.set("h2", { hash: "h2", abiKey: "abi", bytes: wasm2 });
  mirror.rows.set("h3", { hash: "h3", abiKey: "abi", bytes: wasm3 });
  mirror.totalBytes += wasm2.byteLength + wasm3.byteLength;
  packed.deltaHashes.add("h2");
  packed.deltaHashes.add("h3");
  packed.dirtyOps += 2;

  const posted2 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-grow", supportsPacked: true, port: { postMessage: (msg) => posted2.push(msg) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.equal(posted2.length, 1);
  assert.equal(posted2[0].sharedBuffer, sab1, "in-place growable append must reuse same SharedArrayBuffer");
  assert.equal(posted2[0].count, 4);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(mirror.rows.size, 0);

  // Verify PersistentCodeCache hydrates all 4 entries (original + appended) cleanly
  const { createPersistentCodeCache } = await import("../Source/Interface/Utils/PersistentCodeCache.mjs");
  const cache = createPersistentCodeCache({
    abiKey: "abi",
    hydrateFromHost: async () => posted2[0],
    compileModule: (b) => ({ byteLength: b.byteLength, tail: b[7] }),
  });
  await cache.ready;
  assert.equal(cache.getStats().hydratedEntries, 4);
  assert.equal(cache.get("h0").tail, 0);
  assert.equal(cache.get("h3").tail, 3);
  await cache.close();

  // Overwrite of existing hash h1 with differing abiKey must fall back to full unpack+repack (packedRebuilds = 2)
  mirror.rows.set("h1", { hash: "h1", abiKey: "abi-v2", bytes: wasm3 });
  mirror.rows.set("h4", { hash: "h4", abiKey: "abi", bytes: wasm0 });
  mirror.totalBytes += wasm3.byteLength + wasm0.byteLength;
  packed.deltaHashes.add("h1");
  packed.deltaHashes.add("h4");
  packed.dirtyOps += 2;

  const posted3 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-grow", supportsPacked: true, port: { postMessage: (msg) => posted3.push(msg) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.notEqual(posted3[0].sharedBuffer, sab1);
  assert.equal(posted3[0].count, 5);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 1);

  // Exceeding maxByteLength (4096) must fall back to full unpack+repack (packedRebuilds = 3)
  const packed2 = g.__fexCodeCacheHostPacked.get("db-grow");
  const bigBytes = new Uint8Array(4096);
  bigBytes.set(wasm0);
  mirror.rows.set("h5", { hash: "h5", abiKey: "abi", bytes: bigBytes });
  mirror.rows.set("h6", { hash: "h6", abiKey: "abi", bytes: wasm1 });
  mirror.totalBytes += bigBytes.byteLength + wasm1.byteLength;
  packed2.deltaHashes.add("h5");
  packed2.deltaHashes.add("h6");
  packed2.dirtyOps += 2;

  const posted4 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-grow", supportsPacked: true, port: { postMessage: (msg) => posted4.push(msg) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.notEqual(posted4[0].sharedBuffer, posted3[0].sharedBuffer);
  assert.equal(posted4[0].count, 7);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 3);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 1);
  g.__fexCloseHostCodeCache?.();
});

test("patch_compiled_index_js cold-start default 512MiB maxByteLength grows in-place across appends and skips identical-abiKey duplicates", async () => {


  const g = {
    __fexCodeCacheHostHydratePromises: new Map(),
    __fexCodeCacheHostHydrateStats: { requests: 0, sharedHits: 0, idbReads: 0, ttlEvictions: 0, packedRebuilds: 0, packedAppends: 0 },
    __fexCodeCacheHostMirror: new Map(),
    __fexCodeCacheHostPacked: new Map(),
    __fexCodeCacheHostPackedDirtyThreshold: 1,
  };

  const dispatch = createCodeCacheHostDispatcher(g, { open: () => ({}) });

  const makeWasm = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, tag]);
  // Cold start with just 1 small row and NO __fexCodeCacheHostPackedMaxBytes override
  g.__fexCodeCacheHostHydratePromises.set("db-default-max", Promise.resolve([
    { hash: "h0", abiKey: "abi-1", bytes: makeWasm(0) },
  ]));

  const p1 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-default-max", supportsPacked: true, port: { postMessage: (m) => p1.push(m) } });
  await new Promise((r) => setTimeout(r, 15));
  const sab1 = p1[0].sharedBuffer;
  assert.equal(sab1.growable, true);
  assert.equal(sab1.maxByteLength, 512 * 1024 * 1024);
  assert.equal(p1[0].count, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 0);

  // Append 1: new hash -> grows in-place on same SAB
  const mirror = g.__fexCodeCacheHostMirror.get("db-default-max") ?? { rows: new Map(), totalBytes: 0 };
  g.__fexCodeCacheHostMirror.set("db-default-max", mirror);
  const packed = g.__fexCodeCacheHostPacked.get("db-default-max");
  mirror.rows.set("h1", { hash: "h1", abiKey: "abi-1", bytes: makeWasm(1) });
  mirror.totalBytes += 8;
  packed.deltaHashes.add("h1");
  packed.dirtyOps += 1;

  const p2 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-default-max", supportsPacked: true, port: { postMessage: (m) => p2.push(m) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.equal(p2[0].sharedBuffer, sab1);
  assert.equal(p2[0].count, 2);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 1);

  // Append 2: duplicate identical-abiKey put (h1, abi-1) + new hash h2 -> skips h1, appends h2 in-place
  mirror.rows.set("h1", { hash: "h1", abiKey: "abi-1", bytes: makeWasm(1) });
  mirror.rows.set("h2", { hash: "h2", abiKey: "abi-1", bytes: makeWasm(2) });
  mirror.totalBytes += 16;
  packed.deltaHashes.add("h1");
  packed.deltaHashes.add("h2");
  packed.dirtyOps += 2;

  const p3 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-default-max", supportsPacked: true, port: { postMessage: (m) => p3.push(m) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.equal(p3[0].sharedBuffer, sab1);
  assert.equal(p3[0].count, 3);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 2);

  // Append 3: duplicate identical-abiKey only (no new hashes) -> skips cleanly without rebuild
  mirror.rows.set("h2", { hash: "h2", abiKey: "abi-1", bytes: makeWasm(2) });
  mirror.totalBytes += 8;
  packed.deltaHashes.add("h2");
  packed.dirtyOps += 1;

  const p4 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-default-max", supportsPacked: true, port: { postMessage: (m) => p4.push(m) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.equal(p4[0].sharedBuffer, sab1);
  assert.equal(p4[0].count, 3);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 2);

  // Differing-abiKey collision on h2 -> falls back to full rebuild
  mirror.rows.set("h2", { hash: "h2", abiKey: "abi-2", bytes: makeWasm(9) });
  mirror.totalBytes += 8;
  packed.deltaHashes.add("h2");
  packed.dirtyOps += 1;

  const p5 = [];
  await dispatch({ type: "code_cache_hydrate_req", dbName: "db-default-max", supportsPacked: true, port: { postMessage: (m) => p5.push(m) } });
  await new Promise((r) => setTimeout(r, 15));
  assert.notEqual(p5[0].sharedBuffer, sab1);
  assert.equal(p5[0].count, 3);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);
  assert.equal(g.__fexCodeCacheHostHydrateStats.packedAppends, 2);
  g.__fexCloseHostCodeCache?.();
});

test("zero-readback 2D canvas, steady-state FPS logging, and async FEX_GPU_SUBMIT_NONE backpressure wiring", async () => {
  const runnerHtml = fs.readFileSync(RUNNER_HTML, "utf8");
  const presenterJs = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/display/GpuDisplayPresenter.js")), "utf8");
  const builderPy = fs.readFileSync(BUILD_SCRIPT, "utf8");
  const gpuWorkerJs = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/gpu/GpuServiceWorker.js")), "utf8");

  // 1. Display 2D contexts must not use willReadFrequently: true on primary canvas
  assert.match(presenterJs, /canvas\.getContext\("2d",\s*\{\s*alpha:\s*false\s*\}\)/);
  assert.doesNotMatch(presenterJs, /willReadFrequently:\s*true/);
  assert.match(runnerHtml, /ctx\s*=\s*canvas\.getContext\("2d",\s*\{\s*alpha:\s*false\s*\}\)/);
  assert.match(runnerHtml, /gpuSampleCanvas\.getContext\("2d",\s*\{\s*willReadFrequently:\s*true\s*\}\)/);
  assert.match(runnerHtml, /\[fex-gpu-fps\]/);
  assert.match(runnerHtml, /gpuRoundPresents\s*===\s*5\s*\|\|\s*gpuRoundPresents\s*===\s*15\s*\|\|\s*gpuRoundPresents\s*===\s*30\s*\|\|\s*gpuRoundPresents\s*===\s*60/);

  // 2. Async FEX_GPU_SUBMIT_NONE wiring in builder and GpuServiceWorker
  assert.match(builderPy, /GPU_CTRL_INFLIGHT_IDX\s*=\s*2/);
  assert.match(builderPy, /GPU_MAX_INFLIGHT_ASYNC_SUBMITS\s*=\s*4/);
  assert.match(builderPy, /asyncSubmit:\s*true/);
  assert.match(builderPy, /Atomics\.wait\(ctrlI32,\s*GPU_CTRL_INFLIGHT_IDX/);
  assert.match(gpuWorkerJs, /GPU_CTRL_INFLIGHT_IDX\s*=\s*2/);
  assert.match(gpuWorkerJs, /req\.asyncSubmit/);
  assert.match(gpuWorkerJs, /Atomics\.sub\(ctrl,\s*GPU_CTRL_INFLIGHT_IDX,\s*1\)/);
  assert.match(gpuWorkerJs, /Atomics\.notify\(ctrl,\s*GPU_CTRL_INFLIGHT_IDX,\s*1\)/);
});
