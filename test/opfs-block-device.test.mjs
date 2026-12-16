// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

const OPFS_BLOCK_WORKER_URL = import.meta.resolve("@wasys-dev/web-devices/display/opfs-block-worker.js");

import { createOpfsBlockDevice } from "@wasys-dev/web-devices/display/opfs-block-device.js";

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
            slice(start = 0, end = data.byteLength) {
              return {
                async arrayBuffer() {
                  return data.slice(start, end).buffer;
                },
              };
            },
          };
        },
        async createWritable({ keepExistingData = false } = {}) {
          let working = keepExistingData ? (files.get(name) ?? new Uint8Array(0)).slice() : new Uint8Array(0);
          let closed = false;
          return {
            async truncate(newSize) {
              assert.equal(closed, false);
              const next = new Uint8Array(newSize);
              next.set(working.subarray(0, Math.min(working.byteLength, newSize)), 0);
              working = next;
            },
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
  assert.equal(await dev1.read(0, readBuf), 512);
  assert.equal(readBuf[0], 0x11);
  assert.equal(await dev1.read(512, readBuf), 512);
  assert.equal(readBuf[0], 0x22);

  // Write sectors 1 and 3, check dirty tracking, then flush.
  const patch1 = new Uint8Array(512).fill(0xaa);
  const patch3 = new Uint8Array(512).fill(0xbb);
  assert.equal(await dev1.write(512, patch1), 512);
  assert.equal(await dev1.write(1536, patch3), 512);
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

  assert.equal(await dev2.read(0, readBuf), 512);
  assert.equal(readBuf[0], 0x11);
  assert.equal(await dev2.read(512, readBuf), 512);
  assert.equal(readBuf[0], 0xaa);
  assert.equal(await dev2.read(1536, readBuf), 512);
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
  assert.equal(await dev1.write(512, patch), 512);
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
  await dev2.read(512, out);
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
  await dev3.read(0, out);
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
    assert.equal(await dev1.writeZeroes(512, 1024), 1024);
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
    await dev2.read(0, buf);
    assert.equal(buf[0], 0x5a);
    await dev2.read(512, buf);
    assert.equal(buf[0], 0x00);
    await dev2.read(1024, buf);
    assert.equal(buf[0], 0x00);
    await dev2.read(1536, buf);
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
    await dev3.read(512, buf);
    assert.equal(buf[0], 0x5a);
    await dev3.close();
  }
});

test("OpfsBlockDevice paged LRU eviction flushes dirty pages and persists across reopen", async () => {
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const capacity = 512 * 1024; // 8 pages of 64 KiB
  const pageSize = 65536;
  const maxCachedBytes = 2 * pageSize; // 2 pages max in LRU

  const dev1 = await createOpfsBlockDevice({
    name: "lru.img",
    capacity,
    storageRoot,
    pageSize,
    maxCachedBytes,
  });

  // Write to 4 distinct pages -> triggers 2 LRU evictions.
  for (let p = 0; p < 4; p++) {
    const sector = new Uint8Array(512).fill(0x20 + p);
    assert.equal(await dev1.write(p * pageSize, sector), 512);
  }
  const stats = dev1.getStats();
  assert.equal(stats.cachedPages, 2);
  assert.equal(stats.evictions, 2);

  // Sync hit on still-cached page 3 returns number synchronously.
  const out = new Uint8Array(512);
  const syncRet = dev1.read(3 * pageSize, out);
  assert.equal(typeof syncRet, "number");
  assert.equal(syncRet, 512);
  assert.equal(out[0], 0x23);

  await dev1.close();

  const dev2 = await createOpfsBlockDevice({
    name: "lru.img",
    capacity,
    storageRoot,
    pageSize,
    maxCachedBytes,
  });
  for (let p = 0; p < 4; p++) {
    assert.equal(await dev2.read(p * pageSize, out), 512);
    assert.equal(out[0], 0x20 + p);
  }
  await dev2.close();
});

test("OpfsBlockDevice handles sparse 256 MiB capacity without full-disk RAM allocation", async () => {
  const capacity = 256 * 1024 * 1024;
  // Sparse mock storageRoot that only stores written pages.
  const sparsePages = new Map();
  const sparseRoot = {
    async getFileHandle() {
      let size = 0;
      return {
        async getFile() {
          return {
            size,
            async arrayBuffer() {
              throw new Error("should not read full 256 MiB");
            },
            slice(start = 0, end = size) {
              return {
                async arrayBuffer() {
                  const buf = new Uint8Array(end - start);
                  const stored = sparsePages.get(start);
                  if (stored) buf.set(stored.subarray(0, buf.byteLength), 0);
                  return buf.buffer;
                },
              };
            },
          };
        },
        async createWritable() {
          return {
            async truncate(newSize) {
              size = newSize;
            },
            async write(chunk) {
              if (chunk && chunk.type === "write") {
                sparsePages.set(chunk.position, chunk.data.slice());
              }
            },
            async close() {},
          };
        },
      };
    },
  };

  const dev1 = await createOpfsBlockDevice({
    name: "sparse-256m.img",
    capacity,
    storageRoot: sparseRoot,
  });
  const highOffset = 200 * 1024 * 1024;
  const payload = new Uint8Array(512).fill(0xef);
  assert.equal(await dev1.write(highOffset, payload), 512);
  await dev1.flush();
  await dev1.close();

  const dev2 = await createOpfsBlockDevice({
    name: "sparse-256m.img",
    capacity,
    storageRoot: sparseRoot,
  });
  const out = new Uint8Array(512);
  assert.equal(await dev2.read(highOffset, out), 512);
  assert.equal(out[0], 0xef);
  await dev2.close();
});

test("OpfsBlockDevice uses worker-sync-access-handle backend when Worker is available", async () => {
  const backing = new Map();
  let terminated = false;
  const OriginalWorker = globalThis.Worker;
  globalThis.Worker = class MockOpfsWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
    }
    postMessage(msg) {
      const reply = (payload, delay = 0) => {
        setTimeout(() => this.onmessage?.({ data: payload }), delay);
      };
      const { id, op } = msg;
      if (op === "open") {
        const existing = backing.get(msg.name);
        const needsSeed = Boolean(msg.reset) || !existing || existing.byteLength !== msg.totalBytes;
        if (needsSeed) backing.set(msg.name, new Uint8Array(msg.totalBytes));
        reply({ id, ok: true, existingSize: existing?.byteLength ?? 0, needsSeed });
      } else if (op === "write") {
        const arr = backing.get("w.img");
        arr.set(new Uint8Array(msg.buffer), msg.offset);
        reply({ id, ok: true, bytesWritten: msg.buffer.byteLength });
      } else if (op === "read") {
        const arr = backing.get("w.img");
        const slice = arr.slice(msg.offset, msg.offset + msg.length);
        reply({ id, ok: true, buffer: slice.buffer, bytesRead: slice.byteLength });
      } else if (op === "flush" || op === "close") {
        reply({ id, ok: true });
      }
    }
    terminate() {
      terminated = true;
    }
  };

  try {
    const dev = await createOpfsBlockDevice({
      name: "w.img",
      capacity: 65536,
      seedChunkReader: async (_off, len) => new Uint8Array(len).fill(0x3c),
    });
    assert.equal(dev.getStats().backend, "worker-sync-access-handle");
    assert.equal(dev.getStats().seededFromInitial, true);
    const out = new Uint8Array(512);
    assert.equal(await dev.read(0, out), 512);
    assert.equal(out[0], 0x3c);
    assert.equal(dev.write(512, new Uint8Array(512).fill(0x9a)), 512);
    await dev.flush();
    assert.equal(backing.get("w.img")[512], 0x9a);
    await dev.close();
    assert.equal(terminated, true);
  } finally {
    if (OriginalWorker === undefined) delete globalThis.Worker;
    else globalThis.Worker = OriginalWorker;
  }
});

test("OpfsBlockDevice sequential read-ahead prefetch and coalesced dirty-page flush", async () => {
  const backing = new Map();
  let writeRpcCount = 0;
  const OriginalWorker = globalThis.Worker;
  globalThis.Worker = class CoalesceMockWorker {
    constructor() {
      this.onmessage = null;
    }
    postMessage(msg) {
      const reply = (payload) => setTimeout(() => this.onmessage?.({ data: payload }), 0);
      const { id, op } = msg;
      if (op === "open") {
        const existed = backing.has(msg.name);
        if (!existed) backing.set(msg.name, new Uint8Array(msg.totalBytes));
        reply({ id, ok: true, existingSize: existed ? backing.get(msg.name).byteLength : 0, needsSeed: false });
      } else if (op === "write") {
        writeRpcCount += 1;
        backing.get("opt.img").set(new Uint8Array(msg.buffer), msg.offset);
        reply({ id, ok: true, bytesWritten: msg.buffer.byteLength });
      } else if (op === "read") {
        const slice = backing.get("opt.img").slice(msg.offset, msg.offset + msg.length);
        reply({ id, ok: true, buffer: slice.buffer, bytesRead: slice.byteLength });
      } else if (op === "flush" || op === "close") {
        reply({ id, ok: true });
      }
    }
    terminate() {}
  };

  try {
    const pageSize = 65536;
    const capacity = 6 * pageSize;
    const dev = await createOpfsBlockDevice({
      name: "opt.img",
      capacity,
      pageSize,
      maxCachedBytes: 6 * pageSize,
    });

    // Write 3 contiguous dirty pages (pages 0, 1, 2) -> flush should coalesce into 1 write RPC.
    for (let p = 0; p < 3; p++) {
      await dev.write(p * pageSize, new Uint8Array(512).fill(0x10 + p));
    }
    writeRpcCount = 0;
    await dev.flush();
    assert.equal(writeRpcCount, 1);
    assert.equal(dev.getStats().coalescedWrites, 1);
    await dev.close();

    // Reopen and perform consecutive sequential reads on pages 0 -> 1 -> 2 -> 3 to trigger read-ahead.
    const dev2 = await createOpfsBlockDevice({
      name: "opt.img",
      capacity,
      pageSize,
      maxCachedBytes: 6 * pageSize,
    });
    const out = new Uint8Array(512);
    await dev2.read(0, out);
    await dev2.read(pageSize, out);
    // Allow microtask/timer prefetch of pages 2 and 3 to complete.
    await new Promise((r) => setTimeout(r, 20));
    const syncRet = dev2.read(2 * pageSize, out);
    assert.equal(typeof syncRet, "number");
    assert.equal(out[0], 0x12);
    assert.ok(dev2.getStats().readAheadHits >= 1);
    await dev2.close();
  } finally {
    if (OriginalWorker === undefined) delete globalThis.Worker;
    else globalThis.Worker = OriginalWorker;
  }
});

test("OpfsBlockDevice 1-page MRU fast-path tracks mruPageHits and invalidates on eviction", async () => {
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const pageSize = 65536;
  const capacity = 4 * pageSize;
  const maxCachedBytes = 2 * pageSize;

  const dev = await createOpfsBlockDevice({
    name: "mru-fastpath.img",
    capacity,
    pageSize,
    maxCachedBytes,
    storageRoot,
  });

  // First write loads page 0 (miss), subsequent consecutive sector writes/reads hit 1-page MRU fast-path.
  assert.equal(await dev.write(0, new Uint8Array(512).fill(0x41)), 512);
  assert.equal(dev.getStats().mruPageHits, 0);
  assert.equal(dev.write(512, new Uint8Array(512).fill(0x42)), 512);
  assert.equal(dev.write(1024, new Uint8Array(512).fill(0x43)), 512);

  const out = new Uint8Array(512);
  assert.equal(dev.read(0, out), 512);
  assert.equal(out[0], 0x41);
  assert.equal(dev.read(512, out), 512);
  assert.equal(out[0], 0x42);
  assert.equal(dev.read(1024, out), 512);
  assert.equal(out[0], 0x43);

  const statsAfterMru = dev.getStats();
  assert.equal(statsAfterMru.mruPageHits, 5);
  assert.ok(statsAfterMru.mruPageHits > 0);

  // Evict page 0 by writing to pages 1 and 2 (maxCachedBytes = 2 pages).
  assert.equal(await dev.write(1 * pageSize, new Uint8Array(512).fill(0x51)), 512);
  assert.equal(await dev.write(2 * pageSize, new Uint8Array(512).fill(0x52)), 512);
  assert.equal(dev.getStats().evictions, 1);

  // Reading evicted page 0 must reload from OPFS (async) and preserve persisted data.
  const reloadPromise = dev.read(512, out);
  assert.ok(reloadPromise instanceof Promise);
  assert.equal(await reloadPromise, 512);
  assert.equal(out[0], 0x42);

  await dev.close();
});

