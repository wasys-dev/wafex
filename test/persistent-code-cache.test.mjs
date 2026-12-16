// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import fs from "node:fs";
import {
  hashWasmBytes,
  createWasmModuleGcNudger,
  createPersistentCodeCache,
  selectPrecompileCandidates,
} from "@wasys-dev/code-arena/PersistentCodeCache.mjs";

function makeWasmBytes(seed, len = 32) {
  const out = new Uint8Array(len);
  out[0] = 0x00;
  out[1] = 0x61;
  out[2] = 0x73;
  out[3] = 0x6d;
  out[4] = 0x01;
  for (let i = 8; i < len; i++) {
    out[i] = (seed * 31 + i) & 0xff;
  }
  return out;
}

test("hashWasmBytes matches across aligned, unaligned, and SharedArrayBuffer views and rejects invalid input", () => {
  const bytes = makeWasmBytes(7, 37);
  const hAligned = hashWasmBytes(bytes);

  const padded = new Uint8Array(bytes.length + 3);
  padded.set(bytes, 1);
  const unaligned = padded.subarray(1, 1 + bytes.length);
  assert.equal(hashWasmBytes(unaligned), hAligned);

  const sab = new SharedArrayBuffer(bytes.length + 4);
  const sabView = new Uint8Array(sab, 4, bytes.length);
  sabView.set(bytes);
  assert.equal(hashWasmBytes(sabView), hAligned);

  assert.throws(() => hashWasmBytes(null), TypeError);
  assert.throws(() => hashWasmBytes([1, 2, 3]), TypeError);
});

test("createWasmModuleGcNudger tracks releases, nudges at threshold, and backs off on RangeError", () => {
  const nudgedSizes = [];
  let failOnce = true;
  let clock = 1000;
  const nudger = createWasmModuleGcNudger({
    nudgeThreshold: 2,
    initialNudgeBytes: 4096,
    maxNudgeBytes: 16384,
    patienceMs: 100,
    now: () => clock,
    nudgeFn: (bytes) => {
      if (failOnce) {
        failOnce = false;
        throw new RangeError("oom");
      }
      nudgedSizes.push(bytes);
    },
  });

  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 0);
  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 0);
  clock += 150;
  nudger.onRelease();
  assert.equal(nudgedSizes.length, 1);
  assert.equal(nudger.getStats().nudges, 1);
});

test("createPersistentCodeCache evicts LRU entries cleanly and releases memory on clear() and close()", async () => {
  let compiled = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 2,
    maxBytes: 1024,
    compileModule: (bytes) => ({ id: ++compiled, len: bytes.byteLength }),
    retainCompiledBytes: true,
  });

  const b1 = makeWasmBytes(1, 32);
  const b2 = makeWasmBytes(2, 32);
  const b3 = makeWasmBytes(3, 32);

  const m1 = cache.getOrCompile(b1);
  assert.equal(cache.getOrCompile(b1), m1);
  cache.getOrCompile(b2);
  cache.getOrCompile(b3);

  const statsAfterEvict = cache.getStats();
  assert.equal(statsAfterEvict.entries, 2);
  assert.equal(statsAfterEvict.evictions, 1);
  assert.equal(statsAfterEvict.hits, 1);

  cache.clear();
  const statsAfterClear = cache.getStats();
  assert.equal(statsAfterClear.entries, 0);
  assert.equal(statsAfterClear.totalBytes, 0);
  assert.equal(statsAfterClear.retainedBytes, 0);

  cache.getOrCompile(b1);
  const p1 = cache.close();
  const p2 = cache.close();
  assert.equal(p1, p2);
  await p1;
  assert.equal(cache.getStats().entries, 0);
  assert.equal(cache.getStats().retainedBytes, 0);
  assert.equal(cache.hydrateCompiledModules([[hashWasmBytes(b2), { id: 99 }]]), 0);
});

test("createPersistentCodeCache close() still cleans up entries even if onPersist throws during flush", async () => {
  const cache = createPersistentCodeCache({
    maxEntries: 8,
    compileModule: () => ({ ok: true }),
    onPersist: () => {
      throw new Error("persist failure");
    },
    batchFlushMs: 5000,
  });

  cache.getOrCompile(makeWasmBytes(11, 24));
  assert.equal(cache.getStats().entries, 1);

  await cache.close();
  const stats = cache.getStats();
  assert.equal(stats.entries, 0);
  assert.equal(stats.totalBytes, 0);
  assert.equal(stats.retainedBytes, 0);
});

test("selectPrecompileCandidates ranks by hits descending then byteLength descending", () => {
  const rows = [
    { hash: "a", bytes: makeWasmBytes(1, 16), hits: 2 },
    { hash: "b", bytes: makeWasmBytes(2, 64), hits: 5 },
    { hash: "c", bytes: makeWasmBytes(3, 128), hits: 5 },
    { hash: "d", bytes: makeWasmBytes(4, 32), hits: -3 },
  ];
  const top2 = selectPrecompileCandidates(rows, 2);
  assert.deepEqual(
    top2.map((r) => r.hash),
    ["c", "b"],
  );
  assert.deepEqual(selectPrecompileCandidates(null, 5), []);
});

test("createPersistentCodeCache combines packed sharedBuffer, deltaRows, and compiledModules without truncating", async () => {
  const bytesA = makeWasmBytes(21, 32);
  const bytesB = makeWasmBytes(22, 48);
  const bytesC = makeWasmBytes(23, 64);
  const hashA = hashWasmBytes(bytesA);
  const hashB = hashWasmBytes(bytesB);
  const hashC = hashWasmBytes(bytesC);

  // Pack A and B into the FEXC v1 packed buffer format.
  const enc = new TextEncoder();
  const pack = (rows) => {
    let total = 16;
    const encoded = rows.map((r) => {
      const hb = enc.encode(r.hash);
      total += (12 + hb.byteLength + r.bytes.byteLength + 3) & ~3;
      return { hb, rb: r.bytes };
    });
    const sab = new SharedArrayBuffer(total);
    const u8 = new Uint8Array(sab);
    const dv = new DataView(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, rows.length, true);
    let off = 16;
    for (const { hb, rb } of encoded) {
      dv.setUint32(off, hb.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, rb.byteLength, true);
      off += 12;
      u8.set(hb, off);
      off += hb.byteLength;
      u8.set(rb, off);
      off = (off + rb.byteLength + 3) & ~3;
    }
    return sab;
  };

  const sharedModA = { shared: "A" };
  let compiled = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 64,
    compileModule: (b) => {
      compiled += 1;
      return { compiled, len: b.byteLength };
    },
    hydrateFromHost: async () => ({
      sharedBuffer: pack([
        { hash: hashA, bytes: bytesA },
        { hash: hashB, bytes: bytesB },
      ]),
      count: 2,
      deltaRows: [{ hash: hashC, abiKey: "", bytes: bytesC }],
      compiledModules: [[hashA, sharedModA]],
    }),
  });

  await cache.ready;
  const statsBefore = cache.getStats();
  assert.equal(statsBefore.entries, 3);
  assert.equal(statsBefore.hydratedEntries, 3);
  assert.equal(statsBefore.evictions, 0);

  assert.equal(cache.getOrCompile(bytesA), sharedModA);
  const modB = cache.getOrCompile(bytesB);
  const modC = cache.getOrCompile(bytesC);
  assert.equal(modB.len, 48);
  assert.equal(modC.len, 64);
  const statsAfter = cache.getStats();
  assert.equal(statsAfter.hits, 3);
  assert.equal(statsAfter.misses, 0);
  assert.equal(statsAfter.sharedModuleHits, 1);
  assert.equal(statsAfter.lazyMaterializations, 2);
  await cache.close();
});

test("createPersistentCodeCache close() force-nudges uncollected released modules even within patienceMs", async () => {
  let nudges = 0;
  let now = 1000;
  const nudger = createWasmModuleGcNudger({
    nudgeThreshold: 1,
    patienceMs: 60_000,
    now: () => now,
    nudgeFn: () => {
      nudges += 1;
    },
  });
  const cache = createPersistentCodeCache({
    gcNudger: nudger,
    compileModule: (b) => ({ len: b.byteLength }),
  });

  cache.getOrCompile(makeWasmBytes(31, 32));
  nudger.onRelease();
  assert.equal(nudges, 1);

  // Within patienceMs (now = 1005), a second module is compiled and then released on close().
  now = 1005;
  cache.getOrCompile(makeWasmBytes(32, 32));
  await cache.close();
  assert.equal(nudges, 2);
});

test("createPersistentCodeCache hydrateFromPackedBuffer defaults to header rowCount when count is omitted", async () => {
  const bytesA = makeWasmBytes(41, 32);
  const hashA = hashWasmBytes(bytesA);
  const enc = new TextEncoder();
  const hb = enc.encode(hashA);
  const total = (16 + 12 + hb.byteLength + bytesA.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(total);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 1, true);
  dv.setUint32(16, hb.byteLength, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, bytesA.byteLength, true);
  u8.set(hb, 28);
  u8.set(bytesA, 28 + hb.byteLength);

  const cache = createPersistentCodeCache({
    compileModule: (b) => ({ len: b.byteLength }),
    hydrateFromHost: async () => ({ sharedBuffer: sab }),
  });

  await cache.ready;
  assert.equal(cache.getStats().hydratedEntries, 1);
  assert.equal(cache.getOrCompile(bytesA).len, 32);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().lazyMaterializations, 1);
  await cache.close();
});

test("createPersistentCodeCache getStats().hydrateDebug records packed/delta/mod counts and skipReason", async () => {
  const bytesA = makeWasmBytes(51, 32);
  const hashA = hashWasmBytes(bytesA);
  const bytesB = makeWasmBytes(52, 48);
  const hashB = hashWasmBytes(bytesB);
  const enc = new TextEncoder();
  const hb = enc.encode(hashA);
  const total = (16 + 12 + hb.byteLength + bytesA.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(total);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 1, true);
  dv.setUint32(16, hb.byteLength, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, bytesA.byteLength, true);
  u8.set(hb, 28);
  u8.set(bytesA, 28 + hb.byteLength);

  const cache1 = createPersistentCodeCache({
    hydrateFromHost: async () => ({
      sharedBuffer: sab,
      count: 1,
      deltaRows: [{ hash: hashB, abiKey: "", bytes: bytesB }],
      compiledModules: [[hashA, { shared: true }]],
    }),
  });
  await cache1.ready;
  assert.deepEqual(cache1.getStats().hydrateDebug, {
    sharedBufferBytes: total,
    rowCount: 1,
    deltaCount: 1,
    modCount: 1,
    skipReason: null,
  });
  await cache1.close();

  const cache2 = createPersistentCodeCache({
    hydrateFromHost: async () => ({
      compiledModules: [[hashA, { shared: true }]],
    }),
  });
  await cache2.ready;
  assert.deepEqual(cache2.getStats().hydrateDebug, {
    sharedBufferBytes: 0,
    rowCount: 0,
    deltaCount: 0,
    modCount: 1,
    skipReason: "compiled_only_no_shared_buffer",
  });
  await cache2.close();
});

test("createPersistentCodeCache hydrateIncremental absorbs mid-round deltaRows and compiledModules without dropping existing entries", async () => {
  const bytesA = makeWasmBytes(61, 32);
  const bytesB = makeWasmBytes(62, 48);
  const bytesC = makeWasmBytes(63, 64);
  const hashB = hashWasmBytes(bytesB);
  const hashC = hashWasmBytes(bytesC);

  const cache = createPersistentCodeCache({
    maxEntries: 16,
    compileModule: (b) => ({ len: b.byteLength }),
  });
  await cache.ready;

  // Worker compiles A locally first.
  assert.equal(cache.getOrCompile(bytesA).len, 32);
  assert.equal(cache.getStats().entries, 1);

  // Mid-round incremental refresh delivers B (deltaRow) and C (compiledModule).
  const sharedC = { shared: "C" };
  const added = cache.hydrateIncremental({
    deltaRows: [{ hash: hashB, abiKey: "", bytes: bytesB }],
    compiledModules: [[hashC, sharedC]],
  });
  assert.equal(added, 2);
  assert.equal(cache.getStats().entries, 3);
  assert.equal(cache.getOrCompile(bytesB).len, 48);
  assert.equal(cache.getOrCompile(bytesC), sharedC);
  assert.equal(cache.getStats().hits, 2);
  assert.equal(cache.getStats().misses, 1);
  assert.equal(cache.getStats().lazyMaterializations, 1);
  assert.equal(cache.getStats().sharedModuleHits, 1);
  await cache.close();
});

