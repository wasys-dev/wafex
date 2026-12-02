// SPDX-License-Identifier: MIT

const FNV_OFFSET_32 = 0x811c9dc5;
const FNV_PRIME_32 = 0x01000193;

function readU32LE(bytes, offset) {
  return (
    (bytes[offset] |
      (bytes[offset + 1] << 8) |
      (bytes[offset + 2] << 16) |
      (bytes[offset + 3] << 24)) >>>
    0
  );
}

/**
 * Compute a stable 64-bit FNV-1a + length key for emitted Wasm module bytes.
 *
 * @param {Uint8Array} bytes
 * @returns {string}
 */
export function hashWasmBytes(bytes) {
  if (!(bytes instanceof Uint8Array)) {
    throw new TypeError("hashWasmBytes requires a Uint8Array");
  }
  const len = bytes.byteLength;
  const wordCount = len >>> 2;
  let h1 = FNV_OFFSET_32;
  let h2 = (FNV_OFFSET_32 ^ len) >>> 0;
  if ((bytes.byteOffset & 3) === 0 && wordCount > 0) {
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, wordCount);
    for (let i = 0; i < wordCount; i++) {
      const w = words[i];
      h1 = Math.imul(h1 ^ w, FNV_PRIME_32) >>> 0;
      h2 = Math.imul(h2 ^ ((w >>> 16) | (w << 16)), 0x85ebca6b) >>> 0;
    }
  } else {
    for (let i = 0; i < wordCount; i++) {
      const w = readU32LE(bytes, i * 4);
      h1 = Math.imul(h1 ^ w, FNV_PRIME_32) >>> 0;
      h2 = Math.imul(h2 ^ ((w >>> 16) | (w << 16)), 0x85ebca6b) >>> 0;
    }
  }
  const tailStart = wordCount << 2;
  for (let i = tailStart; i < len; i++) {
    const b = bytes[i];
    h1 = Math.imul(h1 ^ b, FNV_PRIME_32) >>> 0;
    h2 = Math.imul(h2 ^ b, 0x85ebca6b) >>> 0;
  }
  return `${h1.toString(16).padStart(8, "0")}${h2.toString(16).padStart(8, "0")}-${len}`;
}

function bytesEqual(a, b) {
  if (a === b) return true;
  if (!a || !b || a.byteLength !== b.byteLength) return false;
  const len = a.byteLength;
  if ((a.byteOffset & 3) === 0 && (b.byteOffset & 3) === 0 && len >= 4) {
    const wordCount = len >>> 2;
    const wa = new Uint32Array(a.buffer, a.byteOffset, wordCount);
    const wb = new Uint32Array(b.buffer, b.byteOffset, wordCount);
    for (let i = 0; i < wordCount; i++) {
      if (wa[i] !== wb[i]) return false;
    }
    const tailStart = wordCount << 2;
    for (let i = tailStart; i < len; i++) {
      if (a[i] !== b[i]) return false;
    }
    return true;
  }
  for (let i = 0; i < len; i++) {
    if (a[i] !== b[i]) return false;
  }
  return true;
}

/**
 * Persistent LRU cache for compiled `WebAssembly.Module` instances keyed by
 * emitted Wasm byte hash, backed by IndexedDB in browser contexts with a clean
 * in-memory fallback in Node/headless environments.
 */