test("OpfsBlockDevice reset:true seeds >1 GiB via seedChunkReader with deterministic high-offset reads", async () => {
  const capacity = 1280 * 1024 * 1024; // 1.25 GiB (> 1 GiB)
  const highOffset = 1152 * 1024 * 1024; // > 1 GiB
  const sparseChunks = new Map();
  let fileSize = capacity;
  let flushCount = 0;

  // Pre-seed stale data at highOffset to verify reset:true clears/overwrites it.
  sparseChunks.set(highOffset, new Uint8Array(512).fill(0xee));

  const sparseSyncRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize() {
              return fileSize;
            },
            truncate(newSize) {
              fileSize = newSize;
              if (newSize === 0) sparseChunks.clear();
            },
            read(buffer, { at = 0 } = {}) {
              const chunkBase = Math.floor(at / (4 * 1024 * 1024)) * (4 * 1024 * 1024);
              const stored = sparseChunks.get(chunkBase);
              if (stored) {
                const rel = at - chunkBase;
                buffer.set(stored.subarray(rel, rel + buffer.byteLength), 0);
              } else {
                buffer.fill(0);
              }
              return buffer.byteLength;
            },
            write(buffer, { at = 0 } = {}) {
              // Store only non-zero or high-offset chunks to keep test RAM tiny.
              if (at === highOffset || buffer[0] !== 0) {
                sparseChunks.set(at, buffer.slice(0, 4096));
              }
              return buffer.byteLength;
            },
            flush() {
              flushCount += 1;
            },
            close() {},
          };
        },
      };
    },
  };

  const zeroChunk = new Uint8Array(4 * 1024 * 1024);
  const dev = await createOpfsBlockDevice({
    name: "big-reset.img",
    capacity,
    reset: true,
    storageRoot: sparseSyncRoot,
    seedChunkReader: async (off, len) => {
      if (off === highOffset) {
        const buf = new Uint8Array(len);
        buf[0] = 0x7a;
        buf[511] = 0x5c;
        return buf;
      }
      return len === zeroChunk.byteLength ? zeroChunk : new Uint8Array(len);
    },
  });

  assert.equal(dev.getStats().seededFromInitial, true);
  assert.ok(flushCount >= 1);

  const out = new Uint8Array(512);
  assert.equal(await dev.read(highOffset, out), 512);
  assert.equal(out[0], 0x7a);
  assert.equal(out[511], 0x5c);

  await dev.close();
});

test("OpfsBlockDevice protects active multi-page span during eviction and OpfsBlockWorker serializes RPCs + reset truncate", async () => {
  // 1. Multi-page span larger than maxPages (maxCachedBytes = 2 pages, span = 3 pages)
  const pageSize = 65536;
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const dev = await createOpfsBlockDevice({
    name: "span-protect.img",
    capacity: 4 * pageSize,
    pageSize,
    maxCachedBytes: 2 * pageSize,
    storageRoot,
  });

  const bigWrite = new Uint8Array(3 * pageSize);
  bigWrite.fill(0x21, 0, pageSize);
  bigWrite.fill(0x22, pageSize, 2 * pageSize);
  bigWrite.fill(0x23, 2 * pageSize, 3 * pageSize);
  assert.equal(await dev.write(0, bigWrite), 3 * pageSize);

  const bigRead = new Uint8Array(3 * pageSize);
  assert.equal(await dev.read(0, bigRead), 3 * pageSize);
  assert.equal(bigRead[0], 0x21);
  assert.equal(bigRead[pageSize], 0x22);
  assert.equal(bigRead[2 * pageSize], 0x23);
  await dev.close();

  // 2. OpfsBlockWorker RPC serialization & reset truncate(0) before truncate(totalBytes)
  const ops = [];
  const messages = [];
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  globalThis.self = {
    postMessage(msg) {
      messages.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          await new Promise((r) => setTimeout(r, 5));
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => 4096,
                    truncate: (sz) => ops.push(["truncate", sz]),
                    write: (buf, { at }) => {
                      ops.push(["write", at, buf.byteLength]);
                      return buf.byteLength;
                    },
                    read: (buf, { at }) => {
                      ops.push(["read", at, buf.byteLength]);
                      return buf.byteLength;
                    },
                    flush: () => ops.push(["flush"]),
                    close: () => ops.push(["close"]),
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    await import("@wasys-dev/web-devices/display/opfs-block-worker.js");
    globalThis.self.onmessage({ data: { id: 1, op: "open", name: "t.img", totalBytes: 4096, reset: true } });
    const writeBuf = new ArrayBuffer(512);
    new Uint8Array(writeBuf)[0] = 0x5a;
    globalThis.self.onmessage({ data: { id: 2, op: "write", offset: 0, buffer: writeBuf } });
    globalThis.self.onmessage({ data: { id: 3, op: "close" } });
    await new Promise((r) => setTimeout(r, 30));

    assert.equal(messages.length, 3);
    assert.deepEqual(messages.map((m) => [m.id, m.ok]), [[1, true], [2, true], [3, true]]);
    assert.deepEqual(ops.slice(0, 3), [["truncate", 0], ["truncate", 4096], ["flush"]]);
    assert.equal(ops[3][0], "write");
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockDevice and OpfsBlockWorker throw cleanly on short syncHandle.write() (ENOSPC guard)", async () => {
  // 1. Direct syncHandle short write on flush
  const shortSyncRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => 65536,
            truncate: () => {},
            read: (buf) => buf.byteLength,
            write: (buf) => Math.floor(buf.byteLength / 2), // Simulate ENOSPC short write
            flush: () => {},
            close: () => {},
          };
        },
      };
    },
  };
  const dev = await createOpfsBlockDevice({
    name: "short-write.img",
    capacity: 65536,
    storageRoot: shortSyncRoot,
  });
  await dev.write(0, new Uint8Array(512).fill(0xab));
  await assert.rejects(() => dev.flush(), /short write/);

  // 2. Direct syncHandle short write during initial seeding
  await assert.rejects(
    () =>
      createOpfsBlockDevice({
        name: "short-seed.img",
        capacity: 65536,
        reset: true,
        initialImage: new Uint8Array(65536).fill(0xcd),
        storageRoot: shortSyncRoot,
      }),
    /short write/,
  );
});

test("OpfsBlockDevice skips all-zero chunks during seeding and OpfsBlockWorker decodes 0xFFFFFFF8 as FILE_ERROR_NO_SPACE", async () => {
  // 1. All-zero chunk skipping during seedChunkReader
  const chunkBytes = 4 * 1024 * 1024;
  const capacity = 3 * chunkBytes; // 12 MiB (chunks 0 and 2 all-zero, chunk 1 non-zero)
  const writtenOffsets = [];
  const backingChunks = new Map();

  const sparseRoot = {
    async getFileHandle() {
      let size = 0;
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => size,
            truncate: (sz) => {
              size = sz;
              if (sz === 0) backingChunks.clear();
            },
            read: (buf, { at }) => {
              const stored = backingChunks.get(at);
              if (stored) buf.set(stored.subarray(0, buf.byteLength), 0);
              else buf.fill(0);
              return buf.byteLength;
            },
            write: (buf, { at }) => {
              writtenOffsets.push(at);
              backingChunks.set(at, buf.slice(0, 4096));
              return buf.byteLength;
            },
            flush: () => {},
            close: () => {},
          };
        },
      };
    },
  };

  const zeroChunk = new Uint8Array(chunkBytes);
  const dev = await createOpfsBlockDevice({
    name: "sparse-zero-skip.img",
    capacity,
    reset: true,
    storageRoot: sparseRoot,
    seedChunkReader: async (off, len) => {
      if (off === chunkBytes) {
        const nz = new Uint8Array(len);
        nz[0] = 0x9e;
        nz[511] = 0x4b;
        return nz;
      }
      return zeroChunk;
    },
  });

  assert.equal(dev.getStats().seedSkippedZeroChunks, 2);
  assert.deepEqual(writtenOffsets, [chunkBytes]);

  const out = new Uint8Array(512);
  assert.equal(await dev.read(0, out), 512);
  assert.equal(out[0], 0);
  assert.equal(await dev.read(chunkBytes, out), 512);
  assert.equal(out[0], 0x9e);
  assert.equal(out[511], 0x4b);
  assert.equal(await dev.read(2 * chunkBytes, out), 512);
  assert.equal(out[0], 0);
  await dev.close();

  // 2. OpfsBlockWorker decodes 0xFFFFFFF8 (-8) as FILE_ERROR_NO_SPACE
  const workerReplies = [];
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  globalThis.self = {
    postMessage(msg) {
      workerReplies.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => 4096,
                    truncate: () => {},
                    write: () => 0xfffffff8, // 4294967288 (-8 = FILE_ERROR_NO_SPACE)
                    read: (buf) => buf.byteLength,
                    flush: () => {},
                    close: () => {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import("@wasys-dev/web-devices/display/opfs-block-worker.js");
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "nospace.img", totalBytes: 4096, reset: false });
    await handleOpfsWorkerMessage({ id: 2, op: "write", offset: 0, buffer: new ArrayBuffer(512) });

    assert.equal(workerReplies.length, 2);
    assert.equal(workerReplies[0].ok, true);
    assert.equal(workerReplies[1].ok, false);
    assert.match(workerReplies[1].error, /FILE_ERROR_NO_SPACE/);
    assert.match(workerReplies[1].error, /-8/);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockDevice worker backend captures byteLength before ArrayBuffer transfer detaches buffer", async () => {
  const origWorker = globalThis.Worker;
  const backing = new Uint8Array(65536);

  class DetachingMockWorker {
    postMessage(msg, transfer = []) {
      const cloned = structuredClone(msg, { transfer });
      setTimeout(() => {
        if (cloned.op === "open") {
          this.onmessage?.({ data: { id: cloned.id, ok: true, existingSize: 0, needsSeed: true } });
        } else if (cloned.op === "write") {
          const view = new Uint8Array(cloned.buffer);
          backing.set(view, cloned.offset);
          this.onmessage?.({ data: { id: cloned.id, ok: true, bytesWritten: view.byteLength } });
        } else if (cloned.op === "read") {
          const out = backing.slice(cloned.offset, cloned.offset + cloned.length);
          this.onmessage?.({ data: { id: cloned.id, ok: true, buffer: out.buffer, bytesRead: out.byteLength } });
        } else {
          this.onmessage?.({ data: { id: cloned.id, ok: true } });
        }
      }, 0);
    }
    terminate() {}
  }

  globalThis.Worker = DetachingMockWorker;
  try {
    const initial = new Uint8Array(65536).fill(0x2a);
    const dev = await createOpfsBlockDevice({
      name: "detach-test.img",
      capacity: 65536,
      reset: true,
      initialImage: initial,
    });
    const dirty = new Uint8Array(512).fill(0x7c);
    assert.equal(await dev.write(0, dirty), 512);
    await dev.flush();
    assert.equal(backing[0], 0x7c);
    assert.equal(backing[512], 0x2a);
    await dev.close();
  } finally {
    if (origWorker === undefined) delete globalThis.Worker;
    else globalThis.Worker = origWorker;
  }
});

test("OpfsBlockDevice batches consecutive multi-page reads and hits single-page MRU fast-path", async () => {
  const pageSize = 4096;
  const capacity = 8 * pageSize;
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const seed = new Uint8Array(capacity);
  for (let p = 0; p < 8; p++) {
    seed.fill(0x10 + p, p * pageSize, (p + 1) * pageSize);
  }

  const dev = await createOpfsBlockDevice({
    name: "batch-read.img",
    capacity,
    pageSize,
    maxCachedBytes: 8 * pageSize,
    initialImage: seed,
    storageRoot,
  });

  // Multi-page uncached read across pages 0..3 should batch into 1 read span
  const multiBuf = new Uint8Array(4 * pageSize);
  const readPromise = dev.read(0, multiBuf);
  assert.ok(readPromise instanceof Promise);
  assert.equal(await readPromise, 4 * pageSize);
  for (let p = 0; p < 4; p++) {
    assert.equal(multiBuf[p * pageSize], 0x10 + p);
    assert.equal(multiBuf[(p + 1) * pageSize - 1], 0x10 + p);
  }
  const afterBatch = dev.getStats();
  assert.equal(afterBatch.batchedReads, 1);
  assert.equal(afterBatch.cacheMisses, 4);

  // Aligned single-page MRU hit (page 3) should return synchronously without Promise
  const singleBuf = new Uint8Array(512);
  const syncRead = dev.read(3 * pageSize, singleBuf);
  assert.equal(typeof syncRead, "number");
  assert.equal(syncRead, 512);
  assert.equal(singleBuf[0], 0x13);

  const syncWrite = dev.write(3 * pageSize + 512, new Uint8Array(512).fill(0xee));
  assert.equal(typeof syncWrite, "number");
  assert.equal(syncWrite, 512);

  const syncVerify = dev.read(3 * pageSize + 512, singleBuf);
  assert.equal(typeof syncVerify, "number");
  assert.equal(singleBuf[0], 0xee);
  assert.equal(dev.getStats().mruPageHits, 3);

  await dev.close();
});

