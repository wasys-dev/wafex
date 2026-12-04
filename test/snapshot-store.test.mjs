// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  decodeMemorySnapshot,
  encodeMemorySnapshot,
} from "../Source/Interface/Utils/SnapshotCodec.mjs";
import {
  createSnapshotStore,
  deleteSnapshot,
  getSnapshot,
  isSnapshotCompatible,
  listSnapshots,
  putSnapshot,
} from "../Source/Interface/Utils/SnapshotStore.mjs";

test("SnapshotStore falls back to memory backend and supports put/get/list/delete + compatibility checks", async () => {
  let clock = 10_000;
  const store = createSnapshotStore({ indexedDB: null, now: () => clock });
  await store.ready;
  assert.equal(store.backend, "memory");

  const snapBytes = new Uint8Array([1, 2, 3, 4, 5]);
  const stored = await putSnapshot(store, {
    diskId: "rootfs.img",
    uid: "uid-abc",
    writeGeneration: 0,
    totalBytes: 64 * 1024 * 1024,
    snapshotBytes: snapBytes,
  });
  assert.equal(stored.updatedAtMs, 10_000);
  // Mutating caller buffer must not mutate stored snapshot.
  snapBytes[0] = 99;

  const got = await getSnapshot(store, "rootfs.img");
  assert.ok(got);
  assert.equal(got.diskId, "rootfs.img");
  assert.equal(got.uid, "uid-abc");
  assert.equal(got.writeGeneration, 0);
  assert.equal(got.totalBytes, 64 * 1024 * 1024);
  assert.deepEqual(Array.from(got.snapshotBytes), [1, 2, 3, 4, 5]);

  assert.equal(isSnapshotCompatible(got, { uid: "uid-abc", writeGeneration: 0, totalBytes: 64 * 1024 * 1024 }), true);
  assert.equal(isSnapshotCompatible(got, { uid: "uid-other", writeGeneration: 0, totalBytes: 64 * 1024 * 1024 }), false);
  assert.equal(isSnapshotCompatible(got, { uid: "uid-abc", writeGeneration: 1, totalBytes: 64 * 1024 * 1024 }), false);
  assert.equal(isSnapshotCompatible(got, { uid: "uid-abc", writeGeneration: 0, totalBytes: 128 * 1024 * 1024 }), false);

  clock = 20_000;
  await putSnapshot(store, {
    diskId: "overlay.img",
    uid: "uid-xyz",
    writeGeneration: 3,
    totalBytes: 4096,
    snapshotBytes: new Uint8Array([9, 8]),
  });

  const all = await listSnapshots(store);
  assert.equal(all.length, 2);

  assert.equal(await deleteSnapshot(store, "rootfs.img"), true);
  assert.equal(await deleteSnapshot(store, "rootfs.img"), false);
  assert.equal(await getSnapshot(store, "rootfs.img"), null);

  await store.close();
  await assert.rejects(() => getSnapshot(store, "overlay.img"), /closed/);
});

