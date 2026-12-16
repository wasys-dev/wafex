// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { createGeneratedCodeImports } from "../Source/Interface/Utils/GeneratedCodeImports.mjs";
import { createPersistentCodeCache, hashWasmBytes } from "../Source/Interface/Utils/PersistentCodeCache.mjs";

const memoryMaximum = 2;
const i64 = 0x7e;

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

function makeModule(bodies, { maximum = memoryMaximum, helpers = [] } = {}) {
  const envImport = (field, kind, type) => [...name("env"), ...name(field), kind, ...type];
  const body = (instructions) => vector([0, ...instructions, 0x0b]);
  return Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vector([[0x60, 1, i64, 1, i64]])),
    ...section(
      2,
      vector([
        envImport("memory", 2, [7, 0, ...uleb(maximum)]),
        envImport("__indirect_function_table", 1, [0x70, 4, 0]),
        ...helpers.map((helper) => envImport(helper, 0, [0])),
      ]),
    ),
    ...section(3, vector(bodies.map(() => 0))),
    ...section(7, vector(bodies.map((_, i) => [...name(`b${i}`), 0, ...uleb(helpers.length + i)]))),
    ...section(10, vector(bodies.map(body))),
  ]);
}

const addConst = (k) => [0x20, 0, 0x42, ...uleb(k), 0x7c];

function testMemory() {
  return new WebAssembly.Memory({
    address: "i64",
    initial: 1n,
    maximum: BigInt(memoryMaximum),
    shared: true,
  });
}

test("createGeneratedCodeImports validates maxArenas and arena capacity lifecycle", () => {
  const memory = testMemory();
  for (const badMax of [0, -1, 1.5, 0x80000000]) {
    assert.throws(
      () =>
        createGeneratedCodeImports({
          memory,
          helpers: {},
          maxSlots: 4,
          maxBytes: 4096,
          maxArenas: badMax,
        }),
      RangeError,
    );
  }

  // Invalid maxSlots causes create() to catch and return 0 cleanly
  const badArenaFactory = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 0,
    maxBytes: 4096,
    maxArenas: 1,
  });
  assert.equal(badArenaFactory.imports.wasm_code_arena.create(), 0);
  badArenaFactory.close();

  const owner = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 4,
    maxBytes: 4096,
    maxArenas: 2,
  });
  const host = owner.imports.wasm_code_arena;
  const a1 = host.create();
  const a2 = host.create();
  assert.ok(a1 > 0 && a2 > 0 && a1 !== a2);
  assert.equal(host.create(), 0);
  assert.equal(host.destroy(a1), 1);
  assert.equal(host.destroy(a1), 0);
  const a3 = host.create();
  assert.ok(a3 > 0 && a3 !== a2);
  owner.close();
  assert.equal(host.create(), 0);
  assert.equal(host.destroy(a2), 0);
});

