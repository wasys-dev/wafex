// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  getSnapshotSummary,
  invalidateMemorySnapshot,
  restoreMemorySnapshot,
  saveMemorySnapshot,
} from "../Source/Interface/Utils/SnapshotManager.mjs";
import { createSnapshotStore } from "../Source/Interface/Utils/SnapshotStore.mjs";

test("SnapshotManager saveMemorySnapshot and restoreMemorySnapshot hit restores guest memory", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const memSize = 4096 * 8;
  const srcMem = new Uint8Array(memSize);
  srcMem[0] = 0x12;
  srcMem[5 * 4096 + 99] = 0x34;

  const diskState = { uid: "disk-uid-1", writeGeneration: 2, capacity: memSize * 4 };
  const saved = await saveMemorySnapshot({
    store,
    diskId: "rootfs.img",
    blockDeviceState: diskState,
    memoryView: srcMem,
    extraMeta: { fingerprint: "fp-w200" },
  });
  assert.equal(saved.saved, true);
  assert.equal(saved.writeGeneration, 2);

  const dstMem = new Uint8Array(memSize).fill(0xff);
  const res = await restoreMemorySnapshot({
    store,
    diskId: "rootfs.img",
    blockDeviceState: diskState,
    memoryView: dstMem,
    expectedFingerprint: "fp-w200",
  });
  assert.equal(res.restored, true);
  assert.equal(res.stats.nonZeroPages, 2);
  assert.equal(res.stats.memoryBytes, memSize);
  assert.equal(dstMem[0], 0x12);
  assert.equal(dstMem[4096], 0);
  assert.equal(dstMem[5 * 4096 + 99], 0x34);

  await store.close();
});

test("SnapshotManager restoreMemorySnapshot misses on missing record, writeGeneration, uid, and totalBytes mismatches", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const memSize = 4096 * 4;
  const srcMem = new Uint8Array(memSize);
  srcMem[4096] = 0xaa;
  const diskState = { uid: "uid-a", writeGeneration: 1, capacity: 1024 * 1024 };

  // 1. Not found
  const dstMem = new Uint8Array(memSize);
  assert.deepEqual(
    await restoreMemorySnapshot({ store, diskId: "missing.img", blockDeviceState: diskState, memoryView: dstMem }),
    { restored: false, reason: "not-found" },
  );

  await saveMemorySnapshot({
    store,
    diskId: "disk.img",
    blockDeviceState: diskState,
    memoryView: srcMem,
  });

  // 2. writeGeneration mismatch
  assert.deepEqual(
    await restoreMemorySnapshot({
      store,
      diskId: "disk.img",
      blockDeviceState: { ...diskState, writeGeneration: 2 },
      memoryView: dstMem,
    }),
    { restored: false, reason: "write-generation-mismatch" },
  );

  // 3. uid mismatch
  assert.deepEqual(
    await restoreMemorySnapshot({
      store,
      diskId: "disk.img",
      blockDeviceState: { ...diskState, uid: "uid-b" },
      memoryView: dstMem,
    }),
    { restored: false, reason: "uid-mismatch" },
  );

  // 4. totalBytes mismatch
  assert.deepEqual(
    await restoreMemorySnapshot({
      store,
      diskId: "disk.img",
      blockDeviceState: { ...diskState, capacity: 2 * 1024 * 1024 },
      memoryView: dstMem,
    }),
    { restored: false, reason: "total-bytes-mismatch" },
  );

  await store.close();
});

test("SnapshotManager getSnapshotSummary and invalidateMemorySnapshot inspect and remove snapshots", async () => {
  const store = createSnapshotStore({ indexedDB: null, now: () => 42_000 });
  await store.ready;

  assert.equal(await getSnapshotSummary({ store, diskId: "rootfs.img" }), null);
  assert.equal(await invalidateMemorySnapshot({ store, diskId: "rootfs.img" }), false);

  const mem = new Uint8Array(4096 * 2);
  mem[10] = 0x55;
  const saved = await saveMemorySnapshot({
    store,
    diskId: "rootfs.img",
    blockDeviceState: { uid: "uid-sum", writeGeneration: 5, capacity: 1024 * 1024 },
    memoryView: mem,
  });

  const summary = await getSnapshotSummary({ store, diskId: "rootfs.img" });
  assert.deepEqual(summary, {
    diskId: "rootfs.img",
    uid: "uid-sum",
    writeGeneration: 5,
    totalBytes: 1024 * 1024,
    snapshotByteLength: saved.snapshotBytes,
    updatedAtMs: 42_000,
  });

  assert.equal(await invalidateMemorySnapshot({ store, diskId: "rootfs.img" }), true);
  assert.equal(await getSnapshotSummary({ store, diskId: "rootfs.img" }), null);
  assert.equal(await invalidateMemorySnapshot({ store, diskId: "rootfs.img" }), false);

  await store.close();
});

test("SnapshotManager saveMemorySnapshot(compress: true) and restoreMemorySnapshot round-trip compressed snapshots", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const memSize = 4096 * 8;
  const srcMem = new Uint8Array(memSize);
  srcMem.fill(0x5a, 0, 4096 * 2);
  srcMem.fill(0xa5, 4096 * 5, 4096 * 7);

  const diskState = { uid: "uid-comp", writeGeneration: 1, capacity: 1024 * 1024 };
  const rawSaved = await saveMemorySnapshot({
    store,
    diskId: "raw.img",
    blockDeviceState: diskState,
    memoryView: srcMem,
  });
  const compSaved = await saveMemorySnapshot({
    store,
    diskId: "comp.img",
    blockDeviceState: diskState,
    memoryView: srcMem,
    extraMeta: { compress: true, fingerprint: "fp-comp" },
  });
  assert.ok(compSaved.snapshotBytes < rawSaved.snapshotBytes / 2);

  const dstMem = new Uint8Array(memSize).fill(0xff);
  const res = await restoreMemorySnapshot({
    store,
    diskId: "comp.img",
    blockDeviceState: diskState,
    memoryView: dstMem,
    expectedFingerprint: "fp-comp",
  });
  assert.equal(res.restored, true);
  assert.equal(res.stats.nonZeroPages, 4);
  assert.equal(Buffer.compare(Buffer.from(dstMem), Buffer.from(srcMem)), 0);

  await store.close();
});
