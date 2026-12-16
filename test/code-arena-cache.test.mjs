// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";
import { fileURLToPath } from "node:url";

import { GeneratedCodeArena } from "../Source/Interface/Utils/GeneratedCodeArena.mjs";
import { createGeneratedCodeImports } from "../Source/Interface/Utils/GeneratedCodeImports.mjs";
import { inspectGeneratedCode } from "../Source/Interface/Utils/GeneratedCodeModule.mjs";
import { handleCodeCacheHostMessage } from "@wasys-dev/code-arena/CodeCacheHost.mjs";
import {
  createPersistentCodeCache,
  createWasmModuleGcNudger,
  hashWasmBytes,
  selectPrecompileCandidates,
} from "../Source/Interface/Utils/PersistentCodeCache.mjs";

const codeCacheHostImport = /^import \{ handleCodeCacheHostMessage \} from "\.\/private-code-arena\/CodeCacheHost\.js";\s*$/m;

function createCodeCacheIndexFactory(indexSource) {
  assert.match(indexSource, codeCacheHostImport, "compiled index imports the standalone cache host");
  const executableIndex = indexSource.replace(codeCacheHostImport, "");
  const makeHandler = new Function(
    "indexedDB",
    "handleCodeCacheHostMessage",
    `${executableIndex}\nreturn handle;`,
  );
  return (indexedDB) =>
    makeHandler(indexedDB, (message) =>
      handleCodeCacheHostMessage(message, { host: globalThis, indexedDB }),
    );
}

function readCompiledCodeCacheHost(fs, path, kernelDist, repoRoot) {
  const source = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
  const copied = fs.readFileSync(path.join(kernelDist, "private-code-arena/CodeCacheHost.js"), "utf8");
  assert.equal(copied, source, "runtime build copies the production code-cache host module");
  return copied;
}

function uleb(value) {
  const bytes = [];
  do {
    const next = value % 128;
    value = Math.floor(value / 128);
    bytes.push(next | (value ? 0x80 : 0));
  } while (value);
  return bytes;
}

const vector = (entries) => [...uleb(entries.length), ...entries.flat()];
const name = (text) => vector(Array.from(new TextEncoder().encode(text)));
const section = (id, payload) => [id, ...vector(payload)];

function makeWasm64Module(returnAdd = 0n) {
  const envImport = (field, kind, type) => [...name("env"), ...name(field), kind, ...type];
  const instructions =
    returnAdd === 0n ? [0x20, 0] : [0x20, 0, 0x42, Number(returnAdd), 0x7c];
  const body = vector([0, ...instructions, 0x0b]);
  return Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vector([[0x60, 1, 0x7e, 1, 0x7e]])),
    ...section(
      2,
      vector([
        envImport("memory", 2, [7, 0, 2]),
        envImport("__indirect_function_table", 1, [0x70, 4, 0]),
      ]),
    ),
    ...section(3, vector([[0]])),
    ...section(7, vector([[...name("b0"), 0, 0]])),
    ...section(10, vector([body])),
  ]);
}

test("PersistentCodeCache hashes, caches WebAssembly.Module, and evicts LRU entries", () => {
  let compileCount = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 2,
    compileModule: (bytes) => {
      compileCount++;
      return new WebAssembly.Module(bytes);
    },
  });
  assert.equal(cache.backend, "memory");

  const modA = makeWasm64Module(1n);
  const modB = makeWasm64Module(2n);
  const modC = makeWasm64Module(3n);

  const hashA = hashWasmBytes(modA);
  assert.equal(hashA, hashWasmBytes(new Uint8Array(modA)));

  const m1 = cache.getOrCompile(modA);
  const m2 = cache.getOrCompile(modA);
  assert.equal(m1, m2);
  assert.equal(compileCount, 1);

  cache.getOrCompile(modB);
  // Touch A again so B becomes LRU
  cache.getOrCompile(modA);
  cache.getOrCompile(modC);

  const stats = cache.getStats();
  assert.equal(stats.hits, 2);
  assert.equal(stats.misses, 3);
  assert.equal(stats.entries, 2);
  assert.equal(stats.bytesSaved, modA.byteLength * 2);
  assert.equal(cache.get(hashWasmBytes(modB)), undefined);
  assert.ok(cache.get(hashA) instanceof WebAssembly.Module);
});

test("GeneratedCodeArena reuses cached WebAssembly.Module across repeated publish() calls", () => {
  let compileCount = 0;
  const codeCache = createPersistentCodeCache({
    compileModule: (bytes) => {
      compileCount++;
      return new WebAssembly.Module(bytes);
    },
  });
  const memory = new WebAssembly.Memory({
    address: "i64",
    initial: 1n,
    maximum: 2n,
    shared: true,
  });
  const arena = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096, codeCache });
  const modBytes = makeWasm64Module(5n);

  const lease1 = arena.publish(modBytes, 1);
  assert.equal(arena.invoke(lease1, 0, 10n), 15n);
  assert.equal(compileCount, 1);

  arena.release(lease1);

  const lease2 = arena.publish(modBytes, 1);
  assert.equal(arena.invoke(lease2, 0, 20n), 25n);
  assert.equal(compileCount, 1, "second publish should reuse cached WebAssembly.Module");

  const stats = codeCache.getStats();
  assert.equal(stats.hits, 1);
  assert.equal(stats.misses, 1);
  assert.equal(stats.bytesSaved, modBytes.byteLength);

  // Unaligned view over same module bytes hits 1-entry MRU cache; clear() invalidates MRU.
  const padded = new Uint8Array(modBytes.byteLength + 1);
  padded.set(modBytes, 1);
  const unaligned = padded.subarray(1);
  assert.equal(hashWasmBytes(unaligned), hashWasmBytes(modBytes));
  assert.equal(codeCache.getOrCompile(unaligned) instanceof WebAssembly.Module, true);
  assert.equal(codeCache.getStats().hits, 2);
  codeCache.clear();
  assert.equal(codeCache.getStats().entries, 0);
  assert.equal(codeCache.get(hashWasmBytes(modBytes)), undefined);

  arena.release(lease2);
  arena.close();
});

test("hashWasmBytes tail-bytes and GeneratedCodeArena zero-copy cache hit", () => {
  for (const tailLen of [0, 1, 2, 3]) {
    const raw = new Uint8Array(16 + tailLen);
    for (let i = 0; i < raw.length; i++) raw[i] = (i * 37 + 11) & 0xff;
    const unalignedWrap = new Uint8Array(raw.length + 3);
    unalignedWrap.set(raw, 3);
    assert.equal(hashWasmBytes(unalignedWrap.subarray(3)), hashWasmBytes(raw));
  }

  let compiles = 0;
  const codeCache = createPersistentCodeCache({
    compileModule: (bytes) => {
      compiles++;
      return new WebAssembly.Module(bytes);
    },
  });
  const memory = new WebAssembly.Memory({
    address: "i64",
    initial: 1n,
    maximum: 2n,
    shared: true,
  });
  const arena = new GeneratedCodeArena({ memory, maxSlots: 4, maxBytes: 4096, codeCache });

  // Invalid module should fail inspection before compilation and leave cache clean
  const invalidBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 0xff]);
  assert.throws(() => arena.publish(invalidBytes, 1));
  assert.equal(compiles, 0);
  assert.equal(codeCache.getStats().entries, 0);

  const valid = makeWasm64Module(9n);
  const l1 = arena.publish(valid, 1);
  const l2 = arena.publish(valid, 1);
  assert.equal(compiles, 1);
  assert.equal(codeCache.getStats().hits, 1);
  assert.equal(arena.invoke(l1, 0, 1n), 10n);
  assert.equal(arena.invoke(l2, 0, 2n), 11n);
  arena.release(l1);
  arena.release(l2);
  arena.close();
});

test("PersistentCodeCache hydrates ArrayBuffer and Uint8Array rows from IndexedDB and deduplicates MRU hits", async () => {
  const modBytes = makeWasm64Module(11n);
  const hash = hashWasmBytes(modBytes);
  const abCopy = modBytes.buffer.slice(modBytes.byteOffset, modBytes.byteOffset + modBytes.byteLength);

  const prevIdb = Object.getOwnPropertyDescriptor(globalThis, "indexedDB");
  Object.defineProperty(globalThis, "indexedDB", {
    configurable: true,
    writable: true,
    value: {
      open() {
        const req = {};
        queueMicrotask(() => {
          req.result = {
            objectStoreNames: { contains: () => true },
            transaction() {
              return {
                objectStore() {
                  return {
                    getAll() {
                      const getReq = {};
                      queueMicrotask(() => {
                        getReq.result = [{ hash, bytes: abCopy }];
                        getReq.onsuccess?.();
                      });
                      return getReq;
                    },
                    put() {},
                  };
                },
              };
            },
          };
          req.onsuccess?.();
        });
        return req;
      },
    },
  });

  try {
    let compiles = 0;
    const cache = createPersistentCodeCache({
      compileModule: (bytes) => {
        compiles++;
        return new WebAssembly.Module(bytes);
      },
    });
    await cache.ready;
    assert.equal(compiles, 0);
    assert.equal(cache.getStats().entries, 1);

    // First getOrCompile lazily materializes hydrated entry, then subsequent lookup hits without recompiling
    const mod = cache.getOrCompile(modBytes);
    assert.ok(mod instanceof WebAssembly.Module);
    assert.equal(compiles, 1);
    assert.equal(cache.getStats().hits, 1);
    const mod2 = cache.getOrCompile(modBytes);
    assert.equal(mod2, mod);
    assert.equal(compiles, 1);
    assert.equal(cache.getStats().hits, 2);
  } finally {
    if (prevIdb) {
      Object.defineProperty(globalThis, "indexedDB", prevIdb);
    } else {
      delete globalThis.indexedDB;
    }
  }
});

test("PersistentCodeCache LRU eviction stress with hot/cold churn and maxEntries=1", () => {
  let compileCount = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 4,
    compileModule: (bytes) => {
      compileCount++;
      return new WebAssembly.Module(bytes);
    },
  });

  const mods = Array.from({ length: 10 }, (_, i) => makeWasm64Module(BigInt(i + 1)));
  const hashes = mods.map((m) => hashWasmBytes(m));

  // Populate 0..3
  for (let i = 0; i < 4; i++) {
    cache.getOrCompile(mods[i]);
  }
  assert.equal(compileCount, 4);
  assert.equal(cache.getStats().entries, 4);

  // Keep 0 and 1 hot while churning 4..9 through the remaining 2 slots
  for (let i = 4; i < mods.length; i++) {
    cache.getOrCompile(mods[0]);
    cache.getOrCompile(mods[1]);
    cache.getOrCompile(mods[i]);
  }

  const stats = cache.getStats();
  assert.equal(stats.entries, 4);
  assert.equal(compileCount, 10);
  assert.ok(cache.get(hashes[0]) instanceof WebAssembly.Module);
  assert.ok(cache.get(hashes[1]) instanceof WebAssembly.Module);
  assert.ok(cache.get(hashes[8]) instanceof WebAssembly.Module);
  assert.ok(cache.get(hashes[9]) instanceof WebAssembly.Module);
  for (let i = 2; i < 8; i++) {
    assert.equal(cache.get(hashes[i]), undefined);
  }

  // Re-inserting an evicted entry recompiles once and evicts the oldest remaining entry (0)
  cache.getOrCompile(mods[2]);
  assert.equal(compileCount, 11);
  assert.equal(cache.get(hashes[0]), undefined);

  // maxEntries=1 rapid replacement
  let singleCompiles = 0;
  const single = createPersistentCodeCache({
    maxEntries: 1,
    compileModule: (bytes) => {
      singleCompiles++;
      return new WebAssembly.Module(bytes);
    },
  });
  single.getOrCompile(mods[0]);
  single.getOrCompile(mods[0]);
  single.getOrCompile(mods[1]);
  assert.equal(single.get(hashes[0]), undefined);
  assert.ok(single.get(hashes[1]) instanceof WebAssembly.Module);
  assert.equal(singleCompiles, 2);
});

test("PersistentCodeCache evicts from IndexedDB, flushes/closes cleanly across rounds, and GeneratedCodeArena.close() releases refs", async () => {
  const origIdb = globalThis.indexedDB;
  const store = new Map();
  let dbCloses = 0;
  let clearCalls = 0;

  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {
            dbCloses += 1;
          },
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              objectStore() {
                return {
                  put(row) {
                    store.set(row.hash, row);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  delete(key) {
                    store.delete(key);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  clear() {
                    clearCalls += 1;
                    store.clear();
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  getAll() {
                    const gReq = { result: Array.from(store.values()), onsuccess: null, onerror: null };
                    queueMicrotask(() => gReq.onsuccess?.());
                    return gReq;
                  },
                };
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
    const m1 = makeWasm64Module(1n);
    const m2 = makeWasm64Module(2n);
    const m3 = makeWasm64Module(3n);
    const h1 = hashWasmBytes(m1);
    const h2 = hashWasmBytes(m2);
    const h3 = hashWasmBytes(m3);

    // Round 1: maxEntries=2, insert 3 modules -> h1 evicted from both mem and IndexedDB
    const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
    const cache1 = createPersistentCodeCache({ dbName: "w120-idb-test", maxEntries: 2 });
    await cache1.ready;
    const arena1 = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096, codeCache: cache1 });
    arena1.publish(m1, 1);
    arena1.publish(m2, 1);
    arena1.publish(m3, 1);
    await cache1.flush();

    assert.equal(store.has(h1), false);
    assert.equal(store.has(h2), true);
    assert.equal(store.has(h3), true);

    arena1.close();
    await cache1.close();
    await cache1.close(); // idempotent
    assert.equal(dbCloses, 1);
    assert.equal(cache1.getStats().entries, 0);
    assert.equal(cache1.getStats().closed, true);

    // Round 2: new cache hydrates only h2 and h3, then clear() wipes IndexedDB too
    const cache2 = createPersistentCodeCache({ dbName: "w120-idb-test", maxEntries: 2 });
    await cache2.ready;
    assert.equal(cache2.get(h1), undefined);
    assert.ok(cache2.get(h2) instanceof WebAssembly.Module);
    assert.ok(cache2.get(h3) instanceof WebAssembly.Module);
    cache2.clear();
    await cache2.flush();
    assert.equal(clearCalls, 1);
    assert.equal(store.size, 0);
    await cache2.close();
    assert.equal(dbCloses, 2);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache settles flush/concurrent close on IDB tx.onabort/QuotaExceededError and GeneratedCodeArena.release() guards closed state", async () => {
  const origIdb = globalThis.indexedDB;
  let dbCloses = 0;

  globalThis.indexedDB = {
    open() {
      const req = {
        result: null,
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
      };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {
            dbCloses += 1;
          },
          transaction(_name, mode) {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = { result: [], onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put() {
                    // Simulate QuotaExceededError aborting transaction without oncomplete
                    queueMicrotask(() => tx.onabort?.());
                  },
                  delete() {
                    queueMicrotask(() => tx.onabort?.());
                  },
                  clear() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
              },
            };
            if (mode === "readonly") {
              // getAll resolves via getReq.onsuccess
            }
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const m1 = makeWasm64Module(11n);
    const cache = createPersistentCodeCache({ dbName: "w122-abort-test", maxEntries: 4 });
    await cache.ready;
    const mod = cache.getOrCompile(m1);
    assert.ok(mod instanceof WebAssembly.Module);

    // flush() and concurrent close() must resolve instead of hanging on tx.onabort
    await cache.flush();
    assert.equal(cache.getStats().idbErrors, 1);
    await Promise.all([cache.close(), cache.close()]);
    assert.equal(dbCloses, 1);
    assert.equal(cache.getStats().closed, true);

    const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
    const arena = new GeneratedCodeArena({ memory, maxSlots: 4, maxBytes: 4096 });
    const lease = arena.publish(m1, 1);
    arena.close();
    assert.equal(arena.release(lease), false);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("hashWasmBytes handles empty/unaligned/tail lengths and PersistentCodeCache guards post-close getOrCompile/set", async () => {
  // Empty and 1/2/3-byte tail lengths + unaligned view must produce identical hashes to aligned copies
  assert.equal(hashWasmBytes(new Uint8Array(0)), "811c9dc5811c9dc5-0");
  for (const len of [1, 2, 3, 5, 7]) {
    const raw = new Uint8Array(len + 1);
    for (let i = 0; i < len; i++) raw[i + 1] = (i * 37 + 13) & 0xff;
    const unaligned = raw.subarray(1);
    const aligned = new Uint8Array(unaligned);
    assert.equal(hashWasmBytes(unaligned), hashWasmBytes(aligned));
  }

  const m1 = makeWasm64Module(21n);
  const m2 = makeWasm64Module(22n);
  const cache = createPersistentCodeCache({ maxEntries: 2 });
  await cache.ready;
  assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
  await cache.close();

  // Post-close getOrCompile still compiles without retaining entries; post-close set is a no-op
  const modAfterClose = cache.getOrCompile(m2);
  assert.ok(modAfterClose instanceof WebAssembly.Module);
  cache.set("k", modAfterClose, m2);
  assert.equal(cache.getStats().entries, 0);
  assert.equal(cache.get("k"), undefined);
});

test("PersistentCodeCache tracks hitRate, compile timing, evictions, hydration errors, and clear() reset", async () => {
  const m1 = makeWasm64Module(31n);
  const m2 = makeWasm64Module(32n);
  const m3 = makeWasm64Module(33n);

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = {
        result: null,
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
      };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = {
                      result: [
                        { hash: hashWasmBytes(m1), bytes: m1 },
                        { hash: "corrupt-entry", bytes: new Uint8Array([0x00, 0x01, 0x02]) },
                      ],
                      onsuccess: null,
                      onerror: null,
                    };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  delete() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  clear() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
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
    const cache = createPersistentCodeCache({ dbName: "w126-telemetry-test", maxEntries: 2 });
    await cache.ready;

    const sInit = cache.getStats();
    assert.equal(sInit.hitRate, 0);
    assert.equal(sInit.hydratedEntries, 1);
    assert.equal(sInit.compileErrors, 1);
    assert.equal(sInit.compileCount, 0);
    assert.equal(sInit.evictions, 1);

    // Hit on hydrated m1
    assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
    // Misses on m2 and m3 -> triggers 1 eviction (maxEntries = 2)
    assert.ok(cache.getOrCompile(m2) instanceof WebAssembly.Module);
    assert.ok(cache.getOrCompile(m3) instanceof WebAssembly.Module);
    // Hit on m3
    assert.ok(cache.getOrCompile(m3) instanceof WebAssembly.Module);

    // Failing compile increments compileErrors without inserting entry
    assert.throws(() => cache.getOrCompile(new Uint8Array([0x00, 0x61, 0x73, 0x6d])));

    const sMid = cache.getStats();
    assert.equal(sMid.hits, 2);
    assert.equal(sMid.misses, 3);
    assert.equal(sMid.hitRate, 2 / 5);
    assert.equal(sMid.compileCount, 2);
    assert.equal(sMid.compileErrors, 2);
    assert.equal(sMid.evictions, 2);
    assert.equal(sMid.entries, 2);
    assert.ok(sMid.totalCompileMs >= 0);
    assert.ok(sMid.avgCompileMs >= 0);
    assert.ok(sMid.lastCompileMs >= 0);

    cache.clear();
    const sCleared = cache.getStats();
    assert.equal(sCleared.hits, 0);
    assert.equal(sCleared.misses, 0);
    assert.equal(sCleared.hitRate, 0);
    assert.equal(sCleared.evictions, 0);
    assert.equal(sCleared.compileCount, 0);
    assert.equal(sCleared.compileErrors, 0);
    assert.equal(sCleared.hydratedEntries, 0);
    assert.equal(sCleared.totalCompileMs, 0);
    assert.equal(sCleared.avgCompileMs, 0);
    assert.equal(sCleared.lastCompileMs, 0);

    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache isolates abiKey and auto-evicts version-mismatched and corrupt entries", async () => {
  const m1 = makeWasm64Module(41n);
  const m2 = makeWasm64Module(42n);
  const deletedKeys = [];
  const storedRows = [
    { hash: `v1:${hashWasmBytes(m1)}`, abiKey: "v1", bytes: m1 },
    { hash: hashWasmBytes(m1), bytes: m1 }, // unversioned legacy row
    { hash: `v2:${hashWasmBytes(m2)}`, abiKey: "v2", bytes: m2 },
    { hash: `v2:corrupt-empty`, abiKey: "v2", bytes: new Uint8Array(0) },
    { hash: `v2:corrupt-wasm`, abiKey: "v2", bytes: new Uint8Array([0x00, 0x61, 0x73, 0x6d]) },
  ];

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = {
        result: null,
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
      };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = { result: storedRows, onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  delete(key) {
                    deletedKeys.push(key);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  clear() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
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
    const cache = createPersistentCodeCache({ dbName: "w126b-abikey-test", abiKey: "v2", maxEntries: 8 });
    await cache.ready;
    await cache.flush();

    const s0 = cache.getStats();
    assert.equal(s0.hydratedEntries, 1);
    assert.equal(s0.compileErrors, 2);
    assert.equal(s0.evictions, 4); // 2 abiKey mismatches + 2 corrupt entries
    assert.equal(s0.entries, 1);
    assert.deepEqual(deletedKeys.sort(), [
      hashWasmBytes(m1),
      `v1:${hashWasmBytes(m1)}`,
      "v2:corrupt-empty",
      "v2:corrupt-wasm",
    ].sort());

    // m2 hits hydrated v2 entry; m1 misses and compiles cleanly into v2 namespace
    assert.ok(cache.getOrCompile(m2) instanceof WebAssembly.Module);
    assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().misses, 1);

    // Corrupt null-module entry set via set() is auto-evicted on get()
    cache.set("bad-key", null, m1);
    assert.equal(cache.get("bad-key"), undefined);
    assert.equal(cache.getStats().compileErrors, 3);
    assert.equal(cache.getStats().evictions, 5);

    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache get() refreshes LRU order and evicts oldest entry from memory and IndexedDB on maxEntries overflow", async () => {
  const m1 = makeWasm64Module(51n);
  const m2 = makeWasm64Module(52n);
  const m3 = makeWasm64Module(53n);
  const mod1 = new WebAssembly.Module(m1);
  const mod2 = new WebAssembly.Module(m2);
  const mod3 = new WebAssembly.Module(m3);
  const deletedKeys = [];

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = {
        result: null,
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
      };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = { result: [], onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  delete(key) {
                    deletedKeys.push(key);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  clear() {
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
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
    const cache = createPersistentCodeCache({ dbName: "w126c-lru-test", maxEntries: 2 });
    await cache.ready;
    assert.equal(cache.getStats().maxEntries, 2);

    cache.set("k1", mod1, m1);
    cache.set("k2", mod2, m2);
    // Refresh k1 via get() so k2 becomes the LRU entry
    assert.equal(cache.get("k1"), mod1);

    // Adding k3 must evict k2 (oldest), keeping k1 and k3
    cache.set("k3", mod3, m3);
    await cache.flush();

    assert.equal(cache.get("k1"), mod1);
    assert.equal(cache.get("k2"), undefined);
    assert.equal(cache.get("k3"), mod3);
    assert.deepEqual(deletedKeys, ["k2"]);
    assert.equal(cache.getStats().entries, 2);
    assert.equal(cache.getStats().evictions, 1);

    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache tracks hydratedMs across rounds and fex-browser-runner exposes __fexCodeCacheStats prewarm hook", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("./fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /__fexCodeCacheStats/);
  assert.match(runnerHtml, /PersistentCodeCache\.js/);

  const m1 = makeWasm64Module(61n);
  const store = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                queueMicrotask(() => tx.oncomplete?.());
              },
              delete(key) {
                store.delete(key);
                queueMicrotask(() => tx.oncomplete?.());
              },
              clear() {
                store.clear();
                queueMicrotask(() => tx.oncomplete?.());
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const c1 = createPersistentCodeCache({ dbName: "w130-prewarm-test", maxEntries: 8 });
    await c1.ready;
    assert.ok(c1.getOrCompile(m1) instanceof WebAssembly.Module);
    await c1.flush();
    await c1.close();

    const c2 = createPersistentCodeCache({ dbName: "w130-prewarm-test", maxEntries: 8 });
    await c2.ready;
    const s2 = c2.getStats();
    assert.equal(s2.hydratedEntries, 1);
    assert.ok(s2.hydratedMs >= 0);
    assert.equal(s2.compileCount, 0);
    assert.equal(s2.stores, 0);
    assert.ok(c2.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().hits, 1);
    assert.equal(c2.getStats().hitRate, 1);
    assert.equal(c1.getStats().stores, 1);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("build-private-code-arena-runtime.py wires shared PersistentCodeCache into createGeneratedCodeImports", async () => {
  const fs = await import("node:fs");
  const builderPy = fs.readFileSync(
    new URL("../scripts/build-private-code-arena-runtime.py", import.meta.url),
    "utf8",
  );
  assert.match(builderPy, /import\s*\{\s*createPersistentCodeCache\s*\}\s*from\s*"\.\/private-code-arena\/PersistentCodeCache\.js"/);
  assert.match(builderPy, /createPersistentCodeCache\(\{\s*dbName:\s*"wafex-code-cache",\s*maxEntries:\s*65536,\s*maxTotalBytes:\s*512 \* 1024 \* 1024/);
  assert.match(builderPy, /codeCache:\s*get_shared_code_cache\(\)/);
  assert.match(builderPy, /PersistentCodeCache\.d\.ts/);
  assert.match(builderPy, /shared_code_cache[\s\S]*cache\.close\(\)/);
});

test("build-private-code-arena-runtime.py --sync-runtime-dir updates external runtime idempotently and rejects helper mismatch", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w132-sync-runtime-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });

    const oldWorker = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      "const active_generated_code_retires = new Set();",
      "const retire_active_generated_code = () => {",
      "    for (const retire of active_generated_code_retires) { try { retire(); } catch {} }",
      "    active_generated_code_retires.clear();",
      "};",
      "function init(context, helpers) {",
      "    let generatedCode;",
      "    const generatedImports = () => {",
      "        if (!generatedCode) {",
      "                generatedCode = createGeneratedCodeImports({",
      "                    memory: context.memory,",
      "                    helpers,",
      "                    maxSlots: 16384,",
      "                    maxBytes: 128 * 1024 * 1024,",
      "                    maxArenas: 4,",
      "                });",
      "        }",
      "        return generatedCode;",
      "    };",
      "    return generatedImports;",
      "}",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), oldWorker, "utf8");
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html>old</html>", "utf8");
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );

    // 1. Sync updates private-code-arena/*.js, worker.js, fex-browser-runner.html, and manifest
    const out1 = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out1.ok, true);
    assert.equal(out1.workerPatched, true);
    assert.equal(out1.runnerSynced, true);
    const syncedRunner = fs.readFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "utf8");
    assert.match(syncedRunner, /probeCodeCache\(2,\s*"prewarm"\)/);
    assert.match(syncedRunner, /probeCodeCache\(2,\s*"post-round"\)/);
    assert.match(syncedRunner, /maxEntries:\s*65536/);
    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /createPersistentCodeCache/);
    assert.match(workerAfter, /void get_shared_code_cache\(\);/);
    assert.match(workerAfter, /codeCache:\s*get_shared_code_cache\(\)/);
    assert.match(workerAfter, /type:\s*"code_cache_stats"/);
    assert.match(workerAfter, /emit_code_cache_stats/);
    assert.match(workerAfter, /cache\.flushSync\?\.\(\);\s*emit_code_cache_stats\(cache\)/);
    assert.match(workerAfter, /code_cache_publish_count/);
    assert.match(workerAfter, /maxEntries:\s*65536/);
    assert.match(workerAfter, /maxTotalBytes:\s*512 \* 1024 \* 1024/);
    assert.match(fs.readFileSync(path.join(arenaDir, "PersistentCodeCache.js"), "utf8"), /hydratedMs/);
    assert.match(fs.readFileSync(path.join(arenaDir, "PersistentCodeCache.js"), "utf8"), /lazyMaterializations/);
    assert.match(fs.readFileSync(path.join(arenaDir, "PersistentCodeCache.js"), "utf8"), /lazyMaterializeMs/);
    const manifestAfter = JSON.parse(fs.readFileSync(path.join(tmpDir, "private-code-arena-build.json"), "utf8"));
    assert.equal(manifestAfter.codeCacheMaxEntries, 65536);
    assert.equal(manifestAfter.codeCacheMaxTotalBytes, 512 * 1024 * 1024);

    // 2. Re-running is idempotent (workerPatched: false)
    const out2 = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { encoding: "utf8" }),
    );
    assert.equal(out2.ok, true);
    assert.equal(out2.workerPatched, false);

    // 2b. Older patched worker.js missing maxTotalBytes upgrades idempotently
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      workerAfter.replace(/\n\s*maxTotalBytes:\s*512 \* 1024 \* 1024,/, ""),
      "utf8",
    );
    const outUpgrade = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { encoding: "utf8" }),
    );
    assert.equal(outUpgrade.ok, true);
    assert.equal(outUpgrade.workerPatched, true);
    assert.match(fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8"), /maxTotalBytes:\s*512 \* 1024 \* 1024/);

    // 2c. Older patched worker.js missing flushSync upgrades idempotently
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      workerAfter.replace(/\n\s*cache\.flushSync\?\.\(\);/, ""),
      "utf8",
    );
    const outUpgradeFlush = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { encoding: "utf8" }),
    );
    assert.equal(outUpgradeFlush.ok, true);
    assert.equal(outUpgradeFlush.workerPatched, true);
    assert.match(
      fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8"),
      /cache\.flushSync\?\.\(\);\s*emit_code_cache_stats\(cache\)/,
    );

    // 3. Mismatched helpers in private-code-arena-build.json must fail cleanly
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers: ["WafexBogus"] }, null, 2),
      "utf8",
    );
    assert.throws(() =>
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { stdio: "pipe" }),
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache coalesces burst puts/evictions into a single batched IndexedDB transaction across rounds", async () => {
  const modules = [71n, 72n, 73n, 74n, 75n].map((n) => makeWasm64Module(n));
  const store = new Map();
  let rwTxCount = 0;
  let putOps = 0;
  let deleteOps = 0;

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction(_name, mode) {
            if (mode === "readwrite") rwTxCount++;
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                putOps++;
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                deleteOps++;
                store.delete(key);
                completeSoon();
              },
              clear() {
                store.clear();
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    // Round 1: burst of 5 compiles with maxEntries=3 -> 2 evictions overwritten/coalesced into 1 rw tx
    const c1 = createPersistentCodeCache({ dbName: "w133-batch-idb", maxEntries: 3 });
    await c1.ready;
    for (const m of modules) {
      assert.ok(c1.getOrCompile(m) instanceof WebAssembly.Module);
    }
    await c1.flush();
    const s1 = c1.getStats();
    assert.equal(s1.stores, 5);
    assert.equal(s1.evictions, 2);
    assert.equal(s1.entries, 3);
    assert.equal(s1.idbTransactions, 1);
    assert.equal(rwTxCount, 1);
    assert.equal(store.size, 3);
    assert.equal(putOps, 3);
    assert.equal(deleteOps, 2);
    await c1.close();

    // Round 2: cold-start hydration restores the 3 surviving modules with 0 compiles and 100% hitRate
    const c2 = createPersistentCodeCache({ dbName: "w133-batch-idb", maxEntries: 3 });
    await c2.ready;
    const s2Init = c2.getStats();
    assert.equal(s2Init.hydratedEntries, 3);
    assert.ok(s2Init.hydratedMs >= 0);
    for (const m of modules.slice(2)) {
      assert.ok(c2.getOrCompile(m) instanceof WebAssembly.Module);
    }
    const s2 = c2.getStats();
    assert.equal(s2.hits, 3);
    assert.equal(s2.misses, 0);
    assert.equal(s2.hitRate, 1);
    assert.equal(s2.compileCount, 0);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache enforces maxTotalBytes byte budget and tracks totalBytes across evictions, clear, and close", async () => {
  const m1 = makeWasm64Module(81n);
  const m2 = makeWasm64Module(82n);
  const m3 = makeWasm64Module(83n);
  assert.ok(m1.byteLength > 20 && m1.byteLength < 100);

  // maxTotalBytes allows 2 modules, evicts oldest when 3rd exceeds byte budget
  const budget = m1.byteLength * 2;
  const cache = createPersistentCodeCache({ maxEntries: 16, maxTotalBytes: budget });
  await cache.ready;
  assert.equal(cache.getStats().maxTotalBytes, budget);

  cache.getOrCompile(m1);
  cache.getOrCompile(m2);
  assert.equal(cache.getStats().entries, 2);
  assert.equal(cache.getStats().totalBytes, budget);
  assert.equal(cache.getStats().evictions, 0);

  // Touch m1 via hot lookup, then insert m3 -> must evict m2 to stay within maxTotalBytes
  cache.getOrCompile(m1);
  cache.getOrCompile(m3);
  const s = cache.getStats();
  assert.equal(s.entries, 2);
  assert.ok(s.totalBytes <= budget);
  assert.equal(s.evictions, 1);

  // m1 and m3 hit; m2 was evicted
  assert.equal(cache.get(hashWasmBytes(m2)), undefined);
  assert.ok(cache.get(hashWasmBytes(m1)) instanceof WebAssembly.Module);
  assert.ok(cache.get(hashWasmBytes(m3)) instanceof WebAssembly.Module);

  cache.clear();
  assert.equal(cache.getStats().totalBytes, 0);

  cache.getOrCompile(m1);
  assert.equal(cache.getStats().totalBytes, m1.byteLength);
  await cache.close();
  assert.equal(cache.getStats().totalBytes, 0);
});