export function createPersistentCodeCache({
  dbName = "fex-code-cache-v1",
  maxEntries = 256,
  compileModule = (bytes) => new WebAssembly.Module(bytes),
} = {}) {
  const cap = Math.max(1, maxEntries | 0);
  const mem = new Map();
  let hits = 0;
  let misses = 0;
  let bytesSaved = 0;
  let lastKey = null;
  let lastEntry = null;

  const idb = typeof globalThis !== "undefined" ? globalThis.indexedDB : undefined;
  const hasIdb = Boolean(idb && typeof idb.open === "function");
  let dbPromise = null;

  function openDb() {
    if (!hasIdb) return Promise.resolve(null);
    if (!dbPromise) {
      dbPromise = new Promise((resolve) => {
        try {
          const req = idb.open(dbName, 1);
          req.onupgradeneeded = () => {
            const db = req.result;
            if (!db.objectStoreNames.contains("modules")) {
              db.createObjectStore("modules", { keyPath: "hash" });
            }
          };
          req.onsuccess = () => resolve(req.result);
          req.onerror = () => resolve(null);
        } catch {
          resolve(null);
        }
      });
    }
    return dbPromise;
  }

  const ready = (async () => {
    const db = await openDb();
    if (!db) return;
    await new Promise((resolve) => {
      try {
        const tx = db.transaction("modules", "readonly");
        const store = tx.objectStore("modules");
        const req = store.getAll();
        req.onsuccess = () => {
          const rows = Array.isArray(req.result) ? req.result : [];
          for (const row of rows.slice(-cap)) {
            if (row?.hash && row?.bytes instanceof Uint8Array) {
              try {
                const mod = compileModule(row.bytes);
                mem.set(row.hash, {
                  module: mod,
                  bytes: row.bytes,
                  byteLength: row.bytes.byteLength,
                });
              } catch {
                // Skip invalid persisted entry.
              }
            }
          }
          resolve();
        };
        req.onerror = () => resolve();
      } catch {
        resolve();
      }
    });
  })();

  function touchLru(hash, entry) {
    if (mem.size === 1 && mem.get(hash) === entry) return;
    mem.delete(hash);
    mem.set(hash, entry);
  }

  function evictIfNeeded() {
    while (mem.size > cap) {
      const oldestKey = mem.keys().next().value;
      mem.delete(oldestKey);
      if (oldestKey === lastKey) {
        lastKey = null;
        lastEntry = null;
      }
    }
  }

  async function persistEntry(hash, bytes) {
    const db = await openDb();
    if (!db) return;
    await new Promise((resolve) => {
      try {
        const tx = db.transaction("modules", "readwrite");
        tx.objectStore("modules").put({ hash, bytes });
        tx.oncomplete = () => resolve();
        tx.onerror = () => resolve();
      } catch {
        resolve();
      }
    });
  }

  function getOrCompile(bytes, { takeOwnership = false, beforeCompile = null } = {}) {
    if (!(bytes instanceof Uint8Array)) {
      throw new TypeError("getOrCompile requires a Uint8Array");
    }
    const hash = hashWasmBytes(bytes);
    if (
      hash === lastKey &&
      lastEntry !== null &&
      (!lastEntry.bytes || bytesEqual(lastEntry.bytes, bytes))
    ) {
      hits++;
      bytesSaved += bytes.byteLength;
      return lastEntry.module;
    }
    const existing = mem.get(hash);
    if (existing && (!existing.bytes || bytesEqual(existing.bytes, bytes))) {
      touchLru(hash, existing);
      lastKey = hash;
      lastEntry = existing;
      hits++;
      bytesSaved += bytes.byteLength;
      return existing.module;
    }
    misses++;
    const owned = takeOwnership ? bytes : new Uint8Array(bytes);
    if (beforeCompile) {
      beforeCompile(owned);
    }
    const module = compileModule(owned);
    const entry = {
      module,
      bytes: owned,
      byteLength: owned.byteLength,
    };
    touchLru(hash, entry);
    lastKey = hash;
    lastEntry = entry;
    evictIfNeeded();
    if (hasIdb) {
      void persistEntry(hash, owned);
    }
    return module;
  }

  function get(hash) {
    if (hash === lastKey && lastEntry !== null) {
      return lastEntry.module;
    }
    const entry = mem.get(hash);
    if (!entry) return undefined;
    touchLru(hash, entry);
    lastKey = hash;
    lastEntry = entry;
    return entry.module;
  }

  function set(hash, module, bytes = null) {
    const entry = {
      module,
      bytes: bytes instanceof Uint8Array ? new Uint8Array(bytes) : null,
      byteLength: bytes instanceof Uint8Array ? bytes.byteLength : 0,
    };
    touchLru(hash, entry);
    lastKey = hash;
    lastEntry = entry;
    evictIfNeeded();
  }

  function clear() {
    mem.clear();
    lastKey = null;
    lastEntry = null;
    hits = 0;
    misses = 0;
    bytesSaved = 0;
  }

  function getStats() {
    return {
      hits,
      misses,
      entries: mem.size,
      bytesSaved,
      backend: hasIdb ? "indexeddb" : "memory",
    };
  }

  return {
    backend: hasIdb ? "indexeddb" : "memory",
    ready,
    getOrCompile,
    get,
    set,
    clear,
    getStats,
  };
}
