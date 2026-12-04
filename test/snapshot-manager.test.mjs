// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  getSnapshotSummary,
  invalidateMemorySnapshot,
  restoreMemorySnapshot,
  saveMemorySnapshot,
} from "../Source/Interface/Utils/SnapshotManager.mjs";
import { createSnapshotStore, putSnapshot } from "../Source/Interface/Utils/SnapshotStore.mjs";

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

test("SnapshotManager validates diskId/memoryView and reports fingerprint-mismatch and corrupt snapshotBytes cleanly", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const diskState = { uid: "uid-val", writeGeneration: 1, capacity: 4096 * 4 };
  const mem = new Uint8Array(4096 * 2);
  mem[0] = 0x77;

  await assert.rejects(
    () => saveMemorySnapshot({ store, diskId: "", blockDeviceState: diskState, memoryView: mem }),
    TypeError,
  );
  await assert.rejects(
    () => saveMemorySnapshot({ store, diskId: "d", blockDeviceState: diskState, memoryView: null }),
    TypeError,
  );
  await assert.rejects(
    () => restoreMemorySnapshot({ store, diskId: "", blockDeviceState: diskState, memoryView: mem }),
    TypeError,
  );
  await assert.rejects(
    () => restoreMemorySnapshot({ store, diskId: "d", blockDeviceState: diskState, memoryView: "bad" }),
    TypeError,
  );
  await assert.rejects(() => getSnapshotSummary({ store, diskId: "" }), TypeError);
  await assert.rejects(() => invalidateMemorySnapshot({ store, diskId: "" }), TypeError);

  await saveMemorySnapshot({
    store,
    diskId: "fp.img",
    blockDeviceState: diskState,
    memoryView: mem,
    extraMeta: { fingerprint: "expected-fp" },
  });
  const dst = new Uint8Array(4096 * 2);
  const fpRes = await restoreMemorySnapshot({
    store,
    diskId: "fp.img",
    blockDeviceState: diskState,
    memoryView: dst,
    expectedFingerprint: "wrong-fp",
  });
  assert.equal(fpRes.restored, false);
  assert.equal(fpRes.reason, "fingerprint-mismatch");

  // Empty/corrupt snapshotBytes in store returns decode-error without throwing
  await putSnapshot(store, {
    diskId: "corrupt.img",
    uid: diskState.uid,
    writeGeneration: diskState.writeGeneration,
    totalBytes: diskState.capacity,
    snapshotBytes: new Uint8Array(0),
  });
  const corruptRes = await restoreMemorySnapshot({
    store,
    diskId: "corrupt.img",
    blockDeviceState: diskState,
    memoryView: dst,
  });
  assert.equal(corruptRes.restored, false);
  assert.equal(corruptRes.reason, "decode-error");

  await store.close();
});

test("SnapshotManager saveMemorySnapshot avoids redundant Uint8Array copy via takeOwnership", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  let passedTakeOwnership = false;
  let capturedBytes = null;
  const wrappedStore = {
    ...store,
    putSnapshot: async (rec) => {
      passedTakeOwnership = rec.takeOwnership === true;
      capturedBytes = rec.snapshotBytes;
      return store.putSnapshot(rec);
    },
    getSnapshot: (id) => store.getSnapshot(id),
  };

  const mem = new Uint8Array(4096 * 2);
  mem[0] = 0x33;
  await saveMemorySnapshot({
    store: wrappedStore,
    diskId: "zero-copy.img",
    blockDeviceState: { uid: "u-zc", writeGeneration: 1, capacity: 4096 * 2 },
    memoryView: mem,
  });
  assert.equal(passedTakeOwnership, true);
  const stored = await store.getSnapshot("zero-copy.img");
  assert.equal(stored.snapshotBytes, capturedBytes);

  await store.close();
});

test("SnapshotManager validates blockDeviceState upfront, preserves memoryView on failed restore, and rejects after store.close()", async () => {
  const store = createSnapshotStore({ indexedDB: null });
  await store.ready;

  const mem = new Uint8Array(4096);
  mem.fill(0xaa);

  await assert.rejects(
    () =>
      saveMemorySnapshot({
        store,
        diskId: "bad.img",
        blockDeviceState: { uid: "", writeGeneration: 0, capacity: 4096 },
        memoryView: mem,
      }),
    RangeError,
  );
  await assert.rejects(
    () =>
      saveMemorySnapshot({
        store,
        diskId: "bad.img",
        blockDeviceState: { uid: "u1", writeGeneration: -1, capacity: 4096 },
        memoryView: mem,
      }),
    RangeError,
  );

  // Save a valid snapshot, then verify failed restores leave target memoryView untouched.
  await saveMemorySnapshot({
    store,
    diskId: "guard.img",
    blockDeviceState: { uid: "u-guard", writeGeneration: 3, capacity: 4096 },
    memoryView: mem,
    extraMeta: { fingerprint: "fp-guard" },
  });

  const target = new Uint8Array(4096);
  target.fill(0x55);
  for (const [label, state, fp] of [
    ["not-found", { uid: "u-guard", writeGeneration: 3, capacity: 4096 }, "fp-guard"],
    ["uid-mismatch", { uid: "other", writeGeneration: 3, capacity: 4096 }, "fp-guard"],
    ["write-generation-mismatch", { uid: "u-guard", writeGeneration: 4, capacity: 4096 }, "fp-guard"],
    ["total-bytes-mismatch", { uid: "u-guard", writeGeneration: 3, capacity: 8192 }, "fp-guard"],
    ["fingerprint-mismatch", { uid: "u-guard", writeGeneration: 3, capacity: 4096 }, "wrong-fp"],
  ]) {
    const res = await restoreMemorySnapshot({
      store,
      diskId: label === "not-found" ? "missing.img" : "guard.img",
      blockDeviceState: state,
      memoryView: target,
      expectedFingerprint: fp,
    });
    assert.equal(res.restored, false);
    assert.equal(res.reason, label);
    assert.equal(target[0], 0x55);
    assert.equal(target[4095], 0x55);
  }

  await store.close();
  await assert.rejects(() => getSnapshotSummary({ store, diskId: "guard.img" }), /closed/);
  await assert.rejects(() => invalidateMemorySnapshot({ store, diskId: "guard.img" }), /closed/);
  await assert.rejects(
    () =>
      restoreMemorySnapshot({
        store,
        diskId: "guard.img",
        blockDeviceState: { uid: "u-guard", writeGeneration: 3, capacity: 4096 },
        memoryView: target,
      }),
    /closed/,
  );
});