test("OpfsBlockWorker reuses and grows scratch Uint8Array buffer across reads and clears on close", async () => {
  const workerReplies = [];
  const readScratchBuffers = [];
  const backing = new Uint8Array(131072);
  backing.fill(0x41, 0, 4096);
  backing.fill(0x52, 0, 131072);
  backing.fill(0x41, 0, 4096);

  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  globalThis.self = {
    postMessage(msg) {
      workerReplies.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => backing.byteLength,
                    truncate: () => {},
                    write: (buf, { at }) => {
                      backing.set(buf, at);
                      return buf.byteLength;
                    },
                    read: (buf, { at }) => {
                      readScratchBuffers.push(buf.buffer);
                      const slice = backing.subarray(at, at + buf.byteLength);
                      buf.set(slice, 0);
                      return slice.byteLength;
                    },
                    flush: () => {},
                    close: () => {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import("@wasys-dev/web-devices/display/opfs-block-worker.js");
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "scratch.img", totalBytes: 131072, reset: false });
    await handleOpfsWorkerMessage({ id: 2, op: "read", offset: 0, length: 4096 });
    await handleOpfsWorkerMessage({ id: 3, op: "read", offset: 4096, length: 4096 });
    // Trigger scratch growth (>64 KiB)
    await handleOpfsWorkerMessage({ id: 4, op: "read", offset: 0, length: 131072 });
    await handleOpfsWorkerMessage({ id: 5, op: "close" });

    assert.equal(readScratchBuffers.length, 3);
    assert.equal(readScratchBuffers[0], readScratchBuffers[1]);
    assert.notEqual(readScratchBuffers[2], readScratchBuffers[0]);
    assert.equal(workerReplies[1].ok, true);
    assert.equal(new Uint8Array(workerReplies[1].buffer)[0], 0x41);
    assert.equal(new Uint8Array(workerReplies[2].buffer)[0], 0x52);
    assert.equal(new Uint8Array(workerReplies[3].buffer).byteLength, 131072);
    assert.equal(workerReplies[4].ok, true);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockDevice: touchPage skips redundant Map reinsertion on MRU hits while preserving LRU order", async () => {
  const root = createMockOpfsRoot();
  const dev = await createOpfsBlockDevice({
    fileName: "mru-skip.img",
    capacity: 16384,
    pageSize: 4096,
    maxCachedBytes: 8192,
    storageRoot: root,
  });

  const origDelete = Map.prototype.delete;
  const origSet = Map.prototype.set;
  let numericDeletes = 0;
  let numericSets = 0;
  const isPageEntry = (val) => val && typeof val === "object" && "dirty" in val && val.data instanceof Uint8Array;
  Map.prototype.delete = function (key) {
    if (typeof key === "number" && isPageEntry(this.get(key))) numericDeletes += 1;
    return origDelete.call(this, key);
  };
  Map.prototype.set = function (key, value) {
    if (typeof key === "number" && isPageEntry(value)) numericSets += 1;
    return origSet.call(this, key, value);
  };

  try {
    const buf = new Uint8Array(512);
    // Miss page 0, miss page 1 -> cache order: [0, 1] (1 is MRU tail)
    await dev.read(0, buf);
    await dev.read(4096, buf);
    const afterMissesDeletes = numericDeletes;
    const afterMissesSets = numericSets;

    // Repeated hits on MRU page 1 must not delete/reinsert in Map.
    await dev.read(4096 + 512, buf);
    await dev.read(4096 + 1024, buf);
    assert.equal(numericDeletes, afterMissesDeletes);
    assert.equal(numericSets, afterMissesSets);
    assert.equal(dev.getStats().mruPageHits, 2);

    // Hit on non-MRU page 0 promotes page 0 to MRU tail: [1, 0].
    await dev.read(512, buf);
    assert.equal(numericDeletes, afterMissesDeletes + 1);
    assert.equal(numericSets, afterMissesSets + 1);

    // Subsequent hit on page 0 skips Map reinsertion again.
    await dev.read(1024, buf);
    assert.equal(numericDeletes, afterMissesDeletes + 1);
    assert.equal(numericSets, afterMissesSets + 1);

    // Miss on page 2 must evict LRU page 1, keeping page 0 cached.
    await dev.read(8192, buf);
    const statsBeforeCheck = dev.getStats();
    assert.equal(statsBeforeCheck.evictions, 1);
    assert.equal(statsBeforeCheck.cacheMisses, 3);

    // Page 0 is still a cache hit; page 1 is a cache miss.
    await dev.read(0, buf);
    assert.equal(dev.getStats().cacheMisses, 3);
    await dev.read(4096, buf);
    assert.equal(dev.getStats().cacheMisses, 4);
  } finally {
    Map.prototype.delete = origDelete;
    Map.prototype.set = origSet;
    await dev.close();
  }
});

test("OpfsBlockDevice: single-page full-page aligned write miss skips OPFS read and aligned read hit returns exact data", async () => {
  const backing = new Uint8Array(16384);
  let opfsReadCalls = 0;
  let opfsWriteCalls = 0;

  const mockFileHandle = {
    async createSyncAccessHandle() {
      return {
        getSize() {
          return backing.byteLength;
        },
        truncate() {},
        read(buf, opts = {}) {
          opfsReadCalls += 1;
          const at = opts.at ?? 0;
          buf.set(backing.subarray(at, at + buf.byteLength));
          return buf.byteLength;
        },
        write(buf, opts = {}) {
          opfsWriteCalls += 1;
          const at = opts.at ?? 0;
          backing.set(buf, at);
          return buf.byteLength;
        },
        flush() {},
        close() {},
      };
    },
  };
  const mockRoot = {
    async getFileHandle() {
      return mockFileHandle;
    },
  };

  const dev = await createOpfsBlockDevice({
    fileName: "aligned-fastpath.img",
    capacity: 16384,
    pageSize: 4096,
    maxCachedBytes: 16384,
    storageRoot: mockRoot,
  });

  const payload = new Uint8Array(4096);
  for (let i = 0; i < payload.byteLength; i++) {
    payload[i] = (i * 17 + 3) & 0xff;
  }

  // Full-page aligned write on cache miss should not read old page from OPFS.
  const written = await dev.write(4096, payload);
  assert.equal(written, 4096);
  assert.equal(opfsReadCalls, 0);
  assert.equal(dev.getStats().cacheMisses, 1);
  assert.equal(dev.getStats().dirtyPageCount, 1);

  // Full-page aligned read on cache hit should return exact bytes without OPFS I/O.
  const out = new Uint8Array(4096);
  const readBytes = dev.read(4096, out);
  assert.equal(readBytes, 4096);
  assert.equal(opfsReadCalls, 0);
  assert.deepEqual(out, payload);
  assert.equal(dev.getStats().mruPageHits, 1);

  // Flush and verify backing store received the full page.
  await dev.flush();
  assert.equal(opfsWriteCalls, 1);
  assert.deepEqual(backing.subarray(4096, 8192), payload);
  await dev.close();
});

test("OpfsBlockWorker onmessage serializes pipelined RPCs in FIFO order and handles 0-byte read without scratch allocation", async () => {
  const replies = [];
  const backing = new Uint8Array(8192);
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  globalThis.self = {
    postMessage(msg) {
      replies.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => backing.byteLength,
                    truncate: () => {},
                    write: (buf, { at }) => {
                      backing.set(buf, at);
                      return buf.byteLength;
                    },
                    read: (buf, { at }) => {
                      const slice = backing.subarray(at, at + buf.byteLength);
                      buf.set(slice, 0);
                      return slice.byteLength;
                    },
                    flush: () => {},
                    close: () => {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    await import("@wasys-dev/web-devices/display/opfs-block-worker.js?fifo=1");
    const scope = globalThis.self;
    const payload = new Uint8Array([0xde, 0xad, 0xbe, 0xef]);
    scope.onmessage({ data: { id: 10, op: "open", name: "fifo.img", totalBytes: 8192, reset: false } });
    scope.onmessage({ data: { id: 11, op: "read", offset: 0, length: 0 } });
    scope.onmessage({ data: { id: 12, op: "write", offset: 512, buffer: payload.buffer } });
    scope.onmessage({ data: { id: 13, op: "read", offset: 512, length: 4 } });
    scope.onmessage({ data: { id: 14, op: "close" } });

    for (let i = 0; i < 20 && replies.length < 5; i++) {
      await new Promise((r) => setTimeout(r, 5));
    }
    assert.deepEqual(
      replies.map((r) => [r.id, r.ok]),
      [
        [10, true],
        [11, true],
        [12, true],
        [13, true],
        [14, true],
      ],
    );
    assert.equal(replies[1].bytesRead, 0);
    assert.equal(new Uint8Array(replies[1].buffer).byteLength, 0);
    assert.deepEqual(Array.from(new Uint8Array(replies[3].buffer)), [0xde, 0xad, 0xbe, 0xef]);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockDevice: multi-page unaligned reads/writes across non-pow2 pageSize and partial tail page with LRU eviction", async () => {
  const storageRoot = createMockOpfsRoot({ supportSyncAccessHandle: true });
  const pageSize = 6144; // non-power-of-2 (12 * 512B sectors)
  const capacity = 28672; // 4 full 6144B pages + 1 partial 4096B tail page
  const maxCachedBytes = 18432; // 3 pages max -> forces LRU eviction

  const dev = await createOpfsBlockDevice({
    fileName: "nonpow2-multipage.img",
    capacity,
    pageSize,
    maxCachedBytes,
    storageRoot,
  });

  // Span 1: offset=512 (not page-aligned), len=15360 -> spans pages 0, 1, 2
  const span1 = new Uint8Array(15360);
  for (let i = 0; i < span1.byteLength; i++) {
    span1[i] = (i * 13 + 7) & 0xff;
  }
  await dev.write(512, span1);

  // Span 2: offset=18432, len=10240 -> spans page 3 and partial tail page 4, forcing eviction
  const span2 = new Uint8Array(10240);
  for (let i = 0; i < span2.byteLength; i++) {
    span2[i] = (i * 29 + 0x41) & 0xff;
  }
  await dev.write(18432, span2);
  assert.ok(dev.getStats().evictions >= 2);

  // Cross-page unaligned read across boundary of page 0 and page 1 (offset=5632, len=2048)
  const crossOut = new Uint8Array(2048);
  await dev.read(5632, crossOut);
  assert.deepEqual(crossOut, span1.subarray(5632 - 512, 5632 - 512 + 2048));

  // Full multi-page read across all 5 pages including partial tail page
  const fullOut = new Uint8Array(capacity);
  await dev.read(0, fullOut);
  assert.deepEqual(fullOut.subarray(512, 512 + span1.byteLength), span1);
  assert.deepEqual(fullOut.subarray(18432, 18432 + span2.byteLength), span2);
  await dev.close();

  // Reopen and verify all multi-page writes persisted across eviction + close
  const dev2 = await createOpfsBlockDevice({
    fileName: "nonpow2-multipage.img",
    capacity,
    pageSize,
    maxCachedBytes,
    storageRoot,
  });
  const persisted = new Uint8Array(capacity);
  await dev2.read(0, persisted);
  assert.deepEqual(persisted.subarray(512, 512 + span1.byteLength), span1);
  assert.deepEqual(persisted.subarray(18432, 18432 + span2.byteLength), span2);
  await dev2.close();
});

test("OpfsBlockDevice recovers cleanly after interrupted 8 MiB seeding on both sync-access-handle and worker-sync-access-handle paths", async () => {
  const DISK_BYTES = 8 * 1024 * 1024;
  const CHUNK_BYTES = 4 * 1024 * 1024;

  // 1. sync-access-handle path
  {
    let backing = new Uint8Array(0);
    let openHandles = 0;
    const syncStorageRoot = {
      async getFileHandle() {
        return {
          async createSyncAccessHandle() {
            openHandles += 1;
            return {
              getSize: () => backing.byteLength,
              truncate(sz) {
                const next = new Uint8Array(sz);
                next.set(backing.subarray(0, Math.min(backing.byteLength, sz)), 0);
                backing = next;
              },
              read(buf, { at }) {
                const slice = backing.subarray(at, at + buf.byteLength);
                buf.set(slice, 0);
                return slice.byteLength;
              },
              write(buf, { at }) {
                if (at + buf.byteLength > backing.byteLength) {
                  const grown = new Uint8Array(at + buf.byteLength);
                  grown.set(backing, 0);
                  backing = grown;
                }
                backing.set(buf, at);
                return buf.byteLength;
              },
              flush() {},
              close() {
                openHandles -= 1;
              },
            };
          },
        };
      },
    };

    // Interrupted on chunk 2 (offset = 4 MiB)
    await assert.rejects(
      () =>
        createOpfsBlockDevice({
          name: "recover-sync.img",
          capacity: DISK_BYTES,
          storageRoot: syncStorageRoot,
          seedChunkReader: async (off, len) => {
            if (off >= CHUNK_BYTES) throw new Error("chunk 2 read failed");
            return new Uint8Array(len).fill(1);
          },
        }),
      /chunk 2 read failed/,
    );
    assert.equal(openHandles, 0);
    assert.notEqual(backing.byteLength, DISK_BYTES);

    // Reopen recovers full 8 MiB seed
    let seedCalls = 0;
    const dev = await createOpfsBlockDevice({
      name: "recover-sync.img",
      capacity: DISK_BYTES,
      storageRoot: syncStorageRoot,
      seedChunkReader: async (off, len) => {
        seedCalls += 1;
        return new Uint8Array(len).fill(off === 0 ? 1 : 2);
      },
    });
    assert.equal(seedCalls, 2);
    const probe = new Uint8Array(512);
    await dev.read(CHUNK_BYTES, probe);
    assert.equal(probe[0], 2);

    // Write user data, close, reopen -> seedChunkReader not called, user data preserved
    await dev.write(4096, new Uint8Array(512).fill(0xab));
    await dev.close();
    assert.equal(openHandles, 0);

    let reopenSeedCalls = 0;
    const dev2 = await createOpfsBlockDevice({
      name: "recover-sync.img",
      capacity: DISK_BYTES,
      storageRoot: syncStorageRoot,
      seedChunkReader: async () => {
        reopenSeedCalls += 1;
        return new Uint8Array(CHUNK_BYTES);
      },
    });
    assert.equal(reopenSeedCalls, 0);
    await dev2.read(4096, probe);
    assert.equal(probe[0], 0xab);
    await dev2.close();
  }

  // 2. worker-sync-access-handle path
  {
    let backing = new Uint8Array(0);
    let openHandles = 0;
    let terminatedWorkers = 0;
    const origWorker = globalThis.Worker;
    const origSelf = globalThis.self;
    const origNav = globalThis.navigator;

    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        storage: {
          async getDirectory() {
            return {
              async getFileHandle() {
                return {
                  async createSyncAccessHandle() {
                    openHandles += 1;
                    return {
                      getSize: () => backing.byteLength,
                      truncate(sz) {
                        const next = new Uint8Array(sz);
                        next.set(backing.subarray(0, Math.min(backing.byteLength, sz)), 0);
                        backing = next;
                      },
                      read(buf, { at }) {
                        const slice = backing.subarray(at, at + buf.byteLength);
                        buf.set(slice, 0);
                        return slice.byteLength;
                      },
                      write(buf, { at }) {
                        if (at + buf.byteLength > backing.byteLength) {
                          const grown = new Uint8Array(at + buf.byteLength);
                          grown.set(backing, 0);
                          backing = grown;
                        }
                        backing.set(buf, at);
                        return buf.byteLength;
                      },
                      flush() {},
                      close() {
                        openHandles -= 1;
                      },
                    };
                  },
                };
              },
            };
          },
        },
      },
    });

    const workerMod = await import("@wasys-dev/web-devices/display/opfs-block-worker.js?recover=1");
    globalThis.Worker = class MockSeedRecoverWorker {
      constructor() {
        this.onmessage = null;
        this.onerror = null;
        this.terminated = false;
      }
      postMessage(msg) {
        if (this.terminated) return;
        globalThis.self = {
          postMessage: (reply) => this.onmessage?.({ data: reply }),
        };
        void workerMod.handleOpfsWorkerMessage(msg);
      }
      terminate() {
        this.terminated = true;
        terminatedWorkers += 1;
      }
    };

    try {
      await assert.rejects(
        () =>
          createOpfsBlockDevice({
            name: "recover-worker.img",
            capacity: DISK_BYTES,
            workerUrl: "mock://opfs-worker.js",
            seedChunkReader: async (off, len) => {
              if (off >= CHUNK_BYTES) throw new Error("worker chunk 2 read failed");
              return new Uint8Array(len).fill(1);
            },
          }),
        /worker chunk 2 read failed/,
      );
      assert.equal(openHandles, 0);
      assert.equal(terminatedWorkers, 1);
      assert.notEqual(backing.byteLength, DISK_BYTES);

      let workerSeedCalls = 0;
      const dev = await createOpfsBlockDevice({
        name: "recover-worker.img",
        capacity: DISK_BYTES,
        workerUrl: "mock://opfs-worker.js",
        seedChunkReader: async (off, len) => {
          workerSeedCalls += 1;
          return new Uint8Array(len).fill(off === 0 ? 1 : 2);
        },
      });
      assert.equal(workerSeedCalls, 2);
      const probe = new Uint8Array(512);
      await dev.read(CHUNK_BYTES, probe);
      assert.equal(probe[0], 2);

      await dev.write(4096, new Uint8Array(512).fill(0xcd));
      await dev.close();
      assert.equal(openHandles, 0);

      let reopenWorkerSeedCalls = 0;
      const dev2 = await createOpfsBlockDevice({
        name: "recover-worker.img",
        capacity: DISK_BYTES,
        workerUrl: "mock://opfs-worker.js",
        seedChunkReader: async () => {
          reopenWorkerSeedCalls += 1;
          return new Uint8Array(CHUNK_BYTES);
        },
      });
      assert.equal(reopenWorkerSeedCalls, 0);
      await dev2.read(4096, probe);
      assert.equal(probe[0], 0xcd);
      await dev2.close();
    } finally {
      if (origWorker === undefined) delete globalThis.Worker;
      else globalThis.Worker = origWorker;
      if (origSelf === undefined) delete globalThis.self;
      else globalThis.self = origSelf;
      if (origNav === undefined) delete globalThis.navigator;
      else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
    }
  }
});

test("OpfsBlockDevice retries transient NoModificationAllowedError on 2-round reopen and deduplicates concurrent close()", async () => {
  let backing = new Uint8Array(0);
  let openHandles = 0;
  let createHandleCalls = 0;
  let flushFailOnce = false;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          createHandleCalls += 1;
          if (createHandleCalls === 2 || createHandleCalls === 3) {
            const err = new Error("Access Handles cannot be created right now");
            err.name = "NoModificationAllowedError";
            throw err;
          }
          openHandles += 1;
          let handleClosed = false;
          return {
            getSize() {
              return backing.byteLength;
            },
            truncate(newSize) {
              if (handleClosed) throw new Error("closed");
              const next = new Uint8Array(newSize);
              next.set(backing.subarray(0, Math.min(backing.byteLength, newSize)));
              backing = next;
            },
            read(target, { at = 0 } = {}) {
              if (handleClosed) throw new Error("closed");
              const slice = backing.subarray(at, Math.min(backing.byteLength, at + target.byteLength));
              target.set(slice, 0);
              return slice.byteLength;
            },
            write(source, { at = 0 } = {}) {
              if (handleClosed) throw new Error("closed");
              if (flushFailOnce) {
                flushFailOnce = false;
                throw new Error("simulated write failure during close");
              }
              if (at + source.byteLength > backing.byteLength) {
                const next = new Uint8Array(at + source.byteLength);
                next.set(backing);
                backing = next;
              }
              backing.set(source, at);
              return source.byteLength;
            },
            flush() {},
            close() {
              if (!handleClosed) {
                handleClosed = true;
                openHandles -= 1;
              }
            },
          };
        },
      };
    },
  };

  // Round 1: open, write dirty data, call concurrent close() twice -> single flush & clean close
  const dev1 = await createOpfsBlockDevice({
    name: "two-round.img",
    capacity: 65536,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  await dev1.write(0, new Uint8Array(512).fill(0x5a));
  await Promise.all([dev1.close(), dev1.close()]);
  assert.equal(openHandles, 0);
  assert.equal(dev1.getStats().flushes, 1);

  // Round 2: rapid reopen hits 2 transient NoModificationAllowedError then succeeds and sees Round 1 data
  const dev2 = await createOpfsBlockDevice({
    name: "two-round.img",
    capacity: 65536,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  assert.equal(createHandleCalls, 4);
  assert.equal(openHandles, 1);
  const readBuf = new Uint8Array(512);
  await dev2.read(0, readBuf);
  assert.equal(readBuf[0], 0x5a);

  // Even if dirty flush fails during close(), syncHandle must still be closed cleanly
  await dev2.write(512, new Uint8Array(512).fill(0x7b));
  flushFailOnce = true;
  await assert.rejects(() => dev2.close(), /simulated write failure during close/);
  assert.equal(openHandles, 0);
  assert.equal(dev2.getStats().closed, true);
});

test("OpfsBlockDevice writable-stream recovers from interrupted seed without committing full capacity", async () => {
  const DISK_BYTES = 8 * 1024 * 1024;
  const CHUNK_BYTES = 4 * 1024 * 1024;
  let committed = new Uint8Array(0);
  let abortCount = 0;

  const storageRoot = {
    async getFileHandle() {
      return {
        async getFile() {
          return {
            get size() {
              return committed.byteLength;
            },
            slice(start, end) {
              return {
                async arrayBuffer() {
                  return committed.slice(start, end).buffer;
                },
              };
            },
          };
        },
        async createWritable() {
          let staging = committed.slice();
          let finished = false;
          return {
            async truncate(size) {
              const next = new Uint8Array(size);
              next.set(staging.subarray(0, Math.min(staging.byteLength, size)));
              staging = next;
            },
            async write({ position = 0, data }) {
              const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
              if (position + bytes.byteLength > staging.byteLength) {
                const next = new Uint8Array(position + bytes.byteLength);
                next.set(staging);
                staging = next;
              }
              staging.set(bytes, position);
            },
            async abort() {
              abortCount += 1;
              finished = true;
            },
            async close() {
              if (!finished) {
                committed = staging;
                finished = true;
              }
            },
          };
        },
      };
    },
  };

  await assert.rejects(
    () =>
      createOpfsBlockDevice({
        name: "writable-recover.img",
        capacity: DISK_BYTES,
        storageRoot,
        seedChunkReader: async (off, len) => {
          if (off >= CHUNK_BYTES) throw new Error("writable chunk 2 failed");
          return new Uint8Array(len).fill(0x33);
        },
      }),
    /writable chunk 2 failed/,
  );
  assert.equal(abortCount, 1);
  assert.notEqual(committed.byteLength, DISK_BYTES);

  // Round 2 reopen must detect partial seed and re-seed cleanly
  let seedCalls = 0;
  const dev = await createOpfsBlockDevice({
    name: "writable-recover.img",
    capacity: DISK_BYTES,
    storageRoot,
    seedChunkReader: async (off, len) => {
      seedCalls += 1;
      return new Uint8Array(len).fill(off === 0 ? 0x11 : 0x22);
    },
  });
  assert.equal(seedCalls, 2);
  const probe = new Uint8Array(512);
  await dev.read(CHUNK_BYTES, probe);
  assert.equal(probe[0], 0x22);
  await dev.close();
});

test("OpfsBlockDevice writable-stream reset:true zeroes existing data without seedBytes", async () => {
  let committed = new Uint8Array(0);
  const storageRoot = {
    async getFileHandle() {
      return {
        async getFile() {
          return {
            get size() {
              return committed.byteLength;
            },
            slice(start, end) {
              return {
                async arrayBuffer() {
                  return committed.slice(start, end).buffer;
                },
              };
            },
          };
        },
        async createWritable() {
          let staging = committed.slice();
          return {
            async truncate(size) {
              const next = new Uint8Array(size);
              next.set(staging.subarray(0, Math.min(staging.byteLength, size)));
              staging = next;
            },
            async write({ position = 0, data }) {
              const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
              if (position + bytes.byteLength > staging.byteLength) {
                const next = new Uint8Array(position + bytes.byteLength);
                next.set(staging);
                staging = next;
              }
              staging.set(bytes, position);
            },
            async close() {
              committed = staging;
            },
          };
        },
      };
    },
  };

  const dev1 = await createOpfsBlockDevice({
    name: "reset-writable.img",
    capacity: 16384,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  await dev1.write(512, new Uint8Array(1024).fill(0xab));
  await dev1.close();

  // Reopen with reset:true and no seed must wipe old data to zeroes
  const dev2 = await createOpfsBlockDevice({
    name: "reset-writable.img",
    capacity: 16384,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
    reset: true,
  });
  const buf = new Uint8Array(1024);
  await dev2.read(512, buf);
  assert.ok(buf.every((b) => b === 0));
  await dev2.close();
});

test("OpfsBlockDevice 3-round partial-chunk writes, explicit flush, and reset semantics under lock contention", async () => {
  let backing = new Uint8Array(0);
  let openHandles = 0;
  let createCalls = 0;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          createCalls += 1;
          if (createCalls === 2 || createCalls === 4) {
            const err = new Error("NoModificationAllowedError");
            err.name = "NoModificationAllowedError";
            throw err;
          }
          openHandles += 1;
          let closed = false;
          return {
            getSize() {
              return backing.byteLength;
            },
            truncate(sz) {
              if (closed) throw new Error("closed");
              const next = new Uint8Array(sz);
              next.set(backing.subarray(0, Math.min(backing.byteLength, sz)));
              backing = next;
            },
            read(target, { at = 0 } = {}) {
              if (closed) throw new Error("closed");
              const slice = backing.subarray(at, Math.min(backing.byteLength, at + target.byteLength));
              target.set(slice, 0);
              return slice.byteLength;
            },
            write(source, { at = 0 } = {}) {
              if (closed) throw new Error("closed");
              if (at + source.byteLength > backing.byteLength) {
                const next = new Uint8Array(at + source.byteLength);
                next.set(backing);
                backing = next;
              }
              backing.set(source, at);
              return source.byteLength;
            },
            flush() {},
            close() {
              if (!closed) {
                closed = true;
                openHandles -= 1;
              }
            },
          };
        },
      };
    },
  };

  // Round 1: unaligned cross-page partial-chunk write + explicit flush + close
  const dev1 = await createOpfsBlockDevice({
    name: "three-round.img",
    capacity: 32768,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  await dev1.write(3584, new Uint8Array(1024).fill(0x41)); // spans page 0 tail + page 1 head
  await dev1.flush();
  assert.equal(dev1.getStats().dirtyPageCount, 0);
  await dev1.close();
  assert.equal(openHandles, 0);

  // Round 2: reopen with lock contention, verify Round 1 bytes, write another span, close
  const dev2 = await createOpfsBlockDevice({
    name: "three-round.img",
    capacity: 32768,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  const check = new Uint8Array(1024);
  await dev2.read(3584, check);
  assert.ok(check.every((b) => b === 0x41));
  await dev2.write(8192, new Uint8Array(512).fill(0x52));
  await dev2.close();
  assert.equal(openHandles, 0);

  // Round 3: reopen with reset:true under lock contention -> all bytes zeroed
  const dev3 = await createOpfsBlockDevice({
    name: "three-round.img",
    capacity: 32768,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
    reset: true,
  });
  await dev3.read(3584, check);
  assert.ok(check.every((b) => b === 0));
  const check2 = new Uint8Array(512);
  await dev3.read(8192, check2);
  assert.ok(check2.every((b) => b === 0));
  await dev3.close();
  assert.equal(openHandles, 0);
  assert.equal(createCalls, 5);
});

test("OpfsBlockDevice releases transient seed buffers and pageCache references across close/reopen rounds", async () => {
  let backing = new Uint8Array(0);
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate(sz) {
              const next = new Uint8Array(sz);
              next.set(backing.subarray(0, Math.min(backing.byteLength, sz)));
              backing = next;
            },
            read(target, { at = 0 } = {}) {
              const slice = backing.subarray(at, Math.min(backing.byteLength, at + target.byteLength));
              target.set(slice, 0);
              return slice.byteLength;
            },
            write(source, { at = 0 } = {}) {
              if (at + source.byteLength > backing.byteLength) {
                const next = new Uint8Array(at + source.byteLength);
                next.set(backing);
                backing = next;
              }
              backing.set(source, at);
              return source.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  let initial = new Uint8Array(65536).fill(0x2a);
  const dev = await createOpfsBlockDevice({
    name: "release-seed.img",
    capacity: 65536,
    initialImage: initial,
    sectorSize: 512,
    pageSize: 4096,
    storageRoot,
  });
  initial = null;

  assert.equal(dev.getStats().seededFromInitial, true);
  assert.equal(dev.getStats().cachedPages, 0);

  const probe = new Uint8Array(512);
  await dev.read(0, probe);
  assert.equal(probe[0], 0x2a);
  assert.equal(dev.getStats().cachedPages, 1);

  await dev.close();
  assert.equal(dev.getStats().closed, true);
  assert.equal(dev.getStats().cachedPages, 0);
  assert.equal(dev.getStats().dirtyPageCount, 0);
  assert.equal(dev.getStats().dirtySectorCount, 0);
});

test("OpfsBlockDevice worker backend cleans up workerPending on postMessage throw and terminates on close error", async () => {
  const origWorker = globalThis.Worker;
  let terminated = 0;
  let throwOnRead = false;
  let failClose = false;

  globalThis.Worker = class MockWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
    }
    postMessage(msg) {
      if (msg.op === "read" && throwOnRead) {
        throw new Error("postMessage clone failure");
      }
      queueMicrotask(() => {
        if (msg.op === "open") {
          this.onmessage?.({ data: { id: msg.id, ok: true, existingSize: msg.totalBytes, needsSeed: false } });
        } else if (msg.op === "flush") {
          this.onmessage?.({ data: { id: msg.id, ok: true } });
        } else if (msg.op === "close") {
          if (failClose) {
            this.onmessage?.({ data: { id: msg.id, ok: false, error: "worker close failed" } });
          } else {
            this.onmessage?.({ data: { id: msg.id, ok: true } });
          }
        }
      });
    }
    terminate() {
      terminated += 1;
    }
  };

  try {
    const dev = await createOpfsBlockDevice({
      name: "worker-err.img",
      capacity: 16384,
      sectorSize: 512,
      pageSize: 4096,
      workerUrl: "mock://worker.js",
    });

    throwOnRead = true;
    await assert.rejects(() => dev.read(0, new Uint8Array(512)), /postMessage clone failure/);

    failClose = true;
    await assert.rejects(() => dev.close(), /worker close failed/);
    assert.equal(terminated, 1);
    assert.equal(dev.getStats().closed, true);
  } finally {
    if (origWorker === undefined) delete globalThis.Worker;
    else globalThis.Worker = origWorker;
  }
});

test("OpfsBlockWorker idempotent close, negative read/write bounds, and abortSeed cleanup on close throw", async () => {
  const { handleOpfsWorkerMessage } = await import("@wasys-dev/web-devices/display/opfs-block-worker.js");
  const origSelf = globalThis.self;
  const origNavDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const replies = [];
  let handleClosed = 0;

  globalThis.self = {
    postMessage(msg) {
      replies.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  let size = 4096;
                  return {
                    getSize: () => size,
                    truncate: (n) => { size = n; },
                    flush: () => {},
                    read: () => 0,
                    write: (v) => v.byteLength,
                    close: () => {
                      handleClosed += 1;
                      throw new Error("syncHandle.close boom");
                    },
                  };
                },
              };
            },
          };
        },
      },
    },
    configurable: true,
    writable: true,
  });

  try {
    // 1. Idempotent close when not open must succeed cleanly
    await handleOpfsWorkerMessage({ id: 1, op: "close" });
    assert.deepEqual(replies.at(-1), { id: 1, ok: true });

    // 2. Open, reject negative read length without 4 GiB alloc, and reject negative write offset
    await handleOpfsWorkerMessage({ id: 2, op: "open", name: "w.img", totalBytes: 4096 });
    assert.equal(replies.at(-1).ok, true);

    await handleOpfsWorkerMessage({ id: 3, op: "read", offset: 0, length: -1 });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /non-negative safe integer/);

    await handleOpfsWorkerMessage({ id: 4, op: "write", offset: -4, buffer: new Uint8Array(4) });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /non-negative safe integer/);

    // 3. abortSeed clears syncHandle even if syncHandle.close() throws; subsequent close() is idempotent
    await handleOpfsWorkerMessage({ id: 5, op: "abortSeed" });
    assert.equal(handleClosed, 1);
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /syncHandle\.close boom/);

    await handleOpfsWorkerMessage({ id: 6, op: "close" });
    assert.deepEqual(replies.at(-1), { id: 6, ok: true });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNavDesc) Object.defineProperty(globalThis, "navigator", origNavDesc);
    else delete globalThis.navigator;
  }
});

