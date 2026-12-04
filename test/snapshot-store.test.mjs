// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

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