test("PersistentCodeCache flushes synchronous bursts >= 64 immediately and tracks idbTransactions, idbCommittedTransactions, and bytesSaved", async () => {
  const store = new Map();
  let rwTxCount = 0;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction(_name, mode) {
            if (mode === "readwrite") rwTxCount++;
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
              clear() {
                store.clear();
                completeSoon();
              },
            });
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
      dbName: "w135-sync-burst",
      maxEntries: 256,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await cache.ready;

    // Compile 70 distinct modules in a single synchronous burst without yielding to microtasks
    const mods = [];
    for (let i = 0; i < 70; i++) {
      const m = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]);
      mods.push(m);
      cache.getOrCompile(m);
    }

    // Before any await/microtask yield, the 64-op threshold must already have submitted 1 IDB tx
    const sMid = cache.getStats();
    assert.equal(sMid.stores, 70);
    assert.equal(sMid.idbTransactions, 1);
    assert.equal(sMid.idbPendingOps, 6);
    assert.equal(rwTxCount, 1);

    // Hit 2 modules (1 MRU hit + 1 mem.get() hit) and verify bytesSaved
    cache.getOrCompile(mods[69]);
    cache.getOrCompile(mods[0]);
    assert.equal(cache.getStats().hits, 2);
    assert.equal(cache.getStats().bytesSaved, mods[69].byteLength + mods[0].byteLength);

    await cache.flush();
    const sEnd = cache.getStats();
    assert.equal(sEnd.idbTransactions, 2);
    assert.equal(sEnd.idbCommittedTransactions, 2);
    assert.equal(sEnd.idbPendingOps, 0);
    assert.equal(store.size, 70);
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache close() synchronously submits remaining < 64 queuedWrites before awaiting tx.oncomplete and db.close()", async () => {
  const store = new Map();
  let dbClosed = false;
  let txCompletedBeforeDbClose = false;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {
            dbClosed = true;
          },
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => {
                  txCompletedBeforeDbClose = !dbClosed;
                  tx.oncomplete?.();
                });
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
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
      dbName: "w135c-close-flush",
      maxEntries: 64,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await cache.ready;

    for (let i = 0; i < 5; i++) {
      cache.getOrCompile(new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, i]));
    }
    assert.equal(cache.getStats().idbPendingOps, 5);
    assert.equal(cache.getStats().idbTransactions, 0);

    // Calling close() synchronously submits the remaining 5 queuedWrites immediately
    const closePromise = cache.close();
    assert.equal(cache.getStats().idbPendingOps, 0);
    assert.equal(cache.getStats().idbTransactions, 1);
    assert.equal(dbClosed, false);

    await closePromise;
    assert.equal(dbClosed, true);
    assert.equal(txCompletedBeforeDbClose, true);
    assert.equal(cache.getStats().idbCommittedTransactions, 1);
    assert.equal(store.size, 5);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache Round 1 -> Round 2 hydration skips already-compiled keys and runner probeCodeCache matches worker budget", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("./fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /dbName:\s*"wafex-code-cache"[\s\S]*maxEntries:\s*65536[\s\S]*maxTotalBytes:\s*512 \* 1024 \* 1024/);
  assert.match(runnerHtml, /probeCodeCache\(1,\s*"prewarm"\)[\s\S]*probeCodeCache\(1,\s*"post-round"\)[\s\S]*probeCodeCache\(2,\s*"prewarm"\)[\s\S]*probeCodeCache\(2,\s*"post-round"\)/);

  const m1 = makeWasm64Module(91n);
  const m2 = makeWasm64Module(92n);
  const store = new Map();
  let compiles = 0;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    // Round 1: compile & persist m1 and m2
    const c1 = createPersistentCodeCache({ dbName: "w137-r1-r2", maxEntries: 2048, maxTotalBytes: 64 * 1024 * 1024 });
    await c1.ready;
    c1.getOrCompile(m1);
    c1.getOrCompile(m2);
    await c1.close();

    // Round 2: call getOrCompile(m1) BEFORE ready finishes; ready must skip re-compiling m1 and hydrate m2
    const c2 = createPersistentCodeCache({
      dbName: "w137-r1-r2",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => {
        compiles++;
        return new WebAssembly.Module(bytes);
      },
    });
    assert.ok(c2.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(compiles, 1);
    await c2.ready;
    assert.equal(compiles, 1); // lazy hydration defers compiling m2 until first hit
    assert.equal(c2.getStats().hydratedEntries, 1);

    // Subsequent lookup of m2 hits hydrated cache with bytesSaved > 0 and compiles m2 once on demand
    assert.ok(c2.getOrCompile(m2) instanceof WebAssembly.Module);
    assert.equal(compiles, 2);
    const s2 = c2.getStats();
    assert.equal(s2.hits, 1);
    assert.equal(s2.bytesSaved, m2.byteLength);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache preserves early bytesSaved across ready hydration and trims excess hydrated bytes by LRU", async () => {
  const m1 = makeWasm64Module(101n);
  const m2 = makeWasm64Module(102n);
  const m3 = makeWasm64Module(103n);
  const modBytes = m1.byteLength;
  const store = new Map([
    [hashWasmBytes(m1), { hash: hashWasmBytes(m1), abiKey: "", bytes: m1 }],
    [hashWasmBytes(m2), { hash: hashWasmBytes(m2), abiKey: "", bytes: m2 }],
    [hashWasmBytes(m3), { hash: hashWasmBytes(m3), abiKey: "", bytes: m3 }],
  ]);

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    // Budget allows 2 modules (m1 + m3), 3rd must be trimmed by LRU
    const cache = createPersistentCodeCache({
      dbName: "w138-hydrate-budget",
      maxEntries: 16,
      maxTotalBytes: modBytes * 2,
    });

    // Early compile + hit of m1 BEFORE ready hydration finishes
    cache.getOrCompile(m1);
    cache.getOrCompile(m1);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().bytesSaved, modBytes);

    await cache.ready;
    await cache.flush();

    const s = cache.getStats();
    assert.equal(s.bytesSaved, modBytes); // preserved across ready hydration
    assert.equal(s.entries, 2);
    assert.ok(s.totalBytes <= modBytes * 2);
    assert.equal(s.evictions, 1); // m2 (oldest hydrated) trimmed, m1 (early MRU) + m3 kept
    assert.equal(s.hitRate, 1 / 2);
    assert.equal(s.idbPendingOps, 0);
    assert.ok(s.idbCommittedTransactions <= s.idbTransactions);
    assert.ok(cache.get(hashWasmBytes(m1)) instanceof WebAssembly.Module);
    assert.equal(cache.get(hashWasmBytes(m2)), undefined);
    assert.ok(cache.get(hashWasmBytes(m3)) instanceof WebAssembly.Module);

    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache flushSync() commits via tx.commit() and clear() isolates stale txEpoch completions", async () => {
  const store = new Map();
  let commitCalls = 0;
  let delayedTx = null;
  let deferFirstWrite = true;

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction(_name, mode) {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              commit() {
                commitCalls++;
              },
            };
            let scheduled = false;
            const completeSoon = () => {
              if (mode === "readwrite" && deferFirstWrite) {
                deferFirstWrite = false;
                delayedTx = tx;
                return;
              }
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
              clear() {
                store.clear();
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const m1 = makeWasm64Module(111n);
    const m2 = makeWasm64Module(112n);
    const c1 = createPersistentCodeCache({ dbName: "w139-flush-sync", maxEntries: 64 });
    await c1.ready;

    // Submit first batch synchronously via flushSync() with delayed completion, then clear()
    c1.getOrCompile(m1);
    c1.flushSync();
    assert.equal(commitCalls, 1);
    assert.equal(c1.getStats().idbPendingOps, 0);
    assert.equal(c1.getStats().idbTransactions, 1);
    assert.equal(c1.getStats().idbCommittedTransactions, 0);

    // clear() starts a new txEpoch; completing the pre-clear delayedTx must not inflate post-clear stats
    c1.clear();
    assert.equal(c1.getStats().idbTransactions, 0);
    assert.equal(c1.getStats().idbCommittedTransactions, 0);
    delayedTx?.oncomplete?.();
    assert.equal(c1.getStats().idbCommittedTransactions, 0);

    // Flush clear() + new entry via flushSync(), then fire-and-forget close() before Round 2 hydrates
    await c1.flush();
    assert.equal(c1.getStats().idbTransactions, 1);
    assert.equal(c1.getStats().idbCommittedTransactions, 1);

    c1.getOrCompile(m2);
    c1.flushSync();
    assert.equal(c1.getStats().idbPendingOps, 0);
    assert.equal(c1.getStats().idbTransactions, 2);
    assert.equal(store.size, 1);
    const c1Close = c1.close();

    // Round 2 hydrates m2 cleanly from IDB
    const c2 = createPersistentCodeCache({ dbName: "w139-flush-sync", maxEntries: 64 });
    await c2.ready;
    assert.equal(c2.getStats().hydratedEntries, 1);
    assert.ok(c2.get(hashWasmBytes(m2)) instanceof WebAssembly.Module);
    await c2.close();
    await c1Close;
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache multi-round worker close and reopen hydrates 200 blocks with 200 hits and bytesSaved > 0", async () => {
  const store = new Map();
  let commitCalls = 0;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              commit() {
                commitCalls++;
              },
            };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
              clear() {
                store.clear();
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const blocks = [];
    let expectedBytesSaved = 0;
    for (let i = 0; i < 200; i++) {
      const b = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]);
      blocks.push(b);
      expectedBytesSaved += b.byteLength;
    }

    // Round 1: write 200 blocks, flushSync() remaining < 64 tail, and close()
    const c1 = createPersistentCodeCache({
      dbName: "w140-reopen-200",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await c1.ready;

    for (let i = 0; i < blocks.length; i++) {
      c1.getOrCompile(blocks[i]);
    }
    c1.flushSync();
    assert.equal(commitCalls, 4); // 3x 64-op batches + 1x 8-op flushSync()
    assert.equal(c1.getStats().idbPendingOps, 0);
    await c1.close();

    const s1 = c1.getStats();
    assert.ok(s1.idbCommittedTransactions >= 1);
    assert.equal(s1.idbCommittedTransactions, 4);
    assert.equal(s1.idbPendingOps, 0);
    assert.equal(store.size, 200);

    // Round 2: reopen new instance from same IndexedDB and hit all 200 blocks
    let r2ExtraCompiles = 0;
    const c2 = createPersistentCodeCache({
      dbName: "w140-reopen-200",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => {
        r2ExtraCompiles++;
        return { len: bytes.byteLength };
      },
    });
    await c2.ready;
    assert.equal(r2ExtraCompiles, 0); // lazy hydration defers compileModule until first lookup

    for (let i = 0; i < blocks.length; i++) {
      c2.getOrCompile(blocks[i]);
    }
    assert.equal(r2ExtraCompiles, 200); // each hydrated block compiled once on demand

    const s2 = c2.getStats();
    assert.equal(s2.hydratedEntries, 200);
    assert.equal(s2.hits, 200);
    assert.equal(s2.misses, 0);
    assert.equal(s2.bytesSaved, expectedBytesSaved);
    assert.ok(s2.bytesSaved > 0);
    assert.equal(s2.idbPendingOps, 0);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache 3-round warm-start preserves getOrCompile() zero-compile hit path and exact bytesSaved across flushSync()/tx.commit()", async () => {
  const store = new Map();
  let commitCalls = 0;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              commit() {
                commitCalls++;
              },
            };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
              clear() {
                store.clear();
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const makeBlock = (i) =>
      new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff, (i % 7) + 1]);
    const r1Blocks = Array.from({ length: 70 }, (_, i) => makeBlock(i));
    const r2NewBlocks = Array.from({ length: 10 }, (_, i) => makeBlock(100 + i));
    const sum70 = r1Blocks.reduce((acc, b) => acc + b.byteLength, 0);
    const sum80 = sum70 + r2NewBlocks.reduce((acc, b) => acc + b.byteLength, 0);

    // Round 1: cold compile 70 blocks (64 batch + 6 tail flushed via flushSync + tx.commit)
    let r1Compiles = 0;
    const c1 = createPersistentCodeCache({
      dbName: "w141-3round-warm",
      abiKey: "w141",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => {
        r1Compiles++;
        return { len: bytes.byteLength };
      },
    });
    await c1.ready;
    for (const b of r1Blocks) c1.getOrCompile(b);
    c1.flushSync();
    await c1.close();
    const s1 = c1.getStats();
    assert.equal(r1Compiles, 70);
    assert.equal(commitCalls, 2);
    assert.equal(s1.compileCount, 70);
    assert.equal(s1.hits, 0);
    assert.equal(s1.bytesSaved, 0);
    assert.equal(s1.idbCommittedTransactions, 2);
    assert.equal(s1.idbPendingOps, 0);

    // Round 2: warm-start 70 blocks + compile 10 new blocks + flushSync + post-flushSync MRU/mem hits
    let r2Compiles = 0;
    const c2 = createPersistentCodeCache({
      dbName: "w141-3round-warm",
      abiKey: "w141",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => {
        r2Compiles++;
        return { len: bytes.byteLength };
      },
    });
    await c2.ready;
    assert.equal(r2Compiles, 0);
    for (const b of r1Blocks) c2.getOrCompile(b);
    assert.equal(r2Compiles, 70);
    for (const b of r2NewBlocks) c2.getOrCompile(b);
    assert.equal(r2Compiles, 80);

    c2.flushSync();
    assert.equal(c2.getStats().idbPendingOps, 0);
    // Repeat hits after flushSync(): MRU fast-path hit on last block + mem.get hit on first new block
    c2.getOrCompile(r2NewBlocks[9]);
    c2.getOrCompile(r2NewBlocks[0]);
    assert.equal(r2Compiles, 80);

    await c2.close();
    const s2 = c2.getStats();
    assert.equal(s2.hydratedEntries, 70);
    assert.equal(s2.compileCount, 10);
    assert.equal(s2.hits, 72);
    assert.equal(s2.misses, 10);
    assert.equal(s2.bytesSaved, sum70 + r2NewBlocks[9].byteLength + r2NewBlocks[0].byteLength);
    assert.ok(s2.idbCommittedTransactions >= 1);

    // Round 3: full warm-start of all 80 blocks -> 0 post-hydration compiles, hitRate=1
    let r3Compiles = 0;
    const c3 = createPersistentCodeCache({
      dbName: "w141-3round-warm",
      abiKey: "w141",
      maxEntries: 2048,
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => {
        r3Compiles++;
        return { len: bytes.byteLength };
      },
    });
    await c3.ready;
    assert.equal(r3Compiles, 0);
    for (const b of [...r1Blocks, ...r2NewBlocks]) c3.getOrCompile(b);
    assert.equal(r3Compiles, 80);
    for (const b of [...r1Blocks, ...r2NewBlocks]) c3.getOrCompile(b);
    assert.equal(r3Compiles, 80);

    const s3 = c3.getStats();
    assert.equal(s3.hydratedEntries, 80);
    assert.equal(s3.hits, 160);
    assert.equal(s3.misses, 0);
    assert.equal(s3.compileCount, 0);
    assert.equal(s3.totalCompileMs, 0);
    assert.equal(s3.hitRate, 1);
    assert.equal(s3.bytesSaved, sum80 * 2);
    assert.equal(s3.idbPendingOps, 0);
    await c3.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache coalesces multi-turn cold-boot writes before openDb() and bounds pending queue via maxPendingWrites", async () => {
  const store = new Map();
  let resolveOpen = null;
  let rwTxCount = 0;
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      resolveOpen = () => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction(_name, mode) {
            if (mode === "readwrite") rwTxCount++;
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      };
      return req;
    },
  };

  try {
    const cache = createPersistentCodeCache({
      dbName: "w142-coalesce-cap",
      maxEntries: 16,
      maxPendingWrites: 3,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });

    // Turn 1 before openDb() resolves
    const blocks = Array.from({ length: 5 }, (_, i) =>
      new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i]),
    );
    cache.getOrCompile(blocks[0]);
    cache.getOrCompile(blocks[1]);
    await Promise.resolve();

    // Turn 2 before openDb() resolves: total 5 > maxPendingWrites=3 -> 2 oldest pending puts dropped
    cache.getOrCompile(blocks[2]);
    cache.getOrCompile(blocks[3]);
    cache.getOrCompile(blocks[4]);
    assert.equal(cache.getStats().idbPendingOps, 3);
    assert.equal(cache.getStats().idbDroppedPendingOps, 2);
    assert.equal(rwTxCount, 0);

    // Resolve openDb() -> all 3 remaining pending writes coalesce into 1 single readwrite transaction
    resolveOpen();
    await cache.ready;
    await cache.flush();

    const s = cache.getStats();
    assert.equal(rwTxCount, 1);
    assert.equal(s.idbTransactions, 1);
    assert.equal(s.idbCommittedTransactions, 1);
    assert.equal(s.idbPendingOps, 0);
    assert.equal(s.idbDroppedPendingOps, 2);
    assert.equal(store.size, 3);
    assert.ok(store.has(hashWasmBytes(blocks[2])));
    assert.ok(store.has(hashWasmBytes(blocks[3])));
    assert.ok(store.has(hashWasmBytes(blocks[4])));
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache defaults maxEntries to 16384 and avoids eviction thrashing above 2048 blocks within maxTotalBytes", async () => {
  const store = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    // Default maxEntries must be 65536; 2500 distinct blocks fit with 0 evictions under 512 MiB
    const c1 = createPersistentCodeCache({
      dbName: "w143-16k-entries",
      maxTotalBytes: 512 * 1024 * 1024,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    assert.equal(c1.getStats().maxEntries, 65536);
    await c1.ready;

    const blocks = Array.from({ length: 2500 }, (_, i) =>
      new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]),
    );
    for (const b of blocks) c1.getOrCompile(b);
    c1.flushSync();
    await c1.close();
    const s1 = c1.getStats();
    assert.equal(s1.stores, 2500);
    assert.equal(s1.evictions, 0);
    assert.equal(store.size, 2500);

    // Round 2 hydrates all 2500 blocks with 0 evictions when within byte budget
    const c2 = createPersistentCodeCache({
      dbName: "w143-16k-entries",
      maxTotalBytes: 64 * 1024 * 1024,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await c2.ready;
    assert.equal(c2.getStats().hydratedEntries, 2500);
    assert.equal(c2.getStats().entries, 2500);
    assert.equal(c2.getStats().evictions, 0);
    await c2.close();

    // Tight byte budget (1000 * 10B = 10000B) still enforces maxTotalBytes eviction during hydration
    const c3 = createPersistentCodeCache({
      dbName: "w143-16k-entries",
      maxTotalBytes: 10000,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await c3.ready;
    const s3 = c3.getStats();
    assert.equal(s3.entries, 1000);
    assert.equal(s3.evictions, 1500);
    assert.ok(s3.totalBytes <= 10000);
    await c3.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache releases raw Wasm bytes/words after IDB commit and during ready hydration while preserving totalBytes and hits", async () => {
  const store = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const m1 = makeWasm64Module(11n);
    const m2 = makeWasm64Module(12n);

    // Round 1: retainedBytes tracks in-memory raw bytes before IDB commit, then drops to 0 on commit
    const c1 = createPersistentCodeCache({ dbName: "w144-release-bytes", maxEntries: 64 });
    await c1.ready;
    c1.getOrCompile(m1);
    c1.getOrCompile(m2);
    assert.equal(c1.getStats().retainedBytes, m1.byteLength + m2.byteLength);
    assert.equal(c1.getStats().totalBytes, m1.byteLength + m2.byteLength);

    await c1.flush();
    assert.equal(c1.getStats().retainedBytes, 0);
    assert.equal(c1.getStats().totalBytes, m1.byteLength + m2.byteLength);
    assert.ok(c1.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(c1.getStats().hits, 1);
    assert.equal(c1.getStats().bytesSaved, m1.byteLength);
    await c1.close();
    assert.equal(c1.getStats().retainedBytes, 0);
    assert.equal(c1.getStats().totalBytes, 0);

    // Round 2: ready hydration holds rawBytes lazily until on-demand compile, then releases them (retainedBytes -> 0)
    const c2 = createPersistentCodeCache({ dbName: "w144-release-bytes", maxEntries: 64 });
    await c2.ready;
    assert.equal(c2.getStats().hydratedEntries, 2);
    assert.equal(c2.getStats().retainedBytes, m1.byteLength + m2.byteLength);
    assert.equal(c2.getStats().totalBytes, m1.byteLength + m2.byteLength);
    assert.ok(c2.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().retainedBytes, m2.byteLength);
    assert.ok(c2.getOrCompile(m2) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().retainedBytes, 0);
    assert.equal(c2.getStats().hits, 2);
    assert.equal(c2.getStats().bytesSaved, m1.byteLength + m2.byteLength);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache onPersist forwards batches synchronously during sync Wasm and build-private-code-arena-runtime wires await_shared_code_cache_ready + code_cache_put", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  // 1. Verify onPersist forwards 64-block batch + flushSync tail synchronously without worker IDB open
  const hostStore = new Map();
  const forwardedBatches = [];
  const c1 = createPersistentCodeCache({
    dbName: "w146-on-persist",
    maxEntries: 16384,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: (batch) => {
      forwardedBatches.push(batch);
      if (batch.clear) hostStore.clear();
      for (const op of batch.ops) {
        if (op.op === "delete") hostStore.delete(op.hash);
        else hostStore.set(op.hash, { hash: op.hash, abiKey: op.abiKey, bytes: new Uint8Array(op.bytes) });
      }
    },
  });

  const blocks = Array.from({ length: 70 }, (_, i) =>
    new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]),
  );
  for (const b of blocks) c1.getOrCompile(b);
  assert.equal(forwardedBatches.length, 1);
  assert.equal(forwardedBatches[0].ops.length, 64);
  assert.equal(c1.getStats().idbTransactions, 1);
  assert.equal(c1.getStats().idbCommittedTransactions, 1);
  assert.equal(c1.getStats().retainedBytes, 6 * 10);

  c1.flushSync();
  assert.equal(forwardedBatches.length, 2);
  assert.equal(forwardedBatches[1].ops.length, 6);
  assert.equal(c1.getStats().idbTransactions, 2);
  assert.equal(c1.getStats().idbCommittedTransactions, 2);
  assert.equal(c1.getStats().retainedBytes, 0);
  assert.equal(hostStore.size, 70);
  await c1.close();

  // 2. Verify build-private-code-arena-runtime.py patches worker.js (await_shared_code_cache_ready + code_cache_put) & index.js (case "code_cache_put")
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w146-sync-runtime-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });

    const workerSrc = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      "const active_generated_code_retires = new Set();",
      "const retire_active_generated_code = () => {",
      "    for (const retire of active_generated_code_retires) { try { retire(); } catch {} }",
      "    active_generated_code_retires.clear();",
      "};",
      "function init(context, helpers) {",
      "    let generatedCode;",
      "    const generatedImports = () => {",
      "        if (!generatedCode) {",
      "                generatedCode = createGeneratedCodeImports({",
      "                    memory: context.memory,",
      "                    helpers,",
      "                    maxSlots: 16384,",
      "                    maxBytes: 128 * 1024 * 1024,",
      "                    maxArenas: 4,",
      "                });",
      "        }",
      "        return generatedCode;",
      "    };",
      "    return generatedImports;",
      "}",
      "listen_endpoint(endpoint, {",
      "    message(raw) {",
      "        const message = raw;",
      '        if (message.type === "forwarded_init") {',
      "            message.port.onmessage = ({ data }) => {",
      "                start_with_shared_ack({ ...data });",
      "            };",
      "            return;",
      "        }",
      "        start_with_shared_ack(message);",
      "    },",
      "});",
    ].join("\n");
    const indexSrc = [
      "switch (message.type) {",
      '                        case "worker_exit": {',
      "                            break;",
      "                        }",
      "}",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), workerSrc, "utf8");
    fs.writeFileSync(path.join(kernelDist, "index.js"), indexSrc, "utf8");
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "b".repeat(40), helpers }, null, 2),
      "utf8",
    );

    const out = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { encoding: "utf8" }),
    );
    assert.equal(out.ok, true);
    assert.equal(out.workerPatched, true);
    assert.ok(out.syncedFiles.some((f) => f.endsWith("index.js")));

    const patchedWorker = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(patchedWorker, /type:\s*"code_cache_put"/);
    assert.match(patchedWorker, /await_shared_code_cache_ready/);
    assert.match(patchedWorker, /Promise\.race\(\[\s*cache\.ready,/);
    assert.match(patchedWorker, /async message\(raw\)/);
    assert.match(patchedWorker, /await await_shared_code_cache_ready\([^)]*\);\s*start_with_shared_ack\(message\);/);

    const patchedIndex = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    assert.match(patchedIndex, /case "code_cache_put":/);
    assert.match(patchedIndex, /case "code_cache_stats":/);
    assert.match(patchedIndex, /import \{ handleCodeCacheHostMessage \} from "\.\/private-code-arena\/CodeCacheHost\.js";/);
    assert.match(patchedIndex, /handleCodeCacheHostMessage\(message\)/);
    const hostModule = readCompiledCodeCacheHost(fs, path, kernelDist, repoRoot);
    assert.match(hostModule, /__fexCodeCacheHostSeen/);
    assert.match(hostModule, /__fexCodeCacheHostDbs/);
    assert.match(hostModule, /__fexCloseHostCodeCache/);
    assert.match(hostModule, /tx\.commit\(\)/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache deduplicates in-session onPersist hashes and chunks oversized batches to <= 64 ops", async () => {
  const forwardedBatches = [];
  const cache = createPersistentCodeCache({
    dbName: "w147-dedup-chunk",
    maxEntries: 2, // tight in-memory cap so m1 gets evicted and recompiled in-session
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: (batch) => {
      forwardedBatches.push(batch);
    },
  });

  const m1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1]);
  const m2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 2]);
  const m3 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 3]);

  // Compile m1 and flush via flushSync() -> m1 is in persistedHashes
  cache.getOrCompile(m1);
  cache.flushSync();
  assert.equal(forwardedBatches.length, 1);
  assert.equal(forwardedBatches[0].ops.length, 1);

  // Evict m1 by compiling m2 and m3 (note: deleteEntry(m1) removes m1 from persistedHashes so recompile re-persists)
  // Instead test direct in-session dedup when m1 stays in persistedHashes via a larger maxEntries cache:
  const dedupBatches = [];
  const c2 = createPersistentCodeCache({
    dbName: "w147-dedup-2",
    maxEntries: 256,
    compileModule: (bytes) => ({ len: bytes.byteLength }),
    onPersist: (batch) => {
      dedupBatches.push(batch);
    },
  });

  // Compile 150 blocks in one sync burst -> 64 + 64 + 22 (flushSync) = 3 chunks <= 64 each
  const blocks = Array.from({ length: 150 }, (_, i) =>
    new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, i & 0xff, (i >> 8) & 0xff]),
  );
  for (const b of blocks) c2.getOrCompile(b);
  c2.flushSync();
  assert.equal(dedupBatches.length, 3);
  assert.deepEqual(
    dedupBatches.map((b) => b.ops.length),
    [64, 64, 22],
  );
  assert.ok(dedupBatches.every((b) => b.ops.length <= 64));

  // Re-setting an already-persisted hash in-session via set() or evict-less path does not re-postMessage
  // and getOrCompile() hits in memory with 0 extra batches
  for (const b of blocks) c2.getOrCompile(b);
  c2.flushSync();
  assert.equal(dedupBatches.length, 3);

  await cache.close();
  await c2.close();
});

