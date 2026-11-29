// SPDX-License-Identifier: MIT

const FNV_OFFSET_64 = 0xcbf29ce484222325n;
const FNV_PRIME_64 = 0x100000001b3n;
const MASK_64 = 0xffffffffffffffffn;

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
  let h = FNV_OFFSET_64;
  for (let i = 0; i < bytes.byteLength; i++) {
    h ^= BigInt(bytes[i]);
    h = (h * FNV_PRIME_64) & MASK_64;
  }
  return `${h.toString(16).padStart(16, "0")}-${bytes.byteLength}`;
}

function bytesEqual(a, b) {
  if (!a || !b || a.byteLength !== b.byteLength) return false;
  for (let i = 0; i < a.byteLength; i++) {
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
    mem.delete(hash);
    mem.set(hash, entry);
  }

  function evictIfNeeded() {
    while (mem.size > cap) {
      const oldestKey = mem.keys().next().value;
      mem.delete(oldestKey);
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

  function getOrCompile(bytes) {
    if (!(bytes instanceof Uint8Array)) {
      throw new TypeError("getOrCompile requires a Uint8Array");
    }
    const hash = hashWasmBytes(bytes);
    const existing = mem.get(hash);
    if (existing && (!existing.bytes || bytesEqual(existing.bytes, bytes))) {
      touchLru(hash, existing);
      hits++;
      bytesSaved += bytes.byteLength;
      return existing.module;
    }
    misses++;
    const owned = new Uint8Array(bytes);
    const module = compileModule(owned);
    const entry = {
      module,
      bytes: owned,
      byteLength: owned.byteLength,
    };
    touchLru(hash, entry);
    evictIfNeeded();
    if (hasIdb) {
      void persistEntry(hash, owned);
    }
    return module;
  }

  function get(hash) {
    const entry = mem.get(hash);
    if (!entry) return undefined;
    touchLru(hash, entry);
    return entry.module;
  }

  function set(hash, module, bytes = null) {
    const entry = {
      module,
      bytes: bytes instanceof Uint8Array ? new Uint8Array(bytes) : null,
      byteLength: bytes instanceof Uint8Array ? bytes.byteLength : 0,
    };
    touchLru(hash, entry);
    evictIfNeeded();
  }

  function clear() {
    mem.clear();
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