test("publish validates bounds, generation monotonicity, and rolls back on invalid Wasm", () => {
  const memory = testMemory();
  const owner = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 4,
    maxBytes: 1024,
    maxArenas: 1,
  });
  const host = owner.imports.wasm_code_arena;
  const id = host.create();
  const mod = makeModule([addConst(7)]);
  const addr = 256n;
  new Uint8Array(memory.buffer).set(mod, Number(addr));
  const len = BigInt(mod.byteLength);

  // Unknown arena and out-of-range generation/count/bytes/size
  assert.equal(host.publish(999, 0, addr, len, 1), 0n);
  assert.equal(host.publish(id, 1.5, addr, len, 1), 0n);
  assert.equal(host.publish(id, 0x100000000, addr, len, 1), 0n);
  assert.equal(host.publish(id, -0x80000001, addr, len, 1), 0n);
  assert.equal(host.publish(id, 0, addr, len, 0), 0n);
  assert.equal(host.publish(id, 0, addr, len, 0x80000000), 0n);
  assert.equal(host.publish(id, 0, 256, len, 1), 0n);
  assert.equal(host.publish(id, 0, -1n, len, 1), 0n);
  assert.equal(host.publish(id, 0, addr, 0n, 1), 0n);
  assert.equal(host.publish(id, 0, addr, 1025n, 1), 0n);
  const cap = BigInt(memory.buffer.byteLength);
  assert.equal(host.publish(id, 0, cap + 1n, 8n, 1), 0n);
  assert.equal(host.publish(id, 0, cap - 4n, 8n, 1), 0n);

  // Invalid Wasm module fails publish and does NOT consume generation 0
  new Uint8Array(memory.buffer).set([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 0xff], 1024);
  assert.equal(host.publish(id, 0, 1024n, 9n, 1), 0n);
  assert.throws(() => host.invoke(id, 0, 0, 1n), TypeError);

  // Retrying generation 0 with valid module succeeds
  assert.ok(host.publish(id, 0, addr, len, 1) > 0n);
  assert.equal(host.invoke(id, 0, 0, 3n), 10n);

  // Non-increasing generation rejected; signed -1 maps to 0xffffffff (> 0) and succeeds
  assert.equal(host.publish(id, 0, addr, len, 1), 0n);
  assert.ok(host.publish(id, -1, addr, len, 1) > 0n);
  assert.equal(host.invoke(id, -1, 0, 5n), 12n);
  assert.equal(host.publish(id, 1, addr, len, 1), 0n);

  owner.close();
  assert.equal(host.publish(id, 2, addr, len, 1), 0n);
});

test("release, invoke, close, and retire enforce active-invocation guards and MRU invalidation", () => {
  const memory = testMemory();
  let duringCallChecks = false;
  let id = 0;
  const owner = createGeneratedCodeImports({
    memory,
    maxSlots: 4,
    maxBytes: 4096,
    maxArenas: 1,
    helpers: {
      probe(frame) {
        assert.equal(host.destroy(id), 0);
        assert.throws(() => owner.close(), Error);
        owner.retire();
        owner.retire(); // idempotent
        duringCallChecks = true;
        return frame + 1n;
      },
    },
  });
  const host = owner.imports.wasm_code_arena;
  id = host.create();
  const mod = makeModule([[0x20, 0, 0x10, 0]], { helpers: ["probe"] });
  new Uint8Array(memory.buffer).set(mod, 256);
  assert.ok(host.publish(id, 1, 256n, BigInt(mod.byteLength), 1) > 0n);

  assert.equal(host.release(999, 1), 0);
  assert.equal(host.release(id, 0x100000000), 0);
  assert.equal(host.release(id, 2), 0);
  assert.throws(() => host.invoke(id, 1, 1, 0n), RangeError);

  assert.equal(host.invoke(id, 1, 0, 9n), 10n);
  assert.equal(duringCallChecks, true);

  // After retire() + unwind, all arenas are closed
  assert.throws(() => host.invoke(id, 1, 0, 9n), TypeError);
  assert.equal(host.release(id, 1), 0);
  owner.close(); // no-op once already retired
});

test("GeneratedCodeImports shares PersistentCodeCache across arenas and handles MRU arena switches", () => {
  let compiles = 0;
  const codeCache = createPersistentCodeCache({
    compileModule: (bytes) => {
      compiles++;
      return new WebAssembly.Module(bytes);
    },
  });
  const memory = testMemory();
  const owner = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 4,
    maxBytes: 4096,
    maxArenas: 2,
    codeCache,
  });
  const host = owner.imports.wasm_code_arena;
  const a1 = host.create();
  const a2 = host.create();

  const mod = makeModule([addConst(11)]);
  new Uint8Array(memory.buffer).set(mod, 256);
  assert.ok(host.publish(a1, 0, 256n, BigInt(mod.byteLength), 1) > 0n);
  assert.ok(host.publish(a2, 0, 256n, BigInt(mod.byteLength), 1) > 0n);

  assert.equal(compiles, 1);
  assert.equal(codeCache.getStats().hits, 1);
  assert.equal(codeCache.getStats().bytesSaved, mod.byteLength);

  assert.equal(host.invoke(a1, 0, 0, 4n), 15n);
  assert.equal(host.invoke(a2, 0, 0, 5n), 16n);
  assert.equal(host.invoke(a1, 0, 0, 6n), 17n);

  assert.equal(host.release(a1, 0), 1);
  assert.equal(host.release(a1, 0), 0);
  assert.throws(() => host.invoke(a1, 0, 0, 6n), TypeError);
  assert.equal(host.invoke(a2, 0, 0, 7n), 18n);
  owner.close();
});