test("PersistentCodeCache maintains consistent idbTransactions, idbCommittedTransactions, idbDeduplicatedPuts, and bytesSaved across onPersist and native IDB multi-round restarts", async () => {
  const hostStore = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...hostStore.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                hostStore.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                hostStore.delete(key);
                completeSoon();
              },
              clear() {
                hostStore.clear();
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const hostPersist = (batch) => {
      if (batch.clear) hostStore.clear();
      for (const op of batch.ops) {
        if (op.op === "delete") hostStore.delete(op.hash);
        else hostStore.set(op.hash, { hash: op.hash, abiKey: op.abiKey, bytes: new Uint8Array(op.bytes) });
      }
    };
    const mk = (i) => new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, i & 0xff, (i >> 8) & 0xff]);
    const r1Blocks = Array.from({ length: 70 }, (_, i) => mk(i));
    const r2Blocks = Array.from({ length: 5 }, (_, i) => mk(200 + i));
    const sum70 = r1Blocks.reduce((a, b) => a + b.byteLength, 0);
    const sum75 = sum70 + r2Blocks.reduce((a, b) => a + b.byteLength, 0);

    // Round 1: onPersist mode writes 70 blocks (64 + 6 via flushSync)
    const c1 = createPersistentCodeCache({
      dbName: "w148b-consistency",
      maxEntries: 16384,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
      onPersist: hostPersist,
    });
    await c1.ready;
    for (const b of r1Blocks) c1.getOrCompile(b);
    c1.flushSync();
    const s1 = c1.getStats();
    assert.equal(s1.idbTransactions, 2);
    assert.equal(s1.idbCommittedTransactions, 2);
    assert.equal(s1.idbDeduplicatedPuts, 0);
    assert.equal(s1.bytesSaved, 0);
    assert.equal(s1.retainedBytes, 0);
    await c1.close();

    // Round 2: onPersist + IDB hydration hydrates 70, hits 70, writes 5 new blocks
    const c2 = createPersistentCodeCache({
      dbName: "w148b-consistency",
      maxEntries: 16384,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
      onPersist: hostPersist,
    });
    await c2.ready;
    for (const b of r1Blocks) c2.getOrCompile(b);
    for (const b of r2Blocks) c2.getOrCompile(b);
    c2.flushSync();
    const s2 = c2.getStats();
    assert.equal(s2.hydratedEntries, 70);
    assert.equal(s2.hits, 70);
    assert.equal(s2.misses, 5);
    assert.equal(s2.bytesSaved, sum70);
    assert.equal(s2.idbTransactions, 1);
    assert.equal(s2.idbCommittedTransactions, 1);
    assert.equal(s2.retainedBytes, 0);
    await c2.close();

    // Round 3: native IDB mode (no onPersist) hydrates all 75 blocks with hitRate=1
    const c3 = createPersistentCodeCache({
      dbName: "w148b-consistency",
      maxEntries: 16384,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await c3.ready;
    for (const b of [...r1Blocks, ...r2Blocks]) c3.getOrCompile(b);
    const s3 = c3.getStats();
    assert.equal(s3.hydratedEntries, 75);
    assert.equal(s3.hits, 75);
    assert.equal(s3.misses, 0);
    assert.equal(s3.hitRate, 1);
    assert.equal(s3.bytesSaved, sum75);
    assert.ok(s3.idbCommittedTransactions <= s3.idbTransactions);

    c3.clear();
    const s3Cleared = c3.getStats();
    assert.equal(s3Cleared.idbTransactions, 0);
    assert.equal(s3Cleared.idbCommittedTransactions, 0);
    assert.equal(s3Cleared.idbDeduplicatedPuts, 0);
    assert.equal(s3Cleared.bytesSaved, 0);
    await c3.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("patched index.js code_cache_put reuses single IDB connection across concurrent workers, rolls back seen on abort, and resets cleanly on __fexCloseHostCodeCache", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w149-host-idb-"));
  const origIdb = globalThis.indexedDB;
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'export function handleMessage(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "c".repeat(40), helpers }, null, 2),
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir], { encoding: "utf8" });

    const { handleMessage } = await import(path.join(kernelDist, "index.js"));
    const store = new Map();
    let openCalls = 0;
    let dbCloses = 0;
    let abortNextTx = true;
    const txDbs = [];

    globalThis.indexedDB = {
      open() {
        openCalls++;
        const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
        queueMicrotask(() => {
          const db = {
            objectStoreNames: { contains: () => true },
            onclose: null,
            onversionchange: null,
            close() {
              dbCloses++;
              this.onclose?.();
            },
            transaction() {
              txDbs.push(db);
              const shouldAbort = abortNextTx;
              abortNextTx = false;
              const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
              const pending = [];
              tx.objectStore = () => ({
                put(row) {
                  pending.push(row);
                },
                delete(hash) {
                  store.delete(hash);
                },
                clear() {
                  store.clear();
                },
              });
              queueMicrotask(() => {
                if (shouldAbort) {
                  tx.onabort?.();
                } else {
                  for (const row of pending) store.set(row.hash, row);
                  tx.oncomplete?.();
                }
              });
              return tx;
            },
          };
          req.result = db;
          req.onsuccess?.();
        });
        return req;
      },
    };

    const bytesA = new Uint8Array([1, 2, 3, 4]);
    const bytesB = new Uint8Array([5, 6, 7, 8]);

    // Concurrent messages from 2 workers share 1 open() call; first tx aborts -> h1 rolled back from seen
    handleMessage({
      type: "code_cache_put",
      batch: { dbName: "w149-host-db", clear: false, ops: [{ hash: "h1", op: "put", abiKey: "", bytes: bytesA }] },
    });
    handleMessage({
      type: "code_cache_put",
      batch: { dbName: "w149-host-db", clear: false, ops: [{ hash: "h2", op: "put", abiKey: "", bytes: bytesB }] },
    });
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(openCalls, 1);
    assert.equal(store.has("h1"), false);
    assert.equal(store.has("h2"), true);

    // Re-sending h1 succeeds because aborted tx rolled back seen; h2 is deduplicated.
    // With hostEntry.db already open, submitHostBatch runs synchronously and clears op.bytes/batch.ops.
    const opH1 = { hash: "h1", op: "put", abiKey: "", bytes: bytesA };
    const batchH1 = {
      dbName: "w149-host-db",
      clear: false,
      ops: [opH1, { hash: "h2", op: "put", abiKey: "", bytes: bytesB }],
    };
    const txCountBefore = txDbs.length;
    handleMessage({ type: "code_cache_put", batch: batchH1 });
    assert.equal(txDbs.length, txCountBefore + 1);
    assert.equal(opH1.bytes, null);
    assert.equal(batchH1.ops, null);
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(openCalls, 1);
    assert.equal(store.has("h1"), true);

    // Page reset/close closes DB and clears seen; next round opens a fresh DB connection
    globalThis.__fexCloseHostCodeCache();
    assert.equal(dbCloses, 1);

    // code_cache_stats forwards lazyMaterializations & lazyMaterializeMs intact to __fexCodeCacheSink
    const receivedStats = [];
    globalThis.__fexCodeCacheSink = (msg) => receivedStats.push(msg);
    handleMessage({
      type: "code_cache_stats",
      stats: { hydratedEntries: 10, lazyMaterializations: 7, lazyMaterializeMs: 12.5, bytesSaved: 4096 },
    });
    delete globalThis.__fexCodeCacheSink;
    assert.equal(receivedStats.length, 1);
    assert.equal(receivedStats[0].stats.lazyMaterializations, 7);
    assert.equal(receivedStats[0].stats.lazyMaterializeMs, 12.5);
    handleMessage({
      type: "code_cache_put",
      batch: { dbName: "w149-host-db", clear: false, ops: [{ hash: "h2", op: "put", abiKey: "", bytes: bytesB }] },
    });
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(openCalls, 2);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCloseHostCodeCache;
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache lazy ready hydration avoids 2048-block startup stall and materializes on demand in get()/getOrCompile()", async () => {
  const blocks = Array.from({ length: 2048 }, (_, i) =>
    new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]),
  );
  const corruptValidHeader = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xff, 0xff]);
  const store = new Map(
    blocks.map((b) => {
      const h = hashWasmBytes(b);
      return [h, { hash: h, abiKey: "", bytes: b }];
    }),
  );
  const badHash = "bad-lazy-wasm";
  store.set(badHash, { hash: badHash, abiKey: "", bytes: corruptValidHeader });

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    let compiles = 0;
    const cache = createPersistentCodeCache({
      dbName: "w150-lazy-hydrate",
      maxEntries: 16384,
      compileModule: (bytes) => {
        if (bytes === corruptValidHeader) throw new Error("corrupt lazy wasm");
        compiles++;
        return { len: bytes.byteLength };
      },
    });
    await cache.ready;
    assert.equal(compiles, 0);
    assert.equal(cache.getStats().hydratedEntries, 2049);
    assert.ok(cache.getStats().hydratedMs < 500);
    assert.equal(cache.getStats().retainedBytes, 2049 * 10);

    // On-demand get() and getOrCompile() materialize only accessed blocks and release retainedBytes
    const m0 = cache.get(hashWasmBytes(blocks[0]));
    assert.deepEqual(m0, { len: 10 });
    assert.equal(compiles, 1);
    assert.equal(cache.getStats().retainedBytes, 2048 * 10);

    const m1 = cache.getOrCompile(blocks[1]);
    assert.deepEqual(m1, { len: 10 });
    assert.equal(compiles, 2);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().bytesSaved, 10);
    assert.equal(cache.getStats().retainedBytes, 2047 * 10);

    // Corrupt lazy entry failing compileModule on first get() is auto-evicted
    assert.equal(cache.get(badHash), undefined);
    assert.equal(cache.getStats().compileErrors, 1);
    assert.equal(cache.getStats().evictions, 1);

    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache lazy hydration tracks hits, bytesSaved, retainedBytes, and maxTotalBytes evictions across 1st materialize and 2nd warm hit", async () => {
  const m1 = makeWasm64Module(1n);
  const m2 = makeWasm64Module(2n);
  const m3 = makeWasm64Module(3n);
  const m4 = makeWasm64Module(4n);
  const modBytes = m1.byteLength;
  const store = new Map([
    [hashWasmBytes(m1), { hash: hashWasmBytes(m1), abiKey: "", bytes: m1 }],
    [hashWasmBytes(m2), { hash: hashWasmBytes(m2), abiKey: "", bytes: m2 }],
    [hashWasmBytes(m3), { hash: hashWasmBytes(m3), abiKey: "", bytes: m3 }],
  ]);

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    let compiles = 0;
    const cache = createPersistentCodeCache({
      dbName: "w151-lazy-evict",
      maxEntries: 16,
      maxTotalBytes: modBytes * 2,
      compileModule: (bytes) => {
        compiles++;
        return new WebAssembly.Module(bytes);
      },
    });
    await cache.ready;
    assert.equal(compiles, 0);
    assert.equal(cache.getStats().hydratedEntries, 3);
    assert.equal(cache.getStats().entries, 2); // m1 evicted by maxTotalBytes
    assert.equal(cache.getStats().evictions, 1);
    assert.equal(cache.getStats().totalBytes, modBytes * 2);
    assert.equal(cache.getStats().retainedBytes, modBytes * 2);

    // 1st hit on m2 materializes on demand and releases m2's raw bytes
    const mod2a = cache.getOrCompile(m2);
    assert.ok(mod2a instanceof WebAssembly.Module);
    assert.equal(compiles, 1);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.ok(cache.getStats().lazyMaterializeMs >= 0);
    assert.equal(cache.getStats().bytesSaved, modBytes);
    assert.equal(cache.getStats().retainedBytes, modBytes); // only m3 remains unmaterialized

    // 2nd warm hit on m2 hits MRU fast-path with 0 compiles
    const mod2b = cache.getOrCompile(m2);
    assert.equal(mod2b, mod2a);
    assert.equal(compiles, 1);
    assert.equal(cache.getStats().hits, 2);
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.equal(cache.getStats().bytesSaved, modBytes * 2);
    assert.equal(cache.getStats().retainedBytes, modBytes);

    // Miss on m4 evicts still-lazy m3 under maxTotalBytes, keeping retainedBytes === m4.byteLength until flush()
    const mod4 = cache.getOrCompile(m4);
    assert.ok(mod4 instanceof WebAssembly.Module);
    assert.equal(compiles, 2);
    assert.equal(cache.getStats().evictions, 2);
    assert.equal(cache.getStats().totalBytes, modBytes * 2);
    assert.equal(cache.getStats().retainedBytes, modBytes);

    await cache.flush();
    assert.equal(cache.getStats().retainedBytes, 0);
    cache.clear();
    assert.equal(cache.getStats().lazyMaterializations, 0);
    assert.equal(cache.getStats().lazyMaterializeMs, 0);
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache recompile after maxTotalBytes eviction of lazy hydrated entry preserves lazyMaterializeMs, onPersist, and bytesSaved", async () => {
  const m1 = makeWasm64Module(1n);
  const m2 = makeWasm64Module(2n);
  const m3 = makeWasm64Module(3n);
  const modBytes = m1.byteLength;
  const hostStore = new Map([
    [hashWasmBytes(m1), { hash: hashWasmBytes(m1), abiKey: "", bytes: m1 }],
    [hashWasmBytes(m2), { hash: hashWasmBytes(m2), abiKey: "", bytes: m2 }],
    [hashWasmBytes(m3), { hash: hashWasmBytes(m3), abiKey: "", bytes: m3 }],
  ]);
  const forwardedBatches = [];
  const onPersist = (batch) => {
    forwardedBatches.push(batch);
    if (batch.clear) hostStore.clear();
    for (const op of batch.ops) {
      if (op.op === "delete") hostStore.delete(op.hash);
      else hostStore.set(op.hash, { hash: op.hash, abiKey: op.abiKey, bytes: new Uint8Array(op.bytes) });
    }
  };

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...hostStore.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
            });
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
      dbName: "w153b-lazy-repersist",
      maxEntries: 16,
      maxTotalBytes: modBytes * 2,
      onPersist,
      compileModule: (bytes) => new WebAssembly.Module(bytes),
    });
    await cache.ready;
    // m1 was evicted during ready by maxTotalBytes; m2 & m3 remain lazy
    assert.equal(cache.getStats().evictions, 1);

    // Hit m2 -> lazy materialize
    assert.ok(cache.getOrCompile(m2) instanceof WebAssembly.Module);
    const msAfterLazy = cache.getStats().lazyMaterializeMs;
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().bytesSaved, modBytes);

    // Miss/recompile m1 (was evicted from mem & persistedHashes) -> evicts m3, re-persists m1 via onPersist
    assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(cache.getStats().misses, 1);
    assert.equal(cache.getStats().compileCount, 1);
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.equal(cache.getStats().lazyMaterializeMs, msAfterLazy);
    assert.equal(cache.getStats().bytesSaved, modBytes);

    cache.flushSync();
    assert.ok(forwardedBatches.length >= 1);
    assert.equal(hostStore.has(hashWasmBytes(m1)), true);
    assert.equal(hostStore.has(hashWasmBytes(m2)), true);
    assert.equal(hostStore.has(hashWasmBytes(m3)), false);

    // Subsequent hit on recompiled m1 increments hits & bytesSaved without touching lazyMaterializations
    assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
    assert.equal(cache.getStats().hits, 2);
    assert.equal(cache.getStats().bytesSaved, modBytes * 2);
    assert.equal(cache.getStats().lazyMaterializations, 1);
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache ready hydration cleans up excess rows beyond maxEntries cap and preserves totalBytes/retainedBytes consistency at 16384 scale", async () => {
  const blocks = Array.from({ length: 16400 }, (_, i) =>
    new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]),
  );
  const store = new Map(
    blocks.map((b) => {
      const h = hashWasmBytes(b);
      return [h, { hash: h, abiKey: "", bytes: b }];
    }),
  );
  const deleted = [];
  const onPersist = (batch) => {
    for (const op of batch.ops) {
      if (op.op === "delete") {
        deleted.push(op.hash);
        store.delete(op.hash);
      }
    }
  };

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
            });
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
      dbName: "w154-16k-excess",
      maxEntries: 16384,
      maxTotalBytes: 64 * 1024 * 1024,
      onPersist,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await cache.ready;
    cache.flushSync();

    const s = cache.getStats();
    assert.equal(s.hydratedEntries, 16384);
    assert.equal(s.entries, 16384);
    assert.equal(s.evictions, 16);
    assert.equal(s.totalBytes, 16384 * 10);
    assert.equal(s.retainedBytes, 16384 * 10);
    assert.equal(deleted.length, 16);
    assert.equal(store.size, 16384);

    // Oldest 16 rows were deleted; newest 16384th row is present
    assert.equal(cache.get(hashWasmBytes(blocks[0])), undefined);
    assert.deepEqual(cache.get(hashWasmBytes(blocks[16399])), { len: 10 });
    assert.equal(cache.getStats().retainedBytes, 16383 * 10);
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache Round 1 persist -> Round 2 lazy hydrate -> selective get() materialization decrements retainedBytes to 0", async () => {
  const hostStore = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...hostStore.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                hostStore.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                hostStore.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const mods = [1n, 2n, 3n, 4n].map((n) => makeWasm64Module(n));
    const modBytes = mods[0].byteLength;

    // Round 1: persist 4 modules
    const c1 = createPersistentCodeCache({ dbName: "w154b-selective-get", maxEntries: 64 });
    await c1.ready;
    for (const m of mods) c1.getOrCompile(m);
    await c1.close();
    assert.equal(hostStore.size, 4);

    // Round 2: lazy hydrate 4 modules, selectively materialize via get() then getOrCompile()
    const c2 = createPersistentCodeCache({ dbName: "w154b-selective-get", maxEntries: 64 });
    await c2.ready;
    assert.equal(c2.getStats().hydratedEntries, 4);
    assert.equal(c2.getStats().lazyMaterializations, 0);
    assert.equal(c2.getStats().retainedBytes, modBytes * 4);

    // Selectively materialize 2 entries via get()
    assert.ok(c2.get(hashWasmBytes(mods[0])) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 1);
    assert.equal(c2.getStats().retainedBytes, modBytes * 3);

    assert.ok(c2.get(hashWasmBytes(mods[2])) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 2);
    assert.equal(c2.getStats().retainedBytes, modBytes * 2);

    // Repeat get() on already-materialized entry does not increment lazyMaterializations
    assert.ok(c2.get(hashWasmBytes(mods[0])) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 2);
    assert.equal(c2.getStats().retainedBytes, modBytes * 2);

    // Materialize remaining 2 via getOrCompile() -> retainedBytes drops to 0
    assert.ok(c2.getOrCompile(mods[1]) instanceof WebAssembly.Module);
    assert.ok(c2.getOrCompile(mods[3]) instanceof WebAssembly.Module);
    const s2 = c2.getStats();
    assert.equal(s2.lazyMaterializations, 4);
    assert.ok(s2.lazyMaterializeMs >= 0);
    assert.equal(s2.retainedBytes, 0);
    assert.equal(s2.totalBytes, modBytes * 4);
    assert.equal(s2.hits, 2);
    assert.equal(s2.bytesSaved, modBytes * 2);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("GeneratedCodeArena.publish() handles SharedArrayBuffer views zero-copy on cache hit", async () => {
  const memory = new WebAssembly.Memory({ initial: 0n, maximum: 2n, shared: true, address: "i64" });
  const cache = createPersistentCodeCache({ maxEntries: 16 });
  await cache.ready;
  const arena = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096, codeCache: cache });

  const modBytes = makeWasm64Module(5n);
  const sab = new SharedArrayBuffer(modBytes.byteLength);
  const sabView = new Uint8Array(sab);
  sabView.set(modBytes);

  // First publish: miss, copies once into owned Uint8Array inside PersistentCodeCache
  const lease1 = arena.publish(sabView, 1);
  assert.equal(arena.invoke(lease1, 0, 10n), 15n);
  assert.equal(cache.getStats().misses, 1);
  assert.equal(cache.getStats().hits, 0);
  assert.equal(cache.getStats().compileCount, 1);

  // Second publish from SharedArrayBuffer view: zero-copy hit
  const lease2 = arena.publish(sabView, 1);
  assert.equal(arena.invoke(lease2, 0, 20n), 25n);
  assert.equal(cache.getStats().misses, 1);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().bytesSaved, modBytes.byteLength);

  // Mutating the SharedArrayBuffer after publish does not affect cached entry
  sabView.fill(0);
  const sabView2 = new Uint8Array(new SharedArrayBuffer(modBytes.byteLength));
  sabView2.set(modBytes);
  const lease3 = arena.publish(sabView2, 1);
  assert.equal(arena.invoke(lease3, 0, 30n), 35n);
  assert.equal(cache.getStats().hits, 2);

  arena.close();
  await cache.close();
});