test("build-code-arena-runtime triggers early-bootstrap packed rebuild and preserves MRU mirror blocks", async () => {
  const { execFileSync } = await import("node:child_process");
  const path = await import("node:path");
  const { fileURLToPath } = await import("node:url");
  const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const script = path.join(root, "scripts", "build-code-arena-runtime.py");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(script)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
stub = '''switch (message.type) {
                        case "worker_exit": {
                            break;
                        }
}'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": i1 == i2,
    "hasHostDispatch": "handleCodeCacheHostMessage(message);" in i1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasHostDispatch, true);
  const hostSrc = fs.readFileSync(new URL(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.ok(hostSrc.includes("packed.dirtyOps >= 512 && packed.count < 2048"));
  assert.ok(hostSrc.includes("mirrorRows > packed.count * 2 && packed.count < 4096"));
  assert.ok(hostSrc.includes("mirror.rows.set(op.hash, existingMirror);"));
});

test("createPersistentCodeCache applies deltaRows on all_early_keys packed hydrate and supports cold hydrateIncremental", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const modBytes1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const modBytes2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00]);
  const h1 = hashWasmBytes(modBytes1);
  const h2 = hashWasmBytes(modBytes2);

  function packRows(rows) {
    const enc = new TextEncoder();
    const recs = rows.map((r) => ({ hb: enc.encode(r.hash), ab: enc.encode(r.abiKey || ""), rb: r.bytes }));
    let total = 16;
    for (const r of recs) total += (12 + r.hb.byteLength + r.ab.byteLength + r.rb.byteLength + 3) & ~3;
    const sab = new SharedArrayBuffer(total);
    const u8 = new Uint8Array(sab);
    const dv = new DataView(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, recs.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of recs) {
      dv.setUint32(off, r.hb.byteLength, true);
      dv.setUint32(off + 4, r.ab.byteLength, true);
      dv.setUint32(off + 8, r.rb.byteLength, true);
      off += 12;
      u8.set(r.hb, off); off += r.hb.byteLength;
      u8.set(r.ab, off); off += r.ab.byteLength;
      u8.set(r.rb, off); off += r.rb.byteLength;
      off = (off + 3) & ~3;
    }
    return sab;
  }

  let releaseHost;
  const hostGate = new Promise((resolve) => { releaseHost = resolve; });
  const cacheEarly = createPersistentCodeCache({
    maxEntries: 16,
    compile: async (bytes) => ({ bytes }),
    hydrateFromHost: async () => {
      await hostGate;
      return {
        sharedBuffer: packRows([{ hash: h1, bytes: modBytes1 }]),
        count: 1,
        deltaRows: [{ hash: h2, abiKey: "", bytes: modBytes2 }],
      };
    },
  });
  await cacheEarly.getOrCompile(modBytes1);
  releaseHost();
  await cacheEarly.ready;
  const stEarly = cacheEarly.getStats();
  assert.equal(stEarly.hydrateDebug.rowCount, 1);
  assert.equal(stEarly.hydrateDebug.deltaCount, 1);
  assert.equal(stEarly.hydrateDebug.skipReason, null);
  assert.ok(cacheEarly.getOrCompile(modBytes2) instanceof WebAssembly.Module);
  assert.equal(stEarly.entries, 2);
  await cacheEarly.close();

  const cacheCold = createPersistentCodeCache({
    maxEntries: 16,
    hydrateFromHost: async () => [],
  });
  await cacheCold.ready;
  assert.equal(cacheCold.getStats().hydrateDebug.sharedBufferBytes, 0);
  assert.equal(cacheCold.getStats().hydrateDebug.rowCount, 0);
  const added = cacheCold.hydrateIncremental({
    sharedBuffer: packRows([
      { hash: h1, bytes: modBytes1 },
      { hash: h2, bytes: modBytes2 },
    ]),
    count: 2,
  });
  assert.equal(added, 2);
  const stCold = cacheCold.getStats();
  assert.ok(stCold.hydrateDebug.sharedBufferBytes > 0);
  assert.equal(stCold.hydrateDebug.rowCount, 2);
  assert.equal(stCold.hydrateDebug.skipReason, null);
  assert.ok(cacheCold.getOrCompile(modBytes1) instanceof WebAssembly.Module);
  assert.ok(cacheCold.getOrCompile(modBytes2) instanceof WebAssembly.Module);
  assert.equal(cacheCold.getStats().hits, 2);
  await cacheCold.close();
});

test("build-code-arena-runtime wires one-shot maybe_rehydrate_shared_code_cache in worker.js idempotently", async () => {
  const { execFileSync } = await import("node:child_process");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", "scripts/build-code-arena-runtime.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
stub = '''import { createGeneratedCodeImports } from "./code-arena/GeneratedCodeImports.js";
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
w1, ch1 = m.patch_compiled_worker_js(stub)
w2, ch2 = m.patch_compiled_worker_js(w1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": w1 == w2,
    "hasRehydrateFn": "const maybe_rehydrate_shared_code_cache = (cache) => {" in w1,
    "hasPublishTrigger": "maybe_rehydrate_shared_code_cache(shared_code_cache);" in w1,
    "hasIncrementalCall": "cache.hydrateIncremental({" in w1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasRehydrateFn, true);
  assert.equal(res.hasPublishTrigger, true);
  assert.equal(res.hasIncrementalCall, true);
});

test("PersistentCodeCache hydrateIncremental shares compiledModules without duplicating bytes and host modMap preserves hot blocks", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const modBytes1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const modBytes2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00]);
  const h1 = hashWasmBytes(modBytes1);
  const h2 = hashWasmBytes(modBytes2);
  const mod1 = new WebAssembly.Module(modBytes1);
  const mod2 = new WebAssembly.Module(modBytes2);

  const cache = createPersistentCodeCache({
    maxEntries: 16,
    hydrateFromHost: async () => [{ hash: h1, abiKey: "", bytes: modBytes1 }],
  });
  await cache.ready;
  assert.equal(cache.getStats().totalBytes, modBytes1.length);

  // Sharing compiledModules for existing lazy entry (h1) releases its raw bytes;
  // sharing compiledModules for unseen entry (h2) adds 0 raw bytes.
  cache.hydrateIncremental({
    compiledModules: [
      [h1, mod1],
      [h2, mod2],
    ],
  });
  const st = cache.getStats();
  assert.equal(st.retainedBytes, 0);
  assert.equal(st.totalBytes, modBytes1.length);
  assert.equal(st.entries, 2);
  assert.equal(cache.getOrCompile(modBytes1), mod1);
  assert.equal(cache.getOrCompile(modBytes2), mod2);
  assert.equal(cache.getStats().sharedModuleHits, 2);
  await cache.close();

  const { execFileSync } = await import("node:child_process");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", "scripts/build-code-arena-runtime.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
stub = '''switch (message.type) {
                        case "worker_exit": {
                            break;
                        }
}'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": i1 == i2,
    "hasHostDispatch": "handleCodeCacheHostMessage(message);" in i1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasHostDispatch, true);
  const hostSrc = fs.readFileSync(new URL(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.ok(hostSrc.includes("modMap.__hits"));
  assert.ok(hostSrc.includes("if (++probed >= 16)"));
});

test("PersistentCodeCache materializes SharedArrayBuffer-backed packed entries and SAB caller views via scratch buffer", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const modBytes1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const modBytes2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00]);
  const h1 = hashWasmBytes(modBytes1);
  const h2 = hashWasmBytes(modBytes2);

  const enc = new TextEncoder();
  const recs = [
    { hb: enc.encode(h1), ab: new Uint8Array(0), rb: modBytes1 },
    { hb: enc.encode(h2), ab: new Uint8Array(0), rb: modBytes2 },
  ];
  let total = 16;
  for (const r of recs) total += (12 + r.hb.byteLength + r.rb.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(total);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, recs.length, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of recs) {
    dv.setUint32(off, r.hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.rb.byteLength, true);
    off += 12;
    u8.set(r.hb, off); off += r.hb.byteLength;
    u8.set(r.rb, off); off += r.rb.byteLength;
    off = (off + 3) & ~3;
  }

  const cache = createPersistentCodeCache({
    maxEntries: 16,
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: 2 }),
  });
  await cache.ready;
  assert.equal(cache.getStats().retainedBytes, modBytes1.length + modBytes2.length);

  const guestSab = new SharedArrayBuffer(64);
  const sabView1 = new Uint8Array(guestSab, 0, modBytes1.length);
  sabView1.set(modBytes1);
  const sabView2 = new Uint8Array(guestSab, 16, modBytes2.length);
  sabView2.set(modBytes2);

  const m1 = cache.getOrCompile(sabView1);
  const m2 = cache.getOrCompile(sabView2);
  assert.ok(m1 instanceof WebAssembly.Module);
  assert.ok(m2 instanceof WebAssembly.Module);
  const st = cache.getStats();
  assert.equal(st.lazyMaterializations, 2);
  assert.equal(st.hits, 2);
  assert.equal(st.misses, 0);
  assert.equal(st.retainedBytes, 0);
  await cache.close();
});

test("build-code-arena-runtime triggers cross-worker rebuild when mirrorEntry.rows.size >= 1024 and packed.count < 1024", async () => {
  const { execFileSync } = await import("node:child_process");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", "scripts/build-code-arena-runtime.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
stub = '''switch (message.type) {
                        case "worker_exit": {
                            break;
                        }
}'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": i1 == i2,
    "hasHostDispatch": "handleCodeCacheHostMessage(message);" in i1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasHostDispatch, true);
  const hostSrc = fs.readFileSync(new URL(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.ok(hostSrc.includes("(mirrorRows >= 1024 && packed.count < 1024)"));
});

test("PersistentCodeCache evictIdleModules drops byte-released and shared modules after idleMs and re-materializes from callerBytes", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const modBytes1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  const modBytes2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00]);
  const h1 = hashWasmBytes(modBytes1);
  const h2 = hashWasmBytes(modBytes2);
  const sharedMod2 = new WebAssembly.Module(modBytes2);

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxEntries: 16,
    idleModuleEvictMs: 500,
    now: () => fakeNow,
    onPersist: () => {},
  });
  await cache.ready;

  // 1. Compile modBytes1 and flush via onPersist (which releases entry.bytes = null)
  const m1 = cache.getOrCompile(modBytes1);
  assert.ok(m1 instanceof WebAssembly.Module);
  await cache.flush();
  assert.equal(cache.getStats().retainedBytes, 0);

  // 2. Hydrate sharedMod2 (which also has bytes = null, packedU8 = null)
  assert.equal(cache.hydrateCompiledModules([[h2, sharedMod2]]), 1);

  // Within idle grace window -> 0 drops
  assert.equal(cache.evictIdleModules(fakeNow + 100, 500), 0);

  // Past idle window -> both byte-released and shared modules are dropped
  fakeNow = 2000;
  assert.equal(cache.evictIdleModules(fakeNow, 500), 2);
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 2);
  assert.equal(cache.get(h1), undefined);
  assert.equal(cache.get(h2), undefined);

  // Re-materializes seamlessly from callerBytes on subsequent getOrCompile
  const m1Again = cache.getOrCompile(modBytes1);
  const m2Again = cache.getOrCompile(modBytes2);
  assert.ok(m1Again instanceof WebAssembly.Module);
  assert.ok(m2Again instanceof WebAssembly.Module);
  assert.equal(cache.getStats().lazyMaterializations, 2);
  assert.equal(cache.getStats().misses, 1);

  await cache.close();
});

