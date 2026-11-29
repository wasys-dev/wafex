// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { createOpfsBlockDevice } from "../runtime/private-display/OpfsBlockDevice.js";

function createMockOpfsRoot({ supportSyncAccessHandle = false } = {}) {
  const files = new Map();

  function getOrCreateEntry(name) {
    if (!files.has(name)) {
      files.set(name, new Uint8Array(0));
    }
    return files.get(name);
  }

  return {
    files,
    async getFileHandle(name, { create = false } = {}) {
      if (!files.has(name) && !create) {
        throw new Error(`NotFoundError: ${name}`);
      }
      getOrCreateEntry(name);

      const handle = {
        async getFile() {
          const data = files.get(name) ?? new Uint8Array(0);
          return {
            size: data.byteLength,
            async arrayBuffer() {
              return data.slice().buffer;
            },
          };
        },
        async createWritable({ keepExistingData = false } = {}) {
          let working = keepExistingData ? (files.get(name) ?? new Uint8Array(0)).slice() : new Uint8Array(0);
          let closed = false;
          return {
            async write(chunk) {
              assert.equal(closed, false);
              if (chunk instanceof Uint8Array) {
                working = chunk.slice();
                return;
              }
              if (chunk && chunk.type === "write") {
                const end = chunk.position + chunk.data.byteLength;
                if (end > working.byteLength) {
                  const grown = new Uint8Array(end);
                  grown.set(working, 0);
                  working = grown;
                }
                working.set(chunk.data, chunk.position);
                return;
              }
              throw new TypeError("unsupported mock write chunk");
            },
            async close() {
              if (!closed) {
                closed = true;
                files.set(name, working.slice());
              }
            },
          };
        },
      };

      if (supportSyncAccessHandle) {
        handle.createSyncAccessHandle = async () => {
          let closed = false;
          return {
            getSize() {
              assert.equal(closed, false);
              return (files.get(name) ?? new Uint8Array(0)).byteLength;
            },
            truncate(newSize) {
              assert.equal(closed, false);
              const prev = files.get(name) ?? new Uint8Array(0);
              const next = new Uint8Array(newSize);
              next.set(prev.subarray(0, Math.min(prev.byteLength, newSize)), 0);
              files.set(name, next);
            },
            read(buffer, { at = 0 } = {}) {
              assert.equal(closed, false);
              const cur = files.get(name) ?? new Uint8Array(0);
              const slice = cur.subarray(at, at + buffer.byteLength);
              buffer.set(slice, 0);
              return slice.byteLength;
            },
            write(buffer, { at = 0 } = {}) {
              assert.equal(closed, false);
              const cur = files.get(name) ?? new Uint8Array(0);
              const end = at + buffer.byteLength;
              let next = cur;
              if (end > cur.byteLength) {
                next = new Uint8Array(end);
                next.set(cur, 0);
                files.set(name, next);
              }
              next.set(buffer, at);
              return buffer.byteLength;
            },
            flush() {
              assert.equal(closed, false);
            },
            close() {
              closed = true;
            },
          };
        };
      }

      return handle;
    },
  };
}

test("OpfsBlockDevice seeds on first boot, persists dirty writes across reopen, and preserves non-empty data", async () => {
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: false });
  const capacity = 4096;
  const seedA = new Uint8Array(capacity);
  seedA.fill(0x11, 0, 512);
  seedA.fill(0x22, 512, 1024);

  const dev1 = await createOpfsBlockDevice({
    name: "disk.img",
    capacity,
    initialImage: seedA,
    storageRoot,
  });
  assert.equal(dev1.capacity, capacity);
  assert.equal(dev1.getStats().backend, "writable-stream");
  assert.equal(dev1.getStats().seededFromInitial, true);

  const readBuf = new Uint8Array(512);
  assert.equal(dev1.read(0, readBuf), 512);
  assert.equal(readBuf[0], 0x11);
  assert.equal(dev1.read(512, readBuf), 512);
  assert.equal(readBuf[0], 0x22);

  // Write sectors 1 and 3, check dirty tracking, then flush.
  const patch1 = new Uint8Array(512).fill(0xaa);
  const patch3 = new Uint8Array(512).fill(0xbb);
  assert.equal(dev1.write(512, patch1), 512);
  assert.equal(dev1.write(1536, patch3), 512);
  assert.equal(dev1.getStats().dirtySectorCount, 2);

  await dev1.flush();
  assert.equal(dev1.getStats().dirtySectorCount, 0);
  assert.equal(dev1.getStats().flushes, 1);
  await dev1.close();
  assert.equal(dev1.getStats().closed, true);

  // Reopen with a different initialImage; persisted bytes must NOT be overwritten.
  const seedB = new Uint8Array(capacity).fill(0x99);
  const dev2 = await createOpfsBlockDevice({
    name: "disk.img",
    capacity,
    initialImage: seedB,
    storageRoot,
  });
  assert.equal(dev2.getStats().seededFromInitial, false);

  assert.equal(dev2.read(0, readBuf), 512);
  assert.equal(readBuf[0], 0x11);
  assert.equal(dev2.read(512, readBuf), 512);
  assert.equal(readBuf[0], 0xaa);
  assert.equal(dev2.read(1536, readBuf), 512);
  assert.equal(readBuf[0], 0xbb);
  await dev2.close();
});