test("PersistentCodeCache releases retainedBytes when dropping pending puts under maxPendingWrites cap", async () => {
  const origIdb = globalThis.indexedDB;
  // Mock IDB whose open never completes during initial synchronous burst so queuedWrites fills
  let resolveOpen;
  const openWait = new Promise((r) => {
    resolveOpen = r;
  });
  globalThis.indexedDB = {
    open() {
      const req = {
        result: null,
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
        onblocked: null,
      };
      void openWait.then(() => req.onerror?.());
      return req;
    },
  };

  try {
    const cache = createPersistentCodeCache({
      dbName: "w155-drop-retained",
      maxEntries: 16,
      maxPendingWrites: 2,
    });
    const mods = [1n, 2n, 3n, 4n].map((n) => makeWasm64Module(n));
    const modBytes = mods[0].byteLength;
    for (const m of mods) {
      cache.getOrCompile(m);
    }
    const stats = cache.getStats();
    assert.equal(stats.idbDroppedPendingOps, 2);
    assert.equal(stats.idbPendingOps, 2);
    assert.equal(stats.retainedBytes, modBytes * 2);
    assert.equal(stats.totalBytes, modBytes * 4);
    resolveOpen();
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache lazy hydration, idbCommittedTransactions, and zero duplicate puts at 65536 / 512 MiB defaults", async () => {
  const totalRows = 65600;
  const blocks = Array.from({ length: totalRows }, (_, i) =>
    new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff, (i >> 16) & 0xff]),
  );
  const store = new Map(
    blocks.map((b) => {
      const h = hashWasmBytes(b);
      return [h, { hash: h, abiKey: "", bytes: b }];
    }),
  );
  let putCount = 0;
  let deleteCount = 0;
  const onPersist = (batch) => {
    for (const op of batch.ops) {
      if (op.op === "delete") {
        deleteCount++;
        store.delete(op.hash);
      } else if (op.op === "put") {
        putCount++;
        store.set(op.hash, { hash: op.hash, abiKey: op.abiKey ?? "", bytes: op.bytes });
      }
    }
  };

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    // 1. Prewarm probe (like fex-browser-runner.html) cleans excess > 65536 rows cleanly
    const prewarm = createPersistentCodeCache({
      dbName: "w156-24k-scale",
      maxTotalBytes: 512 * 1024 * 1024,
      onPersist,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await prewarm.ready;
    await prewarm.close();
    assert.equal(prewarm.getStats().maxEntries, 65536);
    assert.equal(prewarm.getStats().hydratedEntries, 65536);
    assert.equal(prewarm.getStats().evictions, totalRows - 65536);
    assert.equal(deleteCount, totalRows - 65536);
    assert.equal(store.size, 65536);

    // 2. Live worker hydrates 65536 entries lazily with 0 duplicate puts and 0 upfront compiles
    const live = createPersistentCodeCache({
      dbName: "w156-24k-scale",
      maxTotalBytes: 512 * 1024 * 1024,
      onPersist,
      compileModule: (bytes) => ({ len: bytes.byteLength }),
    });
    await live.ready;
    const sBefore = live.getStats();
    assert.equal(sBefore.hydratedEntries, 65536);
    assert.equal(sBefore.lazyMaterializations, 0);
    assert.equal(sBefore.retainedBytes, 65536 * 11);

    // Hit newest block -> lazyMaterializations === 1, zero duplicate put
    assert.deepEqual(live.getOrCompile(blocks[totalRows - 1]), { len: 11 });
    live.flushSync();
    const sAfter = live.getStats();
    assert.equal(sAfter.hits, 1);
    assert.equal(sAfter.misses, 0);
    assert.equal(sAfter.lazyMaterializations, 1);
    assert.equal(sAfter.retainedBytes, 65535 * 11);
    assert.equal(putCount, 0);
    await live.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("PersistentCodeCache lazy hydration with words:null validates unaligned and aligned bytesEqual on first getOrCompile()", async () => {
  const mod = makeWasm64Module(17n);
  const hash = hashWasmBytes(mod);
  // Store with non-zero byteOffset (unaligned) to exercise bytesEqual fallback with words:null
  const backing = new Uint8Array(mod.byteLength + 3);
  backing.set(mod, 3);
  const unalignedRowBytes = backing.subarray(3);

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            tx.objectStore = () => ({
              getAll() {
                const getReq = {
                  result: [{ hash, abiKey: "", bytes: unalignedRowBytes }],
                  onsuccess: null,
                  onerror: null,
                };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const cache = createPersistentCodeCache({ dbName: "w157-lazy-words-null" });
    await cache.ready;
    assert.equal(cache.getStats().hydratedEntries, 1);
    assert.equal(cache.getStats().retainedBytes, mod.byteLength);

    const compiled = cache.getOrCompile(mod);
    assert.ok(compiled instanceof WebAssembly.Module);
    assert.equal(cache.getStats().hits, 1);
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.equal(cache.getStats().retainedBytes, 0);
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("build-private-code-arena-runtime.py worker onPersist transfers ArrayBuffers zero-copy via postMessage", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w158-transfer-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const arenaDir = path.join(kernelDist, "private-code-arena");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(arenaDir, { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "b".repeat(40), helpers }, null, 2),
      "utf8",
    );

    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const workerJs = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerJs, /postMessage\(\{\s*type:\s*"code_cache_put",\s*batch\s*\},\s*transfer\)/);
    assert.match(workerJs, /b\.buffer instanceof ArrayBuffer && !seenBuf\.has\(b\.buffer\)/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache monomorphic entries with words:null handle 20000+ cold compiles, unaligned hits, and onPersist release", async () => {
  const persisted = new Map();
  const cache = createPersistentCodeCache({
    maxEntries: 24576,
    maxTotalBytes: 192 * 1024 * 1024,
    compileModule: (bytes) => ({ byteLength: bytes.byteLength }),
    onPersist: ({ ops }) => {
      for (const op of ops) {
        if (op.op === "put") persisted.set(op.hash, op.bytes);
        else if (op.op === "delete") persisted.delete(op.hash);
      }
    },
  });
  await cache.ready;

  const buf = new Uint8Array(32);
  buf[0] = 0x00;
  buf[1] = 0x61;
  buf[2] = 0x73;
  buf[3] = 0x6d;
  for (let i = 0; i < 20500; i++) {
    buf[4] = i & 0xff;
    buf[5] = (i >>> 8) & 0xff;
    buf[6] = (i >>> 16) & 0xff;
    cache.getOrCompile(buf);
  }
  cache.flushSync();
  const s1 = cache.getStats();
  assert.equal(s1.entries, 20500);
  assert.equal(s1.misses, 20500);
  assert.equal(s1.retainedBytes, 0);
  assert.equal(persisted.size, 20500);

  // Unaligned view hit against monomorphic entry
  const unalignedBacking = new Uint8Array(35);
  unalignedBacking.set(buf, 3);
  const hitMod = cache.getOrCompile(unalignedBacking.subarray(3));
  assert.deepEqual(hitMod, { byteLength: 32 });
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().bytesSaved, 32);
  await cache.close();
});

test("PersistentCodeCache mixed selective get(), getOrCompile() hit/miss, set(), and flush() preserves lazyMaterializations and retainedBytes", async () => {
  const hostStore = new Map();
  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null, commit() {} };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...hostStore.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                hostStore.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                hostStore.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const mods = [1n, 2n, 3n, 4n, 5n].map((n) => makeWasm64Module(n));
    const modBytes = mods[0].byteLength;

    // Round 1: persist mods[0..3]
    const c1 = createPersistentCodeCache({ dbName: "w161d-mixed", maxEntries: 64 });
    await c1.ready;
    for (let i = 0; i < 4; i++) c1.getOrCompile(mods[i]);
    await c1.flush();
    assert.equal(c1.getStats().retainedBytes, 0);
    assert.equal(c1.getStats().lazyMaterializations, 0);
    await c1.close();

    // Round 2: lazy hydrate mods[0..3], then mix get(), getOrCompile() hit/miss, set(), and flush()
    const c2 = createPersistentCodeCache({ dbName: "w161d-mixed", maxEntries: 64 });
    await c2.ready;
    assert.equal(c2.getStats().hydratedEntries, 4);
    assert.equal(c2.getStats().retainedBytes, modBytes * 4);

    // 1. Selective get() on mods[0]
    assert.ok(c2.get(hashWasmBytes(mods[0])) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 1);
    assert.equal(c2.getStats().retainedBytes, modBytes * 3);

    // 2. getOrCompile() hit on lazy mods[1]
    assert.ok(c2.getOrCompile(mods[1]) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 2);
    assert.equal(c2.getStats().hits, 1);
    assert.equal(c2.getStats().retainedBytes, modBytes * 2);

    // 3. getOrCompile() miss on new mods[4]
    assert.ok(c2.getOrCompile(mods[4]) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().misses, 1);
    assert.equal(c2.getStats().stores, 1);
    assert.equal(c2.getStats().retainedBytes, modBytes * 3);

    // 4. set() custom key (0 bytes) and overwrite lazy mods[2] -> releases mods[2] retainedBytes
    const customMod = new WebAssembly.Module(mods[0]);
    c2.set("custom-key", customMod, null);
    c2.set(hashWasmBytes(mods[2]), customMod, null);
    assert.equal(c2.getStats().lazyMaterializations, 2);
    assert.equal(c2.getStats().retainedBytes, modBytes * 2);

    // 5. flush() commits mods[4] and releases its bytes -> only unmaterialized mods[3] retained
    await c2.flush();
    assert.equal(c2.getStats().retainedBytes, modBytes);

    // 6. Selective get() on remaining mods[3] -> retainedBytes drops to 0
    assert.ok(c2.get(hashWasmBytes(mods[3])) instanceof WebAssembly.Module);
    assert.equal(c2.getStats().lazyMaterializations, 3);
    assert.equal(c2.getStats().retainedBytes, 0);
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("build-private-code-arena-runtime.py await_shared_code_cache_ready clears 2s fallback timer on fast ready", async () => {
  const fs = await import("node:fs");
  const builderPy = fs.readFileSync(
    new URL("../scripts/build-private-code-arena-runtime.py", import.meta.url),
    "utf8",
  );
  assert.match(builderPy, /await_shared_code_cache_ready[\s\S]*clearTimeout\(timer\)/);
});

test("build-private-code-arena-runtime.py --sync-runtime-dir --update-runtime-only syncs VulkanWebGPUExecutor.js and WebAudioPlayer.js into kernel/dist and runtime", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w164-runtime-sync-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    for (const base of [kernelDist, runtimeDir]) {
      fs.mkdirSync(path.join(base, "private-code-arena"), { recursive: true });
      fs.mkdirSync(path.join(base, "private-audio"), { recursive: true });
      fs.mkdirSync(path.join(base, "private-gpu"), { recursive: true });
    }
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      [
        "function handle(message) {",
        "    switch (message.type) {",
        '                        case "worker_exit": {',
        "                            break;",
        "                        }",
        "    }",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(path.join(kernelDist, "private-gpu", "VulkanWebGPUExecutor.js"), "// stale", "utf8");
    fs.writeFileSync(path.join(runtimeDir, "private-gpu", "VulkanWebGPUExecutor.js"), "// stale", "utf8");
    fs.writeFileSync(path.join(kernelDist, "private-audio", "WebAudioPlayer.js"), "// stale", "utf8");
    fs.writeFileSync(path.join(runtimeDir, "private-audio", "WebAudioPlayer.js"), "// stale", "utf8");
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "c".repeat(40), helpers }, null, 2),
      "utf8",
    );

    // 1. --update-code-arena-only leaves private-gpu/private-audio untouched
    const outArenaOnly = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(outArenaOnly.runtimeModulesSynced, 0);
    assert.equal(fs.readFileSync(path.join(kernelDist, "private-gpu", "VulkanWebGPUExecutor.js"), "utf8"), "// stale");

    // 2. --update-runtime-only syncs VulkanWebGPUExecutor.js, WebAudioPlayer.js, worker.js, index.js, and runner
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html>stale-runner</html>", "utf8");
    const outRuntime = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-runtime-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(outRuntime.ok, true);
    assert.equal(outRuntime.runnerSynced, true);
    assert.equal(outRuntime.indexPatched, false);
    assert.ok(outRuntime.runtimeModulesSynced >= 16);
    assert.match(fs.readFileSync(path.join(kernelDist, "index.js"), "utf8"), /case "code_cache_put":/);
    assert.match(fs.readFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "utf8"), /probeCodeCache/);
    const expectedVulkan = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/gpu/VulkanWebGPUExecutor.js")), "utf8");
    const expectedAudio = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/audio/WebAudioPlayer.js")), "utf8");
    assert.equal(fs.readFileSync(path.join(kernelDist, "private-gpu", "VulkanWebGPUExecutor.js"), "utf8"), expectedVulkan);
    assert.equal(fs.readFileSync(path.join(runtimeDir, "private-gpu", "VulkanWebGPUExecutor.js"), "utf8"), expectedVulkan);
    assert.equal(fs.readFileSync(path.join(kernelDist, "private-audio", "WebAudioPlayer.js"), "utf8"), expectedAudio);
    assert.equal(fs.readFileSync(path.join(runtimeDir, "private-audio", "WebAudioPlayer.js"), "utf8"), expectedAudio);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache ready hydration batches excess-row deletes into a single IDB transaction", async () => {
  const prevIdb = globalThis.indexedDB;
  const store = new Map();
  for (let i = 0; i < 364; i++) {
    const bytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]);
    const hash = `excess-row-${i}`;
    store.set(hash, { hash, abiKey: "", bytes });
  }
  let rwTxCount = 0;
  let deleteCount = 0;
  globalThis.indexedDB = {
    open() {
      const req = {
        result: {
          objectStoreNames: { contains: () => true },
          createObjectStore() {},
          close() {},
          transaction(_name, mode) {
            if (mode === "readwrite") rwTxCount++;
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              commit() {
                queueMicrotask(() => tx.oncomplete?.());
              },
              objectStore() {
                return {
                  getAll() {
                    const getReq = { result: Array.from(store.values()), onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  delete(key) {
                    deleteCount++;
                    store.delete(key);
                  },
                };
              },
            };
            return tx;
          },
        },
        onsuccess: null,
        onerror: null,
        onupgradeneeded: null,
        onblocked: null,
      };
      queueMicrotask(() => req.onsuccess?.());
      return req;
    },
  };
  try {
    const cache = createPersistentCodeCache({
      dbName: "excess-batch-delete-test",
      maxEntries: 64,
      compileModule: (b) => ({ byteLength: b.byteLength }),
    });
    await cache.ready;
    await cache.flush();
    const s = cache.getStats();
    assert.equal(s.hydratedEntries, 64);
    assert.equal(s.evictions, 300);
    assert.equal(deleteCount, 300);
    assert.equal(rwTxCount, 1);
    assert.equal(s.idbTransactions, 1);
    assert.equal(s.idbCommittedTransactions, 1);
    assert.equal(store.size, 64);
    await cache.close();
  } finally {
    globalThis.indexedDB = prevIdb;
  }
});

test("PersistentCodeCache hydrateFromHost hydrates lazily without opening IDB and falls back on null", async () => {
  const modA = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xaa]);
  const modB = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xbb]);
  let idbOpens = 0;
  const prevIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      idbOpens++;
      const req = {
        result: {
          objectStoreNames: { contains: () => true },
          createObjectStore() {},
          close() {},
          transaction() {
            return {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const getReq = {
                      result: [{ hash: hashWasmBytes(modB), abiKey: "", bytes: modB }],
                      onsuccess: null,
                      onerror: null,
                    };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                };
              },
            };
          },
        },
        onsuccess: null,
        onerror: null,
        onupgradeneeded: null,
        onblocked: null,
      };
      queueMicrotask(() => req.onsuccess?.());
      return req;
    },
  };
  try {
    const c1 = createPersistentCodeCache({
      hydrateFromHost: async () => [{ hash: hashWasmBytes(modA), abiKey: "", bytes: modA }],
      compileModule: (b) => ({ len: b.byteLength }),
    });
    await c1.ready;
    assert.equal(idbOpens, 0);
    assert.equal(c1.getStats().hydratedEntries, 1);
    assert.equal(c1.getStats().retainedBytes, modA.byteLength);
    c1.getOrCompile(modA);
    assert.equal(c1.getStats().hits, 1);
    assert.equal(c1.getStats().lazyMaterializations, 1);
    assert.equal(c1.getStats().retainedBytes, 0);
    await c1.close();

    const c2 = createPersistentCodeCache({
      hydrateFromHost: async () => null,
      compileModule: (b) => ({ len: b.byteLength }),
    });
    await c2.ready;
    assert.equal(idbOpens, 1);
    assert.equal(c2.getStats().hydratedEntries, 1);
    c2.getOrCompile(modB);
    assert.equal(c2.getStats().hits, 1);
    await c2.close();
  } finally {
    globalThis.indexedDB = prevIdb;
  }
});

test("patched worker upgrades await_shared_code_cache_ready to 25000ms and index.js shares one getAll across concurrent code_cache_hydrate_req", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w170-hydrate-host-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    const legacyPatchedWorker = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      'import { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";',
      "const active_generated_code_retires = new Set();",
      "let shared_code_cache;",
      "const get_shared_code_cache = () => {",
      "    if (!shared_code_cache) {",
      "        try {",
      "            shared_code_cache = createPersistentCodeCache({",
      '                dbName: "wafex-code-cache",',
      "                maxEntries: 24576,",
      "                maxTotalBytes: 192 * 1024 * 1024,",
      "                onPersist: (batch) => {",
      '                    postMessage({ type: "code_cache_put", batch }, transfer);',
      "                },",
      "            });",
      "        } catch {}",
      "    }",
      "    return shared_code_cache;",
      "};",
      "void get_shared_code_cache();",
      "const await_shared_code_cache_ready = async () => {",
      "    const cache = get_shared_code_cache();",
      "    if (!cache?.ready) return;",
      "    let timer;",
      "    try {",
      "        await Promise.race([cache.ready, new Promise((resolve) => { timer = setTimeout(resolve, 2000); })]);",
      "    } finally { if (timer !== undefined) clearTimeout(timer); }",
      "};",
      "const emit_code_cache_stats = () => {};",
      "const retire_active_generated_code = () => { cache.flushSync?.(); };",
      "function init(context, helpers) { return () => createGeneratedCodeImports({ codeCache: get_shared_code_cache() }); }",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), legacyPatchedWorker, "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );

    const out = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out.workerPatched, true);
    assert.equal(out.indexPatched, true);

    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /setTimeout\(resolve,\s*25000\)/);
    assert.doesNotMatch(workerAfter, /setTimeout\(resolve,\s*2000\)/);
    assert.match(workerAfter, /hydrateFromHost:/);
    assert.match(workerAfter, /type:\s*"code_cache_hydrate_req"/);

    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const fn = createCodeCacheIndexFactory(indexAfter);
    let getAllCalls = 0;
    const fakeRows = [{ hash: "h1", abiKey: "", bytes: new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]) }];
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                objectStore() {
                  return {
                    getAll() {
                      getAllCalls++;
                      const getReq = { result: fakeRows, onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    const handle = fn(fakeIdb);
    const makeReq = () =>
      new Promise((resolve) => {
        const port = {
          postMessage(data) {
            resolve(data);
          },
          close() {},
        };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });
    const [r1, r2, r3] = await Promise.all([makeReq(), makeReq(), makeReq()]);
    assert.equal(getAllCalls, 1);
    assert.equal(r1.rows.length, 1);
    assert.equal(r2.rows.length, 1);
    assert.equal(r3.rows.length, 1);

    globalThis.__fexCloseHostCodeCache();
    const r4 = await makeReq();
    assert.equal(getAllCalls, 2);
    assert.equal(r4.rows.length, 1);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("index.js code_cache_hydrate_req clears cached rows after TTL and re-hydrates cleanly on next request", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w172-hydrate-ttl-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    let getAllCalls = 0;
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                objectStore() {
                  return {
                    getAll() {
                      getAllCalls++;
                      const getReq = {
                        result: [{ hash: `h-${getAllCalls}`, abiKey: "", bytes: new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]) }],
                        onsuccess: null,
                        onerror: null,
                      };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    globalThis.__fexCodeCacheHostHydrateTtlMs = 20;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    const handle = handleFn(fakeIdb);
    const sendReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });

    // Concurrent requests within TTL share 1 getAll()
    const [a, b] = await Promise.all([sendReq(), sendReq()]);
    assert.equal(getAllCalls, 1);
    assert.equal(a.rows[0].hash, "h-1");
    assert.equal(b.rows[0].hash, "h-1");

    // Wait past TTL -> promise map clears so rows aren't retained on main thread
    await new Promise((r) => setTimeout(r, 45));
    assert.equal(globalThis.__fexCodeCacheHostHydratePromises.size, 0);

    // Next request re-hydrates cleanly from IDB
    const c = await sendReq();
    assert.equal(getAllCalls, 2);
    assert.equal(c.rows[0].hash, "h-2");
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache hydrateFromHost evicts excess rows via onPersist and index.js retries after IDB error", async () => {
  const hostRows = [];
  for (let i = 0; i < 80; i++) {
    hostRows.push({
      hash: `host-excess-${i}`,
      abiKey: "",
      bytes: new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff]),
    });
  }
  const persistedBatches = [];
  const cache = createPersistentCodeCache({
    maxEntries: 16,
    hydrateFromHost: async () => hostRows,
    onPersist: (batch) => persistedBatches.push(batch),
    compileModule: (b) => ({ len: b.byteLength }),
  });
  await cache.ready;
  await cache.flush();
  const s = cache.getStats();
  assert.equal(s.hydratedEntries, 16);
  assert.equal(s.evictions, 64);
  const deletedHashes = persistedBatches.flatMap((b) => b.ops.filter((o) => o.op === "delete").map((o) => o.hash));
  assert.equal(deletedHashes.length, 64);
  await cache.close();

  // Verify index.js code_cache_hydrate_req clears hydratePromises on req.onerror and succeeds on retry
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w171-hydrate-err-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    let attempt = 0;
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                objectStore() {
                  return {
                    getAll() {
                      attempt++;
                      const getReq = {
                        result: attempt === 1 ? null : [{ hash: "h-ok", abiKey: "", bytes: new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]) }],
                        onsuccess: null,
                        onerror: null,
                      };
                      queueMicrotask(() => (attempt === 1 ? getReq.onerror?.() : getReq.onsuccess?.()));
                      return getReq;
                    },
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    const handle = handleFn(fakeIdb);
    const sendReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });
    const first = await sendReq();
    assert.equal(first.rows, null);
    const second = await sendReq();
    assert.equal(second.rows.length, 1);
    assert.equal(attempt, 2);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("index.js code_cache_hydrate_req clears cached rows after TTL and re-hydrates cleanly on next request", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w172-hydrate-ttl-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    let getAllCalls = 0;
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                objectStore() {
                  return {
                    getAll() {
                      getAllCalls++;
                      const getReq = {
                        result: [{ hash: `h-${getAllCalls}`, abiKey: "", bytes: new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]) }],
                        onsuccess: null,
                        onerror: null,
                      };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    globalThis.__fexCodeCacheHostHydrateTtlMs = 20;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    const handle = handleFn(fakeIdb);
    const sendReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });

    // Concurrent requests within TTL share 1 getAll()
    const [a, b] = await Promise.all([sendReq(), sendReq()]);
    assert.equal(getAllCalls, 1);
    assert.equal(a.rows[0].hash, "h-1");
    assert.equal(b.rows[0].hash, "h-1");

    // Wait past TTL -> promise map clears so rows aren't retained on main thread
    await new Promise((r) => setTimeout(r, 45));
    assert.equal(globalThis.__fexCodeCacheHostHydratePromises.size, 0);

    // Next request re-hydrates cleanly from IDB
    const c = await sendReq();
    assert.equal(getAllCalls, 2);
    assert.equal(c.rows[0].hash, "h-2");
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("inspectGeneratedCode validates imports without TextDecoder allocations and rejects reserved names with wrong kind", async () => {
  const { inspectGeneratedCode } = await import("../Source/Interface/Utils/GeneratedCodeModule.mjs");
  const origDecode = TextDecoder.prototype.decode;
  let decodeCalls = 0;
  TextDecoder.prototype.decode = function (...args) {
    decodeCalls++;
    return origDecode.apply(this, args);
  };
  try {
    const valid = makeWasm64Module(0n);
    inspectGeneratedCode(valid, 1);
    assert.equal(decodeCalls, 0);

    // Build a module with env.memory imported as kind=0 (function) instead of kind=2 (memory)
    const badImportModule = new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x06, 0x01, 0x60, 0x01, 0x7e, 0x01, 0x7e,
      0x02, 0x0d, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00,
      0x07, 0x06, 0x01, 0x02, 0x62, 0x30, 0x00, 0x01,
      0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b,
    ]);
    assert.throws(() => inspectGeneratedCode(badImportModule, 1), /unexpected import/);
  } finally {
    TextDecoder.prototype.decode = origDecode;
  }
});

