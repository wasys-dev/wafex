// SPDX-License-Identifier: MIT
// Adapted in part from MIT pithings/unkernel (js/core/snapshot.ts,
// Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>); see THIRD_PARTY_NOTICES.md.

const DEFAULT_DB_NAME = "fex-wasm-snapshots";
const DEFAULT_STORE_NAME = "snapshots";

function normalizeSnapshotBytes(bytes) {
  if (bytes instanceof Uint8Array) {
    return new Uint8Array(bytes);
  }
  if (ArrayBuffer.isView(bytes)) {
    return new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength).slice();
  }
  if (bytes instanceof ArrayBuffer || (typeof SharedArrayBuffer === "function" && bytes instanceof SharedArrayBuffer)) {
    return new Uint8Array(bytes).slice();
  }
  throw new TypeError("SnapshotStore snapshotBytes must be a Uint8Array, ArrayBuffer, or TypedArray");
}

function normalizeRecord(raw, now) {
  if (!raw || typeof raw !== "object") {
    throw new TypeError("SnapshotStore record must be an object");
  }
  const diskId = typeof raw.diskId === "string" ? raw.diskId : "";
  const uid = typeof raw.uid === "string" ? raw.uid : "";
  if (!diskId) throw new RangeError("SnapshotStore record requires a non-empty diskId");
  if (!uid) throw new RangeError("SnapshotStore record requires a non-empty uid");
  if (!Number.isSafeInteger(raw.writeGeneration) || raw.writeGeneration < 0) {
    throw new RangeError("SnapshotStore writeGeneration must be a non-negative safe integer");
  }
  if (!Number.isSafeInteger(raw.totalBytes) || raw.totalBytes < 0) {
    throw new RangeError("SnapshotStore totalBytes must be a non-negative safe integer");
  }
  const snapshotBytes = normalizeSnapshotBytes(raw.snapshotBytes);
  const updatedAtMs =
    typeof raw.updatedAtMs === "number" && Number.isFinite(raw.updatedAtMs)
      ? raw.updatedAtMs
      : now();
  return {
    diskId,
    uid,
    writeGeneration: raw.writeGeneration,
    totalBytes: raw.totalBytes,
    snapshotBytes,
    updatedAtMs,
  };
}

function deserializeRecord(raw) {
  if (!raw || typeof raw !== "object") return null;
  const snapshotBytes =
    raw.snapshotBytes instanceof Uint8Array
      ? raw.snapshotBytes
      : raw.snapshotBytes instanceof ArrayBuffer
        ? new Uint8Array(raw.snapshotBytes)
        : ArrayBuffer.isView(raw.snapshotBytes)
          ? new Uint8Array(raw.snapshotBytes.buffer, raw.snapshotBytes.byteOffset, raw.snapshotBytes.byteLength)
          : new Uint8Array(0);
  return {
    diskId: raw.diskId,
    uid: raw.uid,
    writeGeneration: raw.writeGeneration,
    totalBytes: raw.totalBytes,
    snapshotBytes,
    updatedAtMs: raw.updatedAtMs,
  };
}

/**
 * Check whether a stored snapshot record matches the current disk identity,
 * monotonic writeGeneration, and logical byte capacity.
 */
export function isSnapshotCompatible(record, expected) {
  if (!record || typeof record !== "object" || !expected || typeof expected !== "object") {
    return false;
  }
  if (typeof record.uid !== "string" || !record.uid) return false;
  if (record.uid !== expected.uid) return false;
  if (record.writeGeneration !== expected.writeGeneration) return false;
  if (record.totalBytes !== expected.totalBytes) return false;
  return true;
}

/**
 * Create a persistent snapshot store backed by IndexedDB (`fex-wasm-snapshots` /
 * `snapshots`) with automatic in-memory fallback when IndexedDB is unavailable.
 */