test("SnapshotStore persists and reloads records through IndexedDB (fex-wasm-snapshots / snapshots)", async () => {
  const backing = new Map();
  let createdStoreName = null;
  let openedDbName = null;

  const mockIndexedDb = {
    open(name) {
      openedDbName = name;
      const req = {
        result: {
          objectStoreNames: { contains: (s) => s === createdStoreName },
          createObjectStore(s) {
            createdStoreName = s;
          },
          close() {},
          transaction(_storeName, _mode) {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  put(val) {
                    const r = { result: val.diskId, onsuccess: null, onerror: null };
                    backing.set(val.diskId, structuredClone(val));
                    queueMicrotask(() => {
                      r.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return r;
                  },
                  get(key) {
                    const r = { result: backing.get(key), onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      r.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return r;
                  },
                  getAll() {
                    const r = { result: Array.from(backing.values()), onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      r.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return r;
                  },
                  delete(key) {
                    const r = { result: undefined, onsuccess: null, onerror: null };
                    backing.delete(key);
                    queueMicrotask(() => {
                      r.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return r;
                  },
                };
              },
            };
            return tx;
          },
        },
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
        onblocked: null,
      };
      queueMicrotask(() => {
        if (!createdStoreName) req.onupgradeneeded?.();
        req.onsuccess?.();
      });
      return req;
    },
  };

  const s1 = createSnapshotStore({ indexedDB: mockIndexedDb });
  await s1.ready;
  assert.equal(s1.backend, "indexeddb");
  assert.equal(openedDbName, "fex-wasm-snapshots");
  assert.equal(createdStoreName, "snapshots");

  await putSnapshot(s1, {
    diskId: "disk-0",
    uid: "u0",
    writeGeneration: 2,
    totalBytes: 8192,
    snapshotBytes: new Uint8Array([0xaa, 0xbb]),
    updatedAtMs: 1234,
  });
  await s1.close();

  const s2 = createSnapshotStore({ indexedDB: mockIndexedDb });
  await s2.ready;
  const loaded = await getSnapshot(s2, "disk-0");
  assert.ok(loaded);
  assert.equal(loaded.uid, "u0");
  assert.equal(loaded.writeGeneration, 2);
  assert.deepEqual(Array.from(loaded.snapshotBytes), [0xaa, 0xbb]);
  assert.equal((await listSnapshots(s2)).length, 1);
  assert.equal(await deleteSnapshot(s2, "disk-0"), true);
  assert.equal((await listSnapshots(s2)).length, 0);
  await s2.close();
});

test("SnapshotStore evicts oldest updatedAtMs entries under maxSnapshots and maxTotalBytes in memory and IDB", async () => {
  // 1. In-memory maxSnapshots + maxTotalBytes eviction
  const memStore = createSnapshotStore({
    indexedDB: null,
    maxSnapshots: 2,
    maxTotalBytes: 10,
  });
  await memStore.ready;
  await putSnapshot(memStore, { diskId: "d1", uid: "u1", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array(4), updatedAtMs: 100 });
  await putSnapshot(memStore, { diskId: "d2", uid: "u2", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array(4), updatedAtMs: 50 }); // oldest
  // Adding d3 (4 bytes): total 12 > 10 and count 3 > 2 -> evicts d2 (oldest updatedAtMs=50).
  await putSnapshot(memStore, { diskId: "d3", uid: "u3", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array(4), updatedAtMs: 200 });
  assert.equal(await getSnapshot(memStore, "d2"), null);
  assert.ok(await getSnapshot(memStore, "d1"));
  assert.ok(await getSnapshot(memStore, "d3"));
  // Adding d4 (7 bytes): total 15 > 10 -> evicts d1 (oldest remaining updatedAtMs=100), leaving d3 (4) + d4 (7) = 11? Wait: also evicts d3 so total <= 10!
  await putSnapshot(memStore, { diskId: "d4", uid: "u4", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array(7), updatedAtMs: 300 });
  assert.equal(await getSnapshot(memStore, "d1"), null);
  assert.equal(await getSnapshot(memStore, "d3"), null);
  assert.ok(await getSnapshot(memStore, "d4"));
  await memStore.close();

  // 2. IndexedDB eviction
  const backing = new Map();
  let storeCreated = false;
  const mockIdb = {
    open() {
      const req = {
        result: {
          objectStoreNames: { contains: () => storeCreated },
          createObjectStore() { storeCreated = true; },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let pending = 0;
            const done = () => { if (--pending === 0) queueMicrotask(() => tx.oncomplete?.()); };
            tx.objectStore = () => ({
              put(val) {
                pending++;
                const r = { result: val.diskId, onsuccess: null, onerror: null };
                backing.set(val.diskId, structuredClone(val));
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              get(key) {
                pending++;
                const r = { result: backing.get(key), onsuccess: null, onerror: null };
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              getAll() {
                pending++;
                const r = { result: Array.from(backing.values()), onsuccess: null, onerror: null };
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              delete(key) {
                pending++;
                const r = { result: undefined, onsuccess: null, onerror: null };
                backing.delete(key);
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
            });
            return tx;
          },
        },
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
        onblocked: null,
      };
      queueMicrotask(() => {
        if (!storeCreated) req.onupgradeneeded?.();
        req.onsuccess?.();
      });
      return req;
    },
  };
  const idbStore = createSnapshotStore({ indexedDB: mockIdb, maxSnapshots: 2 });
  await idbStore.ready;
  await putSnapshot(idbStore, { diskId: "a", uid: "ua", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array([1]), updatedAtMs: 30 });
  await putSnapshot(idbStore, { diskId: "b", uid: "ub", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array([2]), updatedAtMs: 10 }); // oldest
  await putSnapshot(idbStore, { diskId: "c", uid: "uc", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array([3]), updatedAtMs: 20 });
  assert.equal(await getSnapshot(idbStore, "b"), null);
  assert.ok(await getSnapshot(idbStore, "a"));
  assert.ok(await getSnapshot(idbStore, "c"));
  await idbStore.close();
});

test("SnapshotStore + SnapshotCodec integration round-trip (encode -> put -> get -> compatible -> decode)", async () => {
  const guestMem = new Uint8Array(4096 * 16);
  guestMem[0] = 0x7f;
  guestMem[9 * 4096 + 42] = 0x99;

  const encoded = encodeMemorySnapshot(guestMem, {
    fingerprint: "fp-int-1",
    diskUid: "disk-uid-int",
    diskWriteGeneration: 4,
  });

  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;
  await putSnapshot(store, {
    diskId: "main.img",
    uid: "disk-uid-int",
    writeGeneration: 4,
    totalBytes: 128 * 1024 * 1024,
    snapshotBytes: encoded,
  });

  const record = await getSnapshot(store, "main.img");
  assert.ok(record);
  assert.equal(
    isSnapshotCompatible(record, { uid: "disk-uid-int", writeGeneration: 4, totalBytes: 128 * 1024 * 1024 }),
    true,
  );
  assert.equal(
    isSnapshotCompatible(record, { uid: "disk-uid-int", writeGeneration: 5, totalBytes: 128 * 1024 * 1024 }),
    false,
  );

  const decoded = decodeMemorySnapshot(record.snapshotBytes, {
    expectedFingerprint: "fp-int-1",
    expectedDiskUid: "disk-uid-int",
    expectedDiskWriteGeneration: 4,
  });
  assert.deepEqual(decoded.pages, [0, 9]);
  assert.equal(decoded.memory[0], 0x7f);
  assert.equal(decoded.memory[9 * 4096 + 42], 0x99);
  assert.equal(Buffer.compare(Buffer.from(decoded.memory), Buffer.from(guestMem)), 0);
  await store.close();
});

test("SnapshotStore coalesces put+evict and deleteSnapshot into single IndexedDB transactions", async () => {
  const backing = new Map();
  let storeCreated = false;
  let txCount = 0;
  const mockIdb = {
    open() {
      const req = {
        result: {
          objectStoreNames: { contains: () => storeCreated },
          createObjectStore() { storeCreated = true; },
          close() {},
          transaction() {
            txCount += 1;
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let pending = 0;
            const done = () => { if (--pending === 0) queueMicrotask(() => tx.oncomplete?.()); };
            tx.objectStore = () => ({
              put(val) {
                pending++;
                const r = { result: val.diskId, onsuccess: null, onerror: null };
                backing.set(val.diskId, structuredClone(val));
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              get(key) {
                pending++;
                const r = { result: backing.get(key), onsuccess: null, onerror: null };
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              getAll() {
                pending++;
                const r = { result: Array.from(backing.values()), onsuccess: null, onerror: null };
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
              delete(key) {
                pending++;
                const r = { result: undefined, onsuccess: null, onerror: null };
                backing.delete(key);
                queueMicrotask(() => { r.onsuccess?.(); done(); });
                return r;
              },
            });
            return tx;
          },
        },
        onupgradeneeded: null,
        onsuccess: null,
        onerror: null,
        onblocked: null,
      };
      queueMicrotask(() => {
        if (!storeCreated) req.onupgradeneeded?.();
        req.onsuccess?.();
      });
      return req;
    },
  };

  const store = createSnapshotStore({ indexedDB: mockIdb, maxSnapshots: 1 });
  await store.ready;

  // Put 1 (single tx)
  await putSnapshot(store, { diskId: "d1", uid: "u1", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array([1]).buffer, updatedAtMs: 10 });
  assert.equal(txCount, 1);

  // Put 2 with eviction of d1 (single tx, not 3)
  await putSnapshot(store, { diskId: "d2", uid: "u2", writeGeneration: 0, totalBytes: 4096, snapshotBytes: new Uint8Array([2]), updatedAtMs: 20 });
  assert.equal(txCount, 2);
  assert.equal(backing.has("d1"), false);
  assert.equal(backing.has("d2"), true);

  // deleteSnapshot hit + miss (1 tx each, not 2)
  assert.equal(await deleteSnapshot(store, "d2"), true);
  assert.equal(txCount, 3);
  assert.equal(await deleteSnapshot(store, "missing"), false);
  assert.equal(txCount, 4);

  await store.close();
});

test("SnapshotStore putSnapshot(takeOwnership: true) reuses exact standalone Uint8Array without copying", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const owned = new Uint8Array([1, 2, 3, 4]);
  const recOwned = await putSnapshot(store, {
    diskId: "owned",
    uid: "u1",
    writeGeneration: 1,
    totalBytes: 4096,
    snapshotBytes: owned,
    takeOwnership: true,
  });
  assert.equal(recOwned.snapshotBytes, owned);

  // Sliced view still copies so backing buffer isn't retained oversized
  const backing = new Uint8Array(16);
  const sliced = backing.subarray(4, 8);
  const recSliced = await putSnapshot(store, {
    diskId: "sliced",
    uid: "u2",
    writeGeneration: 1,
    totalBytes: 4096,
    snapshotBytes: sliced,
    takeOwnership: true,
  });
  assert.notEqual(recSliced.snapshotBytes, sliced);
  assert.equal(recSliced.snapshotBytes.byteLength, 4);

  await store.close();
});

test("SnapshotStore normalizes SharedArrayBuffer input and enforces maxTotalBytes eviction across rounds", async () => {
  let clock = 100;
  const store = createSnapshotStore({
    indexedDB: null,
    maxSnapshots: 4,
    maxTotalBytes: 100,
    now: () => ++clock,
  });
  await store.ready;

  const sab = new SharedArrayBuffer(60);
  new Uint8Array(sab).fill(0x5a);
  const r1 = await putSnapshot(store, {
    diskId: "d1",
    uid: "u1",
    writeGeneration: 1,
    totalBytes: 4096,
    snapshotBytes: sab,
  });
  assert.equal(r1.snapshotBytes.byteLength, 60);
  assert.equal(r1.snapshotBytes[0], 0x5a);
  assert.equal(r1.snapshotBytes.buffer instanceof ArrayBuffer, true);

  // Second 60-byte snapshot exceeds maxTotalBytes=100, so oldest ("d1") is evicted
  await putSnapshot(store, {
    diskId: "d2",
    uid: "u2",
    writeGeneration: 2,
    totalBytes: 4096,
    snapshotBytes: new Uint8Array(60).fill(0x7b),
  });
  assert.equal(await getSnapshot(store, "d1"), null);
  const list = await listSnapshots(store);
  assert.deepEqual(list.map((r) => r.diskId), ["d2"]);

  await store.close();
});

test("SnapshotStore deserializeRecord filters corrupt rows on getSnapshot and listSnapshots", async () => {
  const corruptRows = new Map([
    ["bad-uid", { diskId: "bad-uid", uid: "", writeGeneration: 1, totalBytes: 4096, snapshotBytes: new Uint8Array(4) }],
    ["bad-gen", { diskId: "bad-gen", uid: "u1", writeGeneration: -1, totalBytes: 4096, snapshotBytes: new Uint8Array(4) }],
    ["good", { diskId: "good", uid: "u1", writeGeneration: 2, totalBytes: 4096, snapshotBytes: new Uint8Array([1, 2]) }],
  ]);
  const mockIdb = {
    open() {
      const req = {};
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          transaction: () => {
            const tx = {};
            const storeObj = {
              get: (k) => {
                const r = {};
                queueMicrotask(() => {
                  r.result = corruptRows.get(k);
                  r.onsuccess?.();
                  tx.oncomplete?.();
                });
                return r;
              },
              getAll: () => {
                const r = {};
                queueMicrotask(() => {
                  r.result = Array.from(corruptRows.values());
                  r.onsuccess?.();
                  tx.oncomplete?.();
                });
                return r;
              },
            };
            tx.objectStore = () => storeObj;
            return tx;
          },
          close: () => {},
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  const store = createSnapshotStore({ indexedDB: mockIdb });
  assert.equal(await getSnapshot(store, "bad-uid"), null);
  assert.equal(await getSnapshot(store, "bad-gen"), null);
  const good = await getSnapshot(store, "good");
  assert.equal(good?.diskId, "good");
  const all = await listSnapshots(store);
  assert.deepEqual(all.map((r) => r.diskId), ["good"]);
  await store.close();
});