test("index.js __fexCodeCacheHostHydrateStats tracks requests, idbReads, sharedHits, ttlEvictions, and errors", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w173-hydrate-stats-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    let call = 0;
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                objectStore() {
                  return {
                    getAll() {
                      call++;
                      const getReq = {
                        result: call === 1 ? null : [{ hash: "h-1", abiKey: "", bytes: new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]) }],
                        onsuccess: null,
                        onerror: null,
                      };
                      queueMicrotask(() => (call === 1 ? getReq.onerror?.() : getReq.onsuccess?.()));
                      return getReq;
                    },
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    globalThis.__fexCodeCacheHostHydrateTtlMs = 20;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    const handle = handleFn(fakeIdb);
    const sendReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });

    // 1st request errors
    const rErr = await sendReq();
    assert.equal(rErr.rows, null);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.requests, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.errors, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.idbReads, 1);

    // Next 2 concurrent requests share 1 IDB read
    const [r1, r2] = await Promise.all([sendReq(), sendReq()]);
    assert.equal(r1.rows.length, 1);
    assert.equal(r2.rows.length, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.requests, 3);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.idbReads, 2);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.sharedHits, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.lastRowCount, 1);

    await new Promise((r) => setTimeout(r, 45));
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.ttlEvictions, 1);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("fex-browser-runner probeCodeCache includes __fexCodeCacheHostHydrateStats when present", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(
    runnerHtml,
    /const hostHydrateStats = globalThis\.__fexCodeCacheHostHydrateStats[\s\S]{0,160}?globalThis\.__fexCodeCacheStats\.push\(\{[\s\S]{0,160}?\.\.\.\(hostHydrateStats \? \{ hostHydrateStats \} : \{\}\)/,
  );
});

test("patch_compiled_worker_js upgrades Wave-170 worker.js (2000 -> 25000, 15000 -> 30000, hoisted ch/timer)", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w174-upgrade-worker-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    const wave170Worker = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      'import { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";',
      "const active_generated_code_retires = new Set();",
      "let shared_code_cache;",
      "const get_shared_code_cache = () => {",
      "    if (!shared_code_cache) {",
      "        try {",
      "            shared_code_cache = createPersistentCodeCache({",
      '                dbName: "wafex-code-cache",',
      "                maxEntries: 24576,",
      "                maxTotalBytes: 192 * 1024 * 1024,",
      '                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"',
      "                    ? () => new Promise((resolve) => {",
      "                        try {",
      "                            const ch = new MessageChannel();",
      "                            let settled = false;",
      "                            const finish = (rows) => {",
      "                                if (settled)",
      "                                    return;",
      "                                settled = true;",
      "                                clearTimeout(timer);",
      "                                try {",
      "                                    ch.port1.onmessage = null;",
      "                                    ch.port1.close();",
      "                                }",
      "                                catch { }",
      "                                resolve(rows);",
      "                            };",
      "                            const timer = setTimeout(() => finish(null), 15000);",
      "                            ch.port1.onmessage = (ev) => finish(Array.isArray(ev?.data?.rows) ? ev.data.rows : null);",
      '                            postMessage({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port: ch.port2 }, [ch.port2]);',
      "                        }",
      "                        catch {",
      "                            resolve(null);",
      "                        }",
      "                    })",
      "                    : null,",
      "                onPersist: (batch) => {",
      '                    postMessage({ type: "code_cache_put", batch }, transfer);',
      "                },",
      "            });",
      "        } catch {}",
      "    }",
      "    return shared_code_cache;",
      "};",
      "void get_shared_code_cache();",
      "const await_shared_code_cache_ready = async () => {",
      "    const cache = get_shared_code_cache();",
      "    if (!cache?.ready) return;",
      "    try {",
      "        await Promise.race([",
      "            cache.ready,",
      "            new Promise((resolve) => setTimeout(resolve, 2000)),",
      "        ]);",
      "    } catch {}",
      "};",
      "const emit_code_cache_stats = () => {};",
      "const retire_active_generated_code = () => { cache.flushSync?.(); };",
      "function init() { return () => createGeneratedCodeImports({ codeCache: get_shared_code_cache() }); }",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), wave170Worker, "utf8");
    const out1 = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out1.workerPatched, true);
    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /setTimeout\(resolve,\s*25000\)/);
    assert.doesNotMatch(workerAfter, /setTimeout\(resolve,\s*2000\)/);
    assert.match(workerAfter, /setTimeout\(\(\) => finish\(null\),\s*30000\)/);
    assert.doesNotMatch(workerAfter, /setTimeout\(\(\) => finish\(null\),\s*15000\)/);
    assert.match(workerAfter, /let ch = null;/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache hydrateFromHost at 24576 scale triggers lazyMaterializations and releases retainedBytes cleanly", async () => {
  const N = 24576;
  const hostRows = new Array(N);
  const sampleMods = [];
  for (let i = 0; i < N; i++) {
    const bytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff, (i >> 8) & 0xff]);
    const hash = hashWasmBytes(bytes);
    hostRows[i] = { hash, abiKey: "", bytes };
    if (i < 5) sampleMods.push(bytes);
  }
  const persistCalls = [];
  let compiles = 0;
  const cache = createPersistentCodeCache({
    maxEntries: 24576,
    maxTotalBytes: 192 * 1024 * 1024,
    hydrateFromHost: async () => hostRows,
    onPersist: (batch) => persistCalls.push(batch),
    compileModule: (b) => {
      compiles++;
      return { len: b.byteLength };
    },
  });
  await cache.ready;
  const sReady = cache.getStats();
  assert.equal(sReady.hydratedEntries, N);
  assert.equal(sReady.lazyMaterializations, 0);
  assert.equal(sReady.compileCount, 0);
  assert.equal(sReady.retainedBytes, N * 10);

  for (const mod of sampleMods) {
    cache.getOrCompile(mod);
  }
  const sAfter1 = cache.getStats();
  assert.equal(sAfter1.hits, 5);
  assert.equal(sAfter1.lazyMaterializations, 5);
  assert.equal(compiles, 5);
  assert.equal(sAfter1.retainedBytes, (N - 5) * 10);
  assert.equal(persistCalls.length, 0);

  // Second lookup hits materialized module without re-materializing
  for (const mod of sampleMods) {
    cache.getOrCompile(mod);
  }
  const sAfter2 = cache.getStats();
  assert.equal(sAfter2.hits, 10);
  assert.equal(sAfter2.lazyMaterializations, 5);
  assert.equal(compiles, 5);

  await cache.close();
  assert.equal(cache.getStats().totalBytes, 0);
  assert.equal(cache.getStats().retainedBytes, 0);
});

test("fex-browser-runner tags live codeCacheStats with currentCodeCacheRound and run-chrome-dxvk-acceptance isolates rounds", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  assert.match(runnerHtml, /currentCodeCacheRound = round;/);
  assert.match(
    runnerHtml,
    /globalThis\.__fexCodeCacheStats\.push\(\{\s*round:\s*currentCodeCacheRound,\s*phase:\s*"live",\s*\.\.\.msg\.stats,[\s\S]*?\}\)/,
  );
  const accPy = fs.readFileSync(new URL("../scripts/run-chrome-dxvk-acceptance.py", import.meta.url), "utf8");
  assert.match(accPy, /if any\(isinstance\(e, dict\) and "round" in e for e in page_stats\):/);
  assert.match(accPy, /r_entries = \[e for e in snap_cc if isinstance\(e, dict\) and e\.get\("round"\) == r_num\]/);
});

test("index.js __fexCodeCacheHostMirror shares newly put blocks within the same round before IDB commit and clears on reset", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w179-host-mirror-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    // IDB starts empty and never commits writes in this test (proving mirror works without waiting for IDB commit)
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                commit() {},
                objectStore() {
                  return {
                    getAll() {
                      const getReq = { result: [], onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    delete globalThis.__fexCodeCacheHostHydrateStats;
    const handle = handleFn(fakeIdb);
    const sendReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", port });
      });

    // 1. Cold Round 1 boot (init): IDB is empty -> 0 rows
    const initHydrate = await sendReq();
    assert.equal(initHydrate.rows.length, 0);

    // 2. Earlier process (explorer.exe) compiles & puts 200 blocks
    const ops = [];
    for (let i = 0; i < 200; i++) {
      ops.push({
        hash: `r1-blk-${i}`,
        op: "put",
        abiKey: "",
        bytes: new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, i & 0xff]),
      });
    }
    handle({ type: "code_cache_put", batch: { dbName: "wafex-code-cache", clear: false, ops } });

    // 3. Later process (pe_win.exe) in the SAME Round 1 immediately hydrates all 200 blocks from host mirror
    const peWinHydrate = await sendReq();
    assert.equal(peWinHydrate.rows.length, 200);
    assert.equal(peWinHydrate.rows[0].hash, "r1-blk-0");
    assert.equal(peWinHydrate.rows[199].hash, "r1-blk-199");

    // 4. Round reset clears host mirror cleanly
    globalThis.__fexCloseHostCodeCache();
    assert.equal(globalThis.__fexCodeCacheHostMirror.size, 0);
    const afterReset = await sendReq();
    assert.equal(afterReset.rows.length, 0);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostMirror;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("non-code-arena workers skip code_cache_hydrate_req and supportsPacked shares one SharedArrayBuffer across FEX workers", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w180-packed-sab-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });

    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /deferred until a code-arena import: void get_shared_code_cache\(\);/);
    assert.match(workerAfter, /const module_requests_code_cache =/);
    assert.match(workerAfter, /if \(!module_requests_code_cache\(mod\)\)\s*return;/);
    assert.match(workerAfter, /supportsPacked:\s*typeof SharedArrayBuffer === "function"/);

    const mMatch = workerAfter.match(/const module_requests_code_cache = [\s\S]*?;/);
    assert.ok(mMatch);
    const checkMod = new Function(`${mMatch[0]}\nreturn module_requests_code_cache;`)();
    const nonJitMod = new WebAssembly.Module(makeWasm64Module(0n));
    const jitMod = new WebAssembly.Module(
      Uint8Array.from([
        0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
        ...section(1, vector([[0x60, 0, 0]])),
        ...section(2, vector([[...name("wasm_code_arena"), ...name("create"), 0, 0]])),
      ]),
    );
    const publicCodeArenaMod = new WebAssembly.Module(
      Uint8Array.from([
        0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
        ...section(1, vector([[0x60, 0, 0]])),
        ...section(2, vector([[...name("wasm_code_arena"), ...name("create"), 0, 0]])),
      ]),
    );
    assert.equal(checkMod(nonJitMod), false);
    assert.equal(checkMod(jitMod), true);
    assert.equal(checkMod(publicCodeArenaMod), true);
    assert.equal(checkMod(null), false);

    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    const mod0 = makeWasm64Module(0n);
    const mod1 = makeWasm64Module(1n);
    const fakeRows = [
      { hash: hashWasmBytes(mod0), abiKey: "", bytes: mod0 },
      { hash: hashWasmBytes(mod1), abiKey: "", bytes: mod1 },
    ];
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                commit() {},
                objectStore() {
                  return {
                    getAll() {
                      const getReq = { result: fakeRows, onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    const handle = handleFn(fakeIdb);
    const sendPackedReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: true, port });
      });

    const [p1, p2] = await Promise.all([sendPackedReq(), sendPackedReq()]);
    assert.ok(p1.sharedBuffer instanceof SharedArrayBuffer);
    assert.equal(p1.count, 2);
    assert.equal(p1.sharedBuffer, p2.sharedBuffer);

    let compiles = 0;
    const c = createPersistentCodeCache({
      hydrateFromHost: async () => p1,
      compileModule: (b) => {
        compiles++;
        assert.ok(b instanceof Uint8Array);
        assert.equal(b.buffer instanceof SharedArrayBuffer, false);
        return { byteLength: b.byteLength };
      },
    });
    await c.ready;
    assert.equal(c.getStats().hydratedEntries, 2);
    assert.equal(c.getStats().lazyMaterializations, 0);
    c.getOrCompile(mod0);
    assert.equal(c.getStats().hits, 1);
    assert.equal(c.getStats().lazyMaterializations, 1);
    assert.equal(compiles, 1);
    await c.close();
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostMirror;
    delete globalThis.__fexCodeCacheHostPacked;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("index.js coalesces packHostCacheRows rebuilds across code_cache_put bursts and serves deltaRows", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w181-packed-coalesce-"));
  try {
    const runtimeDir = path.join(tmpDir, "runtime");
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });

    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    const mod0 = makeWasm64Module(0n);
    const mod1 = makeWasm64Module(1n);
    const mod2 = makeWasm64Module(2n);
    const mod3 = makeWasm64Module(3n);
    const mod4 = makeWasm64Module(4n);
    const mod5 = makeWasm64Module(5n);
    const fakeRows = [
      { hash: hashWasmBytes(mod0), abiKey: "", bytes: mod0 },
      { hash: hashWasmBytes(mod1), abiKey: "", bytes: mod1 },
    ];
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                oncomplete: null,
                commit() {
                  queueMicrotask(() => this.oncomplete?.());
                },
                objectStore() {
                  return {
                    getAll() {
                      const getReq = { result: fakeRows, onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    globalThis.__fexCodeCacheHostPackedDirtyThreshold = 4;
    globalThis.__fexCodeCacheHostPackedRebuildTtlMs = 60000;
    globalThis.__fexCodeCacheHostPackedMaxBytes = 512;
    const handle = handleFn(fakeIdb);
    const sendPackedReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: true, port });
      });

    const p1 = await sendPackedReq();
    assert.ok(p1.sharedBuffer instanceof SharedArrayBuffer);
    assert.equal(p1.count, 2);
    assert.equal(p1.deltaRows, undefined);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);

    // 2 puts < dirtyThreshold (4): should reuse p1.sharedBuffer and return deltaRows without rebuilding.
    handle({
      type: "code_cache_put",
      batch: {
        dbName: "wafex-code-cache",
        ops: [
          { op: "put", hash: hashWasmBytes(mod2), abiKey: "", bytes: mod2 },
          { op: "put", hash: hashWasmBytes(mod3), abiKey: "", bytes: mod3 },
        ],
      },
    });
    const p2 = await sendPackedReq();
    assert.equal(p2.sharedBuffer, p1.sharedBuffer);
    assert.equal(p2.count, 2);
    assert.equal(p2.deltaRows.length, 2);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);

    // Worker hydrates both packed base SAB and deltaRows seamlessly.
    let compiles = 0;
    const c = createPersistentCodeCache({
      hydrateFromHost: async () => p2,
      compileModule: (b) => {
        compiles++;
        assert.equal(b.buffer instanceof SharedArrayBuffer, false);
        return { byteLength: b.byteLength };
      },
    });
    await c.ready;
    assert.equal(c.getStats().hydratedEntries, 4);
    for (const m of [mod0, mod1, mod2, mod3]) {
      assert.ok(c.getOrCompile(m));
    }
    assert.equal(c.getStats().hits, 4);
    assert.equal(compiles, 4);
    await c.close();

    // 2 more puts -> dirtyOps === 4 (>= threshold): next hydrate rebuilds packed SharedArrayBuffer once.
    handle({
      type: "code_cache_put",
      batch: {
        dbName: "wafex-code-cache",
        ops: [
          { op: "put", hash: hashWasmBytes(mod4), abiKey: "", bytes: mod4 },
          { op: "put", hash: hashWasmBytes(mod5), abiKey: "", bytes: mod5 },
        ],
      },
    });
    const p3 = await sendPackedReq();
    assert.ok(p3.sharedBuffer instanceof SharedArrayBuffer);
    assert.notEqual(p3.sharedBuffer, p1.sharedBuffer);
    assert.equal(p3.count, 6);
    assert.equal(p3.deltaRows, undefined);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostMirror;
    delete globalThis.__fexCodeCacheHostPacked;
    delete globalThis.__fexCodeCacheHostPackedDirtyThreshold;
    delete globalThis.__fexCodeCacheHostPackedRebuildTtlMs;
    delete globalThis.__fexCodeCacheHostPackedMaxBytes;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache hydrateFromPackedBuffer works when TextDecoder rejects SharedArrayBuffer views (Blink WebIDL)", async () => {
  const OrigTextDecoder = globalThis.TextDecoder;
  globalThis.TextDecoder = class StrictBlinkTextDecoder extends OrigTextDecoder {
    decode(input, options) {
      if (input && typeof SharedArrayBuffer === "function" && input.buffer instanceof SharedArrayBuffer) {
        throw new TypeError("Failed to execute 'decode' on 'TextDecoder': The provided ArrayBufferView value must not be shared.");
      }
      return super.decode(input, options);
    }
  };
  try {
    const mod0 = makeWasm64Module(0n);
    const mod1 = makeWasm64Module(1n);
    const rows = [
      { hash: hashWasmBytes(mod0), abiKey: "fex-abi-v1", bytes: mod0 },
      { hash: hashWasmBytes(mod1), abiKey: "fex-abi-v1", bytes: mod1 },
    ];
    const enc = new OrigTextDecoder();
    const textEnc = new TextEncoder();
    const encoded = rows.map((r) => ({
      hb: textEnc.encode(r.hash),
      ab: textEnc.encode(r.abiKey),
      rb: r.bytes,
    }));
    let totalBytes = 16;
    for (const { hb, ab, rb } of encoded) {
      totalBytes += (12 + hb.byteLength + ab.byteLength + rb.byteLength + 3) & ~3;
    }
    const sab = new SharedArrayBuffer(totalBytes);
    const u8 = new Uint8Array(sab);
    const dv = new DataView(sab);
    dv.setUint32(0, 0x46455843, true);
    dv.setUint32(4, 1, true);
    dv.setUint32(8, encoded.length, true);
    dv.setUint32(12, 0, true);
    let off = 16;
    for (const { hb, ab, rb } of encoded) {
      dv.setUint32(off, hb.byteLength, true);
      dv.setUint32(off + 4, ab.byteLength, true);
      dv.setUint32(off + 8, rb.byteLength, true);
      off += 12;
      u8.set(hb, off);
      off += hb.byteLength;
      u8.set(ab, off);
      off += ab.byteLength;
      u8.set(rb, off);
      off += rb.byteLength;
      off = (off + 3) & ~3;
    }
    assert.ok(enc);

    let fallbackIdbCalled = false;
    let compiles = 0;
    const cache = createPersistentCodeCache({
      abiKey: "fex-abi-v1",
      indexedDB: {
        open() {
          fallbackIdbCalled = true;
          throw new Error("should not fall back to indexedDB");
        },
      },
      hydrateFromHost: async () => ({ sharedBuffer: sab, count: encoded.length }),
      compileModule: (b) => {
        compiles++;
        assert.equal(b.buffer instanceof SharedArrayBuffer, false);
        return { byteLength: b.byteLength };
      },
    });
    await cache.ready;
    assert.equal(fallbackIdbCalled, false);
    assert.equal(cache.getStats().hydratedEntries, 2);
    assert.ok(cache.getOrCompile(mod0));
    assert.ok(cache.getOrCompile(mod1));
    assert.equal(cache.getStats().hits, 2);
    assert.equal(compiles, 2);
    await cache.close();
  } finally {
    globalThis.TextDecoder = OrigTextDecoder;
  }
});

test("Blink WebIDL SharedArrayBuffer audit: inspectGeneratedCode and getOrCompile(takeOwnership:true) never pass shared views to WebIDL APIs", async () => {
  const { inspectGeneratedCode } = await import("../Source/Interface/Utils/GeneratedCodeModule.mjs");
  const OrigTextDecoder = globalThis.TextDecoder;
  globalThis.TextDecoder = class StrictBlinkTextDecoder extends OrigTextDecoder {
    decode(input, options) {
      if (input && typeof SharedArrayBuffer === "function" && input.buffer instanceof SharedArrayBuffer) {
        throw new TypeError("Failed to execute 'decode' on 'TextDecoder': The provided ArrayBufferView value must not be shared.");
      }
      return super.decode(input, options);
    }
  };
  try {
    const raw = makeWasm64Module(0n);
    const sab = new SharedArrayBuffer(raw.byteLength);
    const sabView = new Uint8Array(sab);
    sabView.set(raw);

    // 1. inspectGeneratedCode on SharedArrayBuffer view (including Reader.name() UTF-8 decode)
    inspectGeneratedCode(sabView, 1);

    // 2. getOrCompile with takeOwnership:true on SharedArrayBuffer view
    const persisted = [];
    const cache = createPersistentCodeCache({
      compileModule: (b) => {
        if (b.buffer instanceof SharedArrayBuffer) {
          throw new TypeError("WebAssembly.Module(): Argument 0 must not be a shared buffer");
        }
        return new WebAssembly.Module(b);
      },
      onPersist: (batch) => {
        for (const op of batch.ops) {
          if (op.bytes && op.bytes.buffer instanceof SharedArrayBuffer) {
            throw new TypeError("IDBObjectStore.put / transfer must not receive SharedArrayBuffer");
          }
          persisted.push(op);
        }
      },
    });
    await cache.ready;
    const mod = cache.getOrCompile(sabView, {
      takeOwnership: true,
      beforeCompile: (b) => inspectGeneratedCode(b, 1),
    });
    assert.ok(mod instanceof WebAssembly.Module);
    const hitMod = cache.getOrCompile(sabView, { takeOwnership: true });
    assert.equal(hitMod, mod);
    assert.equal(cache.getStats().hits, 1);
    cache.flushSync();
    assert.equal(persisted.length, 1);
    assert.equal(persisted[0].bytes.buffer instanceof ArrayBuffer, true);
    await cache.close();
  } finally {
    globalThis.TextDecoder = OrigTextDecoder;
  }
});

test("patch_compiled_worker_js passes init?.user?.module ?? init?.module to await_shared_code_cache_ready and upgrades Wave 180-183 worker.js", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w184-user-module-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    // First patch a clean unpatched worker.js, then downgrade it to Wave 180-183's init?.module / message?.module
    const baseWorker = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      "const active_generated_code_retires = new Set();",
      "const retire_active_generated_code = () => {",
      "    active_generated_code_retires.clear();",
      "};",
      "function init(context, helpers) {",
      "    return () =>",
      "                generatedCode = createGeneratedCodeImports({",
      "                    memory: context.memory,",
      "                    helpers,",
      "                    maxSlots: 16384,",
      "                    maxBytes: 128 * 1024 * 1024,",
      "                    maxArenas: 4,",
      "                });",
      "}",
      "function listen() {",
      "    if (forwarded) {",
      "        message.port.onmessage = ({ data }) => {",
      "            const init = data;",
      "                start_with_shared_ack({",
      "                    ...init,",
      "                });",
      "        };",
      "        return;",
      "    }",
      "        start_with_shared_ack(message);",
      "}",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), baseWorker, "utf8");
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const w180Worker = fs
      .readFileSync(path.join(kernelDist, "worker.js"), "utf8")
      .replaceAll("init?.user?.module ?? init?.module", "init?.module")
      .replaceAll("message?.user?.module ?? message?.module", "message?.module");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), w180Worker, "utf8");

    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });

    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /await await_shared_code_cache_ready\(init\?\.user\?\.module \?\? init\?\.module\);/);
    assert.match(workerAfter, /await await_shared_code_cache_ready\(message\?\.user\?\.module \?\? message\?\.module\);/);
    assert.doesNotMatch(workerAfter, /await_shared_code_cache_ready\(init\?\.module\)/);
    assert.doesNotMatch(workerAfter, /await_shared_code_cache_ready\(message\?\.module\)/);

    // Idempotent second run
    const out2 = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out2.workerPatched, false);
    assert.equal(out2.indexPatched, false);

    // Functional check: init.user.module triggers ready wait for wasm_code_arena, skips for non-FEX (wineserver/sh)
    const mMatch = workerAfter.match(/const module_requests_code_cache = [\s\S]*?;/);
    assert.ok(mMatch);
    const nonJitMod = new WebAssembly.Module(makeWasm64Module(0n));
    const jitMod = new WebAssembly.Module(
      Uint8Array.from([
        0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
        ...section(1, vector([[0x60, 0, 0]])),
        ...section(2, vector([[...name("wasm_code_arena"), ...name("create"), 0, 0]])),
      ]),
    );
    const checkMod = new Function(`${mMatch[0]}\nreturn module_requests_code_cache;`)();
    const fexInitMsg = { user: { module: jitMod } };
    const wineInitMsg = { user: { module: nonJitMod } };
    assert.equal(checkMod(fexInitMsg?.user?.module ?? fexInitMsg?.module), true);
    assert.equal(checkMod(wineInitMsg?.user?.module ?? wineInitMsg?.module), false);
    assert.equal(checkMod(undefined), false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache releases raw wasmBytes immediately when !canPersist and in set(), and releases packed SAB refs on materialize/close", async () => {
  const mod0 = makeWasm64Module(0n);
  const mod1 = makeWasm64Module(1n);

  // 1. !canPersist: getOrCompile and set() release raw wasmBytes immediately (retainedBytes === 0)
  const memOnly = createPersistentCodeCache({
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await memOnly.ready;
  const compiled0 = memOnly.getOrCompile(mod0);
  assert.ok(compiled0 instanceof WebAssembly.Module);
  assert.equal(memOnly.getStats().retainedBytes, 0);
  assert.equal(memOnly.getStats().totalBytes, mod0.byteLength);
  assert.equal(memOnly.getOrCompile(mod0), compiled0);
  assert.equal(memOnly.getStats().hits, 1);

  memOnly.set("manual-key", compiled0, mod1);
  assert.equal(memOnly.getStats().retainedBytes, 0);
  assert.equal(memOnly.getStats().totalBytes, mod0.byteLength + mod1.byteLength);
  assert.equal(memOnly.get("manual-key"), compiled0);
  await memOnly.close();

  // 2. hydrateFromPackedBuffer: materializing all entries drops retainedBytes to 0 (releasing SAB views)
  const textEnc = new TextEncoder();
  const h0 = textEnc.encode(hashWasmBytes(mod0));
  const recBytes = (12 + h0.byteLength + mod0.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(16 + recBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, 0, true);
  dv.setUint32(16, h0.byteLength, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, mod0.byteLength, true);
  u8.set(h0, 28);
  u8.set(mod0, 28 + h0.byteLength);

  const packedCache = createPersistentCodeCache({
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: 1 }),
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await packedCache.ready;
  assert.equal(packedCache.getStats().retainedBytes, mod0.byteLength);
  assert.ok(packedCache.getOrCompile(mod0) instanceof WebAssembly.Module);
  assert.equal(packedCache.getStats().retainedBytes, 0);
  await packedCache.close();
});

test("PersistentCodeCache hydrateFromPackedBuffer streams entries without temporary row list and evicts excess/ABI-mismatched rows", async () => {
  const mod0 = makeWasm64Module(0n);
  const mod1 = makeWasm64Module(1n);
  const mod2 = makeWasm64Module(2n);
  const rows = [
    { hash: hashWasmBytes(mod0), abiKey: "v1", bytes: mod0 },
    { hash: hashWasmBytes(mod1), abiKey: "stale-abi", bytes: mod1 },
    { hash: hashWasmBytes(mod2), abiKey: "v1", bytes: mod2 },
  ];
  const textEnc = new TextEncoder();
  const encoded = rows.map((r) => ({
    hb: textEnc.encode(r.hash),
    ab: textEnc.encode(r.abiKey),
    rb: r.bytes,
  }));
  let totalBytes = 16;
  for (const { hb, ab, rb } of encoded) {
    totalBytes += (12 + hb.byteLength + ab.byteLength + rb.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, encoded.length, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const { hb, ab, rb } of encoded) {
    dv.setUint32(off, hb.byteLength, true);
    dv.setUint32(off + 4, ab.byteLength, true);
    dv.setUint32(off + 8, rb.byteLength, true);
    off += 12;
    u8.set(hb, off);
    off += hb.byteLength;
    u8.set(ab, off);
    off += ab.byteLength;
    u8.set(rb, off);
    off += rb.byteLength;
    off = (off + 3) & ~3;
  }

  const deleted = [];
  const cache = createPersistentCodeCache({
    maxEntries: 2,
    abiKey: "v1",
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: encoded.length }),
    onPersist: (batch) => {
      for (const op of batch.ops) {
        if (op.op === "delete") deleted.push(op.hash);
      }
    },
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await cache.ready;
  assert.equal(cache.getStats().hydratedEntries, 1);
  assert.equal(cache.getStats().evictions, 2);
  assert.equal(cache.getStats().retainedBytes, mod2.byteLength);
  assert.ok(cache.getOrCompile(mod2) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().retainedBytes, 0);
  cache.flushSync();
  assert.equal(deleted.length, 2);
  await cache.close();
});

test("patch_compiled_worker_js retires shared_code_cache in start_with_shared_ack and fex-browser-runner closes host cache on post-round", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w186-retire-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => {",
        "    active_generated_code_retires.clear();",
        "};",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
        "function start_with_shared_ack(init) {",
        "    try {",
        "        start(init);",
        "        retire_active_dynamic_worker();",
        "    }",
        "    catch (error) {",
        "        if (!init.shared_user_prepare || !init.user_copy_status) {",
        "            retire_active_dynamic_worker();",
        "            throw error;",
        "        }",
        "    }",
        "}",
      ].join("\n"),
      "utf8",
    );

    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });
    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /start\(init\);\s*retire_active_generated_code\(\);\s*retire_active_dynamic_worker\(\);/);
    assert.match(workerAfter, /if \(!init\.shared_user_prepare \|\| !init\.user_copy_status\) \{\s*retire_active_generated_code\(\);/);

    const out2 = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out2.workerPatched, false);

    const runnerHtml = fs.readFileSync(path.join(repoRoot, "test/fex-browser-runner.html"), "utf8");
    assert.match(runnerHtml, /if \(phase === "post-round"\) \{[\s\S]*__fexCloseHostCodeCache\?\.\(\);[\s\S]*createPersistentCodeCache/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache fast-path hashWasmBytes, unaligned SAB bytesEqual, and reusable materializeScratch", async () => {
  // 1. Verify HEX_BYTES hashWasmBytes formatting matches padStart(8, "0") across odd/leading-zero lengths
  for (const len of [0, 1, 3, 4, 7, 15, 64, 259]) {
    const b = new Uint8Array(len);
    for (let i = 0; i < len; i++) b[i] = (i * 37 + 13) & 0xff;
    const h = hashWasmBytes(b);
    assert.match(h, /^[0-9a-f]{16}-\d+$/);
    assert.ok(h.endsWith(`-${len}`));
  }

  // 2. Pack multiple Wasm modules at unaligned offsets in SharedArrayBuffer and materialize them
  const mods = [makeWasm64Module(0n), makeWasm64Module(1n), makeWasm64Module(2n)];
  const textEnc = new TextEncoder();
  const encoded = mods.map((m) => ({
    hb: textEnc.encode(hashWasmBytes(m)),
    rb: m,
  }));
  let totalBytes = 16;
  for (const { hb, rb } of encoded) {
    totalBytes += (12 + hb.byteLength + rb.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, encoded.length, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const { hb, rb } of encoded) {
    dv.setUint32(off, hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, rb.byteLength, true);
    off += 12;
    u8.set(hb, off);
    off += hb.byteLength;
    u8.set(rb, off);
    off += rb.byteLength;
    off = (off + 3) & ~3;
  }

  const seenBuffers = new Set();
  const cache = createPersistentCodeCache({
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: encoded.length }),
    compileModule: (b) => {
      assert.equal(b.buffer instanceof ArrayBuffer, true);
      seenBuffers.add(b.buffer);
      return new WebAssembly.Module(b);
    },
  });
  await cache.ready;
  for (const m of mods) {
    assert.ok(cache.getOrCompile(m) instanceof WebAssembly.Module);
  }
  assert.equal(cache.getStats().hits, mods.length);
  assert.equal(cache.getStats().lazyMaterializations, mods.length);
  // Each lazy materialization receives its own unaliased ArrayBuffer copy
  assert.equal(seenBuffers.size, mods.length);
  await cache.close();
});