test("GeneratedCodeImports recovers from corrupt lazy hydrated PersistentCodeCache entry and defers multi-arena retire across active invoke", async () => {
  const corruptBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xff, 0xff]);
  const corruptHash = hashWasmBytes(corruptBytes);
  const deleted = [];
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
                  result: [{ hash: corruptHash, abiKey: "", bytes: corruptBytes }],
                  onsuccess: null,
                  onerror: null,
                };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put() {},
              delete(k) {
                deleted.push(k);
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
    const codeCache = createPersistentCodeCache({ dbName: "w162i-corrupt-retire", maxEntries: 16 });
    await codeCache.ready;
    assert.equal(codeCache.getStats().hydratedEntries, 1);

    // Corrupt lazy hydrated entry fails materializeEntry(), auto-evicts, and deletes from IDB
    assert.equal(codeCache.get(corruptHash), undefined);
    assert.equal(codeCache.getStats().compileErrors, 1);
    assert.equal(codeCache.getStats().evictions, 1);

    const memory = testMemory();
    let owner;
    owner = createGeneratedCodeImports({
      memory,
      helpers: {
        retireBoth: (x) => {
          owner.retire();
          return x + 7n;
        },
      },
      maxSlots: 4,
      maxBytes: 4096,
      maxArenas: 2,
      codeCache,
    });
    const host = owner.imports.wasm_code_arena;
    const a1 = host.create();
    const a2 = host.create();

    const callerMod = makeModule([[0x20, 0, 0x10, 0]], { helpers: ["retireBoth"] });
    const leafMod = makeModule([addConst(3)]);
    new Uint8Array(memory.buffer).set(callerMod, 256);
    new Uint8Array(memory.buffer).set(leafMod, 1024);
    assert.ok(host.publish(a1, 0, 256n, BigInt(callerMod.byteLength), 1) > 0n);
    assert.ok(host.publish(a2, 0, 1024n, BigInt(leafMod.byteLength), 1) > 0n);

    // invoke on a1 triggers retire() mid-call; a1 completes, then both a1 and a2 close on unwind
    assert.equal(host.invoke(a1, 0, 0, 10n), 17n);
    assert.throws(() => host.invoke(a2, 0, 0, 10n), TypeError);
    assert.equal(host.create(), 0);
    await codeCache.close();
    assert.deepEqual(deleted, [corruptHash]);
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("GeneratedCodeImports publish() rejects invalid args before view allocation and caches memory.buffer capacity", () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
  const adapter = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 16,
    maxBytes: 4096,
    maxArenas: 1,
  });
  const host = adapter.imports.wasm_code_arena;
  const arenaId = host.create();
  assert.equal(arenaId, 1);

  const modA = makeModule([addConst(1)]);
  const modB = makeModule([addConst(2)]);
  new Uint8Array(memory.buffer, 0, modA.byteLength).set(modA);
  new Uint8Array(memory.buffer, 256, modB.byteLength).set(modB);

  // Invalid arena/generation/count/size must return 0n without calling new Uint8Array(...)
  const origU8 = globalThis.Uint8Array;
  let u8Allocs = 0;
  globalThis.Uint8Array = new Proxy(origU8, {
    construct(target, args, newTarget) {
      u8Allocs += 1;
      return Reflect.construct(target, args, newTarget);
    },
  });
  try {
    assert.equal(host.publish(999, 0, 0n, BigInt(modA.byteLength), 1), 0n);
    assert.equal(host.publish(arenaId, 1.5, 0n, BigInt(modA.byteLength), 1), 0n);
    assert.equal(host.publish(arenaId, 0, 0n, BigInt(modA.byteLength), 0), 0n);
    assert.equal(host.publish(arenaId, 0, -1n, BigInt(modA.byteLength), 1), 0n);
    assert.equal(host.publish(arenaId, 0, 0n, 4097n, 1), 0n);
    assert.equal(u8Allocs, 0);

    // Valid publish allocates 1 view; stale generation (<= 0) returns 0n with 0 view allocs
    assert.ok(host.publish(arenaId, 0, 0n, BigInt(modA.byteLength), 1) > 0n);
    const afterFirst = u8Allocs;
    assert.equal(host.publish(arenaId, 0, 256n, BigInt(modB.byteLength), 1), 0n);
    assert.equal(u8Allocs, afterFirst);

    // Second valid publish succeeds with cached buffer capacity
    assert.ok(host.publish(arenaId, 1, 256n, BigInt(modB.byteLength), 1) > 0n);
  } finally {
    globalThis.Uint8Array = origU8;
    adapter.close();
  }
});