test("OpfsBlockDevice skips redundant syncHandle.flush() during dirty-page LRU evictions and flushes on explicit flush/close", async () => {
  let flushCalls = 0;
  let writeCalls = 0;
  const pageSize = 4096;
  const capacity = pageSize * 6;
  const backing = new Uint8Array(capacity);

  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => capacity,
            truncate() {},
            read(dst, { at }) {
              dst.set(backing.subarray(at, at + dst.byteLength));
              return dst.byteLength;
            },
            write(src, { at }) {
              writeCalls += 1;
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {
              flushCalls += 1;
            },
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "evict-no-fsync.img",
    capacity,
    sectorSize: 512,
    pageSize,
    maxCachedBytes: pageSize * 2,
    storageRoot,
  });

  // Write 5 distinct pages (cache holds 2 -> 3 dirty evictions)
  for (let p = 0; p < 5; p++) {
    const buf = new Uint8Array(pageSize);
    buf.fill(p + 1);
    await dev.write(p * pageSize, buf);
  }
  assert.equal(dev.getStats().evictions, 3);
  assert.equal(writeCalls, 3);
  assert.equal(flushCalls, 0);

  // Explicit flush triggers syncHandle.flush() once
  await dev.flush();
  assert.equal(flushCalls, 1);

  // Re-read all 5 pages to verify evicted + flushed data is intact
  for (let p = 0; p < 5; p++) {
    const out = new Uint8Array(pageSize);
    await dev.read(p * pageSize, out);
    assert.equal(out[0], p + 1);
    assert.equal(out[pageSize - 1], p + 1);
  }
  await dev.close();
});