test("PersistentCodeCache getWholeBufferU32 handles aligned/unaligned slices and growable Wasm SharedArrayBuffer", async () => {
  const mem = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const mod0 = makeWasm64Module(0n);
  const view0 = new Uint8Array(mem.buffer, 64, mod0.byteLength);
  view0.set(mod0);
  const h0 = hashWasmBytes(view0);

  // Unaligned slice of same bytes must produce identical hash
  const unalignedBuf = new Uint8Array(mod0.byteLength + 3);
  unalignedBuf.set(mod0, 3);
  const unalignedView = unalignedBuf.subarray(3);
  assert.equal(hashWasmBytes(unalignedView), h0);

  const cache = createPersistentCodeCache({ compileModule: (b) => new WebAssembly.Module(b) });
  await cache.ready;
  const compiled = cache.getOrCompile(view0);
  assert.ok(compiled instanceof WebAssembly.Module);

  // Grow shared Wasm memory: cached whole-buffer Uint32Array must refresh cleanly
  mem.grow(1);
  const mod1 = makeWasm64Module(1n);
  const view1 = new Uint8Array(mem.buffer, 65536 + 16, mod1.byteLength);
  view1.set(mod1);
  assert.equal(cache.getOrCompile(new Uint8Array(mem.buffer, 64, mod0.byteLength)), compiled);
  assert.ok(cache.getOrCompile(view1) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 1);
  await cache.close();
});

test("index.js keeps host hydrate promise and packed SAB alive for 1800000ms within a round (0 ttlEvictions, 1 packedRebuild)", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w188-ttl-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), "function init() {}", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    }).trim();
  } catch {
    // Fake worker.js has no createGeneratedCodeImports anchor; test index.js directly via python import below.
  }
  try {
    const indexSrc = 'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n';
    const patchedIndex = execFileSync(
      "python3",
      [
        "-c",
        `import importlib.util, sys; spec = importlib.util.spec_from_file_location("b", sys.argv[1]); b = importlib.util.module_from_spec(spec); spec.loader.exec_module(b); p1, ch1 = b.patch_compiled_index_js(sys.stdin.read()); p2, ch2 = b.patch_compiled_index_js(p1); assert ch1 and not ch2; sys.stdout.write(p1)`,
        builderScript,
      ],
      { input: indexSrc, encoding: "utf8" },
    );
    const hostModule = fs.readFileSync(fileURLToPath(import.meta.resolve("@wasys-dev/code-arena/CodeCacheHost.mjs")), "utf8");
    assert.match(hostModule, /rawTtl\s*:\s*1800000/);
    assert.match(hostModule, /rawRebuildTtl\s*:\s*1800000/);

    const mod0 = makeWasm64Module(0n);
    const mod1 = makeWasm64Module(1n);
    const fakeRows = [{ hash: hashWasmBytes(mod0), abiKey: "", bytes: mod0 }];
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                oncomplete: null,
                commit() {
                  queueMicrotask(() => this.oncomplete?.());
                },
                objectStore() {
                  return {
                    getAll() {
                      const getReq = { result: fakeRows, onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };
    const handle = createCodeCacheIndexFactory(patchedIndex)(fakeIdb);
    const sendPackedReq = () =>
      new Promise((resolve) => {
        const port = { postMessage: resolve, close() {} };
        handle({ type: "code_cache_hydrate_req", dbName: "wafex-code-cache", supportsPacked: true, port });
      });

    const p1 = await sendPackedReq();
    handle({
      type: "code_cache_put",
      batch: { dbName: "wafex-code-cache", ops: [{ op: "put", hash: hashWasmBytes(mod1), abiKey: "", bytes: mod1 }] },
    });
    const p2 = await sendPackedReq();
    assert.equal(p2.sharedBuffer, p1.sharedBuffer);
    assert.equal(p2.deltaRows.length, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.idbReads, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.sharedHits, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.ttlEvictions, 0);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
  } finally {
    globalThis.__fexCloseHostCodeCache?.();
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostMirror;
    delete globalThis.__fexCodeCacheHostPacked;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    delete globalThis.__fexCodeCacheHostHydrateStats;
    delete globalThis.__fexCloseHostCodeCache;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache coalesces multi-turn cold-compile puts within batchFlushMs into a single transaction", async () => {
  const batches = [];
  const cache = createPersistentCodeCache({
    onPersist: (batch) => batches.push(batch),
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await cache.ready;

  // 5 separate microtask turns of 2 compiles each (< 64 total) within 16ms window
  for (let turn = 0; turn < 5; turn++) {
    cache.getOrCompile(makeWasm64Module(BigInt(turn * 2)));
    cache.getOrCompile(makeWasm64Module(BigInt(turn * 2 + 1)));
    await Promise.resolve();
  }
  assert.equal(batches.length, 0);
  assert.equal(cache.getStats().idbPendingOps, 10);

  // Wait for 16ms batch window to flush all 10 in 1 transaction
  await new Promise((r) => setTimeout(r, 35));
  assert.equal(batches.length, 1);
  assert.equal(batches[0].ops.length, 10);
  assert.equal(cache.getStats().idbTransactions, 1);
  assert.equal(cache.getStats().idbPendingOps, 0);

  // Explicit flush() / close() bypasses the 16ms timer immediately
  cache.getOrCompile(makeWasm64Module(100n));
  const t0 = Date.now();
  await cache.flush();
  assert.ok(Date.now() - t0 < 50);
  assert.equal(batches.length, 2);
  assert.equal(batches[1].ops.length, 1);
  await cache.close();
});

test("fex-browser-runner compactLiveCodeCacheStats caps live snapshots per round while preserving prewarm, post-round, and peak hydratedEntries", async () => {
  const fs = await import("node:fs");
  const runnerHtml = fs.readFileSync(new URL("../test/fex-browser-runner.html", import.meta.url), "utf8");
  const fnMatch = runnerHtml.match(/function compactLiveCodeCacheStats\(statsArr, roundNum, maxLive = 32\) \{[\s\S]*?\n\}/);
  assert.ok(fnMatch, "compactLiveCodeCacheStats helper must exist in fex-browser-runner.html");
  assert.match(runnerHtml, /compactLiveCodeCacheStats\(globalThis\.__fexCodeCacheStats,\s*currentCodeCacheRound,\s*32\);/);

  const compact = new Function(`${fnMatch[0]}\nreturn compactLiveCodeCacheStats;`)();
  const stats = [{ round: 1, phase: "prewarm", hydratedEntries: 0 }];
  for (let i = 1; i <= 200; i++) {
    stats.push({
      round: 1,
      phase: "live",
      hydratedEntries: i === 5 ? 24576 : 0,
      hits: i * 10,
      misses: i,
    });
    compact(stats, 1, 32);
  }
  stats.push({ round: 1, phase: "post-round", hydratedEntries: 24576 });

  const live = stats.filter((e) => e.phase === "live");
  assert.equal(live.length, 32);
  assert.equal(stats[0].phase, "prewarm");
  assert.equal(stats.at(-1).phase, "post-round");
  assert.ok(live.some((e) => e.hydratedEntries === 24576), "peak hydratedEntries snapshot must be preserved");
  assert.equal(live.at(-1).hits, 2000);
});

test("PersistentCodeCache stress audit: same-SAB slices, memory.grow(), lastEntry fast-path, and varying-size materializeScratch", async () => {
  const mem = new WebAssembly.Memory({ initial: 1, maximum: 4, shared: true });
  const m0 = makeWasm64Module(64n);
  const m1 = makeWasm64Module(65n);
  const mBig = makeWasm64Module(0x123456789abcdef0n);
  assert.equal(m0.byteLength, m1.byteLength);

  // Two distinct slices in the SAME SharedArrayBuffer at different aligned offsets
  const sliceA = new Uint8Array(mem.buffer, 64, m0.byteLength);
  sliceA.set(m0);
  const sliceB = new Uint8Array(mem.buffer, 256, m0.byteLength);
  sliceB.set(m0);
  const sliceDiff = new Uint8Array(mem.buffer, 512, m1.byteLength);
  sliceDiff.set(m1);

  const cache = createPersistentCodeCache({
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await cache.ready;

  // 1. Same-SAB identical slices hit via lastEntry and mem; different slice misses cleanly
  const modA = cache.getOrCompile(sliceA);
  assert.equal(cache.getOrCompile(sliceB), modA);
  const modDiff = cache.getOrCompile(sliceDiff);
  assert.notEqual(modDiff, modA);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().misses, 2);

  // 2. Grow SharedArrayBuffer and verify packed SAB + scratch + same-SAB bytesEqual after grow
  mem.grow(2);
  const textEnc = new TextEncoder();
  const rows = [
    { hash: hashWasmBytes(m0), rb: m0 },
    { hash: hashWasmBytes(mBig), rb: mBig },
  ];
  let totalBytes = 16;
  for (const r of rows) {
    const hb = textEnc.encode(r.hash);
    totalBytes += (12 + hb.byteLength + r.rb.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, rows.length, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    const hb = textEnc.encode(r.hash);
    dv.setUint32(off, hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.rb.byteLength, true);
    off += 12;
    u8.set(hb, off);
    off += hb.byteLength;
    u8.set(r.rb, off);
    off += r.rb.byteLength;
    off = (off + 3) & ~3;
  }

  const cache2 = createPersistentCodeCache({
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: rows.length }),
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await cache2.ready;
  const highSlice = new Uint8Array(mem.buffer, 131072 + 128, mBig.byteLength);
  highSlice.set(mBig);
  assert.ok(cache2.getOrCompile(highSlice) instanceof WebAssembly.Module);
  assert.ok(cache2.getOrCompile(new Uint8Array(mem.buffer, 64, m0.byteLength)) instanceof WebAssembly.Module);
  assert.equal(cache2.getStats().hits, 2);
  assert.equal(cache2.getStats().lazyMaterializations, 2);

  await cache.close();
  await cache2.close();
});

test("hashWasmBytes and bytesEqual match byte-by-byte reference across 1000 random and boundary-length cases", async () => {
  const refHashWasmBytes = (bytes) => {
    const FNV_OFFSET_32 = 0x811c9dc5;
    const FNV_PRIME_32 = 0x01000193;
    const len = bytes.byteLength;
    const wordCount = len >>> 2;
    let h1 = FNV_OFFSET_32;
    let h2 = (FNV_OFFSET_32 ^ len) >>> 0;
    for (let i = 0; i < wordCount; i++) {
      const off = i * 4;
      const w = (bytes[off] | (bytes[off + 1] << 8) | (bytes[off + 2] << 16) | (bytes[off + 3] << 24)) >>> 0;
      h1 = Math.imul(h1 ^ w, FNV_PRIME_32) >>> 0;
      h2 = Math.imul(h2 ^ ((w >>> 16) | (w << 16)), 0x85ebca6b) >>> 0;
    }
    for (let i = wordCount << 2; i < len; i++) {
      const b = bytes[i];
      h1 = Math.imul(h1 ^ b, FNV_PRIME_32) >>> 0;
      h2 = Math.imul(h2 ^ b, 0x85ebca6b) >>> 0;
    }
    return `${h1.toString(16).padStart(8, "0")}${h2.toString(16).padStart(8, "0")}-${len}`;
  };

  let seed = 0x9e3779b9;
  const nextU32 = () => {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    return seed >>> 0;
  };
  const edgeLengths = [0, 1, 2, 3, 4, 5, 7, 8, 11, 15, 16, 31, 32, 63, 64, 127, 259];
  const sabScratch = new SharedArrayBuffer(4096);
  const sabAll = new Uint8Array(sabScratch);
  const abScratch = new ArrayBuffer(4096);
  const abAll = new Uint8Array(abScratch);

  // Use a lazy cache to exercise bytesEqual across aligned/unaligned ArrayBuffer & SharedArrayBuffer slices
  const cache = createPersistentCodeCache({
    maxEntries: 2048,
    compileModule: (b) => ({ byteLength: b.byteLength, copy: new Uint8Array(b) }),
  });
  await cache.ready;

  for (let i = 0; i < 1000; i++) {
    const len = i < edgeLengths.length ? edgeLengths[i] : nextU32() % 1025;
    const offA = nextU32() % 16;
    const offB = nextU32() % 16;
    const useSabA = (i & 1) === 0;
    const useSabB = (i & 2) === 0;
    const viewA = (useSabA ? sabAll : abAll).subarray(offA, offA + len);
    const viewB = (useSabB ? sabAll : abAll).subarray(1024 + offB, 1024 + offB + len);
    for (let j = 0; j < len; j++) {
      const v = nextU32() & 0xff;
      viewA[j] = v;
      viewB[j] = v;
    }
    const expectedHash = refHashWasmBytes(viewA);
    assert.equal(hashWasmBytes(viewA), expectedHash, `case ${i} viewA len=${len} off=${offA} sab=${useSabA}`);
    assert.equal(hashWasmBytes(viewB), expectedHash, `case ${i} viewB len=${len} off=${offB} sab=${useSabB}`);

    if (len >= 8) {
      // Exercise getOrCompile hit via viewA then viewB (different offsets/buffers -> bytesEqual)
      const modA = cache.getOrCompile(viewA);
      const modB = cache.getOrCompile(viewB);
      assert.equal(modB, modA, `case ${i} bytesEqual hit mismatch len=${len}`);
      // Flip 1 bit in viewB -> hash & bytesEqual must distinguish
      const flipPos = nextU32() % len;
      viewB[flipPos] ^= 0x01;
      assert.notEqual(hashWasmBytes(viewB), expectedHash);
      const modDiff = cache.getOrCompile(viewB);
      assert.notEqual(modDiff, modA, `case ${i} 1-bit flip collided at pos=${flipPos}`);
    }
  }
  await cache.close();
});

test("PersistentCodeCache schedules no timers or onPersist after close() and evicts packed entries cleanly under maxTotalBytes", async () => {
  const m0 = makeWasm64Module(64n);
  const m1 = makeWasm64Module(65n);
  const m2 = makeWasm64Module(66n);
  const textEnc = new TextEncoder();
  const rows = [
    { hash: hashWasmBytes(m0), rb: m0 },
    { hash: hashWasmBytes(m1), rb: m1 },
  ];
  let totalBytes = 16;
  for (const r of rows) {
    const hb = textEnc.encode(r.hash);
    totalBytes += (12 + hb.byteLength + r.rb.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, rows.length, true);
  dv.setUint32(12, 0, true);
  let off = 16;
  for (const r of rows) {
    const hb = textEnc.encode(r.hash);
    dv.setUint32(off, hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.rb.byteLength, true);
    off += 12;
    u8.set(hb, off);
    off += hb.byteLength;
    u8.set(r.rb, off);
    off += r.rb.byteLength;
    off = (off + 3) & ~3;
  }

  const ops = [];
  const cache = createPersistentCodeCache({
    maxTotalBytes: m0.byteLength + m1.byteLength,
    batchFlushMs: 50,
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: rows.length }),
    onPersist: (batch) => ops.push(...batch.ops),
    compileModule: (b) => new WebAssembly.Module(b),
  });
  await cache.ready;
  assert.equal(cache.getStats().entries, 2);
  assert.equal(cache.getStats().retainedBytes, m0.byteLength + m1.byteLength);

  // Compiling m2 evicts oldest packed entry (m0) under maxTotalBytes, decrementing retainedBytes
  assert.ok(cache.getOrCompile(m2) instanceof WebAssembly.Module);
  assert.equal(cache.getStats().entries, 2);
  assert.equal(cache.getStats().retainedBytes, m1.byteLength + m2.byteLength);
  assert.equal(cache.getStats().evictions, 1);

  await cache.close();
  const opsAtClose = ops.length;
  assert.ok(opsAtClose >= 2); // delete m0 + put m2

  // Post-close calls must not schedule timers or emit onPersist
  assert.ok(cache.getOrCompile(m0) instanceof WebAssembly.Module);
  cache.clear();
  cache.flushSync();
  await cache.flush();
  await new Promise((r) => setTimeout(r, 70));
  assert.equal(ops.length, opsAtClose);
});

test("PersistentCodeCache avoids 32-bit byteOffset truncation on Wasm64 memory and compiles SharedArrayBuffer slices safely", async () => {
  const { readFileSync } = await import("node:fs");
  const src = readFileSync(new URL("../Source/Interface/Utils/PersistentCodeCache.mjs", import.meta.url), "utf8");
  assert.equal(/byteOffset\s*>>>\s*2/.test(src), false);
  assert.equal(/byteOffset\s*&\s*3/.test(src), false);

  const m0 = makeWasm64Module(1n);
  const m1 = makeWasm64Module(2n);
  const enc = new TextEncoder();
  const rows = [m0, m1].map((rb) => ({ hb: enc.encode(hashWasmBytes(rb)), rb }));
  let total = 16;
  for (const r of rows) {
    total += 12 + r.hb.byteLength + r.rb.byteLength;
    total = (total + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(total);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, rows.length, true);
  let off = 16;
  for (const r of rows) {
    dv.setUint32(off, r.hb.byteLength, true);
    dv.setUint32(off + 4, 0, true);
    dv.setUint32(off + 8, r.rb.byteLength, true);
    off += 12;
    u8.set(r.hb, off);
    off += r.hb.byteLength;
    u8.set(r.rb, off);
    off += r.rb.byteLength;
    off = (off + 3) & ~3;
  }

  const cache = createPersistentCodeCache({
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: rows.length }),
    compileModule: (b) => {
      assert.equal(b.buffer instanceof SharedArrayBuffer, false);
      return new WebAssembly.Module(b);
    },
  });
  await cache.ready;
  const mod0 = cache.getOrCompile(m0);
  const mod1 = cache.getOrCompile(m1);
  assert.ok(mod0 instanceof WebAssembly.Module);
  assert.ok(mod1 instanceof WebAssembly.Module);
  assert.equal(cache.getStats().hits, 2);
  await cache.close();
});

test("index.js code_cache_put skips duplicate mirror.rows updates and fast-path serves packed + deltaRows", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w193-dedup-mirror-"));
  try {
    const runtimeDir = path.join(tmpDir, "runtime");
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => { active_generated_code_retires.clear(); };",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });

    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                oncomplete: null,
                commit() { queueMicrotask(() => this.oncomplete?.()); },
                objectStore() {
                  return {
                    getAll() {
                      const getReq = { result: [], onsuccess: null, onerror: null };
                      queueMicrotask(() => getReq.onsuccess?.());
                      return getReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
          onblocked: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };

    const handle = handleFn(fakeIdb);
    const dbName = "test-dedup-mirror";
    const bytes1 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0]);
    const bytes2 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0]);
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "h1", abiKey: "a", bytes: bytes1 }] } });
    // Duplicate put for already-seen hash must keep original mirror.rows entry (bytes1).
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "h1", abiKey: "a", bytes: bytes2 }] } });
    const mirror = globalThis.__fexCodeCacheHostMirror.get(dbName);
    assert.equal(mirror.rows.get("h1").bytes, bytes1);

    // First hydrate builds packed SAB.
    const r1 = await new Promise((resolve) => {
      handle({ type: "code_cache_hydrate_req", dbName, supportsPacked: true, port: { postMessage: resolve } });
    });
    assert.equal(r1.count, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
    assert.equal(mirror.rows.size, 0);
    assert.equal(mirror.totalBytes, 0);
    assert.equal(globalThis.__fexCodeCacheHostHydratePromises.get(dbName).__fexPackedBacked, true);

    // Add 1 delta put (< dirtyThreshold), then second hydrate should hit fast-path without rebuild.
    const bytes3 = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 1]);
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "h2", abiKey: "a", bytes: bytes3 }] } });
    const r2 = await new Promise((resolve) => {
      handle({ type: "code_cache_hydrate_req", dbName, supportsPacked: true, port: { postMessage: resolve } });
    });
    assert.equal(r2.sharedBuffer, r1.sharedBuffer);
    assert.equal(r2.deltaRows.length, 1);
    assert.equal(r2.deltaRows[0].hash, "h2");
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.sharedHits, 1);

    // Delete h1 (< 4096 threshold): stays on fast-path without packedRebuilds.
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "h1", op: "delete" }] } });
    const r3Fast = await new Promise((resolve) => {
      handle({ type: "code_cache_hydrate_req", dbName, supportsPacked: true, port: { postMessage: resolve } });
    });
    assert.equal(r3Fast.sharedBuffer, r1.sharedBuffer);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 1);

    // Trigger explicit rebuild: must unpack packed SAB, exclude h1, include h2, and clear mirror again.
    globalThis.__fexCodeCacheHostPacked.get(dbName).forceRebuild = true;
    const r3 = await new Promise((resolve) => {
      handle({ type: "code_cache_hydrate_req", dbName, supportsPacked: true, port: { postMessage: resolve } });
    });
    assert.notEqual(r3.sharedBuffer, r1.sharedBuffer);
    assert.equal(r3.count, 1);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.packedRebuilds, 2);
    assert.equal(globalThis.__fexCodeCacheHostHydrateStats.idbReads, 1);
    assert.equal(mirror.rows.size, 0);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
    delete globalThis.__fexCodeCacheHostSeen;
    delete globalThis.__fexCodeCacheHostMirror;
    delete globalThis.__fexCodeCacheHostPacked;
    delete globalThis.__fexCodeCacheHostDbs;
    delete globalThis.__fexCodeCacheHostHydratePromises;
    delete globalThis.__fexCodeCacheHostHydrateTimers;
    delete globalThis.__fexCodeCacheHostHydrateStats;
  }
});

test("PersistentCodeCache hydrateFromPackedBuffer byte-matches ABI, validates magic, and materializes lazily without subarray views", async () => {
  const m0 = makeWasm64Module(101n);
  const m1 = makeWasm64Module(102n);
  const badMagic = new Uint8Array([0x01, 0x02, 0x03, 0x04, 1, 0, 0, 0]);
  const abiKey = "abi-v1";
  const rows = [
    { hash: hashWasmBytes(m0), abi: abiKey, bytes: m0 },
    { hash: hashWasmBytes(m1), abi: "abi-old", bytes: m1 }, // ABI mismatch -> evicted
    { hash: "bad-magic", abi: abiKey, bytes: badMagic }, // bad magic -> evicted
  ];
  const enc = new TextEncoder();
  const encoded = rows.map((r) => ({
    hb: enc.encode(r.hash),
    ab: enc.encode(r.abi),
    rb: r.bytes,
  }));
  let totalBytes = 16;
  for (const r of encoded) {
    totalBytes += (12 + r.hb.byteLength + r.ab.byteLength + r.rb.byteLength + 3) & ~3;
  }
  const sab = new SharedArrayBuffer(totalBytes);
  const u8 = new Uint8Array(sab);
  const dv = new DataView(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, encoded.length, true);
  let off = 16;
  for (const r of encoded) {
    dv.setUint32(off, r.hb.byteLength, true);
    dv.setUint32(off + 4, r.ab.byteLength, true);
    dv.setUint32(off + 8, r.rb.byteLength, true);
    off += 12;
    u8.set(r.hb, off);
    off += r.hb.byteLength;
    u8.set(r.ab, off);
    off += r.ab.byteLength;
    u8.set(r.rb, off);
    off += r.rb.byteLength;
    off = (off + 3) & ~3;
  }

  let compiles = 0;
  const cache = createPersistentCodeCache({
    abiKey,
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: encoded.length }),
    compileModule: (b) => {
      compiles++;
      assert.equal(b.buffer instanceof SharedArrayBuffer, false);
      return new WebAssembly.Module(b);
    },
  });
  await cache.ready;
  const sReady = cache.getStats();
  assert.equal(sReady.hydratedEntries, 1);
  assert.equal(sReady.evictions, 2);
  assert.equal(sReady.compileErrors, 1);
  assert.equal(sReady.retainedBytes, m0.byteLength);
  assert.equal(compiles, 0);

  const mod0 = cache.getOrCompile(m0);
  assert.ok(mod0 instanceof WebAssembly.Module);
  assert.equal(compiles, 1);
  assert.equal(cache.getStats().hits, 1);
  assert.equal(cache.getStats().retainedBytes, 0);
  await cache.close();
});