test("GeneratedCodeImports shares cached WebAssembly.Module across arenas and cleans up MRU on destroy", () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 2n, shared: true, address: "i64" });
  let compiles = 0;
  const cacheMap = new Map();
  const fakeCache = {
    getOrCompile: (bytes, opts) => {
      const key = `${bytes.byteLength}:${bytes[bytes.byteLength - 2]}`;
      let mod = cacheMap.get(key);
      if (!mod) {
        opts?.beforeCompile?.(bytes);
        compiles += 1;
        mod = new WebAssembly.Module(bytes);
        cacheMap.set(key, mod);
      }
      return mod;
    },
  };

  const adapter = createGeneratedCodeImports({
    memory,
    helpers: {},
    maxSlots: 16,
    maxBytes: 4096,
    maxArenas: 2,
    codeCache: fakeCache,
  });
  const host = adapter.imports.wasm_code_arena;
  const modBytes = makeModule([addConst(9)]);
  new Uint8Array(memory.buffer, 0, modBytes.byteLength).set(modBytes);

  const a1 = host.create();
  const a2 = host.create();
  assert.ok(host.publish(a1, 0, 0n, BigInt(modBytes.byteLength), 1) > 0n);
  assert.ok(host.publish(a2, 0, 0n, BigInt(modBytes.byteLength), 1) > 0n);
  assert.equal(compiles, 1);

  assert.equal(host.invoke(a1, 0, 0, 10n), 19n);
  assert.equal(host.invoke(a2, 0, 0, 20n), 29n);

  // Destroy active MRU arena a2 -> subsequent invoke/release on a2 fail cleanly
  assert.equal(host.destroy(a2), 1);
  assert.throws(() => host.invoke(a2, 0, 0, 10n), TypeError);
  assert.equal(host.release(a2, 0), 0);
  assert.equal(host.invoke(a1, 0, 0, 5n), 14n);

  adapter.close();
});