test("OpfsBlockDevice concurrent read/write waits for in-flight dirty LRU eviction writeback", async () => {
  const pageSize = 4096;
  const capacity = pageSize * 4;
  const backing = new Uint8Array(capacity);
  const rpcLog = [];
  const OriginalWorker = globalThis.Worker;
  globalThis.Worker = class DelayedWriteWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
    }
    postMessage(msg) {
      const reply = (payload, delay = 0) => {
        setTimeout(() => this.onmessage?.({ data: payload }), delay);
      };
      const { id, op } = msg;
      if (op === "open") {
        reply({ id, ok: true, existingSize: capacity, needsSeed: false });
      } else if (op === "write") {
        rpcLog.push(`write:${msg.offset}:start`);
        const bytes = new Uint8Array(msg.buffer);
        const delay = msg.offset === 0 ? 25 : 0;
        setTimeout(() => {
          backing.set(bytes, msg.offset);
          rpcLog.push(`write:${msg.offset}:done`);
          this.onmessage?.({ data: { id, ok: true, bytesWritten: bytes.byteLength } });
        }, delay);
      } else if (op === "read") {
        rpcLog.push(`read:${msg.offset}`);
        const slice = backing.slice(msg.offset, msg.offset + msg.length);
        reply({ id, ok: true, buffer: slice.buffer, bytesRead: slice.byteLength });
      } else if (op === "flush" || op === "close") {
        reply({ id, ok: true });
      }
    }
    terminate() {}
  };

  try {
    const dev = await createOpfsBlockDevice({
      name: "concurrent-evict.img",
      capacity,
      sectorSize: 512,
      pageSize,
      maxCachedBytes: pageSize * 2,
    });

    // Populate cache with dirty pages 0 and 1.
    await dev.write(0, new Uint8Array(pageSize).fill(0xaa));
    await dev.write(pageSize, new Uint8Array(pageSize).fill(0xbb));

    // Trigger dirty LRU eviction of page 0 ({ sync: false }) while writing page 2,
    // then immediately issue a concurrent read AND partial write on page 0 before
    // the 25ms delayed worker writeback completes.
    const writePage2 = dev.write(pageSize * 2, new Uint8Array(pageSize).fill(0xcc));
    const readPage0Out = new Uint8Array(pageSize);
    const concurrentReadPage0 = dev.read(0, readPage0Out);
    const concurrentWritePage0Tail = dev.write(512, new Uint8Array(512).fill(0xdd));

    await Promise.all([writePage2, concurrentReadPage0, concurrentWritePage0Tail]);

    // Concurrent read must not observe stale 0x00 bytes from backing; it sees 0xaa
    // (or 0xdd at [512..1024) if ordered after the concurrent write).
    assert.equal(readPage0Out[0], 0xaa);
    assert.equal(rpcLog.indexOf("write:0:done") < rpcLog.indexOf("read:0"), true);

    await dev.flush();
    const finalPage0 = new Uint8Array(pageSize);
    await dev.read(0, finalPage0);
    assert.equal(finalPage0[0], 0xaa);
    assert.equal(finalPage0[512], 0xdd);

    await dev.close();
  } finally {
    if (OriginalWorker === undefined) delete globalThis.Worker;
    else globalThis.Worker = OriginalWorker;
  }
});