test("PersistentCodeCache maybeCheckIdleModules protects hot reused modules during compilation bursts while dropping cold ones", async () => {
  const { createPersistentCodeCache } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, tag & 0xff]);
  const hotBytes = makeMod(1);
  const coldBytes = makeMod(2);

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxEntries: 256,
    idleModuleEvictMs: 1000,
    now: () => fakeNow,
  });
  await cache.ready;

  // Populate hotBytes (hits >= 2) and coldBytes (0 hits)
  cache.getOrCompile(hotBytes);
  cache.getOrCompile(hotBytes);
  cache.getOrCompile(hotBytes);
  cache.getOrCompile(coldBytes);

  // Advance clock past idleModuleEvictMs (1000ms) but < 4x hot grace (4000ms)
  // and trigger 64+ cold compiles to invoke maybeCheckIdleModules().
  fakeNow = 2500;
  for (let i = 10; i < 80; i++) {
    cache.getOrCompile(makeMod(i));
  }

  // Cold entry was dropped (idleModuleDrops >= 1), while hot entry stayed compiled (0 lazyMaterializations).
  assert.ok(cache.getStats().gcStats.idleModuleDrops >= 1);
  assert.ok(cache.getOrCompile(hotBytes) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().lazyMaterializations, 0);

  // Past 4x hot grace window, automatic sweep drops hotBytes too to bound RSS.
  fakeNow = 7000;
  for (let i = 80; i < 150; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.ok(cache.getOrCompile(hotBytes) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().lazyMaterializations, 1);

  await cache.close();
});