test("createWasmModuleGcNudger tracks uncollected modules, doubles backoff after patienceMs, and halves on RangeError", () => {
  let clock = 1000;
  const nudgeCalls = [];
  let failRange = false;
  const nudger = createWasmModuleGcNudger({
    nudgeThreshold: 4,
    initialNudgeBytes: 64 * 1024 * 1024,
    maxNudgeBytes: 512 * 1024 * 1024,
    patienceMs: 5000,
    maxPatienceMs: 5000,
    now: () => clock,
    nudgeFn: (bytes) => {
      nudgeCalls.push(bytes);
      if (failRange) {
        throw new RangeError("OOM");
      }
    },
  });

  for (let i = 0; i < 3; i++) {
    nudger.onCompile({});
    nudger.onRelease();
  }
  assert.equal(nudger.getStats().nudges, 0);
  assert.equal(nudger.getStats().uncollected, 3);

  // 4th release crosses threshold -> 64 MiB nudge.
  nudger.onCompile({});
  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 1);
  assert.equal(nudger.getStats().lastNudgeBytes, 64 * 1024 * 1024);

  // Within patienceMs -> no extra nudge.
  clock += 1000;
  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 1);

  // After patienceMs -> doubles 64 -> 128 -> 256 -> 512 (clamped).
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().lastNudgeBytes, 128 * 1024 * 1024);
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().lastNudgeBytes, 256 * 1024 * 1024);
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().lastNudgeBytes, 512 * 1024 * 1024);
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().lastNudgeBytes, 512 * 1024 * 1024);

  // RangeError halves target size without incrementing nudges.
  failRange = true;
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 5);
  failRange = false;
  clock += 5000;
  nudger.onRelease();
  assert.equal(nudger.getStats().nudges, 6);
  assert.equal(nudger.getStats().lastNudgeBytes, 512 * 1024 * 1024);
});

test("PersistentCodeCache evictIdleModules drops stale modules while preserving bytes for lazy re-materialization and GeneratedCodeArena tracks standalone gcStats", async () => {
  let clock = 1000;
  let compiles = 0;
  const m0 = makeWasm64Module(11n);
  const m1 = makeWasm64Module(12n);

  const cache = createPersistentCodeCache({
    onPersist: () => {},
    batchFlushMs: 60_000, // keep bytes in-memory on entry before flush
    idleModuleEvictMs: 60_000,
    now: () => clock,
    compileModule: (b) => {
      compiles++;
      return new WebAssembly.Module(b);
    },
  });
  await cache.ready;

  assert.ok(cache.getOrCompile(m0) instanceof WebAssembly.Module);
  clock += 30_000;
  assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
  assert.equal(compiles, 2);

  // At clock = 61_000: m0 is 60s idle (dropped), m1 is 30s idle (kept).
  clock = 61_000;
  const dropped = cache.evictIdleModules(clock, 60_000);
  assert.equal(dropped, 1);
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 1);
  assert.equal(cache.getStats().gcStats.released, 1);

  // m1 is still hot (no recompile); m0 lazily re-materializes from preserved bytes.
  assert.ok(cache.getOrCompile(m1) instanceof WebAssembly.Module);
  assert.equal(compiles, 2);
  assert.ok(cache.getOrCompile(m0) instanceof WebAssembly.Module);
  assert.equal(compiles, 3);
  assert.equal(cache.getStats().lazyMaterializations, 1);
  await cache.close();

  // Standalone GeneratedCodeArena without codeCache tracks gcStats.
  const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 1n, shared: true });
  const arena = new GeneratedCodeArena({ memory, maxSlots: 16, maxBytes: 1024 * 1024 });
  const lease = arena.publish(m0, 1);
  const aStats = arena.getStats();
  assert.equal(aStats.codeCacheStats, null);
  assert.equal(aStats.gcStats.released, 1);
  assert.equal(arena.release(lease), true);
  arena.close();
});

test("inspectGeneratedCode validates without subarray allocations and enforces 64-bit limits + bounds", () => {
  const validMod = makeWasm64Module(5n);
  const origSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls += 1;
    return origSubarray.apply(this, args);
  };
  try {
    inspectGeneratedCode(validMod, 1);
    assert.equal(subarrayCalls, 0);
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
  }

  // Construct a minimal module with memory64 maximum >= 2^32 (5-byte u64 LEB128: 0x80 0x80 0x80 0x80 0x10).
  const sec = (id, payload) => [id, ...uleb(payload.length), ...payload];
  const str = (s) => [s.length, ...[...s].map((c) => c.charCodeAt(0))];
  const modWith64Max = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...sec(1, [1, 0x60, 1, 0x7e, 1, 0x7e]),
    ...sec(2, [
      2,
      ...str("env"), ...str("memory"), 2, 7, 0x00, 0x80, 0x80, 0x80, 0x80, 0x10,
      ...str("env"), ...str("__indirect_function_table"), 1, 0x70, 4, 0x00,
    ]),
    ...sec(3, [1, 0]),
    ...sec(7, [1, ...str("b0"), 0, 0]),
    ...sec(10, [1, 4, 0, 0x20, 0, 0x0b]),
  ]);
  inspectGeneratedCode(modWith64Max, 1);

  assert.throws(() => inspectGeneratedCode(null, 1), /expected Uint8Array/);
  assert.throws(() => inspectGeneratedCode(validMod.slice(0, validMod.byteLength - 1), 1), /truncated payload/);

  // Overflowing u64 LEB128 (10th byte > 1) must be rejected.
  const badU64Mod = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...sec(1, [1, 0x60, 1, 0x7e, 1, 0x7e]),
    ...sec(2, [
      2,
      ...str("env"), ...str("memory"), 2, 7, 0x00,
      0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02,
      ...str("env"), ...str("__indirect_function_table"), 1, 0x70, 4, 0x00,
    ]),
    ...sec(3, [1, 0]),
    ...sec(7, [1, ...str("b0"), 0, 0]),
    ...sec(10, [1, 4, 0, 0x20, 0, 0x0b]),
  ]);
  assert.throws(() => inspectGeneratedCode(badU64Mod, 1), /u64 overflow/);
});

test("PersistentCodeCache hot hit path samples now() periodically and skips now() when idleModuleEvictMs is 0", async () => {
  let clock = 1000;
  let nowCalls = 0;
  const now = () => {
    nowCalls += 1;
    return clock;
  };
  const m0 = makeWasm64Module(21n);
  const m1 = makeWasm64Module(22n);

  // 1. idleModuleEvictMs = 60_000: 10,000 hits should only call now() ~10,000/64 times.
  const cache = createPersistentCodeCache({
    idleModuleEvictMs: 60_000,
    now,
  });
  await cache.ready;
  cache.getOrCompile(m0);
  cache.getOrCompile(m1);
  const afterMissCalls = nowCalls;
  for (let i = 0; i < 10_000; i++) {
    cache.getOrCompile(i & 1 ? m0 : m1);
  }
  const hitNowCalls = nowCalls - afterMissCalls;
  assert.ok(hitNowCalls >= 150 && hitNowCalls <= 165, `expected ~156 sampled now() calls, got ${hitNowCalls}`);
  await cache.close();

  // 2. idleModuleEvictMs = 0: 10,000 hits call now() 0 times.
  nowCalls = 0;
  const cacheNoIdle = createPersistentCodeCache({
    idleModuleEvictMs: 0,
    now,
  });
  await cacheNoIdle.ready;
  cacheNoIdle.getOrCompile(m0);
  const afterMissNoIdle = nowCalls;
  for (let i = 0; i < 10_000; i++) {
    cacheNoIdle.getOrCompile(m0);
  }
  assert.equal(nowCalls - afterMissNoIdle, 0);
  await cacheNoIdle.close();
});

test("PersistentCodeCache hydrateCompiledModules installs shared WebAssembly.Module without recompile and tracks gcNudger", async () => {
  const m0 = makeWasm64Module(31n);
  const m1 = makeWasm64Module(32n);
  const sharedMod0 = new WebAssembly.Module(m0);
  const sharedMod1 = new WebAssembly.Module(m1);
  const h0 = hashWasmBytes(m0);
  const h1 = hashWasmBytes(m1);

  let compiles = 0;
  const cache = createPersistentCodeCache({
    hydrateFromHost: async () => ({
      compiledModules: new Map([
        [h0, sharedMod0],
        [h1, sharedMod1],
      ]),
    }),
    compileModule: () => {
      compiles += 1;
      throw new Error("should not compile shared modules");
    },
  });
  await cache.ready;

  assert.equal(cache.getStats().hydratedEntries, 2);
  assert.equal(cache.get(h0), sharedMod0);
  assert.equal(cache.getOrCompile(m1), sharedMod1);
  assert.equal(compiles, 0);
  assert.equal(cache.getStats().lazyMaterializations, 0);
  assert.equal(cache.getStats().hits, 1);

  await cache.close();
  assert.equal(cache.getStats().gcStats.released, 2);
});

test("createGeneratedCodeImports fast-paths repeated invoke and invalidates lastGenRaw on release", () => {
  const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 1n, shared: true });
  const modBytes = makeWasm64Module(7n);
  new Uint8Array(memory.buffer).set(modBytes, 64);

  const adapter = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 16,
    maxBytes: 1024 * 1024,
    maxArenas: 1,
  });
  const api = adapter.imports.wasm_code_arena;
  const arenaId = api.create();
  assert.ok(arenaId > 0);

  // Publish with signed-negative i32 generation (-1 -> 0xffffffff uint32) and invoke repeatedly.
  const firstSlot = api.publish(arenaId, -1, 64n, BigInt(modBytes.byteLength), 1);
  assert.equal(firstSlot, 1n);
  for (let i = 0; i < 16; i++) {
    assert.equal(api.invoke(arenaId, -1, 0, 10n), 17n);
  }
  // Equivalent uint32 representation (0xffffffff) also resolves the same lease.
  assert.equal(api.invoke(arenaId, 0xffffffff, 0, 10n), 17n);

  // Release invalidates lastGenRaw/lastGenKey so subsequent invoke throws.
  assert.equal(api.release(arenaId, -1), 1);
  assert.throws(() => api.invoke(arenaId, -1, 0, 10n), /unknown generated code arena or generation/);

  assert.equal(api.destroy(arenaId), 1);
  adapter.close();
});

test("PersistentCodeCache onModuleCompiled emits once per key on compile/materialize/set, re-emits after eviction, and swallows throws", async () => {
  const m0 = makeWasm64Module(41n);
  const m1 = makeWasm64Module(42n);
  const h0 = hashWasmBytes(m0);
  const h1 = hashWasmBytes(m1);
  const emitted = [];
  let shouldThrow = true;

  // 1. getOrCompile miss + set() + eviction re-emit + throw safety
  const cache = createPersistentCodeCache({
    maxEntries: 1,
    onModuleCompiled: (key, mod) => {
      emitted.push([key, mod]);
      if (shouldThrow) {
        throw new Error("structured clone failed");
      }
    },
  });
  await cache.ready;

  const mod0 = cache.getOrCompile(m0);
  assert.ok(mod0 instanceof WebAssembly.Module);
  assert.equal(emitted.length, 1);
  assert.equal(emitted[0][0], h0);

  // Cache hit must not re-emit; set() on same key must not re-emit while still cached.
  cache.getOrCompile(m0);
  cache.set(h0, mod0, m0);
  assert.equal(emitted.length, 1);

  // Compiling m1 evicts m0 (maxEntries=1); re-compiling m0 afterwards must re-emit.
  shouldThrow = false;
  cache.getOrCompile(m1);
  assert.equal(emitted.length, 2);
  assert.equal(emitted[1][0], h1);

  cache.getOrCompile(m0);
  assert.equal(emitted.length, 3);
  assert.equal(emitted[2][0], h0);

  // set() on a fresh key emits once.
  cache.set("custom-key", mod0);
  assert.equal(emitted.length, 4);
  assert.equal(emitted[3][0], "custom-key");
  await cache.close();

  // 2. materializeEntry from packed/host hydration also invokes onModuleCompiled once.
  const emittedLazy = [];
  const lazyCache = createPersistentCodeCache({
    hydrateFromHost: async () => [{ hash: h0, abiKey: "", bytes: m0 }],
    onModuleCompiled: (key, mod) => emittedLazy.push([key, mod]),
  });
  await lazyCache.ready;
  assert.equal(emittedLazy.length, 0);
  assert.ok(lazyCache.getOrCompile(m0) instanceof WebAssembly.Module);
  assert.equal(emittedLazy.length, 1);
  assert.equal(emittedLazy[0][0], h0);
  assert.ok(lazyCache.get(h0) instanceof WebAssembly.Module);
  assert.equal(emittedLazy.length, 1);
  await lazyCache.close();
});

test("evictIdleModules clears lastEntry and retains zero strong WeakRef refs after arena lease release", async () => {
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");
  const path = await import("node:path");
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const cacheUrl = new URL("../Source/Interface/Utils/PersistentCodeCache.mjs", import.meta.url).href;
  const arenaUrl = new URL("../Source/Interface/Utils/GeneratedCodeArena.mjs", import.meta.url).href;

  const m0Bytes = Array.from(makeWasm64Module(51n));
  const script = `
    import assert from "node:assert/strict";
    import { createPersistentCodeCache } from ${JSON.stringify(cacheUrl)};
    import { GeneratedCodeArena } from ${JSON.stringify(arenaUrl)};
    const m0 = new Uint8Array(${JSON.stringify(m0Bytes)});
    let clock = 1000;
    const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 1n, shared: true });
    const cache = createPersistentCodeCache({
      onPersist: () => {},
      batchFlushMs: 60000,
      idleModuleEvictMs: 60000,
      now: () => clock,
    });
    await cache.ready;
    const arena = new GeneratedCodeArena({ memory, maxSlots: 16, maxBytes: 1024 * 1024, codeCache: cache });
    let weakMod;
    let lease;
    function publishOne() {
      const mod = cache.getOrCompile(m0);
      weakMod = new WeakRef(mod);
      lease = arena.publish(m0, 1);
    }
    publishOne();
    clock = 62000;
    assert.equal(cache.evictIdleModules(clock, 60000), 1);
    assert.equal(cache.getStats().gcStats.idleModuleDrops, 1);
    assert.equal(arena.release(lease), true);
    for (let i = 0; i < 5; i++) {
      globalThis.gc();
      await new Promise((r) => setTimeout(r, 10));
    }
    assert.equal(weakMod.deref(), undefined);
    assert.ok(cache.getStats().gcStats.collected >= 1);
    arena.close();
    await cache.close();
  `;
  execFileSync(process.execPath, ["--expose-gc", "--input-type=module", "-e", script], {
    cwd: repoRoot,
    encoding: "utf8",
  });
});

test("selectPrecompileCandidates prioritizes by hit count then byte size and enforces limit cap", () => {
  const entries = [
    { hash: "small-cold", hits: 0, bytes: new Uint8Array(64) },
    { hash: "large-cold", hits: 0, bytes: new Uint8Array(4096) },
    { hash: "already-compiled", hits: 100, module: {}, bytes: new Uint8Array(8192) },
    { hash: "hot-small", hitCount: 10, bytes: new Uint8Array(128) },
    { hash: "hot-large", hits: 10, bytes: new Uint8Array(2048) },
    { hash: "hottest", hits: 50, bytes: new Uint8Array(256) },
    { hash: "too-short", hits: 99, bytes: new Uint8Array(4) },
  ];

  const top3 = selectPrecompileCandidates(entries, 3);
  assert.deepEqual(
    top3.map((e) => e.hash),
    ["hottest", "hot-large", "hot-small"],
  );

  const allValid = selectPrecompileCandidates(entries, 10);
  assert.deepEqual(
    allValid.map((e) => e.hash),
    ["hottest", "hot-large", "hot-small", "large-cold", "small-cold"],
  );

  // Default 256 cap on > 256 Map entries
  const largeMap = new Map();
  for (let i = 0; i < 300; i++) {
    largeMap.set(`k-${i}`, { hits: i, byteLength: 100 + i });
  }
  const capped = selectPrecompileCandidates(largeMap);
  assert.equal(capped.length, 256);
  assert.equal(capped[0].hash, "k-299");
  assert.equal(capped[255].hash, "k-44");
  assert.deepEqual(selectPrecompileCandidates(largeMap, 0), []);
});

test("PersistentCodeCache.precompileTopCandidates prioritizes by hits/size with bounded concurrency and error resilience", async () => {
  let clock = 1000;
  let syncCompiles = 0;
  const cache = createPersistentCodeCache({
    idb: null,
    onPersist: () => {},
    batchFlushMs: 60000,
    compileModule: (bytes) => {
      syncCompiles += 1;
      return new WebAssembly.Module(bytes);
    },
    idleModuleEvictMs: 1000,
    now: () => clock,
  });
  await cache.ready;

  // Build 4 valid distinct Wasm modules of different sizes.
  const makeSizedModule = (extraCustomBytes) => {
    const base = makeWasm64Module(0n);
    if (extraCustomBytes <= 0) return base;
    // Append a custom section (id=0): [0, sectionLen, nameLen=1, 'x', ...padding]
    const payloadLen = 2 + extraCustomBytes;
    assert.ok(payloadLen < 128);
    const out = new Uint8Array(base.length + 2 + payloadLen);
    out.set(base, 0);
    out[base.length] = 0;
    out[base.length + 1] = payloadLen;
    out[base.length + 2] = 1;
    out[base.length + 3] = 0x78;
    return out;
  };

  const bColdSmall = makeSizedModule(0);
  const bColdLarge = makeSizedModule(40);
  const bWarm = makeSizedModule(10);
  const bHot = makeSizedModule(20);
  const bFail = makeSizedModule(30);

  cache.getOrCompile(bColdSmall);
  cache.getOrCompile(bColdLarge);
  cache.getOrCompile(bWarm);
  cache.getOrCompile(bHot);
  cache.getOrCompile(bFail);

  // Record hits: bHot (3 hits), bFail (2 hits), bWarm (1 hit), bColdLarge/bColdSmall (0 hits).
  cache.getOrCompile(bHot);
  cache.getOrCompile(bHot);
  cache.getOrCompile(bHot);
  cache.getOrCompile(bFail);
  cache.getOrCompile(bFail);
  cache.getOrCompile(bWarm);
  assert.equal(syncCompiles, 5);

  // Evict all compiled modules to lazy state so precompileTopCandidates can recompile top entries.
  clock = 5000;
  assert.equal(cache.evictIdleModules(clock, 1000), 5);

  const order = [];
  let inFlight = 0;
  let maxInFlight = 0;
  const compiledCount = await cache.precompileTopCandidates(
    async (bytes) => {
      inFlight += 1;
      if (inFlight > maxInFlight) maxInFlight = inFlight;
      order.push(bytes.byteLength);
      await new Promise((r) => setTimeout(r, 15));
      inFlight -= 1;
      if (bytes.byteLength === bFail.byteLength) {
        throw new Error("simulated precompile failure");
      }
      return await WebAssembly.compile(bytes);
    },
    4,
    { concurrency: 2 },
  );

  // Top 4 by hits/size: bHot (3 hits), bFail (2 hits, throws), bWarm (1 hit), bColdSmall (0 hits, smaller/faster than bColdLarge).
  assert.equal(compiledCount, 3);
  assert.equal(maxInFlight, 2);
  assert.deepEqual(order, [bHot.byteLength, bFail.byteLength, bWarm.byteLength, bColdSmall.byteLength]);
  assert.equal(cache.getStats().compileErrors, 1);

  // Precompiled modules must now resolve via getOrCompile without triggering sync compileModule.
  const beforeSync = syncCompiles;
  const modHot = cache.getOrCompile(bHot);
  const modWarm = cache.getOrCompile(bWarm);
  const modColdSmall = cache.getOrCompile(bColdSmall);
  assert.ok(modHot instanceof WebAssembly.Module);
  assert.ok(modWarm instanceof WebAssembly.Module);
  assert.ok(modColdSmall instanceof WebAssembly.Module);
  assert.equal(syncCompiles, beforeSync);

  await cache.close();
});

test("createGeneratedCodeImports invokes onPublishError with (err, { id, generation, size, count }) and swallows callback throws", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const helpers = { b0: () => {} };
  const recorded = [];
  const adapter = createGeneratedCodeImports({
    memory,
    helpers,
    maxSlots: 16,
    maxBytes: 64 * 1024,
    maxArenas: 1,
    onPublishError: (err, info) => {
      recorded.push({ err, info });
      if (recorded.length === 2) {
        throw new Error("callback boom");
      }
    },
  });

  const arenaId = adapter.imports.wasm_code_arena.create();
  assert.equal(arenaId, 1);

  // Write invalid Wasm bytes at offset 64 so publish() fails WebAssembly.Module compilation.
  const badBytes = new Uint8Array([0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4]);
  new Uint8Array(memory.buffer, 64, badBytes.length).set(badBytes);

  const first = adapter.imports.wasm_code_arena.publish(arenaId, 7, 64n, BigInt(badBytes.length), 1);
  assert.equal(first, 0n);
  const second = adapter.imports.wasm_code_arena.publish(arenaId, 8, 64n, BigInt(badBytes.length), 2);
  assert.equal(second, 0n);

  assert.equal(recorded.length, 2);
  assert.ok(recorded[0].err instanceof Error);
  assert.deepEqual(recorded[0].info, { id: arenaId, generation: 7, size: BigInt(badBytes.length), count: 1 });
  assert.deepEqual(recorded[1].info, { id: arenaId, generation: 8, size: BigInt(badBytes.length), count: 2 });

  assert.equal(adapter.imports.wasm_code_arena.destroy(arenaId), 1);
});

test("PersistentCodeCache hydrateCompiledModules refreshes lastUsedAt grace timestamp so evictIdleModules keeps modules until first hit", async () => {
  const m0 = makeWasm64Module(41n);
  const m1 = makeWasm64Module(42n);
  const sharedMod0 = new WebAssembly.Module(m0);
  const sharedMod1 = new WebAssembly.Module(m1);
  const h0 = hashWasmBytes(m0);
  const h1 = hashWasmBytes(m1);

  let fakeNow = 1000;
  let compiles = 0;
  const cache = createPersistentCodeCache({
    nowMs: () => fakeNow,
    idleModuleEvictMs: 500,
    hydrateFromHost: async () => ({
      rows: [{ key: h0, bytes: m0 }],
    }),
    compileModule: () => {
      compiles += 1;
      throw new Error("should not compile hydrated shared modules");
    },
  });
  await cache.ready;

  // Advance clock past idleEvictThresholdMs before hydrateCompiledModules runs
  fakeNow = 5000;
  const installed = cache.hydrateCompiledModules(
    new Map([
      [h0, sharedMod0],
      [h1, sharedMod1],
    ]),
  );
  assert.equal(installed, 2);

  // Immediately after hydration (still within grace window), evictIdleModules must not drop them
  const droppedDuringGrace = cache.evictIdleModules(fakeNow + 100, 500);
  assert.equal(droppedDuringGrace, 0);

  // getOrCompile() hits hydrated entry.module directly with zero lazyMaterializations
  assert.equal(cache.getOrCompile(m0), sharedMod0);
  assert.equal(cache.getOrCompile(m1), sharedMod1);
  assert.equal(compiles, 0);
  assert.equal(cache.getStats().lazyMaterializations, 0);
  assert.equal(cache.getStats().gcStats.idleModuleDrops, 0);
  assert.equal(cache.getStats().hits, 2);

  await cache.close();
});

test("GeneratedCodeArena reuses importObject, avoids non-SAB byte copy, and calls codeCache.getStats() once in getStats()", () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
  const helpers = {};
  let getStatsCalls = 0;
  const fakeCache = {
    getOrCompile: (bytes, opts) => {
      opts?.beforeCompile?.(bytes);
      return new WebAssembly.Module(bytes);
    },
    getStats: () => {
      getStatsCalls += 1;
      return { hits: 1, gcStats: { idleModuleDrops: 0 } };
    },
  };

  // 1. With codeCache: getStats() calls codeCache.getStats() only once, and WebAssembly.Instance reuses frozen importObject
  const arenaWithCache = new GeneratedCodeArena({
    memory,
    helpers,
    maxSlots: 64,
    maxBytes: 64 * 1024,
    codeCache: fakeCache,
  });
  const stats = arenaWithCache.getStats();
  assert.equal(getStatsCalls, 1);
  assert.deepEqual(stats.gcStats, { idleModuleDrops: 0 });

  const modBytes = makeWasm64Module(5n);
  const origInstance = WebAssembly.Instance;
  const seenImportObjects = [];
  WebAssembly.Instance = function (mod, importObj) {
    seenImportObjects.push(importObj);
    return new origInstance(mod, importObj);
  };
  try {
    const l1 = arenaWithCache.publish(modBytes, 1);
    const l2 = arenaWithCache.publish(modBytes, 1);
    assert.equal(seenImportObjects.length, 2);
    assert.equal(seenImportObjects[0], seenImportObjects[1]);
    assert.ok(Object.isFrozen(seenImportObjects[0]));
    assert.equal(arenaWithCache.invoke(l1, 0, 10n), 15n);
    assert.equal(arenaWithCache.invoke(l2, 0, 20n), 25n);
  } finally {
    WebAssembly.Instance = origInstance;
    arenaWithCache.close();
  }

  // 2. Standalone (no codeCache): non-SAB Uint8Array is passed directly to WebAssembly.Module without copying
  const arenaStandalone = new GeneratedCodeArena({
    memory,
    helpers,
    maxSlots: 64,
    maxBytes: 64 * 1024,
  });
  const origModule = WebAssembly.Module;
  const seenModuleArgs = [];
  WebAssembly.Module = function (arg) {
    seenModuleArgs.push(arg);
    return new origModule(arg);
  };
  try {
    arenaStandalone.publish(modBytes, 1);
    assert.equal(seenModuleArgs.length, 1);
    assert.equal(seenModuleArgs[0], modBytes);

    const sab = new SharedArrayBuffer(modBytes.byteLength);
    const sabView = new Uint8Array(sab);
    sabView.set(modBytes);
    arenaStandalone.publish(sabView, 1);
    assert.equal(seenModuleArgs.length, 2);
    assert.notEqual(seenModuleArgs[1], sabView);
    assert.equal(seenModuleArgs[1].buffer instanceof ArrayBuffer, true);
  } finally {
    WebAssembly.Module = origModule;
    arenaStandalone.close();
  }
});

test("PersistentCodeCache tracks sharedModuleHits for hydrateCompiledModules and clears on local recompile/clear", async () => {
  let clock = 1000;
  const mShared = makeWasm64Module(1n);
  const mLocal = makeWasm64Module(2n);
  const hShared = hashWasmBytes(mShared);
  const sharedMod = new WebAssembly.Module(mShared);

  let compiles = 0;
  const cache = createPersistentCodeCache({
    idb: null,
    onPersist: () => {},
    batchFlushMs: 60000,
    idleModuleEvictMs: 500,
    now: () => clock,
    compileModule: (bytes) => {
      compiles += 1;
      return new WebAssembly.Module(bytes);
    },
  });
  await cache.ready;

  assert.equal(cache.getStats().sharedModuleHits, 0);
  assert.equal(cache.hydrateCompiledModules([[hShared, sharedMod]]), 1);

  // Hitting via getOrCompile() and get() increments sharedModuleHits without local compile
  assert.equal(cache.getOrCompile(mShared), sharedMod);
  assert.equal(cache.get(hShared), sharedMod);
  assert.equal(cache.getOrCompile(mShared), sharedMod);
  assert.equal(compiles, 0);
  assert.equal(cache.getStats().sharedModuleHits, 3);

  // Local compile miss + subsequent hit does NOT increment sharedModuleHits
  cache.getOrCompile(mLocal);
  cache.getOrCompile(mLocal);
  assert.equal(compiles, 1);
  assert.equal(cache.getStats().sharedModuleHits, 3);

  // Evict local entry to lazy, then re-materialize locally -> must not count as sharedModuleHit
  clock = 2000;
  cache.evictIdleModules(clock, 500);
  cache.getOrCompile(mLocal);
  assert.equal(compiles, 2);
  assert.equal(cache.getStats().sharedModuleHits, 3);

  // clear() resets sharedModuleHits
  cache.clear();
  assert.equal(cache.getStats().sharedModuleHits, 0);

  await cache.close();
});