test("OpfsBlockDevice handles 4 GiB boundary offsets without 32-bit shift truncation", async () => {
  const pageSize = 4096;
  const sectorSize = 512;
  const capacity = 4 * 1024 * 1024 * 1024; // 4 GiB (MAX_OPFS_DISK_BYTES)
  const sparsePages = new Map();

  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => capacity,
            truncate() {},
            read(dst, { at }) {
              let done = 0;
              while (done < dst.byteLength) {
                const pos = at + done;
                const p = Math.floor(pos / pageSize);
                const off = pos - p * pageSize;
                const chunk = Math.min(dst.byteLength - done, pageSize - off);
                const page = sparsePages.get(p);
                if (page) {
                  dst.set(page.subarray(off, off + chunk), done);
                } else {
                  dst.fill(0, done, done + chunk);
                }
                done += chunk;
              }
              return dst.byteLength;
            },
            write(src, { at }) {
              let done = 0;
              while (done < src.byteLength) {
                const pos = at + done;
                const p = Math.floor(pos / pageSize);
                const off = pos - p * pageSize;
                const chunk = Math.min(src.byteLength - done, pageSize - off);
                let page = sparsePages.get(p);
                if (!page) {
                  page = new Uint8Array(pageSize);
                  sparsePages.set(p, page);
                }
                page.set(src.subarray(done, done + chunk), off);
                done += chunk;
              }
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "4gb-boundary.img",
    capacity,
    sectorSize,
    pageSize,
    maxCachedBytes: pageSize * 2,
    storageRoot,
  });

  // Write page 0 first so we can verify high offsets near 4 GiB do not alias page 0.
  await dev.write(0, new Uint8Array(pageSize).fill(0x11));

  const offsetNear4GiB = capacity - pageSize * 2;
  const offsetLastSector = capacity - sectorSize;

  // Full-page write miss and partial-page write at the 4 GiB boundary.
  await dev.write(offsetNear4GiB, new Uint8Array(pageSize).fill(0x44));
  await dev.write(offsetLastSector, new Uint8Array(sectorSize).fill(0x55));

  const stats = dev.getStats();
  assert.equal(stats.evictions, 1);
  assert.equal(stats.dirtySectorCount, pageSize / sectorSize + 1);

  await dev.flush();
  assert.equal(sparsePages.has(0), true);
  assert.equal(sparsePages.has(Math.floor(offsetNear4GiB / pageSize)), true);
  assert.equal(sparsePages.has(Math.floor(offsetLastSector / pageSize)), true);

  const p0Out = new Uint8Array(pageSize);
  const pNearOut = new Uint8Array(pageSize);
  const pLastOut = new Uint8Array(sectorSize);
  await dev.read(0, p0Out);
  await dev.read(offsetNear4GiB, pNearOut);
  await dev.read(offsetLastSector, pLastOut);

  assert.equal(p0Out[0], 0x11);
  assert.equal(pNearOut[0], 0x44);
  assert.equal(pNearOut[pageSize - 1], 0x44);
  assert.equal(pLastOut[0], 0x55);
  assert.equal(pLastOut[sectorSize - 1], 0x55);

  await dev.close();
});

test("OpfsBlockDevice avoids truncate(capacity) pre-sizing on sparse/unwritten tails and serves past-EOF reads as zeros", async () => {
  const DISK_BYTES = 8 * 1024 * 1024;
  const CHUNK_BYTES = 4 * 1024 * 1024;
  const truncateCalls = [];
  let backing = new Uint8Array(0);

  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate(sz) {
              truncateCalls.push(sz);
              const next = new Uint8Array(sz);
              next.set(backing.subarray(0, Math.min(backing.byteLength, sz)), 0);
              backing = next;
            },
            read(buf, { at }) {
              if (at >= backing.byteLength) return 0;
              const slice = backing.subarray(at, Math.min(backing.byteLength, at + buf.byteLength));
              buf.set(slice, 0);
              return slice.byteLength;
            },
            write(buf, { at }) {
              if (at + buf.byteLength > backing.byteLength) {
                const grown = new Uint8Array(at + buf.byteLength);
                grown.set(backing, 0);
                backing = grown;
              }
              backing.set(buf, at);
              return buf.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  // 1. Unseeded sparse open must not pre-allocate capacity.
  const unseeded = await createOpfsBlockDevice({
    name: "sparse-empty.img",
    capacity: DISK_BYTES,
    storageRoot,
  });
  assert.deepEqual(truncateCalls, []);
  assert.equal(backing.byteLength, 0);
  const zeroProbe = new Uint8Array(512).fill(0xff);
  assert.equal(await unseeded.read(CHUNK_BYTES + 4096, zeroProbe), 512);
  assert.equal(zeroProbe.every((b) => b === 0), true);
  assert.equal(backing.byteLength, 0);
  await unseeded.close();

  // 2. Seeded disk with an all-zero tail skips truncate(capacity) and serves tail reads as zeros.
  const seed = new Uint8Array(DISK_BYTES);
  seed.fill(0x5a, 0, CHUNK_BYTES);
  const seeded = await createOpfsBlockDevice({
    name: "sparse-tail.img",
    capacity: DISK_BYTES,
    initialImage: seed,
    storageRoot,
  });
  assert.equal(seeded.getStats().seedSkippedZeroChunks, 1);
  assert.deepEqual(truncateCalls, []);
  assert.equal(backing.byteLength, CHUNK_BYTES);

  const headOut = new Uint8Array(512);
  const tailOut = new Uint8Array(512).fill(0xff);
  assert.equal(await seeded.read(0, headOut), 512);
  assert.equal(headOut[0], 0x5a);
  assert.equal(await seeded.read(CHUNK_BYTES + 8192, tailOut), 512);
  assert.equal(tailOut.every((b) => b === 0), true);
  assert.equal(backing.byteLength, CHUNK_BYTES);
  await seeded.close();
});

test("OpfsBlockDevice and OpfsBlockWorker track dirtySinceFlush to skip flush() on clean handles", async () => {
  // 1. OpfsBlockDevice sync-access-handle clean flush skip
  let syncFlushCalls = 0;
  const capacity = 65536;
  const backing = new Uint8Array(capacity);
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate() {},
            read(dst, { at }) {
              dst.set(backing.subarray(at, at + dst.byteLength));
              return dst.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {
              syncFlushCalls += 1;
            },
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "clean-flush.img",
    capacity,
    storageRoot,
  });
  await dev.flush();
  assert.equal(syncFlushCalls, 0);
  assert.equal(dev.getStats().skippedFlushes, 1);
  assert.equal(dev.getStats().dirtySinceFlush, false);

  await dev.write(0, new Uint8Array(512).fill(0x3c));
  await dev.flush();
  assert.equal(syncFlushCalls, 1);
  assert.equal(dev.getStats().dirtySinceFlush, false);

  // Subsequent flush and close on clean handle skip syncHandle.flush().
  await dev.flush();
  assert.equal(syncFlushCalls, 1);
  assert.equal(dev.getStats().skippedFlushes, 2);
  await dev.close();
  assert.equal(syncFlushCalls, 1);

  // 2. OpfsBlockWorker clean flush skip & past-EOF zero read without stale scratch leakage
  let workerFlushCalls = 0;
  let workerBacking = new Uint8Array(4096).fill(0x77);
  const messages = [];
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  globalThis.self = {
    postMessage(msg) {
      messages.push(msg);
    },
  };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle() {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => workerBacking.byteLength,
                    truncate(sz) {
                      const next = new Uint8Array(sz);
                      next.set(workerBacking.subarray(0, Math.min(workerBacking.byteLength, sz)), 0);
                      workerBacking = next;
                    },
                    read(buf, { at }) {
                      if (at >= workerBacking.byteLength) return 0;
                      const slice = workerBacking.subarray(at, Math.min(workerBacking.byteLength, at + buf.byteLength));
                      buf.set(slice, 0);
                      return slice.byteLength;
                    },
                    write(buf, { at }) {
                      if (at + buf.byteLength > workerBacking.byteLength) {
                        const grown = new Uint8Array(at + buf.byteLength);
                        grown.set(workerBacking, 0);
                        workerBacking = grown;
                      }
                      workerBacking.set(buf, at);
                      return buf.byteLength;
                    },
                    flush() {
                      workerFlushCalls += 1;
                    },
                    close() {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import("@wasys-dev/web-devices/display/opfs-block-worker.js?cleanflush=1");
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "w-clean.img", totalBytes: 16384, sparse: true });
    await handleOpfsWorkerMessage({ id: 2, op: "flush" });
    assert.equal(workerFlushCalls, 0);
    assert.equal(messages[1].skipped, true);

    // Read non-zero head into scratch, then read past EOF -> must be all zeros, not stale 0x77.
    await handleOpfsWorkerMessage({ id: 3, op: "read", offset: 0, length: 512 });
    await handleOpfsWorkerMessage({ id: 4, op: "read", offset: 8192, length: 512 });
    assert.equal(new Uint8Array(messages[2].buffer)[0], 0x77);
    assert.equal(new Uint8Array(messages[3].buffer).every((b) => b === 0), true);
    assert.equal(messages[3].bytesRead, 0);

    // Write marks dirty, flush syncs once, close skips redundant flush.
    await handleOpfsWorkerMessage({ id: 5, op: "write", offset: 0, buffer: new Uint8Array(512).fill(0xaa).buffer });
    await handleOpfsWorkerMessage({ id: 6, op: "flush" });
    assert.equal(workerFlushCalls, 1);
    assert.equal(messages[5].skipped, false);
    await handleOpfsWorkerMessage({ id: 7, op: "close" });
    assert.equal(workerFlushCalls, 1);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});


test("OpfsBlockDevice tracks snapshot uid and monotonic writeGeneration across sealSnapshot() and writes", async () => {
  const capacity = 65536;
  const backing = new Uint8Array(capacity);
  let flushCalls = 0;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate() {},
            read(dst, { at }) {
              dst.set(backing.subarray(at, at + dst.byteLength));
              return dst.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {
              flushCalls += 1;
            },
            close() {},
          };
        },
      };
    },
  };

  // 1. Default generated uid + initial writeGeneration = 0
  const devAuto = await createOpfsBlockDevice({
    name: "snap-auto.img",
    capacity,
    storageRoot,
  });
  const s0 = devAuto.getSnapshotState();
  assert.equal(typeof s0.uid, "string");
  assert.ok(s0.uid.length > 0);
  assert.equal(s0.writeGeneration, 0);
  assert.equal(s0.capacity, capacity);
  assert.equal(s0.dirtySinceFlush, false);
  assert.equal(s0.sealed, false);
  await devAuto.close();

  // 2. Explicit uid + writeGeneration across seal -> write -> seal -> writeZeroes -> seal
  const dev = await createOpfsBlockDevice({
    name: "snap-explicit.img",
    capacity,
    storageRoot,
    uid: "disk-uid-199",
    writeGeneration: 5,
  });
  assert.equal(dev.getSnapshotState().uid, "disk-uid-199");
  assert.equal(dev.getSnapshotState().writeGeneration, 5);

  // Writes before first sealSnapshot() keep writeGeneration at 5
  await dev.write(0, new Uint8Array(512).fill(0x11));
  await dev.write(512, new Uint8Array(512).fill(0x22));
  assert.equal(dev.getSnapshotState().writeGeneration, 5);

  // sealSnapshot() flushes dirty pages and returns { uid, writeGeneration }
  const snap1 = await dev.sealSnapshot();
  assert.deepEqual(snap1, { uid: "disk-uid-199", writeGeneration: 5 });
  assert.equal(flushCalls, 1);
  assert.equal(dev.getSnapshotState().sealed, true);
  assert.equal(dev.getSnapshotState().dirtySinceFlush, false);

  // Repeated sealSnapshot() without writes does not advance writeGeneration or re-flush
  const snap1b = await dev.sealSnapshot();
  assert.deepEqual(snap1b, { uid: "disk-uid-199", writeGeneration: 5 });
  assert.equal(flushCalls, 1);

  // 0-byte write does not advance writeGeneration
  assert.equal(await dev.write(0, new Uint8Array(0)), 0);
  assert.equal(dev.getSnapshotState().writeGeneration, 5);
  assert.equal(dev.getSnapshotState().sealed, true);

  // Non-empty write after sealSnapshot() increments writeGeneration before mutating disk
  await dev.write(0, new Uint8Array(512).fill(0x33));
  assert.equal(dev.getSnapshotState().writeGeneration, 6);
  assert.equal(dev.getSnapshotState().sealed, false);

  const snap2 = await dev.sealSnapshot();
  assert.deepEqual(snap2, { uid: "disk-uid-199", writeGeneration: 6 });
  assert.equal(flushCalls, 2);

  // writeZeroes after sealSnapshot() also increments writeGeneration
  await dev.writeZeroes(512, 512);
  assert.equal(dev.getSnapshotState().writeGeneration, 7);
  assert.equal(dev.getStats().writeGeneration, 7);

  await dev.close();
  await assert.rejects(() => dev.sealSnapshot(), /closed/);
});