export function createSnapshotStore({
  dbName = DEFAULT_DB_NAME,
  storeName = DEFAULT_STORE_NAME,
  maxSnapshots = Infinity,
  maxTotalBytes = Infinity,
  indexedDB: idbOverride = undefined,
  now = () => Date.now(),
} = {}) {
  const capSnapshots =
    Number.isFinite(maxSnapshots) && maxSnapshots >= 1 ? Math.floor(maxSnapshots) : Infinity;
  const capTotalBytes =
    Number.isFinite(maxTotalBytes) && maxTotalBytes >= 1 ? Math.floor(maxTotalBytes) : Infinity;
  const idb = idbOverride !== undefined ? idbOverride : (typeof globalThis !== "undefined" ? globalThis.indexedDB : undefined);
  const hasIdb = Boolean(idb && typeof idb.open === "function");
  const mem = new Map();
  let db = null;
  let closed = false;
  let backend = hasIdb ? "indexeddb" : "memory";

  const ready = (async () => {
    if (!hasIdb) return;
    await new Promise((resolve) => {
      try {
        const req = idb.open(dbName, 1);
        req.onupgradeneeded = () => {
          const opened = req.result;
          if (!opened.objectStoreNames.contains(storeName)) {
            opened.createObjectStore(storeName, { keyPath: "diskId" });
          }
        };
        req.onsuccess = () => {
          db = req.result;
          if (closed) {
            try {
              db.close?.();
            } catch {
              // ignore
            }
            db = null;
          }
          resolve();
        };
        req.onerror = () => {
          backend = "memory";
          resolve();
        };
        req.onblocked = () => {
          backend = "memory";
          resolve();
        };
      } catch {
        backend = "memory";
        resolve();
      }
    });
  })();

  function ensureOpen() {
    if (closed) {
      throw new Error("SnapshotStore is closed");
    }
  }

  function runIdbTx(mode, fn) {
    return new Promise((resolve, reject) => {
      try {
        const tx = db.transaction(storeName, mode);
        const store = tx.objectStore(storeName);
        let result;
        const req = fn(store);
        if (req && typeof req === "object") {
          req.onsuccess = () => {
            result = req.result;
          };
          req.onerror = () => reject(req.error ?? new Error("IndexedDB request failed"));
        }
        tx.oncomplete = () => resolve(result);
        tx.onerror = () => reject(tx.error ?? new Error("IndexedDB transaction failed"));
        tx.onabort = () => reject(tx.error ?? new Error("IndexedDB transaction aborted"));
      } catch (err) {
        reject(err);
      }
    });
  }

  async function evictOldestIfNeeded(keepDiskId) {
    if (!Number.isFinite(capSnapshots) && !Number.isFinite(capTotalBytes)) return;
    const rows = db
      ? ((await runIdbTx("readonly", (store) => store.getAll())) ?? [])
      : Array.from(mem.values());
    if (!Array.isArray(rows) || rows.length === 0) return;

    let totalCount = rows.length;
    let totalBytes = 0;
    const evictable = [];
    for (let i = 0; i < rows.length; i++) {
      const r = rows[i];
      if (!r || typeof r !== "object") continue;
      const bytesLen = r.snapshotBytes?.byteLength ?? 0;
      totalBytes += bytesLen;
      if (r.diskId !== keepDiskId) {
        evictable.push({ diskId: r.diskId, updatedAtMs: r.updatedAtMs ?? 0, bytesLen });
      }
    }
    if (totalCount <= capSnapshots && totalBytes <= capTotalBytes) return;

    evictable.sort((a, b) => a.updatedAtMs - b.updatedAtMs);
    const toDelete = [];
    for (let i = 0; i < evictable.length; i++) {
      if (totalCount <= capSnapshots && totalBytes <= capTotalBytes) break;
      const victim = evictable[i];
      toDelete.push(victim.diskId);
      totalCount -= 1;
      totalBytes -= victim.bytesLen;
    }
    if (toDelete.length === 0) return;

    if (db) {
      await runIdbTx("readwrite", (store) => {
        let lastReq;
        for (let i = 0; i < toDelete.length; i++) {
          lastReq = store.delete(toDelete[i]);
        }
        return lastReq;
      });
    } else {
      for (let i = 0; i < toDelete.length; i++) {
        mem.delete(toDelete[i]);
      }
    }
  }

  async function put(rawRecord) {
    ensureOpen();
    await ready;
    ensureOpen();
    const record = normalizeRecord(rawRecord, now);
    if (db) {
      await runIdbTx("readwrite", (store) => store.put(record));
    } else {
      mem.set(record.diskId, record);
    }
    await evictOldestIfNeeded(record.diskId);
    return record;
  }

  async function get(diskId) {
    ensureOpen();
    await ready;
    ensureOpen();
    if (typeof diskId !== "string" || !diskId) return null;
    if (db) {
      const raw = await runIdbTx("readonly", (store) => store.get(diskId));
      return deserializeRecord(raw);
    }
    const existing = mem.get(diskId);
    return existing ? deserializeRecord(existing) : null;
  }

  async function remove(diskId) {
    ensureOpen();
    await ready;
    ensureOpen();
    if (typeof diskId !== "string" || !diskId) return false;
    if (db) {
      const existing = await runIdbTx("readonly", (store) => store.get(diskId));
      if (!existing) return false;
      await runIdbTx("readwrite", (store) => store.delete(diskId));
      return true;
    }
    return mem.delete(diskId);
  }

  async function list() {
    ensureOpen();
    await ready;
    ensureOpen();
    if (db) {
      const rows = await runIdbTx("readonly", (store) => store.getAll());
      return Array.isArray(rows) ? rows.map(deserializeRecord).filter(Boolean) : [];
    }
    return Array.from(mem.values(), deserializeRecord);
  }

  async function close() {
    if (closed) return;
    closed = true;
    await ready;
    if (db) {
      try {
        db.close?.();
      } catch {
        // ignore
      }
      db = null;
    }
    mem.clear();
  }

  return {
    get backend() {
      return backend;
    },
    ready,
    putSnapshot: put,
    getSnapshot: get,
    deleteSnapshot: remove,
    listSnapshots: list,
    close,
    isSnapshotCompatible,
  };
}

export function putSnapshot(store, record) {
  return store.putSnapshot(record);
}

export function getSnapshot(store, diskId) {
  return store.getSnapshot(diskId);
}

export function deleteSnapshot(store, diskId) {
  return store.deleteSnapshot(diskId);
}

export function listSnapshots(store) {
  return store.listSnapshots();
}
