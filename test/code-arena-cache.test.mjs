// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { GeneratedCodeArena } from "../Source/Interface/Utils/GeneratedCodeArena.mjs";
import {
  createPersistentCodeCache,
  hashWasmBytes,
} from "../Source/Interface/Utils/PersistentCodeCache.mjs";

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