test("build-code-arena-runtime triggers modCount < 1024 one-shot rehydrate and weights precompiled modules >= 2", async () => {
  const { execFileSync } = await import("node:child_process");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", "scripts/build-code-arena-runtime.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
w_stub = '''import { createGeneratedCodeImports } from "./code-arena/GeneratedCodeImports.js";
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
w1, wch1 = m.patch_compiled_worker_js(w_stub)
w2, wch2 = m.patch_compiled_worker_js(w1)
i_stub = '''switch (message.type) {
                        case "worker_exit": {
                            break;
                        }
}'''
i1, ich1 = m.patch_compiled_index_js(i_stub)
i2, ich2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "wch1": wch1,
    "wch2": wch2,
    "wsame": w1 == w2,
    "ich1": ich1,
    "ich2": ich2,
    "isame": i1 == i2,
    "hasModCount1024": "(hd.modCount || 0) >= 1024" in w1,
    "hasHostDispatch": "handleCodeCacheHostMessage(message);" in i1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.wch1, true);
  assert.equal(res.wch2, false);
  assert.equal(res.wsame, true);
  assert.equal(res.ich1, true);
  assert.equal(res.ich2, false);
  assert.equal(res.isame, true);
  assert.equal(res.hasModCount1024, true);
  assert.equal(res.hasHostDispatch, true);
  const hostSrc = fs.readFileSync(new URL(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.ok(hostSrc.includes("Math.max(modMap.__hits.get(key) || 0, hitScore, 2)"));
});

test("PersistentCodeCache re-hydrates from host at 32 and 128 misses when initial hydration was sparse (< 4096 rows) or all_early_keys", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);

  const sharedBytesList = Array.from({ length: 10 }, (_, i) => makeMod(1000 + i));
  const sharedCompiled = sharedBytesList.map((b) => [hashWasmBytes(b), new WebAssembly.Module(b)]);

  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 512,
    hydrateFromHost: async () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        return { rows: [] };
      }
      if (hostCalls === 2) {
        return {
          deltaRows: sharedBytesList.slice(0, 5).map((b) => ({ hash: hashWasmBytes(b), abiKey: "", bytes: b })),
        };
      }
      return {
        compiledModules: sharedCompiled.slice(5),
      };
    },
  });
  await cache.ready;
  assert.equal(hostCalls, 1);

  for (let i = 0; i < 32; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 20));
  assert.equal(hostCalls, 2);

  for (const b of sharedBytesList.slice(0, 5)) {
    assert.ok(cache.getOrCompile(b) instanceof WebAssembly.Module);
  }

  for (let i = 32; i < 128; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 20));
  assert.equal(hostCalls, 3);

  for (const b of sharedBytesList.slice(5)) {
    assert.ok(cache.getOrCompile(b) instanceof WebAssembly.Module);
  }
  const st = cache.getStats();
  assert.equal(st.hits, 10);
  assert.equal(st.misses, 128);
  assert.equal(st.sharedModuleHits, 5);
  assert.equal(st.hydrateDebug.skipReason, null);

  await cache.close();
});

test("PersistentCodeCache re-hydrates at 256 misses when ready settled late or initial retries returned empty", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const sharedModBytes = makeMod(5001);
  const sharedHash = hashWasmBytes(sharedModBytes);

  let releaseReady;
  const readyGate = new Promise((resolve) => {
    releaseReady = resolve;
  });
  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 1024,
    hydrateFromHost: async () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        await readyGate;
        return { rows: [] };
      }
      return {
        deltaRows: [{ hash: sharedHash, abiKey: "", bytes: sharedModBytes }],
      };
    },
  });

  // First 150 misses occur while ready is still pending (!readySettled)
  for (let i = 0; i < 150; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(hostCalls, 1);

  releaseReady();
  await cache.ready;

  // By miss 256, maybeRehydrateFromHost() triggers and absorbs sharedModBytes
  for (let i = 150; i < 256; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 20));
  assert.equal(hostCalls, 2);
  assert.ok(cache.getOrCompile(sharedModBytes) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().misses, 256);
  assert.equal(cache.getStats().rehydrateAttempts, 1);
  assert.equal(cache.getStats().rehydrateHits, 1);

  cache.clear();
  assert.equal(cache.getStats().rehydrateAttempts, 0);
  assert.equal(cache.getStats().rehydrateHits, 0);

  await cache.close();
});

test("PersistentCodeCache keeps rehydrating past 4 attempts when skipReason=all_early_keys and hydratedEntries<4096", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hashBytes: enc.encode(r.hash),
      bytes: r.bytes,
    }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const earlyMods = Array.from({ length: 128 }, (_, i) => makeMod(10000 + i));
  const earlyPacked = packRows(earlyMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const siblingMods = Array.from({ length: 16 }, (_, i) => makeMod(20000 + i));
  const siblingDelta = siblingMods.map((b) => ({ hash: hashWasmBytes(b), abiKey: "", bytes: b }));

  let hostCalls = 0;
  let siblingPublished = false;
  const cache = createPersistentCodeCache({
    maxEntries: 8192,
    hydrateFromHost: async () => {
      hostCalls += 1;
      if (siblingPublished) {
        return { deltaRows: siblingDelta };
      }
      return {
        sharedBuffer: earlyPacked,
        count: 128,
      };
    },
  });

  // Populate all 128 early keys before ready settles so initial packed hydration hits skipReason="all_early_keys"
  for (const b of earlyMods) {
    cache.getOrCompile(b);
  }
  await cache.ready;
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");
  assert.equal(cache.getStats().hydrateDebug.rowCount, 128);

  // Misses 256, 512, 768, 1024, 1280 all occur before sibling publishes (5 rehydrate attempts > old cap of 4)
  let nextMissTag = 1;
  const runMisses = async (targetMisses) => {
    while (cache.getStats().misses < targetMisses) {
      cache.getOrCompile(makeMod(nextMissTag++));
    }
    await new Promise((resolve) => setTimeout(resolve, 10));
  };

  await runMisses(256);
  await runMisses(512);
  await runMisses(768);
  await runMisses(1024);
  await runMisses(1280);

  assert.equal(cache.getStats().rehydrateAttempts, 5);
  assert.equal(cache.getStats().rehydrateHits, 0);
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");

  // Sibling publishes; at next 256-miss interval (1536), worker rehydrates and clears skipReason
  siblingPublished = true;
  await runMisses(1536);

  const st = cache.getStats();
  assert.equal(st.rehydrateAttempts, 6);
  assert.equal(st.rehydrateHits, 1);
  assert.equal(st.hydrateDebug.skipReason, null);
  const hitsBefore = st.hits;
  for (const b of siblingMods) {
    assert.ok(cache.getOrCompile(b) instanceof WebAssembly.Module);
  }
  assert.equal(cache.getStats().hits, hitsBefore + siblingMods.length);
  assert.equal(hostCalls, 7);

  await cache.close();
});

test("PersistentCodeCache supersedes wedged rehydrateInFlight after rehydrateStaleMs", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const sharedMod = makeMod(30001);

  let fakeNow = 1000;
  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 1024,
    rehydrateStaleMs: 5000,
    now: () => fakeNow,
    hydrateFromHost: () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        return Promise.resolve({ rows: [] });
      }
      if (hostCalls === 2) {
        // Hung RPC that never settles
        return new Promise(() => {});
      }
      return Promise.resolve({
        deltaRows: [{ hash: hashWasmBytes(sharedMod), abiKey: "", bytes: sharedMod }],
      });
    },
  });

  await cache.ready;
  for (let i = 0; i < 32; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // At 128 misses (only 100ms later), wedged in-flight call still blocks retry
  fakeNow += 100;
  for (let i = 32; i < 128; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // Advance past rehydrateStaleMs and hit 256 misses -> supersedes hung call
  fakeNow += 5000;
  for (let i = 128; i < 256; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 10));

  const st = cache.getStats();
  assert.equal(st.rehydrateAttempts, 2);
  assert.equal(st.rehydrateHits, 1);
  assert.ok(cache.getOrCompile(sharedMod) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);

  await cache.close();
});

test("PersistentCodeCache shares lazily materialized modules to host pool and sibling with >=4096 lazy rows rehydrates them as sharedModuleHits", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hashBytes: enc.encode(r.hash),
      bytes: r.bytes,
    }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const packedCount = 4096;
  const allMods = Array.from({ length: packedCount }, (_, i) => makeMod(40000 + i));
  const packedSab = packRows(allMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const hostPool = new Map();

  // Worker 1: hydrates 4096 lazy entries, lazily materializes first 8, and publishes via onModuleCompiled
  const worker1 = createPersistentCodeCache({
    maxEntries: 8192,
    onModuleCompiled: (hash, mod) => {
      if (!hostPool.has(hash) && hostPool.size < 4096) {
        hostPool.set(hash, mod);
      }
    },
    hydrateFromHost: async () => ({ sharedBuffer: packedSab, count: packedCount }),
  });
  await worker1.ready;

  for (let i = 0; i < 8; i++) {
    assert.ok(worker1.getOrCompile(allMods[i]) instanceof WebAssembly.Module);
  }
  assert.equal(worker1.getStats().lazyMaterializations, 8);
  assert.equal(hostPool.size, 8);

  // Worker 2: hydrates 4096 lazy entries (modCount=0 initially), then after 32 misses rehydrates hostPool
  let worker2HostCalls = 0;
  const worker2 = createPersistentCodeCache({
    maxEntries: 8192,
    hydrateFromHost: async () => {
      worker2HostCalls += 1;
      if (worker2HostCalls === 1) {
        return { sharedBuffer: packedSab, count: packedCount };
      }
      return { compiledModules: Array.from(hostPool.entries()) };
    },
  });
  await worker2.ready;
  assert.equal(worker2.getStats().hydratedEntries, packedCount);
  assert.equal(worker2.getStats().hydrateDebug.modCount, 0);

  for (let i = 0; i < 32; i++) {
    worker2.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 15));

  assert.equal(worker2.getStats().rehydrateAttempts, 1);
  assert.equal(worker2.getStats().rehydrateHits, 1);
  assert.equal(worker2.getStats().hydrateDebug.modCount, 8);

  for (let i = 0; i < 8; i++) {
    assert.ok(worker2.getOrCompile(allMods[i]) instanceof WebAssembly.Module);
  }
  const st2 = worker2.getStats();
  assert.equal(st2.sharedModuleHits, 8);
  assert.equal(st2.lazyMaterializations, 0);

  await worker1.close();
  await worker2.close();
});

test("PersistentCodeCache passes rehydrate metadata to hydrateFromHost and low-hydration worker absorbs post-rebuild packed entries", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const { execFileSync } = await import("node:child_process");
  const path = await import("node:path");
  const { fileURLToPath } = await import("node:url");

  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hashBytes: enc.encode(r.hash),
      bytes: r.bytes,
    }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const initialMods = Array.from({ length: 399 }, (_, i) => makeMod(50000 + i));
  const initialSab = packRows(initialMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const rebuiltMods = Array.from({ length: 2400 }, (_, i) => makeMod(50000 + i));
  const rebuiltSab = packRows(rebuiltMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));

  const seenInfos = [];
  let hostRebuilt = false;
  const cache = createPersistentCodeCache({
    maxEntries: 24576,
    hydrateFromHost: async (info) => {
      seenInfos.push(info ?? null);
      if (!hostRebuilt) {
        return { sharedBuffer: initialSab, count: initialMods.length };
      }
      return { sharedBuffer: rebuiltSab, count: rebuiltMods.length };
    },
  });

  await cache.ready;
  assert.equal(seenInfos[0], null);
  assert.equal(cache.getStats().hydratedEntries, 399);

  hostRebuilt = true;
  for (let i = 0; i < 32; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 20));

  assert.equal(seenInfos.length, 2);
  assert.deepEqual(seenInfos[1], {
    rehydrate: true,
    hydratedEntries: 399,
    rowCount: 399,
    modCount: 0,
  });
  const st = cache.getStats();
  assert.equal(st.rehydrateAttempts, 1);
  assert.equal(st.rehydrateHits, 1);
  assert.equal(st.hydratedEntries, rebuiltMods.length);
  assert.ok(cache.getOrCompile(rebuiltMods[2000]) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);
  await cache.close();

  const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const script = path.join(root, "scripts", "build-code-arena-runtime.py");
  const pyOut = execFileSync(
    "python3",
    [
      "-c",
      `import importlib.util, json
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(script)})
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
stub = '''switch (message.type) {
                        case "worker_exit": {
                            break;
                        }
}'''
i1, ch1 = m.patch_compiled_index_js(stub)
i2, ch2 = m.patch_compiled_index_js(i1)
print(json.dumps({
    "ch1": ch1,
    "ch2": ch2,
    "same": i1 == i2,
    "hasHostDispatch": "handleCodeCacheHostMessage(message);" in i1,
}))`,
    ],
    { encoding: "utf8" },
  );
  const res = JSON.parse(pyOut);
  assert.equal(res.ch1, true);
  assert.equal(res.ch2, false);
  assert.equal(res.same, true);
  assert.equal(res.hasHostDispatch, true);
  const hostSrc = fs.readFileSync(new URL(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  assert.ok(hostSrc.includes("message.rehydrate === true && packed.dirtyOps >= 1024"));
});

test("PersistentCodeCache stuck on skipReason=all_early_keys (rowCount=128) ingests newly published packed rows once host count grows", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hashBytes: enc.encode(r.hash),
      bytes: r.bytes,
    }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const earlyMods = Array.from({ length: 128 }, (_, i) => makeMod(60000 + i));
  const smallSab = packRows(earlyMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const grownMods = Array.from({ length: 640 }, (_, i) => makeMod(60000 + i));
  const grownSab = packRows(grownMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));

  let hostGrown = false;
  const cache = createPersistentCodeCache({
    maxEntries: 8192,
    hydrateFromHost: async () => {
      if (!hostGrown) {
        return { sharedBuffer: smallSab, count: 128 };
      }
      return { sharedBuffer: grownSab, count: 640 };
    },
  });

  // Pre-compile all 128 early keys before ready settles -> skipReason: "all_early_keys"
  for (const b of earlyMods) {
    cache.getOrCompile(b);
  }
  await cache.ready;
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");
  assert.equal(cache.getStats().hydrateDebug.rowCount, 128);
  assert.equal(cache.getStats().hydratedEntries, 0);

  // Host grows to 640 packed rows; at 256 misses rehydration pulls 512+ new entries
  hostGrown = true;
  for (let i = 0; i < 128; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 20));

  const st = cache.getStats();
  assert.equal(st.rehydrateHits > 0, true);
  assert.equal(st.hydratedEntries >= 512, true);
  assert.equal(st.hydrateDebug.skipReason, null);
  assert.equal(st.hydrateDebug.rowCount, 640);
  assert.ok(cache.getOrCompile(grownMods[500]) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);

  await cache.close();
});

test("PersistentCodeCache recovers from rowCount=128/deltaCount=256 all_early_keys and fires deferred rehydratePending once in-flight clears", async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import("@wasys-dev/code-arena/PersistentCodeCache.mjs");
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hashBytes: enc.encode(r.hash),
      bytes: r.bytes,
    }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const earlyPackedMods = Array.from({ length: 128 }, (_, i) => makeMod(70000 + i));
  const deltaMods = Array.from({ length: 256 }, (_, i) => makeMod(71000 + i));
  const fullPackedMods = [
    ...earlyPackedMods,
    ...deltaMods,
    ...Array.from({ length: 640 }, (_, i) => makeMod(72000 + i)),
  ];
  const smallSab = packRows(earlyPackedMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const fullSab = packRows(fullPackedMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const deltaRows = deltaMods.map((b) => ({ hash: hashWasmBytes(b), abiKey: "", bytes: b }));

  let releaseSlowAttempt;
  const slowGate = new Promise((resolve) => {
    releaseSlowAttempt = resolve;
  });
  let hostCalls = 0;
  let hostRebuilt = false;

  const cache = createPersistentCodeCache({
    maxEntries: 24576,
    hydrateFromHost: async () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        return { sharedBuffer: smallSab, count: 128, deltaRows };
      }
      if (hostCalls === 2) {
        await slowGate;
        return { sharedBuffer: smallSab, count: 128 };
      }
      if (hostRebuilt) {
        return { sharedBuffer: fullSab, count: fullPackedMods.length };
      }
      return { sharedBuffer: smallSab, count: 128 };
    },
  });

  for (const b of earlyPackedMods) {
    cache.getOrCompile(b);
  }
  await cache.ready;
  assert.equal(cache.getStats().hydratedEntries, 256);

  // Trigger attempt 1 at 128 -> 256 misses (actually 128 early + 128 misses = 256)
  // Actually earlyMods were 128 misses already; 256th miss triggers attempt 1 (slowGate)
  for (let i = 0; i < 128; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // Hit 512 misses while attempt 1 is still in-flight -> sets rehydratePending
  for (let i = 128; i < 384; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // Release slow attempt 1 (returns smallSab -> skipReason: "all_early_keys") and rebuild host
  releaseSlowAttempt();
  await new Promise((resolve) => setTimeout(resolve, 15));
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");

  hostRebuilt = true;
  // Next miss (513, non-256 boundary) fires deferred rehydratePending and ingests fullSab
  cache.getOrCompile(makeMod(9999));
  await new Promise((resolve) => setTimeout(resolve, 20));

  const st = cache.getStats();
  assert.equal(st.rehydrateAttempts, 2);
  assert.equal(st.rehydrateHits, 1);
  assert.equal(st.hydrateDebug.skipReason, null);
  assert.equal(st.hydratedEntries, 256 + 640);
  assert.ok(cache.getOrCompile(fullPackedMods[fullPackedMods.length - 1]) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);

  await cache.close();
});

test("createWasmModuleGcNudger backs off patience when collected=0 and skips redundant nudges without new releases", () => {
  const nudgeTimes = [];
  let clock = 1000;
  const nudger = createWasmModuleGcNudger({
    nudgeThreshold: 2,
    initialNudgeBytes: 4096,
    maxNudgeBytes: 16384,
    patienceMs: 100,
    maxPatienceMs: 400,
    now: () => clock,
    nudgeFn: (bytes) => nudgeTimes.push([clock, bytes]),
  });

  nudger.onRelease();
  nudger.onRelease();
  assert.equal(nudgeTimes.length, 1);
  assert.deepEqual(nudgeTimes[0], [1000, 4096]);

  // Without new releases, onCompile must not trigger repeated nudges even past patienceMs.
  clock += 500;
  nudger.onCompile({});
  assert.equal(nudgeTimes.length, 1);

  // With a new release at +500ms (>= 100ms initial patience), 2nd nudge fires and doubles bytes.
  nudger.onRelease();
  assert.equal(nudgeTimes.length, 2);
  assert.deepEqual(nudgeTimes[1], [1500, 8192]);

  // Next stall requires 2x patience (200ms): +150ms is too early even with a new release.
  clock += 150;
  nudger.onRelease();
  assert.equal(nudgeTimes.length, 2);

  // At +250ms total (>= 200ms), 3rd nudge fires at maxNudgeBytes (16384).
  clock += 100;
  nudger.onRelease();
  assert.equal(nudgeTimes.length, 3);
  assert.deepEqual(nudgeTimes[2], [1750, 16384]);
});

test("PersistentCodeCache default 180s idleModuleEvictMs and 2048 resident floor prevent mid-boot re-materialization", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxEntries: 2048,
    now: () => fakeNow,
  });
  await cache.ready;

  const firstMod = makeMod(1);
  cache.getOrCompile(firstMod);

  // Advance 90s (past old 60s default, within new 180s default) and compile 100 cold modules.
  fakeNow += 90_000;
  for (let i = 10; i < 110; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);
  assert.ok(cache.getOrCompile(firstMod) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().lazyMaterializations, 0);

  // Even past 180s, automatic sweep preserves resident modules up to the 2048 resident floor.
  fakeNow += 200_000;
  for (let i = 110; i < 600; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);
  assert.ok(cache.getOrCompile(firstMod) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().lazyMaterializations, 0);

  await cache.close();
});

test("PersistentCodeCache default 1800s idleModuleEvictMs, 32768 resident floor, and 512 sweep cap retain warm modules", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff]);
  let fakeNow = 1000;
  const nudges = [];
  const cache = createPersistentCodeCache({
    maxEntries: 65536,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    gcNudger: createWasmModuleGcNudger({
      now: () => fakeNow,
      nudgeFn: (bytes) => nudges.push(bytes),
    }),
    now: () => fakeNow,
  });
  await cache.ready;

  const defaultCache = createPersistentCodeCache();
  assert.equal(defaultCache.getStats().maxEntries, 65536);
  await defaultCache.close();

  const firstMod = makeMod(1);
  cache.getOrCompile(firstMod);

  // Advance 350s (within new 1800s default) and compile 100 modules -> 0 drops.
  fakeNow += 350_000;
  for (let i = 10; i < 110; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);
  cache.getOrCompile(firstMod);
  assert.equal(cache.getStats().lazyMaterializations, 0);

  // Advance past 1800s with 8500 resident modules: still within 32768 resident floor -> 0 idle drops.
  fakeNow += 1_810_000;
  for (let i = 110; i < 8500; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);

  // Populate past 32768 resident modules (33400 total -> 632 excess) and advance 1810s:
  // a single sweep caps drops at 512 and nudges GC once via onReleaseBatch.
  for (let i = 8500; i < 33400; i++) {
    cache.getOrCompile(makeMod(i));
  }
  fakeNow += 1_810_000;
  const nudgesBefore = nudges.length;
  for (let i = 33400; i < 33464; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 512);
  assert.equal(nudges.length - nudgesBefore, 1);

  await cache.close();
});

test("PersistentCodeCache sets rehydratePending when ready settles with hydratedEntries=0 after >=32 misses", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const recoveredMod = makeMod(5001);
  const recoveredRow = { hash: hashWasmBytes(recoveredMod), abiKey: "", bytes: recoveredMod };

  let releaseInitial;
  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 512,
    hydrateFromHost: () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        return new Promise((resolve) => {
          releaseInitial = () => resolve(null);
        });
      }
      return Promise.resolve({ deltaRows: [recoveredRow] });
    },
  });

  // Incur 40 misses (non-256 boundary) while initial ready is still pending.
  for (let i = 0; i < 40; i++) {
    cache.getOrCompile(makeMod(i));
  }
  assert.equal(cache.getStats().rehydrateAttempts, 0);

  // Settle initial ready with null (hydratedEntries=0), then trigger 1 more miss (41, non-checkpoint).
  releaseInitial();
  await cache.ready;
  cache.getOrCompile(makeMod(999));
  await new Promise((resolve) => setTimeout(resolve, 20));

  const st = cache.getStats();
  assert.equal(st.rehydrateAttempts, 1);
  assert.equal(st.rehydrateHits, 1);
  assert.equal(st.hydratedEntries, 1);
  assert.ok(cache.getOrCompile(recoveredMod) instanceof WebAssembly.Module);

  await cache.close();
});

test("PersistentCodeCache applies superseded rehydrate response if event loop delivers it after rehydrateStaleMs", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({ hashBytes: enc.encode(r.hash), bytes: r.bytes }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const earlyMods = Array.from({ length: 128 }, (_, i) => makeMod(60000 + i));
  const earlySab = packRows(earlyMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));
  const fullMods = Array.from({ length: 256 }, (_, i) => makeMod(61000 + i));
  const fullSab = packRows([...earlyMods, ...fullMods].map((b) => ({ hash: hashWasmBytes(b), bytes: b })));

  let fakeNow = 1000;
  let hostCall = 0;
  let resolveDelayedGen1;
  const cache = createPersistentCodeCache({
    maxEntries: 4096,
    rehydrateStaleMs: 5000,
    now: () => fakeNow,
    hydrateFromHost: () => {
      hostCall += 1;
      if (hostCall === 1) {
        return Promise.resolve({ sharedBuffer: earlySab, count: 128 });
      }
      if (hostCall === 2) {
        // Gen 1 rehydrate: host replies with fullSab, but worker's event loop delivers it late.
        return new Promise((resolve) => {
          resolveDelayedGen1 = () => resolve({ sharedBuffer: fullSab, count: 384 });
        });
      }
      // Gen 2 rehydrate returns null (e.g. superseded/timed out)
      return Promise.resolve(null);
    },
  });

  for (const b of earlyMods) cache.getOrCompile(b);
  await cache.ready;
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");

  // Trigger Gen 1 at miss 256
  for (let i = 0; i < 128; i++) cache.getOrCompile(makeMod(i));
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // Advance past rehydrateStaleMs and trigger Gen 2 at miss 512 (superseding Gen 1)
  fakeNow += 6000;
  for (let i = 128; i < 384; i++) cache.getOrCompile(makeMod(i));
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 2);

  // Now Gen 1's delayed fullSab response arrives on the event loop -> must still be applied!
  resolveDelayedGen1();
  await new Promise((resolve) => setTimeout(resolve, 15));

  const st = cache.getStats();
  assert.equal(st.rehydrateHits, 1);
  assert.equal(st.hydrateDebug.skipReason, null);
  assert.equal(st.hydrateDebug.rowCount, 384);
  assert.ok(cache.getOrCompile(fullMods[fullMods.length - 1]) instanceof WebAssembly.Module);

  await cache.close();
});

test("PersistentCodeCache sets rehydratePending for hydratedEntries<=512 after misses>=16 and defaults rehydrateStaleMs=35000", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const initialMod = makeMod(7001);
  const laterMod = makeMod(7002);
  const initialRow = { hash: hashWasmBytes(initialMod), abiKey: "", bytes: initialMod };
  const laterRow = { hash: hashWasmBytes(laterMod), abiKey: "", bytes: laterMod };

  let fakeNow = 1000;
  let releaseInitial;
  let releaseRehydrate;
  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 2048,
    now: () => fakeNow,
    hydrateFromHost: () => {
      hostCalls += 1;
      if (hostCalls === 1) {
        return new Promise((resolve) => {
          releaseInitial = () => resolve({ deltaRows: [initialRow] });
        });
      }
      return new Promise((resolve) => {
        releaseRehydrate = () => resolve({ deltaRows: [laterRow] });
      });
    },
  });

  // 20 misses while ready is still pending
  for (let i = 0; i < 20; i++) cache.getOrCompile(makeMod(i));
  assert.equal(cache.getStats().rehydrateAttempts, 0);

  // Ready settles with hydratedEntries=1 (<=512) -> next miss (21) immediately triggers rehydrate
  releaseInitial();
  await cache.ready;
  cache.getOrCompile(makeMod(900));
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  // Advance 20s (< 35s default rehydrateStaleMs) and hit 256 misses -> does NOT supersede in-flight request
  fakeNow += 20_000;
  for (let i = 20; i < 260; i++) cache.getOrCompile(makeMod(i));
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateAttempts, 1);

  releaseRehydrate();
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.equal(cache.getStats().rehydrateHits, 1);
  assert.ok(cache.getOrCompile(laterMod) instanceof WebAssembly.Module);

  await cache.close();
});

test("PersistentCodeCache backs off and stops redundant zero-hit rehydrate attempts under persistent all_early_keys", async () => {
  const makeMod = (tag) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff]);
  const packRows = (rows) => {
    const enc = new TextEncoder();
    const encoded = rows.map((r) => ({ hashBytes: enc.encode(r.hash), bytes: r.bytes }));
    let totalBytes = 16;
    for (const r of encoded) {
      totalBytes = (totalBytes + 12 + r.hashBytes.byteLength + r.bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };
  const earlyMods = Array.from({ length: 128 }, (_, i) => makeMod(10000 + i));
  const earlyPacked = packRows(earlyMods.map((b) => ({ hash: hashWasmBytes(b), bytes: b })));

  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 8192,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    hydrateFromHost: async () => {
      hostCalls += 1;
      return { sharedBuffer: earlyPacked, count: 128 };
    },
  });

  // Populate all 128 early keys before ready settles -> skipReason="all_early_keys"
  for (const b of earlyMods) {
    cache.getOrCompile(b);
  }
  await cache.ready;
  assert.equal(cache.getStats().hydrateDebug.skipReason, "all_early_keys");

  let nextMissTag = 1;
  const runMisses = async (targetMisses) => {
    while (cache.getStats().misses < targetMisses) {
      cache.getOrCompile(makeMod(nextMissTag++));
    }
    await new Promise((resolve) => setTimeout(resolve, 10));
  };

  // Attempts 1..5 at 129, 257, 513, 769, 1025 (with 1280 queuing rehydratePending),
  // then exponential backoff: 1281 (6, 1536 queues pending at step=512), 1537 (7, 1792 skipped at step=1024),
  // 2048 (8, step=1024), and stopped at >= 8 consecutive zero-hit attempts.
  for (const m of [256, 512, 768, 1024, 1280]) {
    await runMisses(m);
  }
  assert.equal(cache.getStats().rehydrateAttempts, 5);

  await runMisses(1536);
  assert.equal(cache.getStats().rehydrateAttempts, 6);
  await runMisses(1792);
  assert.equal(cache.getStats().rehydrateAttempts, 7);

  for (const m of [2048, 2304, 2560, 2816, 3072, 3328, 3584, 3840]) {
    await runMisses(m);
  }
  assert.equal(cache.getStats().rehydrateAttempts, 8);

  // Past 8 consecutive zero-hit attempts, rehydration stops completely.
  for (const m of [4096, 5120, 6144, 8192]) {
    await runMisses(m);
  }
  assert.equal(cache.getStats().rehydrateAttempts, 8);
  assert.equal(cache.getStats().rehydrateHits, 0);
  assert.equal(hostCalls, 9); // 1 initial + 8 rehydrate attempts

  await cache.close();
});

test("PersistentCodeCache Round 2 warm start at 26000 entries hydrates with 0 evictions and enforces 8192 idle resident floor", async () => {
  const N = 26000;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeMod(i);
    const hashBytes = enc.encode(hashWasmBytes(bytes));
    rows.push({ hashBytes, bytes });
    totalBytes = (totalBytes + 12 + hashBytes.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off + 0, r.hashBytes.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hashBytes, off);
    off += r.hashBytes.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: N }),
    idleModuleEvictMs: 300_000,
    idleMinResidentModules: 8192,
    now: () => fakeNow,
  });
  await cache.ready;

  const stReady = cache.getStats();
  assert.equal(stReady.maxEntries, 65536);
  assert.equal(stReady.entries, N);
  assert.equal(stReady.hydratedEntries, N);
  assert.equal(stReady.evictions, 0);
  assert.equal(stReady.lazyMaterializations, 0);

  // Materialize 8250 modules (> 8192 resident floor); hit module 0 twice so it stays hot.
  cache.getOrCompile(rows[0].bytes);
  cache.getOrCompile(rows[0].bytes);
  for (let i = 1; i < 8250; i++) {
    cache.getOrCompile(rows[i].bytes);
  }
  assert.equal(cache.getStats().lazyMaterializations, 8250);
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);

  // Advance past default 300s idleModuleEvictMs and trigger maybeCheckIdleModules (every 64 accesses).
  fakeNow += 310_000;
  for (let i = 0; i < 64; i++) {
    cache.getOrCompile(rows[1].bytes);
  }
  const stSwept = cache.getStats();
  assert.equal(stSwept.gcStats.idleModuleDrops, 8250 - 8192);

  // Hot module 0 remained resident (no extra lazyMaterializations).
  const matsBefore = stSwept.lazyMaterializations;
  cache.getOrCompile(rows[0].bytes);
  assert.equal(cache.getStats().lazyMaterializations, matsBefore);

  await cache.close();
});

test("PersistentCodeCache preserves exact bytesSaved, lazyMaterializations, and sharedModuleHits invariants at >=10000 hits", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff,
    ]);
  const lazyMods = Array.from({ length: 200 }, (_, i) => makeMod(i));
  const sharedMods = Array.from({ length: 100 }, (_, i) => makeMod(1000 + i));
  const deltaRows = lazyMods.map((b) => ({ hash: hashWasmBytes(b), abiKey: "", bytes: b }));
  const compiledModules = sharedMods.map((b) => [hashWasmBytes(b), { shared: true, len: b.byteLength }]);

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxEntries: 4096,
    compileModule: (bytes) => {
      fakeNow += 0.25;
      return { compiled: true, len: bytes.byteLength };
    },
    hydrateFromHost: async () => ({ deltaRows, compiledModules }),
    now: () => fakeNow,
  });
  await cache.ready;

  let expectedBytesSaved = 0;
  // 6,000 hits across 200 lazy modules (each lazy entry materializes once)
  for (let i = 0; i < 6000; i++) {
    const b = lazyMods[i % lazyMods.length];
    cache.getOrCompile(b);
    expectedBytesSaved += b.byteLength;
  }
  // 6,000 hits across 100 shared modules (both mem.get and lastEntry MRU fast-path)
  for (let i = 0; i < 6000; i++) {
    const b = sharedMods[i < 1000 ? 0 : i % sharedMods.length];
    cache.getOrCompile(b);
    expectedBytesSaved += b.byteLength;
  }
  cache.flushSync();

  const st = cache.getStats();
  assert.equal(st.hits, 12000);
  assert.equal(st.misses, 0);
  assert.equal(st.lazyMaterializations, 200);
  assert.equal(st.sharedModuleHits, 6000);
  assert.equal(st.bytesSaved, expectedBytesSaved);
  assert.equal(st.lazyMaterializeMs, 200 * 0.25);
  assert.ok(st.totalHashMs >= 0 && Number.isFinite(st.totalHashMs));

  await cache.close();
});

test("PersistentCodeCache Round 2 warm start at 26000 packed + 8192 compiledModules incurs zero redundant writes or rehydrates", async () => {
  const N = 26000;
  const MOD_N = 8192;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeMod(i);
    const hash = hashWasmBytes(bytes);
    const hashBytes = enc.encode(hash);
    rows.push({ hash, hashBytes, bytes });
    totalBytes = (totalBytes + 12 + hashBytes.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off + 0, r.hashBytes.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hashBytes, off);
    off += r.hashBytes.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }
  const compiledModules = rows.slice(0, MOD_N).map((r) => [r.hash, { precompiled: true }]);

  let persistCalls = 0;
  let hostCalls = 0;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    onPersist: () => {
      persistCalls += 1;
    },
    hydrateFromHost: async () => {
      hostCalls += 1;
      return { sharedBuffer: sab, count: N, compiledModules };
    },
  });
  await cache.ready;

  const stReady = cache.getStats();
  assert.equal(stReady.entries, N);
  assert.equal(stReady.hydratedEntries, N);
  assert.equal(stReady.evictions, 0);
  assert.equal(stReady.hydrateDebug.modCount, MOD_N);

  for (let i = 0; i < MOD_N; i++) {
    cache.getOrCompile(rows[i].bytes);
  }
  for (let i = MOD_N; i < MOD_N + 100; i++) {
    cache.getOrCompile(rows[i].bytes);
  }
  cache.flushSync();

  const stAfter = cache.getStats();
  assert.equal(stAfter.sharedModuleHits, MOD_N);
  assert.equal(stAfter.lazyMaterializations, 100);
  assert.equal(stAfter.misses, 0);
  assert.equal(stAfter.rehydrateAttempts, 0);
  assert.equal(persistCalls, 0);
  assert.equal(hostCalls, 1);

  await cache.close();
});

test("PersistentCodeCache defaults maxTotalBytes to null (Infinity) and evictIfNeeded trims strictly to byteCap without over-eviction", async () => {
  const defaultCache = createPersistentCodeCache();
  assert.equal(defaultCache.getStats().maxTotalBytes, null);
  assert.equal(defaultCache.getStats().maxEntries, 65536);
  await defaultCache.close();

  // Simulate 1 KiB entries hitting a 100 KiB byteCap: evicts 1-by-1 strictly to <= byteCap (0 over-eviction)
  const makeSizedMod = (tag, targetLen) => {
    const buf = new Uint8Array(targetLen);
    buf.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00]);
    buf[11] = tag & 0xff;
    buf[12] = (tag >> 8) & 0xff;
    return buf;
  };
  const modSize = 1024;
  const cache = createPersistentCodeCache({
    maxEntries: 32768,
    maxTotalBytes: 100 * modSize,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
  });
  await cache.ready;

  for (let i = 0; i < 120; i++) {
    cache.getOrCompile(makeSizedMod(i, modSize));
  }
  const st = cache.getStats();
  assert.equal(st.entries, 100);
  assert.equal(st.totalBytes, 100 * modSize);
  assert.equal(st.evictions, 20);

  await cache.close();
});

test("PersistentCodeCache hydrateFromPackedBuffer and materializeEntry handle 25500 entries and 3300 lazy materializations cleanly", async () => {
  const N = 25500;
  const MAT_N = 3300;
  // Valid minimal Wasm module: magic + version + custom section (id=0, len=5, 5 payload bytes)
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x05, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff, 0x01,
    ]);
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeMod(i);
    const hash = hashWasmBytes(bytes);
    const hashBytes = enc.encode(hash);
    rows.push({ hash, hashBytes, bytes });
    totalBytes = (totalBytes + 12 + hashBytes.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off + 0, r.hashBytes.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hashBytes, off);
    off += r.hashBytes.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }

  let emitted = 0;
  const cache = createPersistentCodeCache({
    onModuleCompiled: () => {
      emitted += 1;
    },
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: N }),
  });
  await cache.ready;

  const stReady = cache.getStats();
  assert.equal(stReady.entries, N);
  assert.equal(stReady.evictions, 0);
  assert.equal(stReady.lazyMaterializations, 0);
  assert.equal(stReady.retainedBytes, N * 15);

  // Materialize half via getOrCompile(callerBytes) and half via get(hash) (packedU8 -> compileScratchBuf)
  for (let i = 0; i < MAT_N / 2; i++) {
    assert.ok(cache.getOrCompile(rows[i].bytes) instanceof WebAssembly.Module);
  }
  for (let i = MAT_N / 2; i < MAT_N; i++) {
    assert.ok(cache.get(rows[i].hash) instanceof WebAssembly.Module);
  }

  const stAfter = cache.getStats();
  assert.equal(stAfter.lazyMaterializations, MAT_N);
  assert.equal(stAfter.misses, 0);
  assert.equal(stAfter.retainedBytes, (N - MAT_N) * 15);
  assert.equal(emitted, MAT_N);

  await cache.close();
});

test("PersistentCodeCache batches 300-miss persistEntry/flushSync into <=64-op chunks and never clamps 65536/Infinity defaults", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff,
    ]);

  const batchSizes = [];
  let totalPersistedOps = 0;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: (batch) => {
      batchSizes.push(batch.ops.length);
      totalPersistedOps += batch.ops.length;
    },
  });
  await cache.ready;

  assert.equal(cache.getStats().maxEntries, 65536);
  assert.equal(cache.getStats().maxTotalBytes, null);

  for (let i = 0; i < 300; i++) {
    cache.getOrCompile(makeMod(i));
  }
  cache.flushSync();
  const batchesAfterFirstFlush = batchSizes.length;
  cache.flushSync();

  const st = cache.getStats();
  assert.equal(st.misses, 300);
  assert.equal(st.stores, 300);
  assert.equal(totalPersistedOps, 300);
  assert.deepEqual(batchSizes, [64, 64, 64, 64, 44]);
  assert.equal(batchSizes.length, batchesAfterFirstFlush);
  assert.equal(st.idbDroppedPendingOps, 0);

  await cache.close();
});

test("PersistentCodeCache handles 65536 exact cap and 65538 overflow cleanly across Round 1 -> Round 2", async () => {
  const N = 65536;
  const OVER = 65538;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const enc = new TextEncoder();
  const buildSab = (count) => {
    const rows = [];
    let totalBytes = 16;
    for (let i = 0; i < count; i++) {
      const bytes = makeMod(i);
      const hashBytes = enc.encode(hashWasmBytes(bytes));
      rows.push({ hashBytes, bytes });
      totalBytes = (totalBytes + 12 + hashBytes.byteLength + bytes.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, count, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of rows) {
      dv.setUint32(off + 0, r.hashBytes.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hashBytes, off);
      off += r.hashBytes.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return { sab, rows };
  };

  // Round 1 -> 2 exact 65536 cap: 0 evictions, 0 redundant puts
  const { sab: sabExact, rows: rowsExact } = buildSab(N);
  let r2Puts = 0;
  const r2 = createPersistentCodeCache({
    maxTotalBytes: 512 * 1024 * 1024,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: () => {
      r2Puts += 1;
    },
    hydrateFromHost: async () => ({ sharedBuffer: sabExact, count: N }),
  });
  await r2.ready;
  assert.equal(r2.getStats().entries, N);
  assert.equal(r2.getStats().hydratedEntries, N);
  assert.equal(r2.getStats().evictions, 0);
  r2.getOrCompile(rowsExact[0].bytes);
  r2.getOrCompile(rowsExact[N - 1].bytes);
  r2.flushSync();
  assert.equal(r2.getStats().misses, 0);
  assert.equal(r2Puts, 0);
  await r2.close();

  // Overflow 65538 -> trims 2 oldest, keeps 65536
  const { sab: sabOver } = buildSab(OVER);
  let deleted = 0;
  const rOver = createPersistentCodeCache({
    maxTotalBytes: 512 * 1024 * 1024,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: (batch) => {
      for (const op of batch.ops) {
        if (op.op === "delete") deleted += 1;
      }
    },
    hydrateFromHost: async () => ({ sharedBuffer: sabOver, count: OVER }),
  });
  await rOver.ready;
  rOver.flushSync();
  assert.equal(rOver.getStats().entries, N);
  assert.equal(rOver.getStats().hydratedEntries, N);
  assert.equal(rOver.getStats().evictions, OVER - N);
  assert.equal(deleted, OVER - N);
  await rOver.close();
});

test("PersistentCodeCache keeps exact counts across interleaved 7500 sharedModuleHits, 9200 lazyMaterializations, and flushSync/close teardown", async () => {
  const LAZY_N = 9200;
  const SHARED_N = 7500;
  const COLD_N = 150;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const lazyRows = [];
  const lazyBytes = [];
  for (let i = 0; i < LAZY_N; i++) {
    const bytes = makeMod(i);
    lazyBytes.push(bytes);
    lazyRows.push({ hash: hashWasmBytes(bytes), abiKey: "", bytes });
  }
  const compiledModules = [];
  const sharedBytes = [];
  for (let i = 0; i < SHARED_N; i++) {
    const bytes = makeMod(50000 + i);
    sharedBytes.push({ hash: hashWasmBytes(bytes), bytes });
    compiledModules.push([sharedBytes[i].hash, { shared: true, idx: i }]);
  }

  let persistedCount = 0;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    onPersist: (batch) => {
      persistedCount += batch.ops.length;
    },
    hydrateFromHost: async () => ({ deltaRows: lazyRows, compiledModules }),
  });
  await cache.ready;

  // Interleave get() on shared modules, getOrCompile() on lazy rows, and cold misses
  for (let i = 0; i < LAZY_N; i++) {
    if (i < SHARED_N) {
      if ((i & 1) === 0) {
        assert.ok(cache.get(sharedBytes[i].hash));
      } else {
        assert.ok(cache.getOrCompile(sharedBytes[i].bytes));
      }
    }
    assert.ok(cache.getOrCompile(lazyBytes[i]));
    if (i < COLD_N) {
      cache.getOrCompile(makeMod(90000 + i));
    }
  }

  cache.flushSync();
  await Promise.all([cache.close(), cache.close()]);

  const st = cache.getStats();
  assert.equal(st.lazyMaterializations, LAZY_N);
  assert.equal(st.sharedModuleHits, SHARED_N);
  assert.equal(st.misses, COLD_N);
  assert.equal(persistedCount, COLD_N);
  assert.equal(st.entries, 0);
  assert.equal(st.retainedBytes, 0);
});

test("PersistentCodeCache gcIdleModules drops only cold modules above 8192 floor while retaining sharedModuleHits across 350s", async () => {
  const SHARED_N = 8400;
  const COLD_N = 200;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const sharedBytes = [];
  const compiledModules = [];
  for (let i = 0; i < SHARED_N; i++) {
    const bytes = makeMod(i);
    sharedBytes.push(bytes);
    compiledModules.push([hashWasmBytes(bytes), { shared: true, idx: i }]);
  }

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    hydrateFromHost: async () => ({ compiledModules }),
    idleModuleEvictMs: 300_000,
    idleMinResidentModules: 8192,
    now: () => fakeNow,
  });
  await cache.ready;

  // Compile 200 cold modules (hits = 1, !fromSharedModule) -> total 8600 resident (> 8192 floor)
  for (let i = 0; i < COLD_N; i++) {
    cache.getOrCompile(makeMod(50000 + i));
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);

  // Advance 350s (> 300s cold threshold, < 1200s 4x shared grace) and trigger sweep (64 accesses)
  fakeNow += 350_000;
  for (let i = 0; i < 64; i++) {
    cache.getOrCompile(sharedBytes[0]);
  }

  // Only the 200 cold modules are dropped; all 8400 shared modules stay resident
  assert.equal(cache.getStats().gcStats.idleModuleDrops, COLD_N);

  for (let i = 0; i < SHARED_N; i++) {
    assert.ok(cache.getOrCompile(sharedBytes[i]));
  }
  const st = cache.getStats();
  assert.equal(st.sharedModuleHits, 64 + SHARED_N);
  assert.equal(st.lazyMaterializations, 0);
  assert.equal(st.misses, COLD_N);

  await cache.close();
});

test("PersistentCodeCache 65536 / 512 MiB hydrates 40500 packed entries, tracks retainedBytes, and enforces 8192 idle floor", async () => {
  const N = 40500;
  const MAT_N = 8300;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeMod(i);
    const hashBytes = enc.encode(hashWasmBytes(bytes));
    rows.push({ hashBytes, bytes });
    totalBytes = (totalBytes + 12 + hashBytes.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off + 0, r.hashBytes.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hashBytes, off);
    off += r.hashBytes.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxTotalBytes: 512 * 1024 * 1024,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: N }),
    idleModuleEvictMs: 300_000,
    idleMinResidentModules: 8192,
    now: () => fakeNow,
  });
  await cache.ready;

  const stReady = cache.getStats();
  assert.equal(stReady.maxEntries, 65536);
  assert.equal(stReady.entries, N);
  assert.equal(stReady.evictions, 0);
  assert.equal(stReady.retainedBytes, N * 14);

  // Materialize 8300 entries (> 8192 floor), releasing their packedU8 retainedBytes
  for (let i = 0; i < MAT_N; i++) {
    cache.getOrCompile(rows[i].bytes);
  }
  const stMat = cache.getStats();
  assert.equal(stMat.lazyMaterializations, MAT_N);
  assert.equal(stMat.retainedBytes, (N - MAT_N) * 14);

  // Advance 310s and trigger sweep: drops excess 108 modules down to 8192 resident floor
  fakeNow += 310_000;
  for (let i = 0; i < 64; i++) {
    cache.getOrCompile(rows[0].bytes);
  }
  const stSwept = cache.getStats();
  assert.equal(stSwept.gcStats.idleModuleDrops, MAT_N - 8192);
  assert.equal(stSwept.gcStats.released, MAT_N - 8192);

  await cache.close();
});

test("PersistentCodeCache handles truncated/corrupt packed rows, precompile failures, duplicate onModuleCompiled, and pendingBytesCap", async () => {
  const makeMod = (tag, len = 14) => {
    const b = new Uint8Array(len);
    b.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00]);
    b[11] = tag & 0xff;
    b[12] = (tag >> 8) & 0xff;
    return b;
  };
  const valid1 = makeMod(1);
  const valid2 = makeMod(2);
  const corrupt = new Uint8Array([0xde, 0xad, 0xbe, 0xef, 0x01, 0x02, 0x03, 0x04]);
  const enc = new TextEncoder();
  const packList = [
    { h: enc.encode(hashWasmBytes(valid1)), b: valid1 },
    { h: enc.encode("corrupt-row"), b: corrupt },
    { h: enc.encode(hashWasmBytes(valid2)), b: valid2 },
  ];
  let totalBytes = 16;
  for (const r of packList) {
    totalBytes = (totalBytes + 12 + r.h.byteLength + r.b.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes + 12); // +12B partial 4th record header -> triggers skipReason="truncated"
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 4, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of packList) {
    dv.setUint32(off + 0, r.h.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.b.byteLength, true);
    off += 12;
    u8.set(r.h, off);
    off += r.h.byteLength;
    u8.set(r.b, off);
    off = (off + r.b.byteLength + 3) & ~3;
  }
  dv.setUint32(off + 0, 8, true);
  dv.setUint32(off + 4, 0, true);
  dv.setUint32(off + 8, 64, true);

  const emittedKeys = [];
  const persisted = [];
  const cache = createPersistentCodeCache({
    maxEntries: 40960,
    maxPendingBytes: 128,
    batchFlushMs: 60_000,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onModuleCompiled: (k) => emittedKeys.push(k),
    onPersist: (batch) => {
      for (const op of batch.ops) persisted.push(op);
    },
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: 4 }),
  });
  await cache.ready;

  const stReady = cache.getStats();
  assert.equal(stReady.hydratedEntries, 2);
  assert.equal(stReady.compileErrors, 1);
  assert.equal(stReady.evictions, 1);
  assert.equal(stReady.hydrateDebug.skipReason, "truncated");

  // Precompile: valid1 throws/returns null on first attempt, valid2 compiles; concurrent getOrCompile deduplicates onModuleCompiled
  let calls = 0;
  const compiled = await cache.precompileTopCandidates(async (bytes) => {
    calls += 1;
    if (calls === 1) throw new Error("boom");
    cache.getOrCompile(valid2); // concurrent hit compiles valid2 first
    return { fromPrecompile: true, len: bytes.byteLength };
  }, 4);
  assert.equal(compiled, 0);
  assert.equal(emittedKeys.filter((k) => k === hashWasmBytes(valid2)).length, 1);

  // Oversized puts beyond maxPendingBytes=128 drop older pending puts cleanly
  cache.getOrCompile(makeMod(10, 80));
  cache.getOrCompile(makeMod(11, 80)); // 80 + 80 > 128 -> drops mod 10 put
  cache.flushSync();
  const stEnd = cache.getStats();
  assert.ok(stEnd.idbDroppedPendingOps >= 1);
  assert.ok(persisted.some((op) => op.op === "delete" && op.hash === "corrupt-row"));

  await cache.close();
});

test("PersistentCodeCache recovers cleanly from IndexedDB QuotaExceededError, tx.onabort, and close() at 65536 / 512 MiB", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x03, 0x00, tag & 0xff, (tag >> 8) & 0xff,
    ]);
  const origIdb = globalThis.indexedDB;
  let txCount = 0;
  let dbClosed = false;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {
            dbClosed = true;
          },
          transaction(_store, mode) {
            txCount += 1;
            const currentTx = txCount;
            if (mode === "readwrite" && currentTx === 3) {
              throw new DOMException("Quota exceeded", "QuotaExceededError");
            }
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const r = { result: [], onsuccess: null, onerror: null };
                    queueMicrotask(() => r.onsuccess?.());
                    return r;
                  },
                  put() {},
                  delete() {},
                  clear() {},
                };
              },
              commit() {
                queueMicrotask(() => {
                  if (mode === "readwrite" && currentTx === 2) {
                    tx.onabort?.({ target: { error: new DOMException("Quota exceeded", "QuotaExceededError") } });
                  } else {
                    tx.oncomplete?.();
                  }
                });
              },
            };
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const cache = createPersistentCodeCache({
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await cache.ready;
    assert.equal(cache.getStats().maxEntries, 65536);

    // Tx 2: async tx.onabort (QuotaExceededError)
    cache.getOrCompile(makeMod(1));
    await cache.flush();
    assert.equal(cache.getStats().idbErrors, 1);
    assert.equal(cache.getStats().idbCommittedTransactions, 0);

    // Tx 3: synchronous QuotaExceededError throw in db.transaction()
    cache.getOrCompile(makeMod(2));
    await cache.flush();
    assert.equal(cache.getStats().idbErrors, 2);
    assert.equal(cache.getStats().idbCommittedTransactions, 0);

    // Tx 4: subsequent write succeeds and close() cleans up all state
    cache.getOrCompile(makeMod(3));
    await cache.close();
    const st = cache.getStats();
    assert.equal(st.idbCommittedTransactions, 1);
    assert.equal(st.entries, 0);
    assert.equal(st.retainedBytes, 0);
    assert.equal(dbClosed, true);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache precompileTopCandidates, hydrateCompiledModules, 8192 floor, and clear/close release all refs", async () => {
  const MOD_N = 8192;
  const EXTRA_COLD = 400;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const lazyRows = [];
  const lazyBytes = [];
  for (let i = 0; i < 600; i++) {
    const bytes = makeMod(i);
    lazyBytes.push(bytes);
    lazyRows.push({ hash: hashWasmBytes(bytes), abiKey: "", bytes });
  }
  const compiledModules = [];
  const sharedBytes = [];
  for (let i = 0; i < MOD_N; i++) {
    const bytes = makeMod(20000 + i);
    sharedBytes.push(bytes);
    compiledModules.push([hashWasmBytes(bytes), { shared: true, idx: i }]);
  }

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    maxTotalBytes: 320 * 1024 * 1024,
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    hydrateFromHost: async () => ({ deltaRows: lazyRows, compiledModules }),
    idleModuleEvictMs: 300_000,
    idleMinResidentModules: 8192,
    now: () => fakeNow,
  });
  await cache.ready;

  // Precompile all 600 lazy rows alongside 8192 shared modules -> 8792 resident (> 8192 floor)
  const precompiled = await cache.precompileTopCandidates(undefined, 8192, { concurrency: 8 });
  assert.equal(precompiled, 600);
  assert.equal(cache.getStats().hydrateDebug.modCount, MOD_N);

  // Add 400 cold modules -> 9192 resident; advance 350s and sweep -> drops 1000 cold/precompiled down to 8192 floor
  for (let i = 0; i < EXTRA_COLD; i++) {
    cache.getOrCompile(makeMod(50000 + i));
  }
  fakeNow += 350_000;
  for (let i = 0; i < 64; i++) {
    cache.getOrCompile(sharedBytes[0]);
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 512);
  fakeNow += 15_000;
  for (let i = 0; i < 64; i++) {
    cache.getOrCompile(sharedBytes[0]);
  }
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 600 + EXTRA_COLD);

  // clear() resets all counters and releases all entries/bytes
  cache.clear();
  const stCleared = cache.getStats();
  assert.equal(stCleared.entries, 0);
  assert.equal(stCleared.totalBytes, 0);
  assert.equal(stCleared.retainedBytes, 0);
  assert.equal(stCleared.hydratedEntries, 0);
  assert.equal(stCleared.sharedModuleHits, 0);
  assert.equal(stCleared.lazyMaterializations, 0);
  assert.equal(stCleared.hydrateDebug.modCount, 0);

  // Repopulate in Round 2 and close() cleanly
  cache.getOrCompile(makeMod(99999));
  await cache.close();
  const stClosed = cache.getStats();
  assert.equal(stClosed.entries, 0);
  assert.equal(stClosed.totalBytes, 0);
  assert.equal(stClosed.retainedBytes, 0);
});

test("PersistentCodeCache precompileTopCandidates strictly prioritizes highest hits, favors smaller blocks on ties, and caps at 8192 across 24500+ entries", async () => {
  const makeSizedMod = (tag, extraBytes) => {
    const out = new Uint8Array(16 + extraBytes);
    out.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00], 0);
    out[11] = tag & 0xff;
    out[12] = (tag >> 8) & 0xff;
    out[13] = (tag >> 16) & 0xff;
    return out;
  };

  // Build 24,500+ hydrated rows:
  // - 100 high-hit large rows (hits=50, extraBytes=256)
  // - 12,000 zero-hit large rows (hits=0, extraBytes=128)
  // - 12,400 zero-hit small rows (hits=0, extraBytes=0)
  const deltaRows = [];
  const highHitHashes = new Set();
  const smallZeroHitHashes = new Set();
  for (let i = 0; i < 100; i++) {
    const bytes = makeSizedMod(i, 256);
    const hash = hashWasmBytes(bytes);
    highHitHashes.add(hash);
    deltaRows.push({ hash, abiKey: "", bytes, hits: 50 });
  }
  for (let i = 0; i < 12000; i++) {
    const bytes = makeSizedMod(1000 + i, 128);
    deltaRows.push({ hash: hashWasmBytes(bytes), abiKey: "", bytes, hits: 0 });
  }
  for (let i = 0; i < 12400; i++) {
    const bytes = makeSizedMod(20000 + i, 0);
    const hash = hashWasmBytes(bytes);
    smallZeroHitHashes.add(hash);
    deltaRows.push({ hash, abiKey: "", bytes, hits: 0 });
  }

  const compiledOrder = [];
  const cache = createPersistentCodeCache({
    maxTotalBytes: 320 * 1024 * 1024,
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    hydrateFromHost: async () => ({ deltaRows }),
  });
  await cache.ready;
  assert.equal(cache.getStats().entries, 24500);

  const precompiled = await cache.precompileTopCandidates(
    (bytes, candidate) => {
      compiledOrder.push(candidate);
      return { compiled: true, len: bytes.byteLength };
    },
    8192,
    { concurrency: 1 },
  );
  assert.equal(precompiled, 8192);
  assert.equal(compiledOrder.length, 8192);

  // First 100 must be all high-hit rows (even though they are larger than zero-hit rows)
  const first100Hashes = new Set(compiledOrder.slice(0, 100).map((c) => c.hash));
  assert.equal(first100Hashes.size, 100);
  for (const h of highHitHashes) {
    assert.ok(first100Hashes.has(h), `expected high-hit hash ${h} in top 100`);
  }

  // Remaining 8092 must all be small zero-hit rows (16 bytes), never the 144-byte zero-hit rows
  const rest = compiledOrder.slice(100);
  assert.equal(rest.length, 8092);
  for (const c of rest) {
    assert.equal(c.byteLength, 16);
    assert.ok(smallZeroHitHashes.has(c.hash));
  }

  // Deterministic hash tie-breaking among equal-hits, equal-size candidates
  const hashes = rest.map((c) => c.hash);
  const sortedHashes = [...hashes].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
  assert.deepEqual(hashes, sortedHashes);

  await cache.close();
});

test("PersistentCodeCache getOrCompile fast-path options, knownAbsent touchLru, and materializeEntry non-SAB direct bytes", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const lazyMod = makeMod(77);
  const lazyHash = hashWasmBytes(lazyMod);
  const compiledInputs = [];
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => {
      compiledInputs.push(bytes);
      return { compiled: true, len: bytes.byteLength };
    },
    hydrateFromHost: async () => ({
      deltaRows: [{ hash: lazyHash, abiKey: "", bytes: lazyMod }],
    }),
  });
  await cache.ready;

  // get() on non-SAB lazy entry should pass entry.bytes directly without copying
  const matMod = cache.get(lazyHash);
  assert.ok(matMod && matMod.compiled);
  assert.equal(compiledInputs.length, 1);
  assert.equal(compiledInputs[0], lazyMod);

  // 1-arg getOrCompile cold miss, lastEntry fast-hit, and mem.get hit
  const modA = makeMod(88);
  const modB = makeMod(89);
  const rA1 = cache.getOrCompile(modA);
  const rA2 = cache.getOrCompile(modA);
  assert.equal(rA1, rA2);
  const rB1 = cache.getOrCompile(modB);
  const rA3 = cache.getOrCompile(modA);
  assert.equal(rA3, rA1);
  assert.ok(rB1);
  assert.equal(cache.getStats().hits, 2);
  assert.equal(cache.getStats().misses, 2);

  // 2-arg getOrCompile with takeOwnership + beforeCompile
  const modC = makeMod(90);
  let beforeSeen = null;
  const rC = cache.getOrCompile(modC, {
    takeOwnership: true,
    beforeCompile: (owned) => {
      beforeSeen = owned;
    },
  });
  assert.ok(rC);
  assert.equal(beforeSeen, modC);

  await cache.close();
});

test("PersistentCodeCache drainQueuedWritesForPersist chunks <= 64 ops, releases bytes, and handles onPersist errors", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const batches = [];
  let shouldThrow = false;
  const cache = createPersistentCodeCache({
    dbName: "persist-batch-db",
    onPersist: (batch) => {
      if (shouldThrow) throw new Error("disk full");
      batches.push(batch);
    },
  });
  await cache.ready;

  for (let i = 0; i < 150; i++) {
    cache.getOrCompile(makeMod(i));
  }
  await cache.flush();

  // 150 puts -> 2 full 64-op chunks + 1 remainder 22-op chunk
  assert.equal(batches.length, 3);
  assert.equal(batches[0].ops.length, 64);
  assert.equal(batches[1].ops.length, 64);
  assert.equal(batches[2].ops.length, 22);
  assert.equal(cache.getStats().retainedBytes, 0);
  assert.equal(cache.getStats().idbCommittedTransactions, 3);

  // Error path: onPersist throws -> idbErrors increments and cache remains usable
  shouldThrow = true;
  cache.getOrCompile(makeMod(999));
  await cache.flush();
  assert.equal(cache.getStats().idbErrors, 1);

  await cache.close();
});

test("PersistentCodeCache hydrateCompiledModules releases packedU8/bytes and keeps retainedBytes accurate across evictIdleModules and multi-round hydration", async () => {
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const packRows = (items) => {
    const enc = new TextEncoder();
    let totalBytes = 16;
    const encoded = items.map((bytes) => {
      const hb = enc.encode(hashWasmBytes(bytes));
      totalBytes = (totalBytes + 12 + hb.byteLength + bytes.byteLength + 3) & ~3;
      return { hb, bytes };
    });
    const sab = new SharedArrayBuffer(totalBytes);
    const dv = new DataView(sab);
    const u8 = new Uint8Array(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, items.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const r of encoded) {
      dv.setUint32(off, r.hb.byteLength, true);
      dv.setUint32(off + 4, 0, true);
      dv.setUint32(off + 8, r.bytes.byteLength, true);
      off += 12;
      u8.set(r.hb, off);
      off += r.hb.byteLength;
      u8.set(r.bytes, off);
      off = (off + r.bytes.byteLength + 3) & ~3;
    }
    return sab;
  };

  const r1Mods = Array.from({ length: 10 }, (_, i) => makeMod(i));
  const r2Mods = Array.from({ length: 6 }, (_, i) => makeMod(100 + i));
  const sab1 = packRows(r1Mods);
  const sab2 = packRows(r2Mods);
  const compiled1 = r1Mods.slice(0, 6).map((b, i) => [hashWasmBytes(b), { shared: true, i }]);

  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    compileModule: (bytes) => ({ compiled: true, len: bytes.byteLength }),
    hydrateFromHost: async () => ({ sharedBuffer: sab1, count: r1Mods.length, compiledModules: compiled1 }),
    idleModuleEvictMs: 10_000,
    idleMinResidentModules: 0,
    now: () => fakeNow,
  });
  await cache.ready;

  // 10 packed rows (14 bytes each) - 6 attached via compiledModules -> 4 lazy rows remain (56 bytes)
  const st1 = cache.getStats();
  assert.equal(st1.entries, 10);
  assert.equal(st1.retainedBytes, 4 * 14);
  assert.equal(st1.totalBytes, 10 * 14);

  // Evict idle modules: shared modules drop to lazy without affecting retainedBytes; getOrCompile re-materializes from callerBytes
  fakeNow += 20_000;
  const dropped = cache.evictIdleModules(fakeNow, 10_000, false, 0);
  assert.equal(dropped, 6);
  assert.equal(cache.getStats().retainedBytes, 4 * 14);
  assert.ok(cache.getOrCompile(r1Mods[0]).compiled);
  assert.equal(cache.getStats().retainedBytes, 4 * 14);

  // Round 2 after clear(): retainedBytes resets to 0, then tracks new packed hydration & full compiledModules release
  cache.clear();
  assert.equal(cache.getStats().retainedBytes, 0);
  cache.hydrateIncremental({ sharedBuffer: sab2, count: r2Mods.length });
  assert.equal(cache.getStats().retainedBytes, 6 * 14);
  cache.hydrateCompiledModules(r2Mods.map((b, i) => [hashWasmBytes(b), { shared: true, r2: i }]));
  assert.equal(cache.getStats().retainedBytes, 0);

  await cache.close();
});

test("PersistentCodeCache never drops below 8192 idleResidentFloor and releases all state across multi-round close/reopen", async () => {
  const N = 8400;
  const makeMod = (tag) =>
    new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x00, tag & 0xff, (tag >> 8) & 0xff, (tag >> 16) & 0xff,
    ]);
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeMod(i);
    const hb = enc.encode(hashWasmBytes(bytes));
    rows.push({ hb, bytes });
    totalBytes = (totalBytes + 12 + hb.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off, r.hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hb, off);
    off += r.hb.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }

  for (let round = 1; round <= 2; round++) {
    let fakeNow = 1000;
    const cache = createPersistentCodeCache({
      maxTotalBytes: 320 * 1024 * 1024,
      compileModule: (bytes) => ({ round, len: bytes.byteLength }),
      hydrateFromHost: async () => ({ sharedBuffer: sab, count: N }),
      idleModuleEvictMs: 300_000,
      idleMinResidentModules: 8192,
      now: () => fakeNow,
    });
    await cache.ready;

    // Materialize all 8400 entries (populating compileScratchBuf for SAB-backed packed entries)
    for (let i = 0; i < N; i++) {
      assert.equal(cache.getOrCompile(rows[i].bytes).round, round);
    }
    assert.equal(cache.getStats().lazyMaterializations, N);

    // Advance 350s and trigger sweep: must drop at most N - 8192 = 208 modules, never below 8192 floor
    fakeNow += 350_000;
    for (let i = 0; i < 64; i++) {
      cache.getOrCompile(rows[0].bytes);
    }
    assert.equal(cache.getStats().gcStats.idleModuleDrops, N - 8192);

    // Close releases all entries, totalBytes, retainedBytes, and scratch buffers cleanly
    await cache.close();
    const st = cache.getStats();
    assert.equal(st.entries, 0);
    assert.equal(st.totalBytes, 0);
    assert.equal(st.retainedBytes, 0);
  }
});

test("PersistentCodeCache hydrateIncremental + getOrCompile overflow at 40960 maxEntries keeps totalBytes, retainedBytes, evictions, and onPersist deletes consistent", async () => {
  const SAB_N = 40900;
  const DELTA_N = 160;
  const COMPILE_N = 50;
  const makeSizedMod = (tag, len) => {
    const out = new Uint8Array(len);
    out.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00], 0);
    out[11] = tag & 0xff;
    out[12] = (tag >> 8) & 0xff;
    out[13] = (tag >> 16) & 0xff;
    return out;
  };
  const enc = new TextEncoder();
  const sabRows = [];
  let totalSabBytes = 16;
  for (let i = 0; i < SAB_N; i++) {
    const bytes = makeSizedMod(i, 14);
    const hash = hashWasmBytes(bytes);
    const hb = enc.encode(hash);
    sabRows.push({ hash, hb, bytes });
    totalSabBytes = (totalSabBytes + 12 + hb.byteLength + bytes.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalSabBytes);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, SAB_N, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of sabRows) {
    dv.setUint32(off, r.hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.bytes.byteLength, true);
    off += 12;
    u8.set(r.hb, off);
    off += r.hb.byteLength;
    u8.set(r.bytes, off);
    off = (off + r.bytes.byteLength + 3) & ~3;
  }

  const persistedOps = [];
  const cache = createPersistentCodeCache({
    maxEntries: 40960,
    maxTotalBytes: 320 * 1024 * 1024,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: SAB_N }),
    onPersist: (batch) => {
      for (const op of batch.ops) {
        persistedOps.push({ hash: op.hash, op: op.op });
      }
    },
  });
  await cache.ready;
  assert.equal(cache.getStats().entries, SAB_N);
  assert.equal(cache.getStats().totalBytes, SAB_N * 14);
  assert.equal(cache.getStats().retainedBytes, SAB_N * 14);

  // Add 160 deltaRows (20 bytes each) -> overflows 40960 by 100, evicting 100 oldest SAB entries
  const deltaRows = [];
  for (let i = 0; i < DELTA_N; i++) {
    const bytes = makeSizedMod(100000 + i, 20);
    deltaRows.push({ hash: hashWasmBytes(bytes), abiKey: "", bytes });
  }
  cache.hydrateIncremental({ deltaRows });
  const stDelta = cache.getStats();
  assert.equal(stDelta.entries, 40960);
  assert.equal(stDelta.evictions, 100);
  assert.equal(stDelta.totalBytes, (SAB_N - 100) * 14 + DELTA_N * 20);
  assert.equal(stDelta.retainedBytes, stDelta.totalBytes);

  // Compile 50 more entries (24 bytes each) -> evicts 50 more oldest SAB entries
  for (let i = 0; i < COMPILE_N; i++) {
    cache.getOrCompile(makeSizedMod(200000 + i, 24));
  }
  await cache.flush();

  const stFinal = cache.getStats();
  assert.equal(stFinal.entries, 40960);
  assert.equal(stFinal.evictions, 150);
  assert.equal(stFinal.totalBytes, (SAB_N - 150) * 14 + DELTA_N * 20 + COMPILE_N * 24);
  // 50 compiled entries released their bytes on flush; 40910 lazy entries remain in retainedBytes
  assert.equal(stFinal.retainedBytes, (SAB_N - 150) * 14 + DELTA_N * 20);

  const deleteOps = persistedOps.filter((o) => o.op === "delete");
  const putOps = persistedOps.filter((o) => o.op === "put");
  assert.equal(deleteOps.length, 150);
  assert.equal(putOps.length, COMPILE_N);
  for (let i = 0; i < 150; i++) {
    assert.equal(deleteOps[i].hash, sabRows[i].hash);
  }

  await cache.close();
});

test("PersistentCodeCache evictIfNeeded single-iterator LRU eviction under byteCap and materialize failure recompile", async () => {
  const makeSizedMod = (tag, len) => {
    const out = new Uint8Array(len);
    out.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00], 0);
    out[11] = tag & 0xff;
    out[12] = (tag >> 8) & 0xff;
    out[13] = (tag >> 16) & 0xff;
    return out;
  };
  let failOnce = true;
  const modLazy = makeSizedMod(1, 32);
  const lazyHash = hashWasmBytes(modLazy);
  const cache = createPersistentCodeCache({
    maxEntries: 100,
    maxTotalBytes: 128,
    hydrateFromHost: async () => ({
      deltaRows: [{ hash: lazyHash, abiKey: "", bytes: modLazy }],
    }),
    compileModule: (bytes) => {
      if (failOnce && bytes.byteLength === 32) {
        failOnce = false;
        throw new Error("transient compile error");
      }
      return { len: bytes.byteLength };
    },
  });
  await cache.ready;

  // Materialize fails once -> evictEntry + knownAbsent=true -> falls through to compileModule and succeeds
  const recovered = cache.getOrCompile(modLazy);
  assert.equal(recovered.len, 32);
  assert.equal(cache.getStats().entries, 1);

  // Add 4x 32-byte modules -> total 5 * 32 = 160 > 128 byteCap -> evicts oldest (modLazy), leaving 4 entries (128 bytes)
  for (let i = 2; i <= 5; i++) {
    cache.getOrCompile(makeSizedMod(i, 32));
  }
  const st = cache.getStats();
  assert.equal(st.entries, 4);
  assert.equal(st.totalBytes, 128);
  assert.ok(st.evictions >= 2);
  assert.equal(cache.get(lazyHash), undefined);

  await cache.close();
});