test("OpfsBlockDevice synchronizes uid and writeGeneration across OpfsBlockWorker get_snapshot_state and seal_snapshot RPCs", async () => {
  const origWorker = globalThis.Worker;
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const files = new Map();
  const rpcLog = [];

  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle(name, opts = {}) {
              if (!files.has(name)) {
                if (!opts.create) throw new Error(`NotFoundError: ${name}`);
                files.set(name, new Uint8Array(0));
              }
              return {
                async getFile() {
                  const buf = files.get(name) ?? new Uint8Array(0);
                  return {
                    size: buf.byteLength,
                    async text() {
                      return new TextDecoder().decode(buf);
                    },
                  };
                },
                async createWritable() {
                  let pending = new Uint8Array(0);
                  return {
                    async truncate() {},
                    async write(data) {
                      pending = typeof data === "string" ? new TextEncoder().encode(data) : new Uint8Array(data);
                    },
                    async close() {
                      files.set(name, pending);
                    },
                  };
                },
                async createSyncAccessHandle() {
                  return {
                    getSize: () => (files.get(name) ?? new Uint8Array(0)).byteLength,
                    truncate(sz) {
                      const cur = files.get(name) ?? new Uint8Array(0);
                      const next = new Uint8Array(sz);
                      next.set(cur.subarray(0, Math.min(cur.byteLength, sz)), 0);
                      files.set(name, next);
                    },
                    read(dst, { at }) {
                      const cur = files.get(name) ?? new Uint8Array(0);
                      if (at >= cur.byteLength) return 0;
                      const slice = cur.subarray(at, Math.min(cur.byteLength, at + dst.byteLength));
                      dst.set(slice, 0);
                      return slice.byteLength;
                    },
                    write(src, { at }) {
                      let cur = files.get(name) ?? new Uint8Array(0);
                      if (at + src.byteLength > cur.byteLength) {
                        const grown = new Uint8Array(at + src.byteLength);
                        grown.set(cur, 0);
                        cur = grown;
                      }
                      cur.set(src, at);
                      files.set(name, cur);
                      return src.byteLength;
                    },
                    flush() {},
                    close() {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  const workerMod = await import(`${OPFS_BLOCK_WORKER_URL}?syncdev=${Date.now()}`);
  globalThis.Worker = class SyncSnapWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
    }
    postMessage(msg) {
      rpcLog.push(msg.op);
      globalThis.self = {
        postMessage: (reply) => queueMicrotask(() => this.onmessage?.({ data: reply })),
      };
      workerMod.handleOpfsWorkerMessage(msg);
    }
    terminate() {}
  };

  try {
    const dev1 = await createOpfsBlockDevice({
      name: "sync-snap.img",
      capacity: 16384,
      uid: "sync-uid-200b",
    });
    await dev1.write(0, new Uint8Array(512).fill(0x42));
    const snap1 = await dev1.sealSnapshot();
    assert.deepEqual(snap1, { uid: "sync-uid-200b", writeGeneration: 0 });
    assert.ok(rpcLog.includes("seal_snapshot"));

    await dev1.write(512, new Uint8Array(512).fill(0x43));
    const state1 = await dev1.getSnapshotStateAsync();
    assert.equal(state1.uid, "sync-uid-200b");
    assert.equal(state1.writeGeneration, 1);
    assert.equal(state1.dirtySinceFlush, true);
    assert.ok(rpcLog.includes("get_snapshot_state"));

    const snap2 = await dev1.sealSnapshot();
    assert.deepEqual(snap2, { uid: "sync-uid-200b", writeGeneration: 1 });
    await dev1.close();

    // Reopen without explicit uid -> restores uid & writeGeneration=1 from worker .meta
    const dev2 = await createOpfsBlockDevice({
      name: "sync-snap.img",
      capacity: 16384,
    });
    const state2 = await dev2.getSnapshotStateAsync();
    assert.equal(state2.uid, "sync-uid-200b");
    assert.equal(state2.writeGeneration, 1);
    await dev2.close();
  } finally {
    globalThis.Worker = origWorker;
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});


test("OpfsBlockDevice zero-length writes preserve writeGeneration/dirtySinceFlush and verifySnapshotState checks uid/writeGeneration/totalBytes", async () => {
  const capacity = 32768;
  const backing = new Uint8Array(capacity);
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate() {},
            read(dst, { at }) {
              dst.set(backing.subarray(at, at + dst.byteLength));
              return dst.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "verify-snap.img",
    capacity,
    storageRoot,
    uid: "verify-uid-201",
    writeGeneration: 2,
  });

  const snap = await dev.sealSnapshot();
  assert.deepEqual(snap, { uid: "verify-uid-201", writeGeneration: 2 });

  // Zero-length write and zero-length writeZeroes must not bump writeGeneration or set dirtySinceFlush
  assert.equal(await dev.write(0, new Uint8Array(0)), 0);
  assert.equal(await dev.writeZeroes(0, 0), 0);
  assert.equal(dev.getSnapshotState().writeGeneration, 2);
  assert.equal(dev.getSnapshotState().dirtySinceFlush, false);
  assert.equal(dev.getSnapshotState().sealed, true);

  // verifySnapshotState matches SnapshotStore.isSnapshotCompatible semantics
  assert.equal(dev.verifySnapshotState({ uid: "verify-uid-201", writeGeneration: 2, totalBytes: capacity }), true);
  assert.equal(dev.verifySnapshotState(null), false);
  assert.equal(dev.verifySnapshotState({ uid: "", writeGeneration: 2, totalBytes: capacity }), false);
  assert.equal(dev.verifySnapshotState({ uid: "other-uid", writeGeneration: 2, totalBytes: capacity }), false);
  assert.equal(dev.verifySnapshotState({ uid: "verify-uid-201", writeGeneration: 3, totalBytes: capacity }), false);
  assert.equal(dev.verifySnapshotState({ uid: "verify-uid-201", writeGeneration: 2, totalBytes: capacity + 512 }), false);

  // Non-empty write invalidates sealed snapshot
  await dev.write(0, new Uint8Array(512).fill(0x99));
  assert.equal(dev.getSnapshotState().writeGeneration, 3);
  assert.equal(dev.verifySnapshotState({ uid: "verify-uid-201", writeGeneration: 2, totalBytes: capacity }), false);
  assert.equal(dev.verifySnapshotState({ uid: "verify-uid-201", writeGeneration: 3, totalBytes: capacity }), true);

  await dev.close();
});


test("OpfsBlockDevice sparse knownZeroPages bitset skips backing reads on zero pages, clears on write, and sets on full-page writeZeroes", async () => {
  const pageSize = 4096;
  const capacity = pageSize * 4;
  const backing = new Uint8Array(capacity);
  backing.fill(0x5a, 0, pageSize); // page 0 has non-zero data on disk
  let syncReadCalls = 0;

  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate() {},
            read(dst, { at }) {
              syncReadCalls += 1;
              dst.set(backing.subarray(at, at + dst.byteLength));
              return dst.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  // 1. Without assumeZeroInit on non-empty disk, reads hit syncHandle.read()
  const conservativeDev = await createOpfsBlockDevice({
    name: "zero-bitset-conservative.img",
    capacity,
    pageSize,
    maxCachedBytes: pageSize * 2,
    storageRoot,
  });
  const out = new Uint8Array(512);
  await conservativeDev.read(pageSize, out);
  assert.equal(syncReadCalls, 1);
  assert.equal(conservativeDev.getStats().zeroPageReadHits, 0);

  // Full-page writeZeroes marks page 1 as known-zero; after eviction, reading page 1 skips syncHandle.read()
  await conservativeDev.writeZeroes(pageSize, pageSize);
  await conservativeDev.write(2 * pageSize, new Uint8Array(pageSize).fill(0x11));
  await conservativeDev.write(3 * pageSize, new Uint8Array(pageSize).fill(0x22));
  const readsBeforeZeroHit = syncReadCalls;
  const zeroProbe = new Uint8Array(512).fill(0xff);
  await conservativeDev.read(pageSize, zeroProbe);
  assert.equal(zeroProbe.every((b) => b === 0), true);
  assert.equal(syncReadCalls, readsBeforeZeroHit);
  assert.equal(conservativeDev.getStats().zeroPageReadHits, 1);

  // Partial-page writeZeroes on page 0 must NOT mark page 0 as known-zero
  await conservativeDev.writeZeroes(512, 512);
  await conservativeDev.read(0, out);
  assert.equal(out[0], 0x5a);
  await conservativeDev.close();

  // 2. With assumeZeroInit: true, uncached reads skip syncHandle.read() until written
  syncReadCalls = 0;
  const zeroInitDev = await createOpfsBlockDevice({
    name: "zero-bitset-init.img",
    capacity,
    pageSize,
    maxCachedBytes: pageSize * 2,
    storageRoot,
    assumeZeroInit: true,
  });
  await zeroInitDev.read(pageSize, zeroProbe);
  assert.equal(zeroProbe.every((b) => b === 0), true);
  assert.equal(syncReadCalls, 0);
  assert.equal(zeroInitDev.getStats().zeroPageReadHits, 1);

  // Writing non-zero to page 1 clears its known-zero bit
  await zeroInitDev.write(pageSize, new Uint8Array(512).fill(0x7c));
  await zeroInitDev.read(pageSize, out);
  assert.equal(out[0], 0x7c);
  const snapState = await zeroInitDev.getSnapshotStateAsync();
  assert.equal(snapState.zeroPageReadHits, 1);
  assert.equal(snapState.skippedZeroWrites, 0);
  await zeroInitDev.close();
});

test("OpfsBlockDevice exposes zeroPageReadHits and worker skippedZeroWrites in getStats() and getSnapshotStateAsync()", async () => {
  const pageSize = 4096;
  const capacity = 4 * pageSize;
  const files = new Map();
  let syncWriteCalls = 0;
  const origWorker = globalThis.Worker;
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;

  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle(name) {
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => (files.get(name) || new Uint8Array(0)).byteLength,
                    truncate(sz) {
                      const cur = files.get(name) || new Uint8Array(0);
                      const next = new Uint8Array(sz);
                      next.set(cur.subarray(0, Math.min(cur.byteLength, sz)), 0);
                      files.set(name, next);
                    },
                    read(buf, { at }) {
                      const cur = files.get(name) || new Uint8Array(0);
                      const dst = new Uint8Array(buf.buffer || buf, buf.byteOffset || 0, buf.byteLength);
                      const end = Math.min(cur.byteLength, at + dst.byteLength);
                      if (end <= at) return 0;
                      dst.set(cur.subarray(at, end), 0);
                      return end - at;
                    },
                    write(buf, { at }) {
                      syncWriteCalls += 1;
                      let cur = files.get(name) || new Uint8Array(0);
                      const src = new Uint8Array(buf.buffer || buf, buf.byteOffset || 0, buf.byteLength);
                      if (at + src.byteLength > cur.byteLength) {
                        const grown = new Uint8Array(at + src.byteLength);
                        grown.set(cur, 0);
                        cur = grown;
                      }
                      cur.set(src, at);
                      files.set(name, cur);
                      return src.byteLength;
                    },
                    flush() {},
                    close() {},
                  };
                },
              };
            },
          };
        },
      },
    },
  });

  const workerMod = await import(`${OPFS_BLOCK_WORKER_URL}?w207stats=${Date.now()}`);
  globalThis.Worker = class ZeroStatsWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
    }
    postMessage(msg) {
      globalThis.self = {
        postMessage: (reply) => queueMicrotask(() => this.onmessage?.({ data: reply })),
      };
      workerMod.handleOpfsWorkerMessage(msg);
    }
    terminate() {}
  };

  try {
    const dev = await createOpfsBlockDevice({
      name: "worker-zero-stats-w207.img",
      capacity,
      pageSize,
      maxCachedBytes: pageSize * 2,
      reset: true,
      assumeZeroInit: true,
    });
    assert.equal(dev.getStats().backend, "worker-sync-access-handle");
    assert.equal(dev.getStats().zeroPageReadHits, 0);
    assert.equal(dev.getStats().skippedZeroWrites, 0);

    // 1. Read known-zero page -> increments zeroPageReadHits
    const probe = new Uint8Array(512);
    await dev.read(0, probe);
    assert.equal(dev.getStats().zeroPageReadHits, 1);

    // 2. Write all-zero page and flush -> worker skips syncHandle.write() and increments skippedZeroWrites
    await dev.write(pageSize, new Uint8Array(pageSize));
    await dev.flush();
    assert.equal(syncWriteCalls, 0);
    assert.equal(dev.getStats().skippedZeroWrites, 1);

    // 3. getSnapshotStateAsync() forwards skippedZeroWrites from OpfsBlockWorker and includes zeroPageReadHits
    const state = await dev.getSnapshotStateAsync();
    assert.equal(state.zeroPageReadHits, 1);
    assert.equal(state.skippedZeroWrites, 1);

    await dev.close();
  } finally {
    globalThis.Worker = origWorker;
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockDevice multi-page read skips OPFS on knownZeroPages and avoids subarray on full cached pages", async () => {
  const pageSize = 4096;
  const capacity = 4 * pageSize;
  const backing = new Uint8Array(capacity);
  let syncReadCalls = 0;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => capacity,
            truncate() {},
            read(dst, { at }) {
              syncReadCalls += 1;
              const slice = backing.subarray(at, at + dst.byteLength);
              dst.set(slice, 0);
              return slice.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "multi-page-zero-read.img",
    capacity,
    pageSize,
    maxCachedBytes: 4 * pageSize,
    storageRoot,
    assumeZeroInit: true,
  });

  // 1. Multi-page uncached read across pages 0..2 skips syncHandle.read() synchronously
  const out3 = new Uint8Array(3 * pageSize).fill(0xaa);
  const readBytes = dev.read(0, out3);
  assert.equal(readBytes, 3 * pageSize);
  assert.equal(syncReadCalls, 0);
  assert.equal(out3.every((b) => b === 0), true);
  assert.equal(dev.getStats().zeroPageReadHits, 3);

  // 2. Write pages 0..1 into cache, then multi-page full-page read avoids subarray()
  await dev.write(0, new Uint8Array(2 * pageSize).fill(0x55));
  const origSubarray = Uint8Array.prototype.subarray;
  let fullPageSubarrayCalls = 0;
  Uint8Array.prototype.subarray = function (...args) {
    if (this.byteLength === pageSize && args[0] === 0 && args[1] === pageSize) {
      fullPageSubarrayCalls += 1;
    }
    return origSubarray.apply(this, args);
  };
  try {
    const out2 = new Uint8Array(2 * pageSize);
    assert.equal(dev.read(0, out2), 2 * pageSize);
    assert.equal(fullPageSubarrayCalls, 0);
    assert.equal(out2.every((b) => b === 0x55), true);
  } finally {
    Uint8Array.prototype.subarray = origSubarray;
  }

  await dev.close();
});