test("GeneratedCodeImports release() fast-paths lastGenRaw and invoke() rejects invalid generation without Map.get(undefined)", () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
  const adapter = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 32,
    maxBytes: 64 * 1024,
    maxArenas: 1,
  });

  const arenaId = adapter.imports.wasm_code_arena.create();
  assert.equal(arenaId, 1);

  const modBytes = makeWasm64Module(3n);
  new Uint8Array(memory.buffer, 0, modBytes.byteLength).set(modBytes);
  const slot = adapter.imports.wasm_code_arena.publish(arenaId, 42, 0n, BigInt(modBytes.byteLength), 1);
  assert.equal(slot, 1n);

  // Spy on Map.prototype.get to verify fast-path invoke and release skip Map lookups
  const origMapGet = Map.prototype.get;
  let mapGetCalls = 0;
  let sawUndefinedKey = false;
  Map.prototype.get = function (k) {
    if (typeof k === "number" || k === undefined) mapGetCalls += 1;
    if (k === undefined) sawUndefinedKey = true;
    return origMapGet.call(this, k);
  };
  try {
    // 1. Repeated invoke on lastGenRaw (42) hits lastGenLease with 0 Map.get calls
    assert.equal(adapter.imports.wasm_code_arena.invoke(arenaId, 42, 0, 10n), 13n);
    assert.equal(adapter.imports.wasm_code_arena.invoke(arenaId, 42, 0, 20n), 23n);
    assert.equal(mapGetCalls, 0);

    // 2. Invalid generation throws TypeError without calling Map.get(undefined)
    assert.throws(() => adapter.imports.wasm_code_arena.invoke(arenaId, 1.5, 0, 10n), TypeError);
    assert.equal(sawUndefinedKey, false);
    assert.equal(mapGetCalls, 0);

    // 3. Releasing lastGenRaw (42) hits lastGenLease fast-path with 0 Map.get calls
    assert.equal(adapter.imports.wasm_code_arena.release(arenaId, 42), 1);
    assert.equal(mapGetCalls, 0);
  } finally {
    Map.prototype.get = origMapGet;
    adapter.close();
  }
});

test("selectPrecompileCandidates avoids cloning entries with matching hash and precompileTopCandidates handles limit<=0 and closed state", async () => {
  const e1 = { hash: "h1", hits: 5, byteLength: 64 };
  const e2 = { hash: "h2", hits: 10, byteLength: 32 };
  const selected = selectPrecompileCandidates([e1, e2], 2);
  assert.equal(selected[0], e2);
  assert.equal(selected[1], e1);

  const cache = createPersistentCodeCache({ idb: null, onPersist: () => {}, batchFlushMs: 60000 });
  await cache.ready;
  assert.equal(await cache.precompileTopCandidates(null, 0), 0);
  await cache.close();
  assert.equal(await cache.precompileTopCandidates(null, 16), 0);
});

test("PersistentCodeCache records hydratedMs when idb is null and skips readonly hydration tx if closed before openDb resolves", async () => {
  let clock = 100;
  const cacheNoIdb = createPersistentCodeCache({
    idb: null,
    now: () => {
      clock += 5;
      return clock;
    },
  });
  await cacheNoIdb.ready;
  assert.ok(cacheNoIdb.getStats().hydratedMs > 0);
  await cacheNoIdb.close();

  // Delayed openDb where close() is called before open() resolves -> no readonly "modules" tx opened
  let readonlyTxOpened = false;
  let resolveOpen;
  const delayedIdb = {
    open: () => {
      const req = { result: null, onsuccess: null, onupgradeneeded: null, onerror: null };
      new Promise((r) => {
        resolveOpen = r;
      }).then(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          transaction: (_store, mode) => {
            if (mode === "readonly") readonlyTxOpened = true;
            return {
              objectStore: () => ({ getAll: () => ({ onsuccess: null, onerror: null }) }),
              oncomplete: null,
            };
          },
          close: () => {},
        };
        req.onsuccess?.({ target: req });
      });
      return req;
    },
  };

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = delayedIdb;
  try {
    const cacheDelayed = createPersistentCodeCache({});
    // Trigger close() before open() resolves, then resolve open()
    const closePromise = cacheDelayed.close();
    await new Promise((r) => setTimeout(r, 5));
    resolveOpen();
    await closePromise;
    assert.equal(readonlyTxOpened, false);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("hydrateCompiledModules handles empty/corrupt batches, maxEntries cap, existing compiled modules, and TTL expiry", async () => {
  let fakeNow = 1000;
  const cache = createPersistentCodeCache({
    abiKey: "v1",
    maxEntries: 2,
    onPersist: () => {},
    batchFlushMs: 60000,
    idleModuleEvictMs: 500,
    now: () => fakeNow,
  });
  await cache.ready;

  // Empty / null / primitive / corrupt batches return 0 without throwing
  assert.equal(cache.hydrateCompiledModules(null), 0);
  assert.equal(cache.hydrateCompiledModules(undefined), 0);
  assert.equal(cache.hydrateCompiledModules([]), 0);
  assert.equal(cache.hydrateCompiledModules(123), 0);
  assert.equal(cache.hydrateCompiledModules([null, "bad", ["", {}], ["h-null", null], ["h-prim", 42]]), 0);
  assert.equal(cache.getStats().entries, 0);

  const m0 = makeWasm64Module(1n);
  const m1 = makeWasm64Module(2n);
  const m2 = makeWasm64Module(3n);
  const h0 = hashWasmBytes(m0);
  const h1 = hashWasmBytes(m1);
  const h2 = hashWasmBytes(m2);
  const mod0 = new WebAssembly.Module(m0);
  const mod1 = new WebAssembly.Module(m1);
  const mod2 = new WebAssembly.Module(m2);
  const mod0Alt = new WebAssembly.Module(m0);

  // Install 3 modules with maxEntries=2 -> evicts oldest, keeps entries <= 2
  assert.equal(
    cache.hydrateCompiledModules([
      [h0, mod0],
      [h1, mod1],
      [h2, mod2],
    ]),
    3,
  );
  assert.equal(cache.getStats().entries, 2);
  assert.equal(cache.get(h0), undefined);
  assert.equal(cache.get(h1), mod1);
  assert.equal(cache.get(h2), mod2);

  // Already-compiled entry is NOT overwritten by hydrateCompiledModules
  assert.equal(cache.hydrateCompiledModules([[`v1:${h1}`, mod0Alt]]), 0);
  assert.equal(cache.get(h1), mod1);

  // Seed a lazy entry with bytes, hydrate it, then verify grace window behavior
  cache.clear();
  cache.getOrCompile(m0);
  fakeNow = 2000;
  assert.equal(cache.evictIdleModules(fakeNow, 500), 1);
  assert.equal(cache.hydrateCompiledModules([[h0, mod0]]), 1);
  assert.equal(cache.evictIdleModules(fakeNow + 200, 500), 0);
  assert.equal(cache.get(h0), mod0);

  await cache.close();
  assert.equal(cache.hydrateCompiledModules([[h1, mod1]]), 0);
});

test("selectPrecompileCandidates handles empty/corrupt inputs, negative hits clamping, tie-breaking, and limit boundaries", () => {
  assert.deepEqual(selectPrecompileCandidates(null), []);
  assert.deepEqual(selectPrecompileCandidates(undefined), []);
  assert.deepEqual(selectPrecompileCandidates([]), []);
  assert.deepEqual(selectPrecompileCandidates(new Map()), []);
  assert.deepEqual(selectPrecompileCandidates([null, "x", 42, { hits: 5, byteLength: 7 }, { hits: 5, byteLength: NaN }]), []);

  // Negative hits clamp to 0; tie-break by byteLength descending, then insertion order
  const a = { hash: "neg", hits: -10, byteLength: 128 };
  const b = { hash: "zero-big", hits: 0, byteLength: 512 };
  const c = { hash: "zero-same-1", hits: 0, byteLength: 256 };
  const d = { hash: "zero-same-2", hits: 0, byteLength: 256 };
  const res = selectPrecompileCandidates([a, c, b, d], 10);
  assert.deepEqual(
    res.map((x) => x.hash),
    ["zero-big", "zero-same-1", "zero-same-2", "neg"],
  );

  // NaN / Infinity limit falls back to 256 cap; limit <= 0 returns []
  assert.deepEqual(selectPrecompileCandidates([a, b], -1), []);
  assert.equal(selectPrecompileCandidates([a, b], Infinity).length, 2);
  assert.equal(selectPrecompileCandidates([a, b], NaN).length, 2);
});

test("host mirror caps delta retention at 64 MiB / 16384, compactSentinel avoids strong __fexPackedOwner retention, and precompile releases ranked/rows", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(Wafex\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-w217-retention-"));
  try {
    const runtimeDir = path.join(tmpDir, "runtime");
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    fs.writeFileSync(
      path.join(kernelDist, "worker.js"),
      [
        'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
        "const active_generated_code_retires = new Set();",
        "const retire_active_generated_code = () => { active_generated_code_retires.clear(); };",
        "function init(context, helpers) {",
        "    return () =>",
        "                generatedCode = createGeneratedCodeImports({",
        "                    memory: context.memory,",
        "                    helpers,",
        "                    maxSlots: 16384,",
        "                    maxBytes: 128 * 1024 * 1024,",
        "                    maxArenas: 4,",
        "                });",
        "}",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      path.join(kernelDist, "index.js"),
      'function handle(message) {\n    switch (message.type) {\n                        case "worker_exit": {\n                            break;\n                        }\n    }\n}\n',
      "utf8",
    );
    execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
      encoding: "utf8",
    });

    const indexAfter = fs.readFileSync(path.join(kernelDist, "index.js"), "utf8");
    const hostModule = readCompiledCodeCacheHost(fs, path, kernelDist, repoRoot);
    assert.match(hostModule, /mirror\.rows\.size > 16384 \|\| \(mirror\.totalBytes > 64 \* 1024 \* 1024/);
    assert.match(hostModule, /compactSentinel\.__fexPackedOwnerId = curHp\.__fexHydrateId;/);
    assert.doesNotMatch(hostModule, /__fexPackedOwner\s*=/);
    assert.match(hostModule, /ranked\[j\] = null;/);

    const dbName = "fex-w217-retention-db";
    const wasmBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
    const idbRows = [
      { hash: "h1", abiKey: "abi", bytes: wasmBytes.slice(), hits: 5 },
      { hash: "h2", abiKey: "abi", bytes: wasmBytes.slice(), hits: 2 },
    ];
    const handleFn = createCodeCacheIndexFactory(indexAfter);
    const fakeIdb = {
      open() {
        const req = {
          result: {
            objectStoreNames: { contains: () => true },
            createObjectStore() {},
            close() {},
            transaction() {
              return {
                onerror: null,
                onabort: null,
                oncomplete: null,
                objectStore() {
                  return {
                    getAll() {
                      const gReq = { result: idbRows, onsuccess: null, onerror: null };
                      queueMicrotask(() => gReq.onsuccess?.());
                      return gReq;
                    },
                    put() {},
                    delete() {},
                    clear() {},
                  };
                },
              };
            },
          },
          onsuccess: null,
          onerror: null,
          onupgradeneeded: null,
        };
        queueMicrotask(() => req.onsuccess?.());
        return req;
      },
    };

    const prevTtl = globalThis.__fexCodeCacheHostHydrateTtlMs;
    globalThis.__fexCodeCacheHostHydrateTtlMs = 20;
    const handle = handleFn(fakeIdb);

    // 1. Hydrate packs SAB and replaces hydratePromise with compactSentinel without strong __fexPackedOwner ref
    const reply = await new Promise((resolve) => {
      const ch = new MessageChannel();
      ch.port1.onmessage = (ev) => {
        ch.port1.close();
        resolve(ev.data);
      };
      handle({ type: "code_cache_hydrate_req", dbName, port: ch.port2, supportsPacked: true, supportsCompiledModules: true });
    });
    assert.ok(reply.sharedBuffer instanceof SharedArrayBuffer);
    assert.equal(reply.count, 2);

    const hp = globalThis.__fexCodeCacheHostHydratePromises.get(dbName);
    assert.equal(hp.__fexPackedBacked, true);
    assert.equal(typeof hp.__fexPackedOwnerId, "number");
    assert.equal(hp.__fexPackedOwner, undefined);

    // Wait for async host precompile and TTL eviction to run
    await new Promise((r) => setTimeout(r, 60));
    const modMap = globalThis.__fexCodeCacheHostCompiledModules.get(dbName);
    assert.equal(modMap.size, 2);
    assert.equal(globalThis.__fexCodeCacheHostHydratePromises.has(dbName), false);

    // 2. Host mirror caps delta retention at 64 MiB without breaking hit rate for recent puts
    const bigBytes = new Uint8Array(36 * 1024 * 1024);
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "b1", abiKey: "abi", bytes: bigBytes }] } });
    handle({ type: "code_cache_put", batch: { dbName, ops: [{ hash: "b2", abiKey: "abi", bytes: bigBytes.slice() }] } });
    const mirror = globalThis.__fexCodeCacheHostMirror.get(dbName);
    assert.equal(mirror.rows.size, 1);
    assert.equal(mirror.rows.has("b2"), true);
    assert.equal(mirror.totalBytes, 36 * 1024 * 1024);

    if (prevTtl === undefined) delete globalThis.__fexCodeCacheHostHydrateTtlMs;
    else globalThis.__fexCodeCacheHostHydrateTtlMs = prevTtl;
    globalThis.__fexCloseHostCodeCache?.();
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("PersistentCodeCache.clear() and close() release retainedBytes/packedU8 refs and GeneratedCodeArena.close() releases codeCache/gcNudger", async () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, shared: true, address: "i64" });
  const helpers = {
    WafexHelper: () => 0n,
  };

  // Build a packed SharedArrayBuffer with 1 valid Wasm block
  const wasmBytes = makeWasm64Module(7n);
  const hashStr = "deadbeef01";
  const enc = new TextEncoder();
  const hb = enc.encode(hashStr);
  const recSize = (12 + hb.byteLength + wasmBytes.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(16 + recSize);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, 0, true);
  dv.setUint32(16, hb.byteLength, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, wasmBytes.byteLength, true);
  u8.set(hb, 28);
  u8.set(wasmBytes, 28 + hb.byteLength);

  let nudges = 0;
  const nudger = createWasmModuleGcNudger({
    nudgeThreshold: 1,
    patienceMs: 0,
    nudgeFn: () => {
      nudges++;
    },
  });

  const cache = createPersistentCodeCache({
    dbName: "w218-release-test",
    maxEntries: 16,
    maxTotalBytes: 1024 * 1024,
    gcNudger: nudger,
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: 1 }),
  });
  await cache.ready;
  assert.equal(cache.getStats().retainedBytes, wasmBytes.byteLength);

  // Materialize via selectPrecompileCandidates + precompileTopCandidates so entry has a compiled module
  const compiled = await cache.precompileTopCandidates(
    (bytes) => new WebAssembly.Module(bytes),
    4,
  );
  assert.equal(compiled, 1);
  assert.equal(cache.getStats().retainedBytes, 0);

  // Also test clear() drops retainedBytes and releases compiled modules
  const sab2 = sab.slice(0);
  const cache2 = createPersistentCodeCache({
    dbName: "w218-clear-test",
    maxEntries: 16,
    maxTotalBytes: 1024 * 1024,
    gcNudger: nudger,
    hydrateFromHost: async () => ({ sharedBuffer: sab2, count: 1 }),
  });
  await cache2.ready;
  assert.equal(cache2.getStats().retainedBytes, wasmBytes.byteLength);
  cache2.clear();
  assert.equal(cache2.getStats().retainedBytes, 0);
  assert.equal(cache2.getStats().entries, 0);

  // Publish into GeneratedCodeArena backed by cache, then close both
  const testArena = new GeneratedCodeArena({
    memory,
    helpers,
    maxSlots: 32,
    maxBytes: 1024 * 1024,
    codeCache: cache,
  });
  const lease = testArena.publish(wasmBytes, 1);
  assert.equal(testArena.getStats().liveLeases, 1);

  testArena.close();
  assert.equal(testArena.getStats().closed, true);
  assert.equal(testArena.getStats().liveLeases, 0);
  assert.equal(testArena.getStats().codeCacheStats, null);

  await cache.close();
  await cache2.close();
  assert.equal(cache.getStats().closed, true);
  assert.equal(cache.getStats().retainedBytes, 0);
  assert.ok(nudges >= 1);
  assert.ok(lease);
});

test("flushSync() before openDb() preserves scheduled flush timer, concurrent close() shares closePromise, and hashWasmBytes matches across unaligned/SAB views", async () => {
  // 1. hashWasmBytes consistency across aligned, unaligned, and SharedArrayBuffer views
  const payload = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33]);
  const alignedHash = hashWasmBytes(payload);
  const unalignedBuf = new ArrayBuffer(payload.byteLength + 5);
  const unalignedView = new Uint8Array(unalignedBuf, 3, payload.byteLength);
  unalignedView.set(payload);
  assert.equal(hashWasmBytes(unalignedView), alignedHash);

  const sab = new SharedArrayBuffer(payload.byteLength + 7);
  const sabView = new Uint8Array(sab, 5, payload.byteLength);
  sabView.set(payload);
  assert.equal(hashWasmBytes(sabView), alignedHash);

  // 2. flushSync() before openDb() resolves must not strand queued writes by cancelling timer
  let resolveOpen;
  const openGate = new Promise((r) => {
    resolveOpen = r;
  });
  const committedKeys = [];
  const delayedIdb = {
    open() {
      const req = {
        result: {
          objectStoreNames: { contains: () => true },
          createObjectStore() {},
          close() {},
          transaction() {
            return {
              onerror: null,
              onabort: null,
              oncomplete: null,
              commit() {
                queueMicrotask(() => this.oncomplete?.());
              },
              objectStore() {
                return {
                  getAll() {
                    const g = { result: [], onsuccess: null, onerror: null };
                    queueMicrotask(() => g.onsuccess?.());
                    return g;
                  },
                  put(row) {
                    committedKeys.push(row.hash);
                  },
                  delete() {},
                  clear() {},
                };
              },
            };
          },
        },
        onsuccess: null,
        onerror: null,
        onupgradeneeded: null,
      };
      void openGate.then(() => req.onsuccess?.());
      return req;
    },
  };

  const prevIdb = globalThis.indexedDB;
  globalThis.indexedDB = delayedIdb;
  try {
    const cache = createPersistentCodeCache({
      dbName: "w219b-flush-sync-before-open",
      batchFlushMs: 10,
      compileModule: () => ({ mockMod: true }),
    });
    cache.getOrCompile(payload);
    // Call flushSync() while openedDb is still null — timer must remain armed
    cache.flushSync();
    resolveOpen();
    await cache.ready;
    await new Promise((r) => setTimeout(r, 30));
    assert.deepEqual(committedKeys, [alignedHash]);

    // 3. Concurrent close() calls share the exact same closePromise
    const p1 = cache.close();
    const p2 = cache.close();
    assert.equal(p1, p2);
    await Promise.all([p1, p2]);
    assert.equal(cache.getStats().closed, true);
  } finally {
    if (prevIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = prevIdb;
  }
});

test("lazy packed getOrCompile avoids subarray allocation in entryBytesMatch, reuses non-SAB callerBytes, and minimizes now() calls", async () => {
  const wasmBytes = makeWasm64Module(11n);
  const hashStr = hashWasmBytes(wasmBytes);
  const enc = new TextEncoder();
  const hb = enc.encode(hashStr);
  const recSize = (12 + hb.byteLength + wasmBytes.byteLength + 3) & ~3;
  const sab = new SharedArrayBuffer(16 + recSize);
  const dv = new DataView(sab);
  const u8 = new Uint8Array(sab);
  dv.setUint32(0, 0x46455843, true);
  dv.setUint32(4, 1, true);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, 0, true);
  dv.setUint32(16, hb.byteLength, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, wasmBytes.byteLength, true);
  u8.set(hb, 28);
  u8.set(wasmBytes, 28 + hb.byteLength);

  let nowCalls = 0;
  let clock = 1000;
  let seenCompileArg = null;
  const cache = createPersistentCodeCache({
    dbName: "w221-lazy-opt",
    maxEntries: 16,
    maxTotalBytes: 1024 * 1024,
    idleModuleEvictMs: 60_000,
    now: () => {
      nowCalls++;
      clock += 5;
      return clock;
    },
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: 1 }),
    compileModule: (b) => {
      seenCompileArg = b;
      return new WebAssembly.Module(b);
    },
  });
  await cache.ready;
  const nowBeforeHit = nowCalls;

  const origSubarray = Uint8Array.prototype.subarray;
  let subarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    subarrayCalls++;
    return origSubarray.apply(this, args);
  };
  try {
    const mod = cache.getOrCompile(wasmBytes);
    assert.ok(mod instanceof WebAssembly.Module);
    assert.equal(subarrayCalls, 0);
    assert.equal(seenCompileArg, wasmBytes);
    assert.equal(nowCalls - nowBeforeHit, 2); // t0 and t1 in materializeEntry only
    assert.equal(cache.getStats().lazyMaterializations, 1);
    assert.equal(cache.getStats().lazyMaterializeMs, 5);
    assert.equal(cache.getStats().retainedBytes, 0);
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
    await cache.close();
  }
});

test("GeneratedCodeArena single-function publish fast-path works across fresh, free-list reuse, and rollback", () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, shared: true, address: "i64" });
  const cache = createPersistentCodeCache({ dbName: "w222-fast-publish", maxEntries: 16 });
  const arena = new GeneratedCodeArena({
    memory,
    helpers: {},
    maxSlots: 8,
    maxBytes: 4096,
    codeCache: cache,
  });

  const m1 = makeWasm64Module(3n);
  const m2 = makeWasm64Module(7n);
  const l1 = arena.publish(m1, 1);
  const l2 = arena.publish(m2, 1);
  assert.equal(l1.firstSlot, 1);
  assert.equal(l2.firstSlot, 2);
  assert.equal(arena.invoke(l1, 0, 10n), 13n);
  assert.equal(arena.invoke(l2, 0, 10n), 17n);

  // Release slot 1 and verify next single-function publish reuses slot 1 via free-list
  assert.equal(arena.release(l1), true);
  const l3 = arena.publish(m1, 1);
  assert.equal(l3.firstSlot, 1);
  assert.equal(arena.invoke(l3, 0, 20n), 23n);

  arena.close();
  void cache.close();
});

test("patch_compiled_worker_js upgrades maybe_rehydrate_shared_code_cache and hydrateFromHost rehydrate cleanly", async () => {
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");
  const path = await import("node:path");
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

  const sampleWorker = `
import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";
const active_generated_code_retires = new Set();
                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });
`;

  const out = execFileSync(
    "python3",
    [
      "-c",
      `
import importlib.util, json, sys
spec = importlib.util.spec_from_file_location("b", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
src = sys.stdin.read()
p1, ch1 = mod.patch_compiled_worker_js(src)
p2, ch2 = mod.patch_compiled_worker_js(p1)
legacy = p1.replace("setTimeout(cleanup, 35000);", "setTimeout(cleanup, 10000);").replace(
    "rehydrate: true, knownCount: Number.isFinite(st?.hydratedEntries) ? st.hydratedEntries : 0, port: ch.port2",
    "port: ch.port2",
)
u1, uch1 = mod.patch_compiled_worker_js(legacy)
u2, uch2 = mod.patch_compiled_worker_js(u1)
print(json.dumps({"ch1": ch1, "ch2": ch2, "uch1": uch1, "uch2": uch2, "p1": p1, "u1": u1}))
`,
      path.join(repoRoot, "scripts", "build-private-code-arena-runtime.py"),
    ],
    { input: sampleWorker, encoding: "utf8" },
  );
  const parsed = JSON.parse(out);
  assert.equal(parsed.ch1, true);
  assert.equal(parsed.ch2, false);
  assert.equal(parsed.uch1, true);
  assert.equal(parsed.uch2, false);
  assert.match(parsed.u1, /setTimeout\(cleanup, 35000\)/);
  assert.match(parsed.u1, /rehydrate: true, knownCount: Number\.isFinite\(st\?\.hydratedEntries\)/);
  assert.match(parsed.p1, /\(info\) => new Promise\(\(resolve\) =>/);
  assert.match(parsed.p1, /rehydrate: Boolean\(info\?\.rehydrate\), knownCount: Number\.isFinite\(info\?\.hydratedEntries\)/);

  // Verify PersistentCodeCache early rehydrate (hydratedEntries <= 512 && misses >= 16)
  // triggers hydrateFromHost({ rehydrate: true }) cleanly.
  const calls = [];
  let resolveOpenDb;
  const openDbGate = new Promise((r) => { resolveOpenDb = r; });
  const cache = createPersistentCodeCache({
    dbName: "w276-early-rehydrate",
    hydrateFromHost: async (info) => {
      calls.push({ rehydrate: Boolean(info?.rehydrate), hydratedEntries: info?.hydratedEntries ?? 0 });
      await openDbGate;
      return { rows: [] };
    },
  });
  for (let i = 0; i < 16; i++) {
    cache.getOrCompile(makeWasm64Module(BigInt(i + 1)));
  }
  resolveOpenDb();
  await cache.ready;
  cache.getOrCompile(makeWasm64Module(100n));
  await new Promise((r) => setTimeout(r, 20));
  assert.equal(calls.length, 2);
  assert.equal(calls[0].rehydrate, false);
  assert.equal(calls[1].rehydrate, true);
  await cache.close();
});

test("PersistentCodeCache.precompileTopCandidates precomputes hashKey tie-break across 25000 SAB entries capped at 8192", async () => {
  const N = 25000;
  const makeSizedMod = (tag, extra = 0) => {
    const out = new Uint8Array(14 + extra);
    out.set([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00], 0);
    out[11] = tag & 0xff;
    out[12] = (tag >> 8) & 0xff;
    out[13] = (tag >> 16) & 0xff;
    return out;
  };
  const enc = new TextEncoder();
  const rows = [];
  let totalBytes = 16;
  for (let i = 0; i < N; i++) {
    const bytes = makeSizedMod(i, i < 15000 ? 0 : 16);
    const hash = hashWasmBytes(bytes);
    const hb = enc.encode(hash);
    rows.push({ hash, hb, bytes });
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

  const compiled = [];
  const cache = createPersistentCodeCache({
    maxTotalBytes: 320 * 1024 * 1024,
    hydrateFromHost: async () => ({ sharedBuffer: sab, count: N }),
    compileModule: (bytes) => ({ len: bytes.byteLength }),
  });
  await cache.ready;
  const count = await cache.precompileTopCandidates(
    (bytes, candidate) => {
      compiled.push(candidate);
      return { len: bytes.byteLength };
    },
    8192,
    { concurrency: 1 },
  );
  assert.equal(count, 8192);
  assert.equal(compiled.length, 8192);
  // All 8192 selected must be 14-byte modules sorted deterministically by hashKey
  for (let i = 0; i < compiled.length; i++) {
    assert.equal(compiled[i].byteLength, 14);
    if (i > 0) {
      assert.ok(compiled[i - 1].hash < compiled[i].hash);
    }
  }
  await cache.close();
});