test("createGeneratedCodeImports retire/close releases memory, helpers, codeCache, and onPublishError references", async () => {
  let mem = testMemory();
  let helperObj = {
    fn: (arg) => {
      adapterRef.retire();
      retiredDuringInvoke = true;
      return arg + 42n;
    },
  };
  let cacheObj = {
    getOrCompile(bytes) {
      return new WebAssembly.Module(bytes);
    },
  };
  let errCb = () => {};

  const memRef = new WeakRef(mem);
  const helperRef = new WeakRef(helperObj);
  const cacheRef = new WeakRef(cacheObj);
  const errRef = new WeakRef(errCb);

  let retiredDuringInvoke = false;
  let adapterRef = createGeneratedCodeImports({
    memory: mem,
    helpers: { helper: helperObj.fn },
    maxSlots: 8,
    maxBytes: 4096,
    maxArenas: 1,
    codeCache: cacheObj,
    onPublishError: errCb,
  });
  const host = adapterRef.imports.wasm_code_arena;
  const callHelperMod = makeModule([[0x20, 0, 0x10, 0]], { helpers: ["helper"] });
  new Uint8Array(mem.buffer, 0, callHelperMod.byteLength).set(callHelperMod);
  const id = host.create();
  assert.ok(host.publish(id, 0, 0n, BigInt(callHelperMod.byteLength), 1) > 0n);
  assert.equal(host.invoke(id, 0, 0, 8n), 50n);
  assert.equal(retiredDuringInvoke, true);

  // After retire() unwinds, adapter rejects new creates/publishes/invokes
  assert.equal(host.create(), 0);
  assert.equal(host.publish(id, 1, 0n, BigInt(callHelperMod.byteLength), 1), 0n);
  assert.throws(() => host.invoke(id, 0, 0, 1n), TypeError);
  assert.equal(host.release(id, 0), 0);
  assert.equal(host.destroy(id), 0);

  // Drop local refs and verify WeakRefs if globalThis.gc is available
  mem = null;
  helperObj = null;
  cacheObj = null;
  errCb = null;
  if (typeof globalThis.gc === "function") {
    await new Promise((r) => setTimeout(r, 0));
    globalThis.gc();
    assert.equal(memRef.deref(), undefined);
    assert.equal(helperRef.deref(), undefined);
    assert.equal(cacheRef.deref(), undefined);
    assert.equal(errRef.deref(), undefined);
  }
});

test("createGeneratedCodeImports publish() refreshes cachedCapacityBig after SharedArrayBuffer memory.grow()", () => {
  const mem = testMemory(); // initial 1 page (64 KiB), max 2 pages (128 KiB), shared: true
  const adapter = createGeneratedCodeImports({
    memory: mem,
    helpers: {},
    maxSlots: 8,
    maxBytes: 4096,
    maxArenas: 1,
  });
  const host = adapter.imports.wasm_code_arena;
  const modBytes = makeModule([addConst(12)]);
  const id = host.create();

  // Populate cache capacity with page 0 publish
  new Uint8Array(mem.buffer, 0, modBytes.byteLength).set(modBytes);
  assert.ok(host.publish(id, 0, 0n, BigInt(modBytes.byteLength), 1) > 0n);

  // Grow shared memory and verify publish() refreshes cached capacity
  mem.grow(1n);
  assert.equal(mem.buffer.byteLength, 131072);

  const grownOffset = 65536n;
  new Uint8Array(mem.buffer, Number(grownOffset), modBytes.byteLength).set(modBytes);
  assert.ok(host.publish(id, 1, grownOffset, BigInt(modBytes.byteLength), 1) > 0n);
  assert.equal(host.invoke(id, 1, 0, 30n), 42n);

  adapter.close();
});

test("createGeneratedCodeImports exposes wasm_code_arena as primary namespace", () => {
  const mem = testMemory();
  const adapter = createGeneratedCodeImports({
    memory: mem,
    helpers: {},
    maxSlots: 8,
    maxBytes: 4096,
    maxArenas: 1,
  });
  assert.equal(adapter.imports.fex_jit_v1, undefined);
  const host = adapter.imports.wasm_code_arena;
  const modBytes = makeModule([addConst(15)]);
  const id = host.create();
  new Uint8Array(mem.buffer, 0, modBytes.byteLength).set(modBytes);
  assert.ok(host.publish(id, 0, 0n, BigInt(modBytes.byteLength), 1) > 0n);
  assert.equal(host.invoke(id, 0, 0, 27n), 42n);
  assert.equal(host.release(id, 0), 1);
  assert.equal(host.destroy(id), 1);
  adapter.close();
});