test("OpfsBlockDevice writeZeroes skips OPFS read on full-page miss and no-ops on uncached knownZeroPages", async () => {
  const pageSize = 4096;
  const capacity = 4 * pageSize;
  const backing = new Uint8Array(capacity).fill(0xaa);
  let syncReadCalls = 0;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => capacity,
            truncate() {},
            read(dst, { at }) {
              syncReadCalls += 1;
              const slice = backing.subarray(at, at + dst.byteLength);
              dst.set(slice, 0);
              return slice.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  // 1. Non-zero disk: full-page writeZeroes miss skips syncHandle.read() and zeroes backing on flush
  const dev1 = await createOpfsBlockDevice({
    name: "writezeroes-full-miss.img",
    capacity,
    pageSize,
    maxCachedBytes: 2 * pageSize,
    storageRoot,
  });
  await dev1.writeZeroes(pageSize, pageSize);
  assert.equal(syncReadCalls, 0);
  await dev1.flush();
  assert.equal(backing.subarray(pageSize, 2 * pageSize).every((b) => b === 0), true);
  await dev1.close();

  // 2. assumeZeroInit disk: writeZeroes on uncached knownZeroPages is synchronous and allocates no pages
  syncReadCalls = 0;
  const dev2 = await createOpfsBlockDevice({
    name: "writezeroes-known-zero.img",
    capacity,
    pageSize,
    maxCachedBytes: 2 * pageSize,
    storageRoot,
    assumeZeroInit: true,
  });
  const written = dev2.writeZeroes(0, 2 * pageSize);
  assert.equal(written, 2 * pageSize);
  assert.equal(syncReadCalls, 0);
  assert.equal(dev2.getStats().cachedPages, 0);
  assert.equal(dev2.getStats().dirtyPageCount, 0);
  await dev2.close();
});

test("OpfsBlockDevice caps dirty-page coalesce flush span at 1 MiB and clears cache on close", async () => {
  const pageSize = 65536;
  const totalPages = 32; // 2 MiB contiguous dirty span
  const capacity = totalPages * pageSize;
  const backing = new Uint8Array(capacity);
  const writeSpans = [];
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => capacity,
            truncate() {},
            read(dst, { at }) {
              const slice = backing.subarray(at, at + dst.byteLength);
              dst.set(slice, 0);
              return slice.byteLength;
            },
            write(src, { at }) {
              writeSpans.push(src.byteLength);
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "flush-cap.img",
    capacity,
    pageSize,
    maxCachedBytes: 4 * 1024 * 1024,
    storageRoot,
  });

  for (let p = 0; p < totalPages; p++) {
    const buf = new Uint8Array(pageSize).fill((p + 1) & 0xff);
    await dev.write(p * pageSize, buf);
  }
  assert.equal(dev.getStats().cachedPages, totalPages);
  assert.equal(dev.getStats().dirtyPageCount, totalPages);

  await dev.flush();
  assert.equal(dev.getStats().dirtyPageCount, 0);
  assert.equal(writeSpans.length, 2);
  assert.ok(writeSpans.every((len) => len <= 1024 * 1024));
  for (let p = 0; p < totalPages; p++) {
    assert.equal(backing[p * pageSize], (p + 1) & 0xff);
  }

  await dev.close();
  assert.equal(dev.getStats().cachedPages, 0);
  assert.equal(dev.getStats().closed, true);
});

test("OpfsBlockDevice read-ahead skips knownZeroPages and clears prefetchedPages on eviction", async () => {
  const pageSize = 4096;
  const totalPages = 8;
  const capacity = totalPages * pageSize;
  const backing = new Uint8Array(capacity);
  // Populate pages 0 and 1 with non-zero data; pages 2..7 remain zero
  backing.fill(0x11, 0, pageSize);
  backing.fill(0x22, pageSize, 2 * pageSize);
  let syncReadCalls = 0;
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => 2 * pageSize,
            truncate() {},
            read(dst, { at }) {
              syncReadCalls += 1;
              const slice = backing.subarray(at, at + dst.byteLength);
              dst.set(slice, 0);
              return slice.byteLength;
            },
            write(src, { at }) {
              backing.set(src, at);
              return src.byteLength;
            },
            flush() {},
            close() {},
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "readahead-zero-skip.img",
    capacity,
    pageSize,
    maxCachedBytes: 4 * pageSize,
    storageRoot,
    assumeZeroInit: true,
  });

  // Write pages 0..1 so they are non-zero in cache; pages 2..7 remain knownZeroPages
  await dev.write(0, new Uint8Array(pageSize).fill(0x11));
  await dev.write(pageSize, new Uint8Array(pageSize).fill(0x22));
  assert.equal(dev.getStats().cachedPages, 2);

  // Sequential read on page 0 -> page 1 triggers scheduleReadAhead(1), which must NOT
  // prefetch known-zero pages 2..3 into pageCache
  const out = new Uint8Array(pageSize);
  assert.equal(dev.read(0, out), pageSize);
  assert.equal(dev.read(pageSize, out), pageSize);
  await new Promise((r) => setTimeout(r, 20));
  assert.equal(dev.getStats().cachedPages, 2);

  // Reading page 2 still hits zeroPageReadHits synchronously without syncHandle.read()
  const readsBefore = syncReadCalls;
  assert.equal(dev.read(2 * pageSize, out), pageSize);
  assert.equal(syncReadCalls, readsBefore);
  assert.equal(dev.getStats().zeroPageReadHits, 1);

  await dev.close();
});

test("OpfsBlockDevice mixed multi-page read skips OPFS I/O on uncached knownZeroPages", async () => {
  const pageSize = 4096;
  const capacity = 5 * pageSize;
  const backing = new Uint8Array(capacity);

  const syncReads = [];
  const storageRoot = {
    async getDirectoryHandle() {
      return this;
    },
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return {
            getSize: () => backing.byteLength,
            truncate: () => {},
            flush: () => {},
            close: () => {},
            read(buf, { at = 0 } = {}) {
              syncReads.push({ at, len: buf.byteLength });
              const n = Math.min(buf.byteLength, backing.byteLength - at);
              buf.set(backing.subarray(at, at + n));
              return n;
            },
            write(buf, { at = 0 } = {}) {
              backing.set(buf, at);
              return buf.byteLength;
            },
          };
        },
      };
    },
  };

  // maxCachedBytes = 2 pages so writing pages 0, 2, 3, 4 evicts pages 0 and 2 to backing while page 1 stays knownZeroPage
  const dev = await createOpfsBlockDevice({
    name: "mixed-zero-read.img",
    capacity,
    pageSize,
    maxCachedBytes: 2 * pageSize,
    storageRoot,
    assumeZeroInit: true,
  });
  await dev.write(0, new Uint8Array(pageSize).fill(0x11));
  await dev.write(2 * pageSize, new Uint8Array(pageSize).fill(0x22));
  await dev.write(3 * pageSize, new Uint8Array(pageSize).fill(0x33));
  await dev.write(4 * pageSize, new Uint8Array(pageSize).fill(0x44));

  // Read across pages 0..2 in one multi-page read: page 1 is knownZeroPage -> only 2 OPFS reads (page 0 and page 2)
  syncReads.length = 0;
  const out = new Uint8Array(3 * pageSize);
  assert.equal(await dev.read(0, out), 3 * pageSize);
  assert.deepEqual(syncReads, [
    { at: 0, len: pageSize },
    { at: 2 * pageSize, len: pageSize },
  ]);
  assert.equal(dev.getStats().zeroPageReadHits, 1);
  assert.equal(out[0], 0x11);
  assert.equal(out[pageSize], 0x00);
  assert.equal(out[2 * pageSize], 0x22);

  await dev.close();
});

test("OpfsBlockWorker validates write buffers, preserves Uint32Array bytes, and clears state when close() flush throws", async () => {
  const prevNavDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const prevPost = globalThis.postMessage;
  const posted = [];
  globalThis.postMessage = (msg) => {
    posted.push(msg);
  };

  let closeCalls = 0;
  let flushShouldThrow = false;
  const backing = new Uint8Array(4096);
  Object.defineProperty(globalThis, "navigator", {
    value: {
      storage: {
        async getDirectory() {
          return {
            async getFileHandle(name) {
              if (name.endsWith(".meta")) throw new Error("no meta");
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => backing.byteLength,
                    truncate() {},
                    read(dst, { at }) {
                      const slice = backing.subarray(at, at + dst.byteLength);
                      dst.set(slice, 0);
                      return slice.byteLength;
                    },
                    write(src, { at }) {
                      backing.set(src, at);
                      return src.byteLength;
                    },
                    flush() {
                      if (flushShouldThrow) {
                        throw new Error("flush failed on close");
                      }
                    },
                    close() {
                      closeCalls += 1;
                    },
                  };
                },
              };
            },
          };
        },
      },
    },
    configurable: true,
    writable: true,
  });

  try {
    const { handleOpfsWorkerMessage } = await import(`${OPFS_BLOCK_WORKER_URL}?w226b=${Date.now()}`);
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "worker-err.img", totalBytes: 4096 });
    assert.equal(posted.at(-1).ok, true);

    // Invalid non-buffer write input must fail with RangeError rather than coercing to Uint8Array(123)
    await handleOpfsWorkerMessage({ id: 2, op: "write", offset: 0, buffer: 123 });
    assert.equal(posted.at(-1).ok, false);
    assert.match(posted.at(-1).error, /offset and buffer/);

    // Uint32Array view must write full 4-byte little-endian representation, not truncated elements
    const u32 = new Uint32Array([0x12345678]);
    await handleOpfsWorkerMessage({ id: 3, op: "write", offset: 0, buffer: u32 });
    assert.equal(posted.at(-1).ok, true);
    assert.equal(posted.at(-1).bytesWritten, 4);
    assert.deepEqual(Array.from(backing.subarray(0, 4)), [0x78, 0x56, 0x34, 0x12]);

    // close() when flush() throws must still call syncHandle.close(), clear worker state, and report error
    flushShouldThrow = true;
    await handleOpfsWorkerMessage({ id: 4, op: "close" });
    assert.equal(closeCalls, 1);
    assert.equal(posted.at(-1).ok, false);
    assert.match(posted.at(-1).error, /flush failed on close/);

    // Subsequent read must fail because clearWorkerState() ran despite close() flush throw
    await handleOpfsWorkerMessage({ id: 5, op: "read", offset: 0, length: 4 });
    assert.equal(posted.at(-1).ok, false);
    assert.match(posted.at(-1).error, /handle is not open/);
  } finally {
    if (prevPost === undefined) delete globalThis.postMessage;
    else globalThis.postMessage = prevPost;
    if (prevNavDesc) Object.defineProperty(globalThis, "navigator", prevNavDesc);
    else delete globalThis.navigator;
  }
});

test("OpfsBlockDevice does not re-populate pageCache when close() races with in-flight read", async () => {
  let resolveSlice = null;
  const storageRoot = {
    async getFileHandle() {
      return {
        async getFile() {
          return {
            size: 131072,
            slice(start, end) {
              return {
                arrayBuffer() {
                  return new Promise((resolve) => {
                    resolveSlice = () => resolve(new Uint8Array(end - start).fill(0x5a).buffer);
                  });
                },
              };
            },
          };
        },
      };
    },
  };

  const dev = await createOpfsBlockDevice({
    name: "close-race.img",
    capacity: 131072,
    storageRoot,
    pageSize: 65536,
    sectorSize: 512,
  });

  const out = new Uint8Array(131072);
  const readPromise = dev.read(0, out);
  await new Promise((r) => setTimeout(r, 10));
  assert.ok(typeof resolveSlice === "function");

  const closePromise = dev.close();
  resolveSlice();

  await assert.rejects(readPromise, /OpfsBlockDevice is closed/);
  await closePromise;
  assert.equal(dev.getStats().closed, true);
  assert.equal(dev.getStats().cachedPages, 0);
});