test("OpfsBlockDevice re-seeds on capacity mismatch, enforces bounds, and flushes on close", async () => {
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const seed1 = new Uint8Array(1024).fill(0x33);
  const dev1 = await createOpfsBlockDevice({
    name: "worker-disk.img",
    capacity: 1024,
    initialImage: seed1,
    storageRoot,
  });
  assert.equal(dev1.getStats().backend, "sync-access-handle");
  assert.equal(dev1.getStats().seededFromInitial, true);

  // Write without explicit flush; close() must flush.
  const patch = new Uint8Array(512).fill(0x77);
  assert.equal(dev1.write(512, patch), 512);
  assert.equal(dev1.getStats().dirtySectorCount, 1);
  await dev1.close();

  assert.throws(() => dev1.read(0, new Uint8Array(512)), /closed/);
  assert.throws(() => dev1.write(0, new Uint8Array(512)), /closed/);
  await assert.rejects(() => dev1.flush(), /closed/);

  // Reopen with same capacity: close()-flushed write is persisted.
  const dev2 = await createOpfsBlockDevice({
    name: "worker-disk.img",
    capacity: 1024,
    initialImage: new Uint8Array(1024).fill(0x44),
    storageRoot,
  });
  assert.equal(dev2.getStats().seededFromInitial, false);
  const out = new Uint8Array(512);
  dev2.read(512, out);
  assert.equal(out[0], 0x77);

  // Bounds & alignment checks.
  assert.throws(() => dev2.read(-512, out), RangeError);
  assert.throws(() => dev2.read(1024, out), RangeError);
  assert.throws(() => dev2.read(128, out), RangeError);
  assert.throws(() => dev2.read(0, new Uint8Array(100)), RangeError);
  assert.throws(() => dev2.write(1024, patch), RangeError);
  await dev2.close();

  // Capacity mismatch re-seeds from initialImage.
  const seed3 = new Uint8Array(2048).fill(0x55);
  const dev3 = await createOpfsBlockDevice({
    name: "worker-disk.img",
    capacity: 2048,
    initialImage: seed3,
    storageRoot,
  });
  assert.equal(dev3.getStats().seededFromInitial, true);
  dev3.read(0, out);
  assert.equal(out[0], 0x55);
  await dev3.close();
});

test("OpfsBlockDevice writeZeroes and reset option work across reopens", async () => {
  for (const supportSyncAccessHandle of [false, true]) {
    const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle });
    const seed = new Uint8Array(2048).fill(0x5a);

    const dev1 = await createOpfsBlockDevice({
      name: "zero-reset.img",
      capacity: 2048,
      initialImage: seed,
      storageRoot,
    });
    assert.equal(dev1.getStats().seededFromInitial, true);
    assert.equal(dev1.writeZeroes(512, 1024), 1024);
    assert.equal(dev1.getStats().dirtySectorCount, 2);

    assert.throws(() => dev1.writeZeroes(128, 512), RangeError);
    assert.throws(() => dev1.writeZeroes(512, 100), RangeError);
    assert.throws(() => dev1.writeZeroes(2048, 512), RangeError);

    await dev1.close();
    assert.throws(() => dev1.writeZeroes(0, 512), /closed/);

    // Reopen with reset: false preserves zeroed sectors.
    const dev2 = await createOpfsBlockDevice({
      name: "zero-reset.img",
      capacity: 2048,
      initialImage: seed,
      storageRoot,
      reset: false,
    });
    assert.equal(dev2.getStats().seededFromInitial, false);
    const buf = new Uint8Array(512);
    dev2.read(0, buf);
    assert.equal(buf[0], 0x5a);
    dev2.read(512, buf);
    assert.equal(buf[0], 0x00);
    dev2.read(1024, buf);
    assert.equal(buf[0], 0x00);
    dev2.read(1536, buf);
    assert.equal(buf[0], 0x5a);
    await dev2.close();

    // Reopen with reset: true re-seeds from initialImage.
    const dev3 = await createOpfsBlockDevice({
      name: "zero-reset.img",
      capacity: 2048,
      initialImage: seed,
      storageRoot,
      reset: true,
    });
    assert.equal(dev3.getStats().seededFromInitial, true);
    dev3.read(512, buf);
    assert.equal(buf[0], 0x5a);
    await dev3.close();
  }
});
